// The Agent Client Protocol client (src/engine/acp_protocol) against a scripted agent: the
// handshake, a streamed turn (thoughts, text, the plan, an edit with its diff, a command), a
// permission request answered (and a rule answering one), cancel, resuming (session/load,
// session/resume, an agent that cannot), the client's file writes; what the editor's
// conversation model and AI CHANGES make of the lines. And Kiro's files (src/engine/kiro_model).
#include "session/agent_protocol.hpp"
#include "session/ai_changes.hpp"
#include "session/approval_rules.hpp"
#include "engine/acp_protocol.hpp"
#include "engine/kiro_model.hpp"

#include <cstdio>
#include <format>
#include <fstream>
#include <map>
#include <string>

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

namespace fs = std::filesystem;
using namespace ed;
using engine::acp::Client;
using engine::acp::Out;

void write(const fs::path& file, const std::string& text) {
	std::error_code error;
	fs::create_directories(file.parent_path(), error);
	std::ofstream(file, std::ios::binary) << text;
}

std::string read(const fs::path& file) {
	std::ifstream in(file, std::ios::binary);
	return std::string(std::istreambuf_iterator<char>(in), {});
}

// the requests the client sent, parsed
std::vector<Json> sent(const Out& out) {
	std::vector<Json> v;
	for (const std::string& s : out.send) {
		if (auto j = Json::parse(s)) v.push_back(*j);
	}
	return v;
}

std::optional<Json> find_method(const std::vector<Json>& msgs, const std::string& method) {
	for (const Json& m : msgs)
		if (m["method"].as_string() == method) return m;
	return std::nullopt;
}

std::string update(const std::string& session, const Json& u) {
	return Json::object({ { "jsonrpc", "2.0" }, { "method", "session/update" }, { "params", Json::object({ { "sessionId", Json(session) }, { "update", u } }) } }).dump();
}

std::string result(int id, Json r) { return Json::object({ { "jsonrpc", "2.0" }, { "id", id }, { "result", std::move(r) } }).dump(); }

// the client plus what the UI and the transcript got
struct Harness {
	Client client;
	session::Conversation chat;
	std::vector<std::string> transcript;
	std::vector<engine::Event> events;
	std::map<std::string, std::string> files;
	Harness() {
		client.now_iso = [] { return std::string("2026-11-29T10:00:00.000Z"); };
		client.read_file = [this](const std::string& p) -> std::optional<std::string> {
			const auto it = files.find(p);
			if (it == files.end()) return std::nullopt;
			return it->second;
		};
		client.write_file = [this](const std::string& p, const std::string& t) {
			if (!p.starts_with("/proj/")) return false;
			files[p] = t;
			return true;
		};
	}
	Out take(Out out) {
		for (const engine::Event& e : out.events) {
			events.push_back(e);
			chat.apply(e);
		}
		for (const std::string& l : out.transcript) transcript.push_back(l);
		return out;
	}
	Out feed(const std::string& line) {
		Out out;
		client.receive(line, out);
		return take(std::move(out));
	}
};

void test_patch() {
	const Json p = engine::acp::structured_patch("a\nb\nc\nd\ne\nf\ng\nh\n", "a\nb\nc\nD\ne\nf\ng\nh\nI\n");
	CHECK(p.size() == 2 || p.size() == 1);
	const Json& h = p[0];
	CHECK(h["oldStart"].as_int() == 1 && h["lines"][3].as_string() == "-d" && h["lines"][4].as_string() == "+D");
	// a part of a file: its lines counted from where it sits
	const Json q = engine::acp::structured_patch("x\n", "y\n", 10);
	CHECK(q.size() == 1 && q[0]["oldStart"].as_int() == 11 && q[0]["newStart"].as_int() == 11);
	CHECK(engine::acp::structured_patch("same\n", "same\n").size() == 0);
}

void test_map_tool() {
	using engine::acp::map_tool;
	auto edit = map_tool(*Json::parse(R"({"kind":"edit","title":"Fix main","content":[{"type":"diff","path":"/p/a.go","oldText":"x","newText":"y"}]})"));
	CHECK(edit.name == "Edit" && edit.input["file_path"].as_string() == "/p/a.go" && edit.input["new_string"].as_string() == "y");
	auto create = map_tool(*Json::parse(R"({"kind":"edit","content":[{"type":"diff","path":"/p/n.go","newText":"package n"}]})"));
	CHECK(create.name == "Write" && create.input["content"].as_string() == "package n");
	auto bash = map_tool(*Json::parse(R"({"kind":"execute","title":"Run tests","rawInput":{"command":["go","test","./..."]}})"));
	CHECK(bash.name == "Bash" && bash.input["command"].as_string() == "go test ./..." && bash.input["description"].as_string() == "Run tests");
	auto read = map_tool(*Json::parse(R"({"kind":"read","title":"Read x","locations":[{"path":"/p/x.go","line":3}]})"));
	CHECK(read.name == "Read" && read.input["file_path"].as_string() == "/p/x.go");
	auto other = map_tool(*Json::parse(R"({"kind":"other","name":"web_search","title":"Search the web","rawInput":{"q":"acp"}})"));
	CHECK(other.name == "web_search" && other.input["q"].as_string() == "acp");
	auto shell = map_tool(*Json::parse(R"({"kind":"other","title":"shell","rawInput":{"command":"ls -la"}})"));
	CHECK(shell.name == "Bash" && shell.input["command"].as_string() == "ls -la");
	// Antigravity's call of an MCP tool: mcp__<server>__<tool> with its arguments (not "Bash: MCP Tool delegate")
	auto mcp = map_tool(*Json::parse(R"({"kind":"execute","title":"MCP Tool delegate","rawInput":{"ServerName":"odin","ToolName":"delegate","Arguments":{"teammate":"fixo","wait":true}}})"));
	CHECK(mcp.name == "mcp__odin__delegate" && mcp.input["teammate"].as_string() == "fixo" && !mcp.input.has("command"));
}

