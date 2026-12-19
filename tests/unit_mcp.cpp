// Unit tests of Claude's MCP tools: the MCP protocol handling (against a fake
// editor) and the local IPC channel (a real server and client in this process).
#include "core/ipc.hpp"
#include "mcp/mcp_server.hpp"
#include "panels/claude_integration.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#else
#include <unistd.h>
#endif

namespace {

int g_failures = 0;
int g_checks = 0;

#define CHECK(condition)                                                                  \
	do {                                                                                  \
		++g_checks;                                                                       \
		if (!(condition)) {                                                               \
			++g_failures;                                                                 \
			std::fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #condition); \
		}                                                                                 \
	} while (0)

using ed::Json;

class FakeEditor final : public ed::mcp::EditorLink {
public:
	std::string last_method;
	Json last_params;
	bool running = true;
	std::optional<Json> call(const std::string& method, const Json& params, std::string& error) override {
		last_method = method;
		last_params = params;
		if (!running) {
			error = "the editor is not running";
			return std::nullopt;
		}
		if (method == "editor_state") return Json::object({ { "open_files", Json::array({ "/a/b.cpp" }) } });
		if (method == "browser_screenshot") return Json::object({ { "image", "iVBORw0KGgo=" }, { "mime", "image/png" }, { "text", "Screenshot of http://localhost:4200/" } });
		return Json::object({ { "text", "done: " + method }, { "is_error", method == "add_place" } });
	}
};

Json parse(const std::optional<std::string>& line) {
	if (!line) return Json();
	const auto v = Json::parse(*line);
	return v ? *v : Json();
}

void test_mcp_protocol() {
	FakeEditor editor;
	ed::mcp::Server server(editor, "s-1", "/work/repo");

	// initialize: the asked version when known, the newest otherwise
	Json r = parse(server.handle(R"({"jsonrpc":"2.0","id":1,"method":"initialize","params":{"protocolVersion":"2025-03-26","capabilities":{}}})"));
	CHECK(r["jsonrpc"].as_string() == "2.0");
	CHECK(r["id"].as_int() == 1);
	CHECK(r["result"]["protocolVersion"].as_string() == "2025-03-26");
	CHECK(r["result"]["serverInfo"]["name"].as_string() == "odin");
	CHECK(r["result"]["capabilities"].has("tools"));
	r = parse(server.handle(R"({"jsonrpc":"2.0","id":"x","method":"initialize","params":{"protocolVersion":"1999-01-01"}})"));
	CHECK(r["id"].as_string() == "x");
	CHECK(r["result"]["protocolVersion"].as_string() == "2025-06-18");

	// notifications get no answer
	CHECK(!server.handle(R"({"jsonrpc":"2.0","method":"notifications/initialized"})"));
	CHECK(!server.handle(R"({"jsonrpc":"2.0","method":"notifications/cancelled","params":{"requestId":3}})"));

	r = parse(server.handle(R"({"jsonrpc":"2.0","id":2,"method":"ping"})"));
	CHECK(r["result"].is_object());

	// tools/list: the tools, each with an object input schema
	r = parse(server.handle(R"({"jsonrpc":"2.0","id":3,"method":"tools/list"})"));
	const Json tools = r["result"]["tools"]; // a copy: r is reassigned below
	CHECK(tools.size() == 57); // 29 + search, find_files (features/index_search) + delegate, delegation_status, delegation_result, delegation_cancel, run_flow (src/flow) + message_agent, reply, inbox_agent, queue_task, queue_status (src/agentmsg) + search_scope_get, search_scope_set, editor_commands, run_editor_command, open_git, open_view, open_workspace + team_list, engines_list, teammate_set, teammate_create, workflow_get, workflow_set (the app: src/assistant) + engine_setup_get, engine_mcp_add, engine_mcp_remove (src/engine/engine_setup)
	// the tool list is pinned with the plugin's version: a tool added or removed -> raise
	// kPluginVersion too (an installed plugin is then updated quietly at startup, so the terminal's
	// Claude and the sessions get the new list) and the count above
	CHECK(std::string(ed::panels::kPluginVersion) == "2.4.0");
	std::vector<std::string> names;
	for (const Json& t : tools.items()) {
		names.push_back(t["name"].as_string());
		CHECK(t["inputSchema"]["type"].as_string() == "object");
		CHECK(!t["description"].as_string().empty());
	}
	for (const char* n : { "editor_state", "open_file", "show_diff", "mark_for_review", "add_place", "set_status", "ask_user", "run_targets",
			 "run_logs", "docker_containers", "pipeline_status", "job_log", "mr_list", "mr_detail", "mr_threads", "run_start", "run_stop", "run_restart", "remember", "save_clip",
			 "browser_open", "browser_reload", "browser_screenshot", "browser_console", "browser_network_errors", "browser_dom_query", "browser_click", "browser_type" })
		CHECK(std::find(names.begin(), names.end(), n) != names.end());
	// the browser tools: forwarded like the others; a screenshot comes back as an image block, its caption after it
	r = parse(server.handle(R"({"jsonrpc":"2.0","id":43,"method":"tools/call","params":{"name":"browser_screenshot","arguments":{"selector":"h1"}}})"));
	CHECK(editor.last_method == "browser_screenshot" && editor.last_params["selector"].as_string() == "h1" && editor.last_params["session"].as_string() == "s-1");
	CHECK(r["result"]["content"][0]["type"].as_string() == "image" && r["result"]["content"][0]["mimeType"].as_string() == "image/png");
	CHECK(r["result"]["content"][0]["data"].as_string() == "iVBORw0KGgo=" && r["result"]["content"][1]["text"].as_string().starts_with("Screenshot"));
	r = parse(server.handle(R"({"jsonrpc":"2.0","id":44,"method":"tools/call","params":{"name":"browser_dom_query","arguments":{"selector":"h1.title"}}})"));
	CHECK(editor.last_method == "browser_dom_query" && r["result"]["content"][0]["text"].as_string() == "done: browser_dom_query");

	// the app's tools (the Odin Assistant, src/assistant): their contracts, as a Claude calls them
	for (const Json& t : tools.items()) {
		const std::string n = t["name"].as_string();
		if (n == "search_scope_set") {
			CHECK(!t["annotations"]["readOnlyHint"].as_bool());
			for (const char* k : { "only", "include", "exclude" }) CHECK(t["inputSchema"]["properties"][k]["type"].as_string() == "array");
			CHECK(t["inputSchema"]["properties"]["reset"]["type"].as_string() == "boolean");
			CHECK(!t["inputSchema"].has("required"));
		}
		if (n == "search_scope_get" || n == "editor_commands" || n == "open_view" || n == "open_git") CHECK(t["annotations"]["readOnlyHint"].as_bool());
		if (n == "open_git") {
			CHECK(t["inputSchema"]["required"][0].as_string() == "view");
			CHECK(t["inputSchema"]["properties"]["view"]["enum"].size() == 4);
			CHECK(t["inputSchema"]["properties"].has("branch") && t["inputSchema"]["properties"].has("repo"));
		}
		if (n == "run_editor_command") CHECK(t["inputSchema"]["required"][0].as_string() == "id" && !t["annotations"]["readOnlyHint"].as_bool());
		if (n == "open_view") CHECK(t["inputSchema"]["required"][0].as_string() == "name");
		if (n == "open_workspace") {
			CHECK(!t["inputSchema"].has("required") && !t["annotations"]["readOnlyHint"].as_bool());
			CHECK(t["inputSchema"]["properties"].has("name") && t["inputSchema"]["properties"].has("path"));
		}
		// the team and the workflow: reads, and changes the user approves (with a diff) first
		if (n == "team_list" || n == "engines_list" || n == "workflow_get") CHECK(t["annotations"]["readOnlyHint"].as_bool());
		if (n == "teammate_set") {
			CHECK(!t["annotations"]["readOnlyHint"].as_bool() && t["inputSchema"]["required"][0].as_string() == "id");
			for (const char* k : { "engine", "model", "enabled", "tools", "write_file" }) CHECK(t["inputSchema"]["properties"].has(k));
		}
		if (n == "teammate_create") CHECK(t["inputSchema"]["required"].size() == 3 && t["inputSchema"]["properties"]["tools"]["type"].as_string() == "array");
		if (n == "workflow_set") {
			CHECK(!t["annotations"]["readOnlyHint"].as_bool() && !t["inputSchema"].has("required"));
			CHECK(t["inputSchema"]["properties"]["ops"]["type"].as_string() == "array" && t["inputSchema"]["properties"]["stages"]["type"].as_string() == "array");
		}
	}
	for (const char* n : { "team_list", "engines_list", "teammate_set", "teammate_create", "workflow_get", "workflow_set", "engine_setup_get", "engine_mcp_add", "engine_mcp_remove" })
		CHECK(std::find(names.begin(), names.end(), n) != names.end());
	// an engine's own setup: read; MCP servers added / removed (the user approves first)
	for (const Json& t : tools.items()) {
		const std::string n = t["name"].as_string();
		if (n == "engine_setup_get") CHECK(t["annotations"]["readOnlyHint"].as_bool() && t["inputSchema"]["required"][0].as_string() == "engine");
		if (n == "engine_mcp_add") CHECK(!t["annotations"]["readOnlyHint"].as_bool() && t["inputSchema"]["required"].size() == 3 && t["inputSchema"]["properties"]["args"]["type"].as_string() == "array");
		if (n == "engine_mcp_remove") CHECK(!t["annotations"]["readOnlyHint"].as_bool() && t["inputSchema"]["required"].size() == 2);
		// the skills a bot relies on (checked against its engine's)
		if (n == "teammate_set" || n == "teammate_create") CHECK(t["inputSchema"]["properties"]["skills"]["type"].as_string() == "array");
	}
	r = parse(server.handle(R"({"jsonrpc":"2.0","id":62,"method":"tools/call","params":{"name":"engine_mcp_add","arguments":{"engine":"codex","name":"fs","command":"npx","args":["-y","x"]}}})"));
	CHECK(editor.last_method == "engine_mcp_add" && editor.last_params["args"].size() == 2 && editor.last_params["session"].as_string() == "s-1");
	// "substitui o Revi pelo agy no review": the ops go to the editor as given, with the session
	r = parse(server.handle(R"({"jsonrpc":"2.0","id":60,"method":"tools/call","params":{"name":"workflow_set","arguments":{"ops":[{"op":"replace_agent","stage":"review","agent":"Revi","engine":"agy"}]}}})"));
	CHECK(editor.last_method == "workflow_set" && editor.last_params["ops"][0]["engine"].as_string() == "agy" && editor.last_params["session"].as_string() == "s-1");
	CHECK(r["result"]["content"][0]["text"].as_string() == "done: workflow_set");
	r = parse(server.handle(R"({"jsonrpc":"2.0","id":61,"method":"tools/call","params":{"name":"teammate_set","arguments":{"id":"maestro","model":"Opus 5.5"}}})"));
	CHECK(editor.last_method == "teammate_set" && editor.last_params["model"].as_string() == "Opus 5.5");
	// "filtra no file explorer só as pastas da apuração": the patterns go to the editor as given, with the session
	r = parse(server.handle(R"({"jsonrpc":"2.0","id":50,"method":"tools/call","params":{"name":"search_scope_set","arguments":{"only":["apuracao"]}}})"));
	CHECK(editor.last_method == "search_scope_set");
	CHECK(editor.last_params["only"].size() == 1 && editor.last_params["only"][0].as_string() == "apuracao");
	CHECK(editor.last_params["session"].as_string() == "s-1" && editor.last_params["cwd"].as_string() == "/work/repo");
	CHECK(r["result"]["content"][0]["text"].as_string() == "done: search_scope_set" && !r["result"]["isError"].as_bool());
	r = parse(server.handle(R"({"jsonrpc":"2.0","id":51,"method":"tools/call","params":{"name":"search_scope_set","arguments":{"reset":true,"exclude":["infra","*-worker"]}}})"));
	CHECK(editor.last_params["reset"].as_bool() && editor.last_params["exclude"][1].as_string() == "*-worker");
	// "abre o git merge da branch feature/x"
	r = parse(server.handle(R"({"jsonrpc":"2.0","id":52,"method":"tools/call","params":{"name":"open_git","arguments":{"view":"merge","branch":"feature/x"}}})"));
	CHECK(editor.last_method == "open_git" && editor.last_params["view"].as_string() == "merge" && editor.last_params["branch"].as_string() == "feature/x");
	CHECK(r["result"]["content"][0]["text"].as_string() == "done: open_git");
	for (const char* n : { "search_scope_get", "editor_commands", "run_editor_command", "open_view" }) {
		const std::string line = std::string(R"({"jsonrpc":"2.0","id":53,"method":"tools/call","params":{"name":")") + n + R"(","arguments":{"id":"view.wrap","name":"pipelines"}}})";
		r = parse(server.handle(line));
		CHECK(editor.last_method == n && !r["result"]["isError"].as_bool());
	}

	// search / find_files (features/index_search): read-only, forwarded with the query and the session
	for (const Json& t : tools.items()) {
		if (t["name"].as_string() == "search" || t["name"].as_string() == "find_files")
			CHECK(t["annotations"]["readOnlyHint"].as_bool() && t["inputSchema"]["required"][0].as_string() == "query");
	}
	r = parse(server.handle(R"({"jsonrpc":"2.0","id":54,"method":"tools/call","params":{"name":"search","arguments":{"query":"func Hello","glob":"*.go","context":2}}})"));
	CHECK(editor.last_method == "search" && editor.last_params["query"].as_string() == "func Hello" && editor.last_params["glob"].as_string() == "*.go");
	CHECK(editor.last_params["session"].as_string() == "s-1" && !r["result"]["isError"].as_bool());
	r = parse(server.handle(R"({"jsonrpc":"2.0","id":55,"method":"tools/call","params":{"name":"find_files","arguments":{"query":"usrctl"}}})"));
	CHECK(editor.last_method == "find_files" && editor.last_params["query"].as_string() == "usrctl");

	// tools/call: forwarded with the session and the folder
	r = parse(server.handle(
		R"({"jsonrpc":"2.0","id":4,"method":"tools/call","params":{"name":"mark_for_review","arguments":{"files":[{"path":"a.cpp","note":"n"}]}}})"));
	CHECK(editor.last_method == "mark_for_review");
	CHECK(editor.last_params["session"].as_string() == "s-1");
	CHECK(editor.last_params["cwd"].as_string() == "/work/repo");
	CHECK(editor.last_params["files"].size() == 1);
	CHECK(r["result"]["content"][0]["type"].as_string() == "text");
	CHECK(r["result"]["content"][0]["text"].as_string() == "done: mark_for_review");
	CHECK(!r["result"]["isError"].as_bool());
	// the run tools: forwarded with their arguments; run_logs needs a target
	r = parse(server.handle(
		R"({"jsonrpc":"2.0","id":40,"method":"tools/call","params":{"name":"run_logs","arguments":{"target":"api","tail":50,"grep":"panic"}}})"));
	CHECK(editor.last_method == "run_logs");
	CHECK(editor.last_params["target"].as_string() == "api");
	CHECK(editor.last_params["tail"].as_int() == 50);
	CHECK(editor.last_params["grep"].as_string() == "panic");
	CHECK(r["result"]["content"][0]["text"].as_string() == "done: run_logs");
	for (const Json& t : tools.items()) {
		if (t["name"].as_string() == "run_logs") CHECK(t["inputSchema"]["required"][0].as_string() == "target");
		if (t["name"].as_string() == "run_targets") CHECK(t["annotations"]["readOnlyHint"].as_bool());
		if (t["name"].as_string() == "run_restart") CHECK(t["inputSchema"]["properties"]["rebuild"]["type"].as_string() == "boolean");
	}
	r = parse(server.handle(R"({"jsonrpc":"2.0","id":41,"method":"tools/call","params":{"name":"run_restart","arguments":{"target":"api","rebuild":true}}})"));
	CHECK(editor.last_method == "run_restart" && editor.last_params["rebuild"].as_bool());
	// save_clip: forwarded with its text and label; text is required
	for (const Json& t : tools.items()) {
		if (t["name"].as_string() == "save_clip") {
			CHECK(t["inputSchema"]["required"][0].as_string() == "text");
			CHECK(t["inputSchema"]["properties"]["label"]["type"].as_string() == "string");
		}
	}
	r = parse(server.handle(
		R"({"jsonrpc":"2.0","id":42,"method":"tools/call","params":{"name":"save_clip","arguments":{"text":"Cenario: login\nDado...","label":"login"}}})"));
	CHECK(editor.last_method == "save_clip");
	CHECK(editor.last_params["text"].as_string() == "Cenario: login\nDado...");
	CHECK(editor.last_params["label"].as_string() == "login");
	CHECK(editor.last_params["session"].as_string() == "s-1");
	// a tool error from the editor
	r = parse(server.handle(R"({"jsonrpc":"2.0","id":5,"method":"tools/call","params":{"name":"add_place","arguments":{"path":"/x"}}})"));
	CHECK(r["result"]["isError"].as_bool());
	// a structured result comes back as JSON text
	r = parse(server.handle(R"({"jsonrpc":"2.0","id":6,"method":"tools/call","params":{"name":"editor_state","arguments":{}}})"));
	const auto state = Json::parse(r["result"]["content"][0]["text"].as_string());
	CHECK(state && (*state)["open_files"][0].as_string() == "/a/b.cpp");
	// unknown tool: a tool error, not a protocol error
	r = parse(server.handle(R"({"jsonrpc":"2.0","id":7,"method":"tools/call","params":{"name":"rm_rf","arguments":{}}})"));
	CHECK(r["result"]["isError"].as_bool());
	// no editor: a tool error that says so
	editor.running = false;
	r = parse(server.handle(R"({"jsonrpc":"2.0","id":8,"method":"tools/call","params":{"name":"set_status","arguments":{"text":"t"}}})"));
	CHECK(r["result"]["isError"].as_bool());
	CHECK(r["result"]["content"][0]["text"].as_string().find("not running") != std::string::npos);

	// protocol errors
	r = parse(server.handle("not json"));
	CHECK(r["error"]["code"].as_int() == -32700);
	r = parse(server.handle(R"({"jsonrpc":"2.0","id":9,"method":"resources/list"})"));
	CHECK(r["error"]["code"].as_int() == -32601);
	r = parse(server.handle(R"({"jsonrpc":"2.0","id":10,"method":"tools/call","params":{}})"));
	CHECK(r["error"]["code"].as_int() == -32602);
}

std::string test_endpoint() {
#ifdef _WIN32
	return "\\\\.\\pipe\\odin_unit_test-" + std::to_string(GetCurrentProcessId());
#else
	return (std::filesystem::temp_directory_path() / ("ce_ut_" + std::to_string(::getpid()) + ".sock")).string();
#endif
}

void test_ipc() {
	ed::ipc::Server server;
	std::string error;
	std::vector<ed::ipc::Server::Reply> held; // a slow answer (like ask_user)
	std::mutex held_mutex;
	const std::string endpoint = test_endpoint();
	const bool started = server.start(endpoint, [&](const Json& request, ed::ipc::Server::Reply reply) {
		const std::string method = request["method"].as_string();
		if (method == "echo") reply(Json::object({ { "result", request["params"] } }));
		else if (method == "fail") reply(Json::object({ { "error", "it failed" } }));
		else if (method == "later") {
			std::lock_guard lock(held_mutex);
			held.push_back(std::move(reply));
		} else reply(Json::object({ { "error", "unknown" } }));
	}, error);
	CHECK(started);
	if (!started) {
		std::fprintf(stderr, "ipc server: %s\n", error.c_str());
		return;
	}

	ed::ipc::Client client(endpoint);
	// a big payload with newlines in strings: framing is one JSON per line
	std::string big(200000, 'x');
	big[1000] = '\n';
	auto r = client.call("echo", Json::object({ { "text", big }, { "n", 42 } }), error);
	if (!r) std::fprintf(stderr, "ipc echo: %s\n", error.c_str());
	CHECK(r && (*r)["text"].as_string() == big);
	CHECK(r && (*r)["n"].as_int() == 42);
	r = client.call("fail", Json::object(), error);
	CHECK(!r && error == "it failed");
	// many calls on one connection
	int ok = 0;
	for (int i = 0; i < 50; ++i) {
		r = client.call("echo", Json::object({ { "i", i } }), error);
		if (r && (*r)["i"].as_int() == i) ++ok;
		else if (!r && i < 3) std::fprintf(stderr, "ipc echo %d: %s\n", i, error.c_str());
	}
	CHECK(ok == 50);

	// a held answer from another thread, while a second client keeps working
	std::atomic<bool> got{ false };
	std::thread waiter([&] {
		ed::ipc::Client slow(endpoint);
		std::string e;
		const auto answer = slow.call("later", Json::object(), e);
		got = answer && (*answer)["answer"].as_string() == "yes";
	});
	for (int i = 0; i < 200; ++i) {
		{
			std::lock_guard lock(held_mutex);
			if (!held.empty()) break;
		}
		std::this_thread::sleep_for(std::chrono::milliseconds(10));
	}
	r = client.call("echo", Json::object({ { "meanwhile", true } }), error);
	CHECK(r && (*r)["meanwhile"].as_bool());
	{
		std::lock_guard lock(held_mutex);
		CHECK(held.size() == 1);
		if (!held.empty()) held.front()(Json::object({ { "result", Json::object({ { "answer", "yes" } }) } }));
	}
	waiter.join();
	CHECK(got);

	// a line that is not JSON gets an error line, the connection stays up
	{
		auto c = ed::ipc::Connection::connect(endpoint, error);
		CHECK(c != nullptr);
		if (c) {
			CHECK(c->write_line("garbage"));
			std::string line;
			CHECK(c->read_line(line));
			const auto v = Json::parse(line);
			CHECK(v && (*v)["error"].is_string());
			CHECK(c->write_line(R"({"id":5,"method":"echo","params":{"k":1}})"));
			CHECK(c->read_line(line));
			const auto w = Json::parse(line);
			CHECK(w && (*w)["id"].as_int() == 5 && (*w)["result"]["k"].as_int() == 1);
		}
	}

	server.stop();
	// stopped: a call fails cleanly
	ed::ipc::Client late(endpoint);
	r = late.call("echo", Json::object(), error);
	CHECK(!r && !error.empty());
	// nobody there at all
	ed::ipc::Client none(endpoint + "-missing");
	r = none.call("echo", Json::object(), error);
	CHECK(!r && error.find("not running") != std::string::npos);
}

// the plugin's MCP declaration and SessionStart context
void test_plugin_files() {
	const auto mcp = Json::parse(ed::panels::mcp_json("C:\\Program Files\\Odin\\odin-editor.exe"));
	CHECK(mcp.has_value());
	if (mcp) {
		const Json& server = (*mcp)["mcpServers"]["odin"];
		CHECK(server["args"].size() == 1 && server["args"][0].as_string() == "--mcp");
#ifdef _WIN32
		CHECK(server["command"].as_string() == "C:/Program Files/Odin/odin-editor.exe"); // forward slashes
#endif
		CHECK(!server["command"].as_string().empty());
	}
	// a session's own server (the Odin Assistant: the RUNNING editor, whatever plugin is installed):
	// its name, `<exe> --mcp`, and this editor's IPC endpoint / session key in its environment
	{
		const auto own = Json::parse(ed::panels::mcp_json("/Applications/Odin.app/Contents/MacOS/odin-editor", "odin-assistant",
			{ "ODIN_IPC=/tmp/odin-1.sock", "ODIN_SESSION=odin-assistant-1", "broken" }));
		CHECK(own.has_value());
		if (own) {
			CHECK(!(*own)["mcpServers"].has("odin"));
			const Json& server = (*own)["mcpServers"]["odin-assistant"];
			CHECK(server["command"].as_string() == "/Applications/Odin.app/Contents/MacOS/odin-editor");
			CHECK(server["args"].size() == 1 && server["args"][0].as_string() == "--mcp");
			CHECK(server["env"]["ODIN_IPC"].as_string() == "/tmp/odin-1.sock" && server["env"]["ODIN_SESSION"].as_string() == "odin-assistant-1");
			CHECK(server["env"].size() == 2); // "broken" (no '=') left out
		}
		const auto bare = Json::parse(ed::panels::mcp_json("/opt/odin", "odin", {}));
		CHECK(bare && (*bare)["mcpServers"]["odin"]["command"].as_string() == "/opt/odin" && !(*bare)["mcpServers"]["odin"].has("env"));
	}
	// whether the installed plugin's server is this editor: this version, this program
	{
		ed::panels::IntegrationState st;
		const std::filesystem::path exe = "/opt/odin/odin-editor";
		CHECK(!ed::panels::integration_serves(st, exe)); // not installed
		st.installed = true;
		st.version = ed::panels::kPluginVersion;
		st.exe = "/opt/odin/odin-editor";
		CHECK(ed::panels::integration_serves(st, exe));
		st.version = "2.0.0"; // older: its tool list is not this editor's
		CHECK(!ed::panels::integration_serves(st, exe));
		st.version = ed::panels::kPluginVersion;
		st.exe = "/Users/me/dev/odin/build/odin-editor"; // another copy (another build)
		CHECK(!ed::panels::integration_serves(st, exe));
		CHECK(std::string(ed::panels::kPluginToolsPrefix) == "mcp__plugin_odin_odin");
	}
	const std::string context = ed::panels::session_context();
	CHECK(std::count(context.begin(), context.end(), '\n') + 1 <= 12);
	for (const char* tool : { "mark_for_review", "set_status", "open_file", "ask_user" }) CHECK(context.find(tool) != std::string::npos);
	const std::string script = ed::panels::session_start_script();
	CHECK(script.find("ODIN_IPC") != std::string::npos);
	CHECK(script.find("CUSTOM_EDITOR_IPC") != std::string::npos); // an editor of before the rename
	CHECK(script.find("@CONTEXT@") == std::string::npos && script.find("@CURRENT@") == std::string::npos);
	CHECK(context.find("Odin") != std::string::npos && context.find("\"odin\"") != std::string::npos);
	// the hook appends where ODIN_EVENTS (or the old CUSTOM_EDITOR_EVENTS) says
	const std::string hook = ed::panels::hook_script();
	CHECK(hook.find("ODIN_EVENTS") != std::string::npos && hook.find("CUSTOM_EDITOR_EVENTS") != std::string::npos);
	// the plugin's names, and the one of before the rename it replaces
	CHECK(std::string(ed::panels::kPlugin) == "odin" && std::string(ed::panels::kMarketplace) == "odin");
	const std::string listed = "Configured marketplaces:\n\n  \xE2\x9D\xAF custom-editor\n    Source: Directory (/Users/me/.config/custom_editor/claude-plugin)\n"
							   "  \xE2\x9D\xAF claude-plugins-official\n    Source: GitHub (anthropics/claude-plugins-official)\n";
	CHECK(ed::panels::cli_lists(listed, ed::panels::kLegacyMarketplace));
	CHECK(!ed::panels::cli_lists(listed, ed::panels::kMarketplace));
	CHECK(!ed::panels::cli_lists(listed, "claude-plugins"));
	CHECK(ed::panels::cli_lists("* odin (/home/me/.config/odin/claude-plugin)\n", "odin"));
	CHECK(!ed::panels::cli_lists("  odin-tools\n    Source: Directory (/x/odin/y)\n", "odin"));
	// Odin's integration offered once per place ("" this computer, a host's key) and engine
	{
		using ed::panels::integration_offered, ed::panels::with_integration_offered;
		std::string offers = with_integration_offered("", "", "codex");
		CHECK(offers == "\tcodex\n");
		CHECK(integration_offered(offers, "", "codex") && !integration_offered(offers, "", "kiro"));
		CHECK(!integration_offered(offers, "ssh:dev", "codex"));
		offers = with_integration_offered(offers, "ssh:dev", "codex");
		CHECK(integration_offered(offers, "ssh:dev", "codex") && integration_offered(offers, "", "codex"));
		CHECK(with_integration_offered(offers, "ssh:dev", "codex") == offers); // not twice
		CHECK(with_integration_offered(offers, "", "") == offers);             // no engine: nothing
		CHECK(!integration_offered(offers, "", "code")); // a whole line, not a prefix
		CHECK(integration_offered("x\tagy\r\n", "x", "agy"));            // written on Windows
		CHECK(with_integration_offered("\tagy", "", "kiro") == "\tagy\n\tkiro\n");
	}
	CHECK(script.find("current.json") != std::string::npos);
	// an old install (or one from another folder) is updated
	ed::panels::IntegrationState state;
	state.installed = true;
	state.version = "1.0.0";
	CHECK(ed::panels::integration_outdated(state));
	state.installed = false;
	CHECK(!ed::panels::integration_outdated(state));
}

} // namespace

int main() {
	test_mcp_protocol();
	test_plugin_files();
	test_ipc();
	std::printf("%d checks, %d failures\n", g_checks, g_failures);
	return g_failures == 0 ? 0 : 1;
}