void test_turn() {
	Harness h;
	h.files["/proj/main.go"] = "package main\n\nfunc main() {\n\tprintln(\"hi\")\n}\n";
	engine::acp::Options o;
	o.cwd = "/proj";
	o.mcp_servers = Json::array({ Json::object({ { "name", "odin" }, { "command", "/bin/ed" }, { "args", Json::array({ "--mcp" }) }, { "env", Json::array() } }) });
	Out out;
	h.client.begin(o, out);
	auto msgs = sent(out);
	CHECK(msgs.size() == 1 && msgs[0]["method"].as_string() == "initialize" && msgs[0]["params"]["protocolVersion"].as_int() == 1);
	CHECK(msgs[0]["params"]["clientCapabilities"]["fs"]["writeTextFile"].as_bool() == false);
	// a prompt before the session is there waits for it
	Out early;
	h.client.prompt("Fix main", {}, early);
	CHECK(early.send.empty());
	auto o1 = h.feed(result(0, *Json::parse(R"({"protocolVersion":1,"agentCapabilities":{"loadSession":true,"promptCapabilities":{"image":true}},"agentInfo":{"name":"fake","title":"Fake Agent"}})")));
	auto fresh = find_method(sent(o1), "session/new");
	CHECK(fresh && (*fresh)["params"]["cwd"].as_string() == "/proj" && (*fresh)["params"]["mcpServers"][0]["name"].as_string() == "odin");
	CHECK(h.client.agent_name() == "Fake Agent");
	auto o2 = h.feed(result(1, *Json::parse(R"({"sessionId":"s-1","modes":{"currentModeId":"ask","availableModes":[{"id":"ask","name":"Ask"},{"id":"code","name":"Code"}]},
		"configOptions":[{"id":"model","category":"model","type":"select","currentValue":"m1","options":[{"value":"m1","name":"Model One"},{"value":"m2","name":"Model Two"}]}]})")));
	CHECK(h.client.ready() && h.client.session_id() == "s-1");
	bool ready = false;
	for (const auto& e : h.events) {
		if (e.kind == engine::Event::Kind::Ready) ready = e.models.size() == 2 && e.models[1].label == "Model Two" && e.permission_mode == "ask";
	}
	CHECK(ready);
	CHECK(h.chat.info().session_id == "s-1" && h.chat.info().model == "m1");
	// the queued prompt went out once the session was there
	auto prompt = find_method(sent(o2), "session/prompt");
	CHECK(prompt && (*prompt)["params"]["sessionId"].as_string() == "s-1" && (*prompt)["params"]["prompt"][0]["text"].as_string() == "Fix main");
	const int prompt_id = prompt ? (*prompt)["id"].as_int() : -1;
	h.chat.add_user("Fix main");
	// the turn: a thought, text in pieces, the plan, an edit with its diff, a command
	h.feed(update("s-1", *Json::parse(R"({"sessionUpdate":"agent_thought_chunk","content":{"type":"text","text":"Look at main"}})")));
	h.feed(update("s-1", *Json::parse(R"({"sessionUpdate":"agent_message_chunk","content":{"type":"text","text":"Hel"}})")));
	h.feed(update("s-1", *Json::parse(R"({"sessionUpdate":"agent_message_chunk","content":{"type":"text","text":"lo"}})")));
	h.feed(update("s-1", *Json::parse(R"({"sessionUpdate":"plan","entries":[{"content":"Edit main","priority":"high","status":"in_progress"},{"content":"Test","priority":"low","status":"pending"}]})")));
	h.feed(update("s-1", *Json::parse(R"({"sessionUpdate":"tool_call","toolCallId":"t1","title":"Edit main.go","kind":"edit","status":"pending","locations":[{"path":"/proj/main.go"}]})")));
	// the agent asks first
	auto ask = h.feed(R"J({"jsonrpc":"2.0","id":7,"method":"session/request_permission","params":{"sessionId":"s-1","toolCall":{"toolCallId":"t1","content":[{"type":"diff","path":"/proj/main.go","oldText":"\tprintln(\"hi\")","newText":"\tprintln(\"hello\")"}]},
		"options":[{"optionId":"yes","name":"Allow","kind":"allow_once"},{"optionId":"always","name":"Always","kind":"allow_always"},{"optionId":"no","name":"Deny","kind":"reject_once"}]}})J");
	std::string rid;
	for (const auto& e : ask.events)
		if (e.kind == engine::Event::Kind::ApprovalRequest) rid = e.json["request_id"].as_string();
	CHECK(!rid.empty());
	const int at = h.chat.approval_index(rid);
	CHECK(at >= 0);
	if (at >= 0) {
		const session::Block& b = h.chat.blocks()[static_cast<size_t>(at)];
		CHECK(b.tool_name == "Edit" && b.input_json.find("/proj/main.go") != std::string::npos && !b.suggestions_json.empty());
	}
	Out answer;
	h.client.answer_permission(rid, true, false, answer);
	auto a = sent(answer);
	CHECK(a.size() == 1 && a[0]["id"].as_int() == 7 && a[0]["result"]["outcome"]["optionId"].as_string() == "yes");
	// the edit happens: the file changes, the call completes
	h.files["/proj/main.go"] = "package main\n\nfunc main() {\n\tprintln(\"hello\")\n}\n";
	h.feed(update("s-1", *Json::parse(R"J({"sessionUpdate":"tool_call_update","toolCallId":"t1","status":"completed","content":[{"type":"diff","path":"/proj/main.go","oldText":"\tprintln(\"hi\")","newText":"\tprintln(\"hello\")"}]})J")));
	h.feed(update("s-1", *Json::parse(R"({"sessionUpdate":"tool_call","toolCallId":"t2","title":"Run the tests","kind":"execute","status":"in_progress","rawInput":{"command":"go test ./..."}})")));
	h.feed(update("s-1", *Json::parse(R"({"sessionUpdate":"tool_call_update","toolCallId":"t2","status":"completed","rawOutput":{"output":"ok  proj 0.1s"}})")));
	h.feed(update("s-1", *Json::parse(R"({"sessionUpdate":"agent_message_chunk","content":{"type":"text","text":"Done."}})")));
	h.feed(result(prompt_id, *Json::parse(R"({"stopReason":"end_turn"})")));
	CHECK(h.chat.take_turn_finished());
	// what the chat shows
	int thinking = 0, texts = 0, edits = 0, bashes = 0, plans = 0, results = 0;
	std::string text;
	for (const session::Block& b : h.chat.blocks()) {
		if (b.kind == session::Block::Kind::Thinking) ++thinking;
		if (b.kind == session::Block::Kind::Text) {
			++texts;
			text += b.text + "|";
		}
		if (b.kind == session::Block::Kind::Tool && b.tool_name == "Edit") edits += b.state == session::Block::State::Done;
		if (b.kind == session::Block::Kind::Tool && b.tool_name == "Bash") bashes += b.state == session::Block::State::Done && b.result.find("ok  proj") != std::string::npos;
		if (b.kind == session::Block::Kind::Tool && b.tool_name == "TodoWrite") ++plans;
		if (b.kind == session::Block::Kind::Result) ++results;
	}
	CHECK(thinking == 1 && texts == 2 && text == "Hello|Done.|");
	CHECK(edits == 1 && bashes == 1 && plans == 1 && results == 1);
	CHECK(!h.chat.edited().empty() && h.chat.edited()[0].first == "/proj/main.go");
	CHECK(h.chat.activity().plan().size() == 2);
	// the transcript: whole messages, no deltas; AI CHANGES reads the edit from it
	bool deltas = false;
	for (const std::string& l : h.transcript) deltas = deltas || l.find("stream_event") != std::string::npos;
	CHECK(!deltas && h.transcript.size() >= 8);
	session::AiChangeLog changes;
	for (const std::string& l : h.transcript) changes.apply_line(l);
	CHECK(changes.files().size() == 1);
	if (!changes.files().empty()) {
		const session::AiFile& f = changes.files()[0];
		CHECK(f.path == "/proj/main.go" && f.added == 1 && f.removed == 1);
		CHECK(!f.steps.empty() && !f.steps[0].hunks.empty() && f.steps[0].hunks[0].old_start == 4);
	}
	CHECK(changes.ran_commands());
	// the transcript read back makes the same chat
	session::Conversation again;
	for (const std::string& l : h.transcript) again.apply_line(l);
	int user = 0, again_texts = 0;
	for (const session::Block& b : again.blocks()) {
		user += b.kind == session::Block::Kind::User && b.text == "Fix main";
		again_texts += b.kind == session::Block::Kind::Text;
	}
	CHECK(user == 1 && again_texts == 2 && again.info().session_id == "s-1");

	// a resumed session's agent numbers its calls again (t1...): new steps, not the old ones
	{
		session::Conversation resumed;
		for (const std::string& l : h.transcript) resumed.apply_line(l);
		Client next;
		next.now_iso = [] { return std::string("2026-11-29T11:00:00.000Z"); };
		engine::acp::Options ro;
		ro.cwd = "/proj";
		ro.resume_id = "s-1";
		Out ob;
		next.begin(ro, ob);
		auto feed2 = [&](const std::string& line) {
			Out o;
			next.receive(line, o);
			for (const auto& e : o.events) resumed.apply(e);
		};
		feed2(result(0, *Json::parse(R"({"protocolVersion":1,"agentCapabilities":{"loadSession":true}})")));
		feed2(result(1, Json::object()));
		feed2(update("s-1", *Json::parse(R"({"sessionUpdate":"tool_call","toolCallId":"t1","title":"Edit again","kind":"edit","status":"completed","content":[{"type":"diff","path":"/proj/b.go","oldText":"a","newText":"b"}]})")));
		int edit_blocks = 0;
		for (const session::Block& b : resumed.blocks()) edit_blocks += b.kind == session::Block::Kind::Tool && b.tool_name == "Edit";
		CHECK(edit_blocks == 2);
	}

	// a rule answers a mapped prompt the way it answers Claude's
	session::ApprovalRule rule;
	rule.tool = "Bash";
	rule.spec = "go test:*";
	session::ApprovalAsk q{ "Bash", engine::acp::map_tool(*Json::parse(R"({"kind":"execute","rawInput":{"command":"go test ./svc/..."}})")).input, "/proj", "" };
	CHECK(session::decide({ rule }, q) == session::ApprovalRule::Decision::Allow);
	session::ApprovalAsk danger{ "Bash", engine::acp::map_tool(*Json::parse(R"({"kind":"execute","rawInput":{"command":"git push --force"}})")).input, "/proj", "" };
	session::ApprovalRule all;
	all.tool = "Bash";
	CHECK(!session::decide({ all }, danger).has_value());

	// cancel: a pending question gets "cancelled", the agent session/cancel
	Out p2;
	h.client.prompt("Again", {}, p2);
	CHECK(h.client.busy());
	h.feed(R"({"jsonrpc":"2.0","id":9,"method":"session/request_permission","params":{"sessionId":"s-1","toolCall":{"toolCallId":"t3","title":"rm","kind":"delete"},"options":[{"optionId":"y","name":"Yes","kind":"allow_once"}]}})");
	Out c;
	h.client.cancel(c);
	auto cm = sent(c);
	CHECK(cm.size() == 2 && cm[0]["result"]["outcome"]["outcome"].as_string() == "cancelled" && cm[1]["method"].as_string() == "session/cancel");
	h.feed(result(sent(p2)[0]["id"].as_int(), *Json::parse(R"({"stopReason":"cancelled"})")));
	CHECK(!h.client.busy());
	// a denial picks the agent's reject option
	Out p3;
	h.client.prompt("Third", {}, p3);
	auto deny = h.feed(R"({"jsonrpc":"2.0","id":11,"method":"session/request_permission","params":{"sessionId":"s-1","toolCall":{"toolCallId":"t4","title":"x","kind":"execute","rawInput":{"command":"make"}},"options":[{"optionId":"ok","kind":"allow_once","name":"ok"},{"optionId":"nope","kind":"reject_once","name":"no"}]}})");
	std::string rid2;
	for (const auto& e : deny.events)
		if (e.kind == engine::Event::Kind::ApprovalRequest) rid2 = e.json["request_id"].as_string();
	Out d;
	h.client.answer_permission(rid2, false, false, d);
	CHECK(sent(d).size() == 1 && sent(d)[0]["result"]["outcome"]["optionId"].as_string() == "nope");
	// models: the config option
	Out m;
	h.client.set_model("m2", m);
	auto setm = find_method(sent(m), "session/set_config_option");
	CHECK(setm && (*setm)["params"]["value"].as_string() == "m2");
	// a mode the agent does not have is not sent (the editor's permission modes are Claude's)
	Out md;
	h.client.set_mode("bypassPermissions", md);
	CHECK(md.send.empty());
	h.client.set_mode("code", md);
	CHECK(find_method(sent(md), "session/set_mode").has_value());
}

void test_resume() {
	// session/load: the replay is not shown again; the transcript is the editor's
	{
		Harness h;
		engine::acp::Options o;
		o.cwd = "/proj";
		o.resume_id = "old-1";
		Out out;
		h.client.begin(o, out);
		auto o1 = h.feed(result(0, *Json::parse(R"({"protocolVersion":1,"agentCapabilities":{"loadSession":true}})")));
		auto load = find_method(sent(o1), "session/load");
		CHECK(load && (*load)["params"]["sessionId"].as_string() == "old-1");
		h.feed(update("old-1", *Json::parse(R"({"sessionUpdate":"agent_message_chunk","content":{"type":"text","text":"replayed"}})")));
		h.feed(result(1, Json::object()));
		CHECK(h.client.ready() && h.client.session_id() == "old-1" && h.client.acp_session_id() == "old-1");
		int texts = 0;
		for (const auto& b : h.chat.blocks()) texts += b.kind == session::Block::Kind::Text;
		CHECK(texts == 0 && h.transcript.empty());
	}
	// session/resume preferred when offered
	{
		Harness h;
		engine::acp::Options o;
		o.cwd = "/proj";
		o.resume_id = "old-2";
		Out out;
		h.client.begin(o, out);
		auto o1 = h.feed(result(0, *Json::parse(R"({"protocolVersion":1,"agentCapabilities":{"loadSession":true,"sessionCapabilities":{"resume":{}}}})")));
		CHECK(find_method(sent(o1), "session/resume").has_value());
	}
	// an agent that cannot: a new session, the editor keeps its id
	{
		Harness h;
		engine::acp::Options o;
		o.cwd = "/proj";
		o.resume_id = "old-3";
		Out out;
		h.client.begin(o, out);
		auto o1 = h.feed(result(0, *Json::parse(R"({"protocolVersion":1,"agentCapabilities":{}})")));
		CHECK(find_method(sent(o1), "session/new").has_value());
		bool notice = false;
		for (const auto& e : o1.events) notice = notice || (e.kind == engine::Event::Kind::Notice && e.text.find("cannot resume") != std::string::npos);
		CHECK(notice);
		h.feed(result(1, *Json::parse(R"({"sessionId":"new-9"})")));
		CHECK(h.client.session_id() == "old-3" && h.client.acp_session_id() == "new-9");
		Out p;
		h.client.prompt("go on", {}, p);
		auto pr = find_method(sent(p), "session/prompt");
		CHECK(pr && (*pr)["params"]["sessionId"].as_string() == "new-9");
	}
}

void test_client_fs() {
	Harness h;
	h.files["/proj/a.txt"] = "one\ntwo\nthree\n";
	engine::acp::Options o;
	o.cwd = "/proj";
	o.client_fs = true;
	Out out;
	h.client.begin(o, out);
	CHECK(sent(out)[0]["params"]["clientCapabilities"]["fs"]["readTextFile"].as_bool());
	h.feed(result(0, *Json::parse(R"({"protocolVersion":1,"agentCapabilities":{}})")));
	h.feed(result(1, *Json::parse(R"({"sessionId":"s"})")));
	auto r = h.feed(R"({"jsonrpc":"2.0","id":5,"method":"fs/read_text_file","params":{"sessionId":"s","path":"/proj/a.txt","line":2,"limit":1}})");
	CHECK(sent(r).size() == 1 && sent(r)[0]["result"]["content"].as_string() == "two\n");
	h.feed(update("s", *Json::parse(R"({"sessionUpdate":"tool_call","toolCallId":"w","title":"Write a","kind":"edit","status":"in_progress"})")));
	auto w = h.feed(R"({"jsonrpc":"2.0","id":6,"method":"fs/write_text_file","params":{"sessionId":"s","path":"/proj/a.txt","content":"one\nTWO\nthree\n"}})");
	CHECK(sent(w).size() == 1 && !sent(w)[0].has("error"));
	h.feed(update("s", *Json::parse(R"({"sessionUpdate":"tool_call_update","toolCallId":"w","status":"completed"})")));
	session::AiChangeLog changes;
	for (const std::string& l : h.transcript) changes.apply_line(l);
	CHECK(changes.files().size() == 1 && changes.files()[0].added == 1 && changes.files()[0].has_before);
	// outside the session's folder: refused
	auto x = h.feed(R"({"jsonrpc":"2.0","id":8,"method":"fs/write_text_file","params":{"sessionId":"s","path":"/etc/passwd","content":"x"}})");
	CHECK(sent(x).size() == 1 && sent(x)[0].has("error"));
	// terminals are not offered
	auto t = h.feed(R"({"jsonrpc":"2.0","id":12,"method":"terminal/create","params":{"sessionId":"s","command":"ls"}})");
	CHECK(sent(t).size() == 1 && sent(t)[0]["error"]["code"].as_int() == -32601);
}

void test_kiro(const fs::path& dir) {
	using namespace engine::kiro;
	const fs::path home = dir / "home", kiro = home / ".kiro", proj = dir / "proj";
	write(kiro / "agents" / "reviewer.json", R"({"name":"reviewer","description":"Reviews diffs","prompt":"You review.","tools":["read"]})");
	write(kiro / "agents" / "custom-editor-maestro.json", R"({"name":"custom-editor-maestro"})"); // published before the rename
	write(kiro / "agents" / "odin-maestro.json", R"({"name":"odin-maestro"})");
	write(proj / ".kiro" / "agents" / "backend.md", "---\nname: backend\ndescription: Backend work\n---\nYou write Go.\n");
	const auto list = agents(kiro, { proj });
	CHECK(list.size() == 2);
	CHECK(list.size() == 2 && list[0].id == "backend" && list[0].scope == team::Scope::Project && list[0].instructions.find("You write Go") != std::string::npos);
	CHECK(list.size() == 2 && list[1].id == "reviewer" && list[1].description == "Reviews diffs" && list[1].scope == team::Scope::User);
	write(kiro / "settings" / "mcp.json", R"({"mcpServers":{"fetch":{"command":"uvx","args":["mcp-fetch"],"env":{"KEY":"secret"}},"remote":{"url":"https://x/mcp","disabled":true}}})");
	write(proj / ".kiro" / "settings" / "mcp.json", R"({"mcpServers":{"db":{"command":"pg-mcp"}}})");
	const auto mcp = mcp_servers(kiro, { proj });
	CHECK(mcp.size() == 3);
	CHECK(mcp.size() == 3 && mcp[0].name == "fetch" && mcp[0].target == "uvx mcp-fetch" && mcp[0].env_keys.size() == 1 && mcp[0].scope == "kiro");
	CHECK(mcp.size() == 3 && mcp[1].transport == "http" && mcp[1].disabled && mcp[2].scope == "kiro project");
	write(kiro / "steering" / "style.md", "Use tabs.\n");
	write(proj / ".kiro" / "steering" / "api.md", "---\ninclusion: fileMatch\nfileMatchPattern: \"api/**\"\n---\nREST rules\n");
	const auto st = steering(kiro, { proj });
	CHECK(st.size() == 2 && st[0].scope == "global" && st[1].inclusion == "fileMatch");
	const std::string tasks = "# Tasks\n\n- [x] 1. Set up the model\n  - Create types\n- [ ] 2. Build the API\n  - [-] 2.1 Handlers\n    - _Requirements: 1.2_\n  - [ ] 2.2 Tests\n- [ ]* 3. Optional docs\n";
	const auto parsed = parse_tasks(tasks);
	CHECK(parsed.size() == 5);
	CHECK(parsed.size() == 5 && parsed[0].done && parsed[0].id == "1" && parsed[0].text == "Set up the model" && parsed[0].details == "- Create types");
	CHECK(parsed.size() == 5 && parsed[2].in_progress && parsed[2].id == "2.1" && parsed[2].depth == 1 && parsed[4].optional);
	write(proj / ".kiro" / "specs" / "billing" / "requirements.md", "# Req\n");
	write(proj / ".kiro" / "specs" / "billing" / "design.md", "# Design\n");
	write(proj / ".kiro" / "specs" / "billing" / "tasks.md", tasks);
	const auto sp = specs({ proj });
	CHECK(sp.size() == 1 && sp[0].name == "billing" && sp[0].done == 1 && sp[0].total == 4 && !sp[0].design.empty());
	if (!sp.empty()) {
		const std::string prompt = task_prompt(sp[0], sp[0].task_list[1]);
		CHECK(prompt.find("task 2 of the spec \"billing\"") != std::string::npos && prompt.find(".kiro/specs/billing/tasks.md") != std::string::npos);
	}
	team::Teammate revi;
	revi.id = "revi";
	revi.name = "Revi";
	revi.description = "Reviews";
	const Json j = agent_json(revi, "Be kind.");
	CHECK(j["name"].as_string() == "odin-revi" && j["prompt"].as_string() == "Be kind." && j["tools"][0].as_string() == "*");
	CHECK(agent_file_name("revi") == "odin-revi.json");
	CHECK(legacy_agent_file_name("revi") == "custom-editor-revi.json");
	CHECK(own_agent_file("odin-revi.json") && own_agent_file("custom-editor-revi.json") && !own_agent_file("odin-notes.md") && !own_agent_file("backend.json"));
	team::Teammate maestro = revi;
	maestro.id = "maestro";
	maestro.orchestrator = true;
	const std::string roster = maestro_kiro_section({ maestro, revi }, list);
	CHECK(roster.find("`odin-revi`") != std::string::npos && roster.find("`backend`") != std::string::npos && roster.find("odin-maestro") == std::string::npos);
}

} // namespace

// an agent that gives both lists (Antigravity: the "model" option is the family, `models` its variants)
void test_model_variants() {
	Harness h;
	engine::acp::Options o;
	o.cwd = "/proj";
	o.model = "gemini-4-hydrogen-low";
	Out out;
	h.client.begin(o, out);
	h.feed(result(0, *Json::parse(R"({"protocolVersion":1,"agentCapabilities":{}})")));
	auto o2 = h.feed(result(1, *Json::parse(R"J({"sessionId":"g-1",
		"models":{"availableModels":[{"modelId":"gemini-4-hydrogen-high","name":"Gemini 4 Hydrogen (High)"},{"modelId":"gemini-4-hydrogen-low","name":"Gemini 4 Hydrogen (Low)"}],"currentModelId":"gemini-4-hydrogen-high"},
		"configOptions":[{"id":"model","category":"model","type":"select","currentValue":"gemini-4-hydrogen","options":[{"value":"gemini-4-hydrogen","name":"Gemini 4 Hydrogen"}]},
			{"id":"thought_level","category":"thought_level","type":"select","currentValue":"high","options":[{"value":"low","name":"Low"},{"value":"high","name":"High"}]}]})J")));
	size_t listed = 0;
	for (const auto& e : h.events)
		if (e.kind == engine::Event::Kind::Ready) listed = e.models.size();
	CHECK(listed == 2);
	auto set = find_method(sent(o2), "session/set_model");
	CHECK(set && (*set)["params"]["modelId"].as_string() == "gemini-4-hydrogen-low");
	CHECK(!find_method(sent(o2), "session/set_config_option").has_value());
}

// session/request_permission: the user's choice -> the option of its exact kind (never more than said);
// the response's outcome {selected, optionId} / {cancelled}; the card knows whether "always" is offered
void test_permission_options() {
	using engine::acp::choose_permission_option;
	const Json all = *Json::parse(R"([{"optionId":"a1","name":"Allow","kind":"allow_once"},{"optionId":"a2","name":"Always","kind":"allow_always"},
		{"optionId":"r1","name":"Reject","kind":"reject_once"},{"optionId":"r2","name":"Never","kind":"reject_always"}])");
	CHECK(choose_permission_option(all, true, false) == "a1");
	CHECK(choose_permission_option(all, true, true) == "a2");
	CHECK(choose_permission_option(all, false, false) == "r1");
	CHECK(choose_permission_option(all, false, true) == "r1"); // "always deny" is not a choice of the card: once
	// an agent without allow_once: "Allow once" never becomes allow_always (cancelled); always falls back to once
	const Json only_always = *Json::parse(R"([{"optionId":"a2","kind":"allow_always"},{"optionId":"r2","kind":"reject_always"}])");
	CHECK(choose_permission_option(only_always, true, false).empty());
	CHECK(choose_permission_option(only_always, false, false) == "r2");
	const Json only_once = *Json::parse(R"([{"optionId":"a1","kind":"allow_once"}])");
	CHECK(choose_permission_option(only_once, true, true) == "a1");
	CHECK(choose_permission_option(only_once, false, false).empty());
	const Json sel = engine::acp::permission_outcome("a1");
	CHECK(sel["outcome"]["outcome"].as_string() == "selected" && sel["outcome"]["optionId"].as_string() == "a1");
	const Json cancel = engine::acp::permission_outcome({});
	CHECK(cancel["outcome"]["outcome"].as_string() == "cancelled" && !cancel["outcome"].has("optionId"));
	// through the client: the request's card (acp_always), Always -> allow_always, Deny -> reject_once
	Harness h;
	engine::acp::Options o;
	o.cwd = "/proj";
	Out out;
	h.client.begin(o, out);
	h.feed(result(0, *Json::parse(R"({"protocolVersion":1,"agentCapabilities":{}})")));
	h.feed(result(1, *Json::parse(R"({"sessionId":"s-9"})")));
	Out p;
	h.client.prompt("Go", {}, p);
	auto ask = [&](int id, const std::string& options) {
		auto o2 = h.feed(std::format(R"({{"jsonrpc":"2.0","id":{},"method":"session/request_permission","params":{{"sessionId":"s-9","toolCall":{{"toolCallId":"c{}","title":"ls","kind":"execute","rawInput":{{"command":"ls"}}}},"options":{}}}}})", id, id, options));
		std::string rid;
		for (const auto& e : o2.events)
			if (e.kind == engine::Event::Kind::ApprovalRequest) rid = e.json["request_id"].as_string();
		return rid;
	};
	const std::string r1 = ask(21, all.dump());
	const int at = h.chat.approval_index(r1);
	CHECK(at >= 0 && h.chat.blocks()[static_cast<size_t>(at)].acp_always && h.chat.blocks()[static_cast<size_t>(at)].tool_name == "Bash");
	Out a1;
	h.client.answer_permission(r1, true, true, a1);
	CHECK(sent(a1).size() == 1 && sent(a1)[0]["id"].as_int() == 21 && sent(a1)[0]["result"]["outcome"]["optionId"].as_string() == "a2");
	const std::string r2 = ask(22, only_once.dump());
	const int at2 = h.chat.approval_index(r2);
	CHECK(at2 >= 0 && !h.chat.blocks()[static_cast<size_t>(at2)].acp_always);
	Out a2;
	h.client.answer_permission(r2, false, false, a2);
	CHECK(sent(a2).size() == 1 && sent(a2)[0]["result"]["outcome"]["outcome"].as_string() == "cancelled");
}

// a workspace of several folders: additionalDirectories when the agent takes it, else the first turn
// of a new session tells it (the chat and the transcript show what was typed only)
void test_additional_dirs() {
	using engine::acp::additional_dirs_note;
	CHECK(additional_dirs_note({}).empty());
	CHECK(additional_dirs_note({ "/w/web", "/w/docs" }).find("\n- /w/web\n- /w/docs") != std::string::npos);
	// offered: on session/new, nothing added to the prompt
	{
		Harness h;
		engine::acp::Options o;
		o.cwd = "/proj";
		o.additional_directories = { "/w/web", "/w/docs" };
		Out out;
		h.client.begin(o, out);
		auto o1 = h.feed(result(0, *Json::parse(R"({"protocolVersion":1,"agentCapabilities":{"sessionCapabilities":{"additionalDirectories":{}}}})")));
		auto created = find_method(sent(o1), "session/new");
		CHECK(created && created->operator[]("params")["additionalDirectories"].size() == 2);
		CHECK(created && created->operator[]("params")["additionalDirectories"][1].as_string() == "/w/docs");
		CHECK(created && created->operator[]("params")["cwd"].as_string() == "/proj");
		h.feed(result(1, *Json::parse(R"({"sessionId":"s-1"})")));
		Out p;
		h.client.prompt("hello", {}, p);
		auto pr = find_method(sent(p), "session/prompt");
		CHECK(pr && (*pr)["params"]["prompt"][0]["text"].as_string() == "hello");
	}
	// offered: a resumed session gets them too
	{
		Harness h;
		engine::acp::Options o;
		o.cwd = "/proj";
		o.resume_id = "old-1";
		o.additional_directories = { "/w/web" };
		Out out;
		h.client.begin(o, out);
		auto o1 = h.feed(result(0, *Json::parse(R"({"protocolVersion":1,"agentCapabilities":{"loadSession":true,"sessionCapabilities":{"additionalDirectories":{}}}})")));
		auto load = find_method(sent(o1), "session/load");
		CHECK(load && (*load)["params"]["additionalDirectories"][0].as_string() == "/w/web");
	}
	// not offered: no unknown field; the first prompt carries the note, the next one does not
	{
		Harness h;
		engine::acp::Options o;
		o.cwd = "/proj";
		o.additional_directories = { "/w/web" };
		Out out;
		h.client.begin(o, out);
		auto o1 = h.feed(result(0, *Json::parse(R"({"protocolVersion":1,"agentCapabilities":{}})")));
		auto created = find_method(sent(o1), "session/new");
		CHECK(created && !(*created)["params"].has("additionalDirectories"));
		h.feed(result(1, *Json::parse(R"({"sessionId":"s-2"})")));
		Out p;
		h.client.prompt("fix it", {}, p);
		h.take(p); // the transcript: what was typed
		auto pr = find_method(sent(p), "session/prompt");
		const std::string text = pr ? (*pr)["params"]["prompt"][0]["text"].as_string() : std::string();
		CHECK(text.starts_with("This workspace also includes these folders") && text.find("- /w/web") != std::string::npos && text.ends_with("\n\nfix it"));
		bool shown_plain = false;
		for (const std::string& line : h.transcript) shown_plain = shown_plain || (line.find("fix it") != std::string::npos && line.find("also includes") == std::string::npos);
		CHECK(shown_plain);
		h.feed(result(2, *Json::parse(R"({"stopReason":"end_turn"})")));
		Out p2;
		h.client.prompt("again", {}, p2);
		auto pr2 = find_method(sent(p2), "session/prompt");
		CHECK(pr2 && (*pr2)["params"]["prompt"][0]["text"].as_string() == "again");
	}
	// not offered, resumed: it was told when it began
	{
		Harness h;
		engine::acp::Options o;
		o.cwd = "/proj";
		o.resume_id = "old-2";
		o.additional_directories = { "/w/web" };
		Out out;
		h.client.begin(o, out);
		h.feed(result(0, *Json::parse(R"({"protocolVersion":1,"agentCapabilities":{"loadSession":true}})")));
		h.feed(result(1, Json::object()));
		Out p;
		h.client.prompt("more", {}, p);
		auto pr = find_method(sent(p), "session/prompt");
		CHECK(pr && (*pr)["params"]["prompt"][0]["text"].as_string() == "more");
	}
}

int main() {
	const fs::path dir = fs::temp_directory_path() / "odin_acp_tests";
	std::error_code error;
	fs::remove_all(dir, error);
	fs::create_directories(dir, error);
	test_patch();
	test_map_tool();
	test_turn();
	test_resume();
	test_additional_dirs();
	test_model_variants();
	test_permission_options();
	test_client_fs();
	test_kiro(dir);
	fs::remove_all(dir, error);
	std::printf("%d checks, %d failures\n", g_checks, g_failures);
	return g_failures == 0 ? 0 : 1;
}
