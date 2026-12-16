// Unit tests of src/core: key parsing and display, editor.toml, files, child processes, JSON,
// and the pure models (git, Claude's stream-json protocol).
// No window and no GPU: runs in CI on Windows, macOS and Linux.
#include "fake_engine.hpp"
#include "core/brand.hpp"
#include "core/command_registry.hpp"
#include "core/config.hpp"
#include "core/files.hpp"
#include "core/json.hpp"
#include "core/toml_edit.hpp"
#include "core/process.hpp"
#include "engine/engine_quick.hpp"
#include "git/git_model.hpp"
#include "git/merge3.hpp"
#include "session/agent_protocol.hpp"
#include "session/chat_search.hpp"
#include "session/attachments.hpp"
#include "session/ai_changes.hpp"
#include "session/session_model.hpp"
#include "session/session_index.hpp"
#include "session/session_workspace.hpp"
#include "session/clips.hpp"
#include "session/link_parse.hpp"
#include "session/text_fit.hpp"
#include "session/markdown.hpp"
#include "session/agent_summary.hpp"
#include "session/skill_use.hpp"
#include "lsp/lsp_util.hpp"
#include <format>
#include "panels/panel_model.hpp"
#include "ci/ci_model.hpp"
#include "run/docker_model.hpp"
#include "run/run_model.hpp"
#include "team/claude_config.hpp"
#include "team/workflow.hpp"
#include "team/model_choices.hpp"
#include "team/teammate.hpp"
#include "workspace/file_index.hpp"
#include "workspace/file_look.hpp"
#include "workspace/workspace_roots.hpp"

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <algorithm>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <vector>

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

ed::fs::path temp_dir() {
	ed::fs::path dir = ed::fs::temp_directory_path() / "odin_unit_tests";
	std::error_code error;
	ed::fs::remove_all(dir, error);
	ed::fs::create_directories(dir, error);
	return dir;
}

void test_keys() {
	RKey key{};
	Ruint mods = 0;
	CHECK(ed::CommandRegistry::parse("Mod+Shift+P", key, mods));
	CHECK(key == R_KEY_P);
#ifdef __APPLE__
	CHECK(mods == (R_MOD_SUPER | R_MOD_SHIFT));
	CHECK(ed::CommandRegistry::display("Mod+Shift+P") == "⌘⇧P");
#else
	CHECK(mods == (R_MOD_CTRL | R_MOD_SHIFT));
	CHECK(ed::CommandRegistry::display("Mod+Shift+P") == "Ctrl+Shift+P");
#endif
	CHECK(ed::CommandRegistry::parse("F12", key, mods) && key == R_KEY_F12 && mods == 0);
	CHECK(ed::CommandRegistry::parse("Ctrl+`", key, mods) && key == R_KEY_GRAVE && mods == R_MOD_CTRL);
	CHECK(ed::CommandRegistry::parse("Shift+Alt+Down", key, mods) && key == R_KEY_DOWN && mods == (R_MOD_SHIFT | R_MOD_ALT));
	CHECK(ed::CommandRegistry::parse("Mod+=", key, mods) && key == R_KEY_EQUAL);
	CHECK(ed::CommandRegistry::parse("Mod+;", key, mods) && key == R_KEY_SEMICOLON);
	CHECK(!ed::CommandRegistry::parse("Mod+Nope", key, mods));
	CHECK(!ed::CommandRegistry::parse("Mod+Shift", key, mods));
}

void test_config(const ed::fs::path& dir) {
	const ed::fs::path file = dir / "editor.toml";
	CHECK(ed::files::write(file,
		"theme = \"gruvbox\"  # comment\n"
		"[editor]\ntab_size = 2\nuse_spaces = true\nword_wrap = true\nkeymap_mode = \"vim\"\n"
		"[font]\nsize = 16\n"
		"[performance]\nmax_file_size_kb = 512\n"
		"[[lsp.servers]]\nid = \"clangd\"\ncommand = \"clangd\"\nargs = [\"--background-index\"]\nlanguages = [\"c\", \"cpp\"]\n"
		"[[lsp.servers]]\nid = \"ols\"\ncommand = \"ols\"\nenabled = false\n"));
	ed::Config config;
	config.load_file(file);
	CHECK(config.theme == "gruvbox");
	CHECK(config.tab_size == 2);
	CHECK(config.use_spaces);
	CHECK(config.word_wrap);
	CHECK(config.keymap == ed::KeymapMode::Vim);
	CHECK(config.font_size == 16.0f);
	CHECK(config.max_file_size_kb == 512);
	CHECK(config.lsp_servers.size() == 2);
	if (config.lsp_servers.size() == 2) {
		CHECK(config.lsp_servers[0].id == "clangd");
		CHECK(config.lsp_servers[0].args.size() == 1 && config.lsp_servers[0].args[0] == "--background-index");
		CHECK(config.lsp_servers[0].languages.size() == 2);
		CHECK(!config.lsp_servers[1].enabled);
	}
	// [sessions] (Settings › Sessions); the older [claude] is still read, [sessions] wins
	const ed::fs::path sessions = dir / "sessions.toml";
	CHECK(ed::files::write(sessions, "[sessions]\nintegration_panel = false\n[claude]\nintegration_panel = true\nshow_in_explorer = false\n"));
	ed::Config migrated;
	migrated.load_file(sessions);
	CHECK(!migrated.claude_integration_panel); // [sessions] before [claude] still wins
	CHECK(!migrated.claude_show_in_explorer);  // only in [claude]: kept
	CHECK(ed::files::write(sessions, "[claude]\nshow_in_explorer = false\n[sessions]\nshow_in_explorer = true\n"));
	ed::Config both;
	both.load_file(sessions);
	CHECK(both.claude_show_in_explorer && both.claude_integration_panel);
	// [ai] bypass_permissions (Settings › AI)
	CHECK(!both.ai_bypass_permissions);
	const ed::fs::path ai_toml = dir / "ai.toml";
	CHECK(ed::files::write(ai_toml, "[ai]\nengine = \"agy\"\nbypass_permissions = true\n"));
	ed::Config ai_cfg;
	ai_cfg.load_file(ai_toml);
	CHECK(ai_cfg.ai_engine == "agy" && ai_cfg.ai_bypass_permissions);
	// a missing file changes nothing
	ed::Config untouched;
	untouched.load_file(dir / "missing.toml");
	CHECK(untouched.tab_size == 4);
}

void test_files(const ed::fs::path& root) {
	const ed::fs::path dir = root / "files";
	std::error_code made;
	ed::fs::create_directories(dir, made);
	std::string text;
	const std::string payload = std::string("line one\nline two\r\n") + std::string(100000, 'x');
	CHECK(ed::files::write(dir / "a.txt", payload));
	CHECK(ed::files::read(dir / "a.txt", text) && text == payload);
	CHECK(!ed::files::read(dir / "does-not-exist.txt", text));

	std::error_code error;
	ed::fs::create_directories(dir / "Zeta", error);
	ed::fs::create_directories(dir / "alpha", error);
	ed::files::write(dir / "Beta.c", "");
	const auto entries = ed::files::list(dir);
	CHECK(entries.size() == 4);
	if (entries.size() != 4) {
		for (const auto& e : entries) std::fprintf(stderr, "  entry: %s\n", e.path().filename().string().c_str());
	}
	if (entries.size() == 4) {
		// folders first, then by name, case-insensitive
		CHECK(entries[0].path().filename() == "alpha");
		CHECK(entries[1].path().filename() == "Zeta");
		CHECK(entries[2].path().filename() == "a.txt");
		CHECK(entries[3].path().filename() == "Beta.c");
	}
	CHECK(ed::files::relative_to(dir / "src" / "main.cpp", dir) == "src/main.cpp");
	CHECK(ed::files::relative_to("/elsewhere/x.c", dir) == "/elsewhere/x.c");
	CHECK(ed::files::name_of("a/b/c.txt") == "c.txt");
	CHECK(ed::files::name_of("a\\b\\c.txt") == "c.txt");
	CHECK(!ed::files::executable_dir().empty());
	CHECK(!ed::files::home().empty());
}

void test_process(const ed::fs::path& dir) {
	// cmake is on PATH wherever this test is built
	const ed::ProcessResult echo = ed::Process::run({ "cmake", "-E", "echo", "hello world" }, dir);
	CHECK(echo.started);
	CHECK(echo.exit_code == 0);
	CHECK(echo.out.find("hello world") != std::string::npos);

	const ed::ProcessResult fails = ed::Process::run({ "cmake", "-E", "false" }, dir);
	CHECK(fails.started && fails.exit_code != 0);

	// cwd is honoured: create a file relative to it
	const ed::ProcessResult touch = ed::Process::run({ "cmake", "-E", "touch", "made_by_child.txt" }, dir);
	CHECK(touch.exit_code == 0);
	std::error_code error;
	CHECK(ed::fs::exists(dir / "made_by_child.txt", error));

	const ed::ProcessResult missing = ed::Process::run({ "definitely-not-a-command-1234" }, dir);
	CHECK(!missing.started || missing.exit_code != 0);
}

void test_json_skipping() {
	using ed::Json;
	// a top-level member left out unread; the rest as parse() gives it
	const std::string line = R"({"type":"user","toolUseResult":{"a":[1,{"b":"x\"}]"}],"s":"\\"},"message":{"toolUseResult":2},"n":3})";
	const auto doc = Json::parse_skipping(line, { "toolUseResult" });
	CHECK(doc.has_value());
	CHECK(!(*doc).has("toolUseResult"));
	CHECK((*doc)["type"].as_string() == "user");
	CHECK((*doc)["message"]["toolUseResult"].as_int() == 2); // nested members are kept
	CHECK((*doc)["n"].as_int() == 3);
	// scalars skipped too; malformed skipped values still fail
	CHECK(Json::parse_skipping(R"({"x":"a\\","toolUseResult":"text \" here","y":true})", { "toolUseResult" }).has_value());
	CHECK(Json::parse_skipping(R"({"toolUseResult":12.5,"y":1})", { "toolUseResult" })->has("y"));
	CHECK(!Json::parse_skipping(R"({"toolUseResult":{"a":[1,2},"y":1})", { "toolUseResult" }).has_value());
	CHECK(!Json::parse_skipping(R"({"toolUseResult":"open)", { "toolUseResult" }).has_value());
}

void test_session_index(const ed::fs::path& root) {
	using namespace ed::session;
	namespace fs = ed::fs;
	// where a tail cut anywhere starts: the first prompt line (not tool results, not a subagent's)
	const std::string tail = std::string("t\":\"x\"}\n") +
		R"({"type":"user","message":{"content":[{"type":"tool_result","tool_use_id":"a"}]}})" "\n" +
		R"({"type":"assistant","message":{"content":[]}})" "\n" +
		R"({"type":"user","message":{"content":"next prompt"},"timestamp":"2026-11-24T23:16:20.123Z"})" "\n" +
		R"({"type":"assistant","timestamp":"2026-11-24T23:17:00.000Z"})" "\n";
	const size_t at = tail_turn_start(tail);
	CHECK(at != std::string::npos && std::string_view(tail).substr(at).starts_with(R"({"type":"user","message":{"content":"next prompt"})"));
	CHECK(tail_turn_start("no line break") == std::string::npos);
	CHECK(tail_turn_start("cut\n{\"type\":\"assistant\"}\n") == 4); // no prompt: after the cut line
	CHECK(last_line_time(tail) == parse_iso_time("2026-11-24T23:17:00.000Z"));
	CHECK(last_line_time("{\"timestamp\":\"2026-11-24T23:16:20Z\"}\n{\"type\":\"x\"}\n{\"partial") == parse_iso_time("2026-11-24T23:16:20Z"));

	// the index: transcripts read at their head and tail once, then from the index
	const fs::path projects = root / "session-index" / "projects" / "-work-app";
	const fs::path store = root / "session-index" / "store";
	fs::create_directories(projects);
	auto write = [](const fs::path& p, const std::string& text) { CHECK(ed::files::write(p, text)); };
	std::string big = R"({"type":"user","cwd":"/work/app","message":{"content":"Add the export button"},"timestamp":"2026-11-20T10:00:00Z"})" "\n";
	const std::string filler = R"({"type":"assistant","message":{"content":[{"type":"text","text":")" + std::string(1000, 'x') + "\"}]}}\n";
	while (big.size() < 300 * 1024) big += filler;
	big += R"({"type":"assistant","timestamp":"2026-11-21T09:30:00Z","message":{"content":[]}})" "\n";
	write(projects / "s1.jsonl", big);
	write(projects / "s2.jsonl", R"({"type":"user","message":{"content":"Fix the login form"},"cwd":"/work/app"})" "\n");
	{
		TranscriptIndex index(store);
		CHECK(index.cached(projects).empty());
		size_t read = 0;
		auto found = index.scan(projects, &read);
		CHECK(read == 2 && found.size() == 2);
		auto s1 = std::find_if(found.begin(), found.end(), [](const TranscriptMeta& m) { return m.id == "s1"; });
		CHECK(s1 != found.end() && s1->title == "Add the export button" && s1->cwd == "/work/app");
		CHECK(s1 != found.end() && s1->last == parse_iso_time("2026-11-21T09:30:00Z"));
		CHECK(s1 != found.end() && s1->size == big.size());
		index.scan(projects, &read);
		CHECK(read == 0); // nothing changed: nothing read
	}
	{
		// another run: the index file answers at once
		TranscriptIndex index(store);
		const auto cached = index.cached(projects);
		CHECK(cached.size() == 2);
		CHECK(std::any_of(cached.begin(), cached.end(), [](const TranscriptMeta& m) { return m.title == "Fix the login form"; }));
		// a transcript grew: read again; one went away: dropped
		write(projects / "s2.jsonl", R"({"type":"user","message":{"content":"Fix the signup form"},"cwd":"/work/app"})" "\n");
		fs::remove(projects / "s1.jsonl");
		size_t read = 0;
		const auto found = index.scan(projects, &read);
		CHECK(read == 1 && found.size() == 1 && found[0].title == "Fix the signup form");
	}
	{
		// another engine's history names its folder as Claude Code does (acp-sessions/<engine>/-work-app):
		// each keeps its own index file (one overwrote the other, and every scan read them all again)
		const fs::path acp = root / "session-index" / "acp-sessions" / "codex" / "-work-app";
		fs::create_directories(acp);
		write(acp / "c1.jsonl", R"({"type":"user","message":{"content":"Refactor payments"},"cwd":"/work/app"})" "\n");
		{
			TranscriptIndex index(store);
			index.scan(projects);
			CHECK(index.scan(acp).size() == 1);
		}
		TranscriptIndex index(store);
		const auto claude = index.cached(projects), codex = index.cached(acp);
		CHECK(claude.size() == 1 && claude[0].id == "s2");
		CHECK(codex.size() == 1 && codex[0].id == "c1");
		size_t read = 0;
		index.scan(projects, &read);
		CHECK(read == 0);
	}
}

// an engine's own history read only (Codex's rollouts): its id, folder and first prompt, the copy in
// the editor's transcript shape, the native index (a temp folder, never the real ~/.codex)
void test_native_history(const ed::fs::path& root) {
	using namespace ed::session;
	namespace fs = ed::fs;
	const std::string id = "5973b6c0-94b8-487b-a530-2aeb6098ae0e";
	const std::string rollout =
		R"({"timestamp":"2026-12-01T10:00:00.000Z","type":"session_meta","payload":{"id":")" + id + R"(","timestamp":"2026-12-01T10:00:00Z","cwd":"/work/app","originator":"codex_cli_rs"}})" "\n"
		R"({"timestamp":"2026-12-01T10:00:01.000Z","type":"response_item","payload":{"type":"message","role":"user","content":[{"type":"input_text","text":"<environment_context>cwd</environment_context>"}]}})" "\n"
		R"({"timestamp":"2026-12-01T10:00:01.000Z","type":"response_item","payload":{"type":"message","role":"user","content":[{"type":"input_text","text":"Add a dark mode"}]}})" "\n"
		R"({"timestamp":"2026-12-01T10:00:01.000Z","type":"event_msg","payload":{"type":"user_message","message":"Add a dark mode","kind":"plain"}})" "\n"
		R"({"timestamp":"2026-12-01T10:00:02.000Z","type":"turn_context","payload":{"cwd":"/work/app","model":"gpt-5-codex"}})" "\n"
		R"({"timestamp":"2026-12-01T10:00:03.000Z","type":"response_item","payload":{"type":"function_call","name":"shell","arguments":"{\"command\":[\"ls\",\"-la\"]}","call_id":"call_1"}})" "\n"
		R"({"timestamp":"2026-12-01T10:00:04.000Z","type":"response_item","payload":{"type":"function_call_output","call_id":"call_1","output":"{\"output\":\"a.txt\\n\",\"metadata\":{}}"}})" "\n"
		R"({"timestamp":"2026-12-01T10:00:05.000Z","type":"response_item","payload":{"type":"message","role":"assistant","content":[{"type":"output_text","text":"Done."}]}})" "\n"
		R"({"timestamp":"2026-12-01T10:00:05.000Z","type":"event_msg","payload":{"type":"agent_message","message":"Done."}})" "\n";
	TranscriptMeta m;
	CHECK(codex_rollout_meta(rollout, "rollout-2026-12-01T10-00-00-" + id, m));
	CHECK(m.id == id && m.cwd == "/work/app" && m.title == "Add a dark mode");
	// an older rollout without session_meta: the id from the file's name, the prompt from the items
	TranscriptMeta old;
	CHECK(codex_rollout_meta(R"({"type":"response_item","payload":{"type":"message","role":"user","content":[{"type":"input_text","text":"Fix it"}]}})" "\n",
		"rollout-2025-01-01T10-00-00-" + id, old));
	CHECK(old.id == id && old.title == "Fix it");
	TranscriptMeta none;
	CHECK(!codex_rollout_meta(R"({"type":"user","message":{"content":"hi"}})" "\n", "x", none));
	CHECK(native_transcript_file("codex-rollout", "rollout-1.jsonl") && !native_transcript_file("codex-rollout", "history.jsonl"));

	// the copy: the init line, one prompt (the injected context left out), the command, its output, the answer
	const auto lines = codex_rollout_transcript(rollout, id, "/work/app");
	CHECK(lines.size() == 5);
	if (lines.size() == 5) {
		const auto init = ed::Json::parse(lines[0]);
		CHECK(init && (*init)["subtype"].as_string() == "init" && (*init)["model"].as_string() == "gpt-5-codex" && (*init)["sessionId"].as_string() == id);
		const auto user = ed::Json::parse(lines[1]);
		CHECK(user && (*user)["type"].as_string() == "user" && (*user)["message"]["content"].items().front()["text"].as_string() == "Add a dark mode");
		const auto tool = ed::Json::parse(lines[2]);
		const ed::Json& use = (*tool)["message"]["content"].items().front();
		CHECK(use["type"].as_string() == "tool_use" && use["name"].as_string() == "Bash" && use["input"]["command"].as_string() == "ls -la");
		const auto result = ed::Json::parse(lines[3]);
		CHECK(result && (*result)["message"]["content"].items().front()["content"].as_string() == "a.txt\n");
		const auto answer = ed::Json::parse(lines[4]);
		CHECK(answer && (*answer)["type"].as_string() == "assistant" && (*answer)["message"]["content"].items().front()["text"].as_string() == "Done.");
		// the editor's own reader takes the copy as a transcript
		CHECK(scan_transcript(lines[1] + "\n", 10).title == "Add a dark mode");
	}

	// the index of a native history: found a few folders deep, read once, others left out
	const fs::path sessions = root / "native-history" / ".codex" / "sessions";
	const fs::path day = sessions / "2026" / "12" / "01";
	fs::create_directories(day);
	CHECK(ed::files::write(day / ("rollout-2026-12-01T10-00-00-" + id + ".jsonl"), rollout));
	CHECK(ed::files::write(day / "notes.jsonl", "{}\n"));
	CHECK(ed::files::write(day / "rollout-broken.jsonl", "not json\n"));
	const fs::path store = root / "native-history" / "store";
	{
		TranscriptIndex index(store);
		size_t read = 0;
		const auto found = index.scan_native(sessions, "codex-rollout", &read);
		CHECK(read == 2 && found.size() == 1 && found[0].id == id && found[0].title == "Add a dark mode");
		CHECK(found.size() == 1 && found[0].last == parse_iso_time("2026-12-01T10:00:05.000Z"));
		index.scan_native(sessions, "codex-rollout", &read);
		CHECK(read == 0);
	}
	TranscriptIndex again(store);
	size_t read = 0;
	CHECK(again.scan_native(sessions, "codex-rollout", &read).size() == 1 && read == 0); // from the index file
}

void test_json() {
	using ed::Json;
	// parse / dump roundtrip (objects keep insertion order)
	const std::string text = R"({"b":1,"a":[true,false,null,-2.5,"x"],"o":{"k":"v"},"big":1234567890123})";
	const auto doc = Json::parse(text);
	CHECK(doc.has_value());
	CHECK(doc && doc->dump() == text);
	CHECK(doc && (*doc)["b"].as_int() == 1);
	CHECK(doc && (*doc)["a"].size() == 5);
	CHECK(doc && (*doc)["a"][3].as_number() == -2.5);
	CHECK(doc && (*doc)["a"].at(4).as_string() == "x");
	CHECK(doc && (*doc)["o"]["k"].as_string() == "v");
	CHECK(doc && (*doc)["missing"]["deeper"].is_null());
	CHECK(doc && (*doc)["b"].as_string().empty());
	CHECK(doc && (*doc)["a"][99].is_null());

	// whitespace, escapes
	const auto esc = Json::parse(" { \"s\" : \"a\\\"b\\\\c\\/d\\n\\t\" } ");
	CHECK(esc && (*esc)["s"].as_string() == "a\"b\\c/d\n\t");
	CHECK(Json::quote("a\"b\n\x01") == "\"a\\\"b\\n\\u0001\"");

	// \uXXXX: BMP, surrogate pair, lone surrogates become U+FFFD
	const auto bmp = Json::parse(R"("\u00e9\u4e2d")");
	CHECK(bmp && bmp->as_string() == "\xC3\xA9\xE4\xB8\xAD");
	const auto pair = Json::parse(R"("\ud83d\ude00")");
	CHECK(pair && pair->as_string() == "\xF0\x9F\x98\x80");
	const auto lone = Json::parse(R"("\ud83dx\ude00\ud83d\u0041")");
	CHECK(lone && lone->as_string() == "\xEF\xBF\xBDx\xEF\xBF\xBD\xEF\xBF\xBD" "A");
	const auto raw = Json::parse("\"caf\xC3\xA9\"");
	CHECK(raw && raw->dump() == "\"caf\xC3\xA9\"");

	// malformed input gives nullopt
	for (const char* bad : { "", "{", "[1,2", "{\"a\" 1}", "{\"a\":}", "tru", "nul", "\"open", "[1,]", "1 2", "{}x",
			"\"\\q\"", "\"\\u12\"", "-", "1e" }) {
		const bool rejected = !Json::parse(bad).has_value();
		CHECK(rejected);
		if (!rejected) std::fprintf(stderr, "  accepted: %s\n", bad);
	}
	std::string deep(1000, '[');
	CHECK(!Json::parse(deep + std::string(1000, ']')).has_value());

	// builders: member() creates (null becomes an object), set() replaces in place
	Json args;
	args.member("source").set("path", "/a.c");
	args.member("source").set("name", "a.c");
	args.set("line", 3);
	args.set("line", 4);
	args.member("list").push(1).push("two");
	CHECK(args.dump() == R"({"source":{"path":"/a.c","name":"a.c"},"line":4,"list":[1,"two"]})");
	Json number = 5;
	number.member("x") = true;
	CHECK(number.dump() == R"({"x":true})");
	const Json& read = args;
	CHECK(read["nope"].is_null() && !read.has("nope"));
	CHECK(Json(0.5).dump() == "0.5" && Json(-0.0).dump() == "0" && Json(1e300).dump() == "1e+300");
}

// history graph lanes, stash / tag lists, whole-file blame
void test_merge3() {
	using namespace ed::merge3;
	// diff: kept lines, then hunks
	const auto h = diff_lines({ "a", "b", "c", "d" }, { "a", "x", "c", "d", "e" });
	CHECK(h.size() == 2 && h[0].b.start == 1 && h[0].b.end == 2 && h[0].s.start == 1 && h[0].s.end == 2);
	CHECK(h.size() == 2 && h[1].b.start == 4 && h[1].b.end == 4 && h[1].s.start == 4 && h[1].s.end == 5);
	CHECK(diff_lines({ "a" }, { "a" }).empty());
	// base: 1..9; ours changes 2 and deletes 9; theirs changes 2 differently, adds after 5, same change on 7
	const std::string base = "1\n2\n3\n4\n5\n6\n7\n8\n9\n";
	const std::string ours = "1\nOURS2\n3\n4\n5\n6\nSAME7\n8\n";
	const std::string theirs = "1\nTHEIRS2\n3\n4\n5\nNEW\n6\nSAME7\n8\n9\n";
	Merge m;
	m.init(base, ours, theirs);
	CHECK(m.result_text() == base); // the result starts as the base
	const auto& c = m.chunks();
	CHECK(m.count() == 4);
	if (m.count() == 4) {
		CHECK(c[0].kind == Kind::Conflict && c[0].base.start == 1 && c[0].base.end == 2);
		CHECK(c[1].kind == Kind::Added && c[1].side(Side::Ours) == State::None && c[1].side(Side::Theirs) == State::Pending);
		CHECK(c[2].kind == Kind::Modified && c[2].same);
		CHECK(c[3].kind == Kind::Deleted && c[3].side(Side::Ours) == State::Pending);
		CHECK(m.unresolved() == 4 && m.unresolved_conflicts() == 1);
		// apply non-conflicting from both sides
		CHECK(m.apply_non_conflicting(true, Side::Ours) == 3);
		CHECK(m.result_text() == "1\n2\n3\n4\n5\nNEW\n6\nSAME7\n8\n");
		CHECK(m.unresolved() == 1);
		// conflict: theirs, then ours appended (both)
		CHECK(m.apply(0, Side::Theirs) && m.apply(0, Side::Ours));
		CHECK(m.result_text() == "1\nTHEIRS2\nOURS2\n3\n4\n5\nNEW\n6\nSAME7\n8\n");
		CHECK(m.unresolved() == 0 && !m.apply(0, Side::Ours));
		auto changes = m.take_changes();
		CHECK(changes.size() == 5 && m.take_changes().empty());
	}
	// ignore both sides of a conflict: the base stays, resolved
	Merge ig;
	ig.init("a\nb\nc\n", "a\nB1\nc\n", "a\nB2\nc\n");
	CHECK(ig.count() == 1 && ig.ignore(0, Side::Ours) && ig.unresolved() == 1 && ig.ignore(0, Side::Theirs) && ig.unresolved() == 0);
	CHECK(ig.result_text() == "a\nb\nc\n");
	// simple conflicts: different parts of the same line
	Merge sm;
	sm.init("x = f(a, b)\nend\n", "x = g(a, b)\nend\n", "x = f(a, c)\nend\n");
	CHECK(sm.count() == 1 && sm.unresolved_conflicts() == 1 && sm.resolve_simple() == 1);
	CHECK(sm.result_text() == "x = g(a, c)\nend\n" && sm.unresolved() == 0);
	std::string out;
	CHECK(!merge_words("abc", "aXc", "aYc", out));
	CHECK(merge_words("return 10", "return 10", "return 50", out) && out == "return 50");
	// a manual edit inside a chunk resolves it; edits elsewhere move the chunks after
	Merge ed;
	ed.init("1\n2\n3\n4\n5\n", "1\nA\n3\n4\n5\n", "1\nB\n3\n4\nE\n");
	CHECK(ed.count() == 2);
	ed.sync_to("0\n1\n2\n3\n4\n5\n"); // a line added on top
	CHECK(ed.chunks()[0].result.start == 2 && ed.chunks()[1].result.start == 5 && ed.unresolved() == 2);
	ed.sync_to("0\n1\nmine\n3\n4\n5\n"); // the conflict edited by hand
	CHECK(ed.chunks()[0].edited && ed.unresolved() == 1 && ed.chunks()[1].result.start == 5);
	// accept a whole side
	Merge all;
	all.init(base, ours, theirs);
	all.accept_file(Side::Theirs);
	CHECK(all.result_text() == theirs && all.unresolved() == 0);
	// CRLF and no final newline are kept apart
	Merge cr;
	cr.init("a\r\nb", "a\r\nB", "a\r\nb");
	CHECK(cr.crlf() && !cr.final_newline() && cr.count() == 1 && cr.chunks()[0].kind == Kind::Modified);
	// add/add: an empty base
	Merge aa;
	aa.init("", "feature config\n", "develop config\n");
	CHECK(aa.count() == 1 && aa.chunks()[0].conflict() && aa.result_text().empty());
}

void test_git_conflicts() {
	using namespace ed::gitmodel;
	// porcelain v2: unmerged entries ("u XY sub m1 m2 m3 mW h1 h2 h3 path") and their kinds
	const char raw[] = "# branch.head feature/x\0u UU N... 100644 100644 100644 100644 a b c api/handler.go\0"
		"u AA N... 000000 100644 100644 100644 a b c config.yml\0u DU N... 100644 000000 100644 100644 a b c NOTES.md\0"
		"u UD N... 100644 100644 000000 100644 a b c gone.txt\0" "1 M. N... 100644 100644 100644 a b src/ok.go\0";
	const RepoStatus st = parse_status_v2(std::string_view(raw, sizeof(raw) - 1));
	CHECK(st.branch == "feature/x" && st.count_conflicts() == 4);
	if (st.entries.size() == 5) {
		CHECK(conflict_kind(st.entries[0]) == "both modified" && !conflict_is_deletion(st.entries[0]));
		CHECK(conflict_kind(st.entries[1]) == "both added");
		CHECK(conflict_kind(st.entries[2]) == "deleted by us" && conflict_is_deletion(st.entries[2]));
		CHECK(conflict_kind(st.entries[3]) == "deleted by them" && conflict_is_deletion(st.entries[3]));
		CHECK(!st.entries[4].conflicted());
	} else {
		CHECK(st.entries.size() == 5);
	}

	// operations in progress, from git's files
	auto files = [](std::map<std::string, std::string> m) {
		return [m](std::string_view name) -> std::optional<std::string> {
			const auto it = m.find(std::string(name));
			if (it == m.end()) return std::nullopt;
			return it->second;
		};
	};
	Operation merge = detect_operation(files({ { "MERGE_HEAD", "a1b2c3d4e5\n" }, { "MERGE_MSG", "Merge branch 'develop' into feature/x\n\n# Conflicts:\n" } }));
	CHECK(merge.kind == Operation::Kind::Merge && merge.incoming == "develop");
	CHECK(describe_operation(merge, "feature/x", 3) == "Merging develop \xE2\x86\x92 feature/x \xC2\xB7 3 conflicts");
	CHECK(describe_operation(merge, "feature/x", 0) == "Merging develop \xE2\x86\x92 feature/x \xC2\xB7 resolved, ready to continue");
	CHECK(merge_source("Merge remote-tracking branch 'origin/release/2.4' into develop") == "origin/release/2.4");
	CHECK(merge_source("Merge commit 'abc123'") == "abc123");
	const Operation rebase = detect_operation(files({ { "rebase-merge/head-name", "refs/heads/feature/x\n" }, { "rebase-merge/onto", "ffee11\n" },
		{ "rebase-merge/msgnum", "2\n" }, { "rebase-merge/end", "3\n" } }));
	CHECK(rebase.kind == Operation::Kind::Rebase && rebase.head_name == "feature/x" && rebase.step == 2 && rebase.total == 3 && rebase.head_sha == "ffee11");
	Operation named = rebase;
	named.incoming = "develop";
	CHECK(describe_operation(named, "(detached)", 1) == "Rebasing feature/x onto develop \xC2\xB7 2/3 \xC2\xB7 1 conflict");
	const Operation apply = detect_operation(files({ { "rebase-apply/next", "1" }, { "rebase-apply/last", "4" }, { "rebase-apply/head-name", "refs/heads/x" } }));
	CHECK(apply.kind == Operation::Kind::Rebase && apply.step == 1 && apply.total == 4 && apply.head_name == "x");
	const Operation am = detect_operation(files({ { "rebase-apply/next", "1" }, { "rebase-apply/applying", "" } }));
	CHECK(am.kind == Operation::Kind::None); // git am, not a rebase
	const Operation pick = detect_operation(files({ { "CHERRY_PICK_HEAD", "0123456789\n" } }));
	CHECK(pick.kind == Operation::Kind::CherryPick && pick.incoming == "0123456" && std::string(operation_verb(pick.kind)) == "cherry-pick");
	CHECK(detect_operation(files({ { "REVERT_HEAD", "9876543210" } })).kind == Operation::Kind::Revert);
	CHECK(!detect_operation(files({})).active());

	// markers: diff3 base, CRLF, labels; resolutions give exact text
	const std::string text = "a\r\n<<<<<<< HEAD\r\nours 1\r\nours 2\r\n||||||| base\r\nold\r\n=======\r\ntheirs\r\n>>>>>>> develop\r\nz\r\n"
		"<<<<<<< HEAD\r\nx\r\n=======\r\ny\r\n>>>>>>> develop\r\n";
	const auto blocks = parse_conflicts(text);
	CHECK(blocks.size() == 2);
	if (blocks.size() == 2) {
		CHECK(blocks[0].ours_label == "HEAD" && blocks[0].theirs_label == "develop" && blocks[0].line == 1);
		CHECK(blocks[0].ours.size() == 2 && blocks[0].ours[1] == "ours 2" && blocks[0].has_base && blocks[0].base.size() == 1 && blocks[0].base[0] == "old");
		CHECK(blocks[0].theirs.size() == 1 && blocks[0].theirs[0] == "theirs" && !blocks[1].has_base);
		CHECK(resolve_conflicts(text, blocks, { Resolution::Ours, Resolution::Theirs }, "\r\n") == "a\r\nours 1\r\nours 2\r\nz\r\ny\r\n");
		CHECK(resolve_conflicts(text, blocks, { Resolution::Both, Resolution::Base }, "\r\n") == "a\r\nours 1\r\nours 2\r\ntheirs\r\nz\r\n");
		CHECK(resolve_conflicts(text, blocks, { Resolution::Base, Resolution::None }, "\r\n") ==
			"a\r\nold\r\nz\r\n<<<<<<< HEAD\r\nx\r\n=======\r\ny\r\n>>>>>>> develop\r\n");
	}
	// a big file with 50 conflicts parses at once
	std::string big;
	for (int i = 0; i < 50; ++i) big += "line\n<<<<<<< HEAD\nours\n=======\ntheirs\n>>>>>>> b\n" + std::string(200, 'x') + "\n";
	CHECK(parse_conflicts(big).size() == 50);
}

void test_git_model() {
	using namespace ed::gitmodel;
	// M merges F into B; F branches from A:   M -> B -> A, M -> F -> A
	const std::string log =
		"m\x1f" "b f\x1f" "m1\x1f" "HEAD -> main\x1f" "Ann\x1f" "1 day ago\x1f" "merge\x1e\n"
		"f\x1f" "a\x1f" "f1\x1f" "feature\x1f" "Bob\x1f" "2 days ago\x1f" "feat\x1e\n"
		"b\x1f" "a\x1f" "b1\x1f" "\x1f" "Ann\x1f" "3 days ago\x1f" "main work\x1e\n"
		"a\x1f" "\x1f" "a1\x1f" "tag: v1\x1f" "Ann\x1f" "4 days ago\x1f" "root\x1e";
	const auto commits = parse_graph_log(log);
	CHECK(commits.size() == 4);
	CHECK(commits[0].parents.size() == 2 && commits[0].refs == "HEAD -> main" && commits[3].parents.empty());
	const auto rows = layout_graph(commits);
	CHECK(rows.size() == 4);
	CHECK(rows[0].lane == 0);
	CHECK(rows[1].lane == 1);        // f waits in the lane the merge opened
	CHECK(rows[2].lane == 0);        // b continues the first parent's lane
	CHECK(rows[3].lane == 0);        // a: both lanes join
	int joins = 0;
	for (const auto& e : rows[3].upper) joins += e.to_lane == 0;
	CHECK(joins == 2);
	CHECK(rows[0].width == 2);
	bool merge_edge = false;
	for (const auto& e : rows[0].lower) merge_edge = merge_edge || (e.from_lane == -1 && e.to_lane == 1);
	CHECK(merge_edge);

	const auto stashes = parse_stashes("stash@{0}\x1fOn main: wip\x1f" "2 hours ago\nstash@{1}\x1fWIP on main: x\x1f" "3 days ago\n");
	CHECK(stashes.size() == 2 && stashes[1].ref == "stash@{1}" && stashes[0].message == "On main: wip");
	const auto tags = parse_tags("v1.1\x1ftag\x1frelease\x1f" "1 day ago\nv1.0\x1f" "commit\x1f" "feat\x1f" "2 days ago\n");
	CHECK(tags.size() == 2 && tags[0].annotated && !tags[1].annotated && tags[1].name == "v1.0");

	const std::string h1(40, 'a'), h0(40, '0');
	const std::string porcelain =
		h1 + " 1 1 2\nauthor Ann\nauthor-time 1700000000\nsummary first\nfilename a.txt\n\tline 1\n" +
		h1 + " 2 2\n\tline 2\n" +
		h0 + " 3 3 1\nauthor Not Committed Yet\nauthor-time 1700000100\nsummary Version of a.txt from a.txt\n\tnew\n";
	const auto blame = parse_blame(porcelain);
	CHECK(blame.commits.size() == 2);
	CHECK(blame.line_commit.size() == 3);
	CHECK(blame.line_commit[0] == 0 && blame.line_commit[1] == 0 && blame.line_commit[2] == 1);
	CHECK(blame.commits[0].author == "Ann" && blame.commits[0].summary == "first" && blame.commits[0].time == 1700000000);
}

// Claude Code's stream-json: deltas, whole messages, tools, approvals, the result
void test_agent_protocol() {
	using ed::session::Block;
	ed::session::Conversation c;
	auto feed = [&](const char* line) { return c.apply_line(line); };
	CHECK(!feed(R"({"type":"system","subtype":"init","session_id":"s1","cwd":"/r","model":"claude-opus-5-5","permissionMode":"manual"})"));
	CHECK(c.info().session_id == "s1" && c.info().cwd == "/r" && c.info().permission_mode == "manual");
	CHECK(!feed("not json: a login shell said hello"));
	c.add_user("fix the bug");
	CHECK(c.title() == "fix the bug" && c.size() == 1);
	// streamed text, then the whole message replaces the deltas (no duplicate block)
	feed(R"({"type":"stream_event","event":{"type":"message_start","message":{"id":"m1"}}})");
	feed(R"({"type":"stream_event","event":{"type":"content_block_start","index":0,"content_block":{"type":"text","text":""}}})");
	feed(R"({"type":"stream_event","event":{"type":"content_block_delta","index":0,"delta":{"type":"text_delta","text":"Hel"}}})");
	feed(R"({"type":"stream_event","event":{"type":"content_block_delta","index":0,"delta":{"type":"text_delta","text":"lo"}}})");
	CHECK(c.size() == 2 && c.blocks()[1].text == "Hello" && c.blocks()[1].streamed);
	feed(R"({"type":"assistant","message":{"id":"m1","content":[{"type":"text","text":"Hello there"}]}})");
	CHECK(c.size() == 2 && c.blocks()[1].text == "Hello there" && !c.blocks()[1].streamed);
	// a tool: its argument relative to the session's folder, then its result
	feed(R"({"type":"stream_event","event":{"type":"content_block_start","index":1,"content_block":{"type":"tool_use","id":"t1","name":"Edit"}}})");
	feed(R"({"type":"stream_event","event":{"type":"content_block_delta","index":1,"delta":{"type":"input_json_delta","partial_json":"{\"file_path\":\"/r/src/a.c\"}"}}})");
	CHECK(c.size() == 3 && c.blocks()[2].kind == Block::Kind::Tool && c.blocks()[2].tool_arg == "src/a.c");
	feed(R"({"type":"assistant","message":{"id":"m1","content":[{"type":"tool_use","id":"t1","name":"Edit","input":{"file_path":"/r/src/a.c","old_string":"a","new_string":"b"}}]}})");
	CHECK(c.size() == 3 && c.blocks()[2].state == Block::State::Running);
	CHECK(c.edited().size() == 1 && c.edited()[0].first == "/r/src/a.c");
	// an approval card, answered with the input sent back
	feed(R"({"type":"control_request","request_id":"q1","request":{"subtype":"can_use_tool","tool_name":"Edit","input":{"file_path":"/r/src/a.c"},"tool_use_id":"t1","permission_suggestions":[{"type":"setMode","mode":"acceptEdits"}]}})");
	CHECK(c.approval_index("q1") == 3 && c.blocks()[3].tool_arg == "src/a.c");
	const std::string allow = ed::session::permission_response_line("q1", true, c.blocks()[3].input_json, c.blocks()[3].suggestions_json, true);
	const auto parsed = ed::Json::parse(allow);
	CHECK(parsed && (*parsed)["type"].as_string() == "control_response");
	CHECK(parsed && (*parsed)["response"]["request_id"].as_string() == "q1");
	CHECK(parsed && (*parsed)["response"]["response"]["behavior"].as_string() == "allow");
	CHECK(parsed && (*parsed)["response"]["response"]["updatedInput"]["file_path"].as_string() == "/r/src/a.c");
	CHECK(parsed && (*parsed)["response"]["response"]["updatedPermissions"].size() == 1);
	const auto deny = ed::Json::parse(ed::session::permission_response_line("q1", false, "{}", "", false));
	CHECK(deny && (*deny)["response"]["response"]["behavior"].as_string() == "deny" && !(*deny)["response"]["response"]["message"].as_string().empty());
	// the tool's result: done, and files were touched
	feed(R"({"type":"user","message":{"role":"user","content":[{"type":"tool_result","tool_use_id":"t1","content":"ok\nline 2"}]}})");
	CHECK(c.blocks()[2].state == Block::State::Done && c.blocks()[2].result == "ok\nline 2");
	CHECK(c.take_files_touched() && !c.take_files_touched());
	// the end of the turn: stats, pending approvals expire
	feed(R"({"type":"result","subtype":"success","num_turns":2,"duration_ms":12400,"total_cost_usd":0.0123,"usage":{"input_tokens":1000,"cache_read_input_tokens":11300,"output_tokens":845}})");
	CHECK(c.take_turn_finished() && !c.take_turn_finished());
	CHECK(c.last_turn().turns == 2 && c.last_turn().input_tokens == 12300 && c.last_turn().output_tokens == 845);
	CHECK(c.blocks().back().kind == Block::Kind::Result);
	CHECK(c.blocks().back().text == "✓ Done · 2 turns · 12.4 s · $0.01 · 12.3k in / 845 out");
	CHECK(c.blocks()[3].answer == Block::Answer::Expired);
	// a transcript: the user's prompt is a plain string; meta and command lines are hidden
	ed::session::Conversation t;
	t.apply_line(R"({"type":"user","message":{"role":"user","content":"<command-name>/clear</command-name>"}})");
	t.apply_line(R"({"type":"user","isMeta":true,"message":{"role":"user","content":"Caveat: ..."}})");
	t.apply_line(R"({"type":"user","message":{"role":"user","content":"hello"}})");
	t.apply_line(R"({"type":"assistant","message":{"id":"x","content":[{"type":"text","text":"hi"},{"type":"tool_use","id":"u","name":"Bash","input":{"command":"ls -la"}}]}})");
	CHECK(t.size() == 3 && t.title() == "hello" && t.blocks()[2].tool_arg == "ls -la");
	// stdin lines
	const auto user = ed::Json::parse(ed::session::user_message_line("say \"hi\"\n"));
	CHECK(user && (*user)["type"].as_string() == "user" && (*user)["message"]["content"].as_string() == "say \"hi\"\n");
	const auto interrupt = ed::Json::parse(ed::session::control_request_line("r9", ed::Json::object({ { "subtype", "interrupt" } })));
	CHECK(interrupt && (*interrupt)["request_id"].as_string() == "r9" && (*interrupt)["request"]["subtype"].as_string() == "interrupt");
	// numstat on the changes list
	std::vector<ed::session::ReviewFile> files = ed::session::parse_changes(std::string("M\0a.c\0A\0b.c\0", 12), std::string("u.txt\0", 6));
	ed::session::apply_numstat(files, std::string("3\t1\ta.c\0-\t-\tb.c\0", 16));
	CHECK(files.size() == 3);
	for (const auto& f : files) {
		if (f.path == "a.c") CHECK(f.added == 3 && f.removed == 1 && f.status == 'M');
		if (f.path == "b.c") CHECK(f.added == -1 && f.status == 'A');
		if (f.path == "u.txt") CHECK(f.status == '?');
	}
}

void test_workspace(const ed::fs::path& dir) {
	using ed::fs::path;
	const path a = dir / "ws" / "api", b = dir / "ws" / "web", c = dir / "other" / "api";
	// one root: paths as always
	const ed::WorkspaceRoots one({ a });
	CHECK(!one.multi());
	CHECK(one.relative(a / "src" / "main.rs") == "src/main.rs");
	CHECK(ed::files::same_path(one.absolute("src/main.rs"), a / "src" / "main.rs"));
	// several: the root's name first; two "api" folders get distinct names
	const ed::WorkspaceRoots three({ a, b, c });
	CHECK(three.size() == 3 && three.multi());
	CHECK(three.list()[2].name == "api (2)");
	CHECK(three.relative(b / "app" / "page.tsx") == "web/app/page.tsx");
	CHECK(three.relative(c / "x.go") == "api (2)/x.go");
	CHECK(ed::files::same_path(three.absolute("web/app/page.tsx"), b / "app" / "page.tsx"));
	CHECK(ed::files::same_path(three.absolute("api (2)/x.go"), c / "x.go"));
	CHECK(three.root_of(b / "deep" / "file") == 1);
	CHECK(three.root_of(dir / "elsewhere") == -1);
	CHECK(three.relative(dir / "ws" / "apix" / "f") == ed::files::generic(dir / "ws" / "apix" / "f")); // a prefix is not a parent
	// the same folder twice is one root
	CHECK(ed::WorkspaceRoots({ a, a }).size() == 1);
	// workspace file: relative paths resolve next to it, names kept, round trip
	const auto parsed = ed::WorkspaceFile::parse(R"({"folders":[{"path":"api"},{"path":"../other/api","name":"legacy"},"web"]})", dir / "ws");
	CHECK(parsed && parsed->folders.size() == 3);
	CHECK(parsed && ed::files::same_path(parsed->folders[1], c) && parsed->names[1] == "legacy");
	CHECK(parsed && ed::files::same_path(parsed->folders[2], b));
	CHECK(!ed::WorkspaceFile::parse("{}", dir));
	CHECK(!ed::WorkspaceFile::parse("not json", dir));
	if (parsed) {
		const path file = dir / "ws" / "mono.ced-workspace";
		std::error_code error;
		ed::fs::create_directories(file.parent_path(), error);
		CHECK(parsed->save(file));
		const auto again = ed::WorkspaceFile::load(file);
		CHECK(again && again->folders.size() == 3 && ed::files::same_path(again->folders[1], c) && again->names[1] == "legacy");
		std::string text;
		CHECK(ed::files::read(file, text) && text.find("\"api\"") != std::string::npos); // written relative
	}
	CHECK(ed::WorkspaceFile::is_workspace_file("x/mono.ced-workspace") && !ed::WorkspaceFile::is_workspace_file("x/mono.json"));

	// git files without git: a repository, a worktree of it (relative commondir), an unrelated repository
	{
		std::error_code error;
		const path repo = dir / "git" / "crab", wt = dir / "trees" / "main-logs", other = dir / "git" / "service";
		ed::fs::create_directories(repo / ".git" / "worktrees" / "main-logs", error);
		ed::fs::create_directories(other / ".git", error);
		ed::fs::create_directories(wt, error);
		ed::files::write(repo / ".git" / "HEAD", "ref: refs/heads/main\n");
		ed::files::write(other / ".git" / "HEAD", "ref: refs/heads/dev\n");
		ed::files::write(repo / ".git" / "worktrees" / "main-logs" / "HEAD", "ref: refs/heads/fix/logs\n");
		ed::files::write(repo / ".git" / "worktrees" / "main-logs" / "commondir", "../..\n");
		ed::files::write(wt / ".git", "gitdir: " + ed::files::generic(repo / ".git" / "worktrees" / "main-logs") + "\n");
		const auto main_loc = ed::git_location(repo), wt_loc = ed::git_location(wt), other_loc = ed::git_location(other);
		CHECK(main_loc && !main_loc->worktree && main_loc->branch == "main");
		CHECK(wt_loc && wt_loc->worktree && wt_loc->branch == "fix/logs");
		CHECK(main_loc && wt_loc && ed::files::same_path(main_loc->common_dir, wt_loc->common_dir)); // same repository
		CHECK(other_loc && main_loc && !ed::files::same_path(other_loc->common_dir, main_loc->common_dir));
		CHECK(!ed::git_location(dir / "nowhere"));
	}
}

} // namespace

// text fitting (a character = 1 unit) and the places a session touched
void test_claude_layout() {
	using namespace ed::session;
	const Measure m = [](std::string_view s) {
		float n = 0;
		for (unsigned char c : s) n += (c & 0xC0) != 0x80 ? 1.0f : 0.0f; // one per UTF-8 character
		return n;
	};
	// a long path breaks after a separator when one is close enough
	CHECK(fit_prefix("C:/Users/me/worktrees/project", 12, m, true) == 12);
	CHECK(fit_prefix("C:/Users/me/worktrees/project", 14, m, true) == 12); // "C:/Users/me/"
	CHECK(fit_prefix("abcdefghij", 4, m, true) == 4);
	CHECK(fit_prefix("abc", 10, m, true) == 3);
	CHECK(fit_prefix("abc", 0, m, true) == 1);
	CHECK(fit_prefix("abc", 0, m, false) == 0);
	CHECK(fit_prefix("çãé", 2, m, true) == 4); // two characters, four bytes
	CHECK(ellipsize_end("git commit -m message", 10, m) == "git commi…");
	CHECK(ellipsize_end("short", 10, m) == "short");
	const std::string mid = ellipsize_middle("/home/me/worktrees/repo/src/menu.ts", 24, m);
	CHECK(mid.ends_with("/menu.ts") && mid.find("…") != std::string::npos && m(mid) <= 24);
	CHECK(ellipsize_middle("C:\\Users\\me\\dev\\docs\\plano.md", 20, m).ends_with("\\plano.md"));
	// paths made short in a line of text, commands as their program and argument (the live lines)
	CHECK(compact_path("C:\\Users\\jane.doe\\dev\\acme-billing-frontend\\src") == "\xE2\x80\xA6/acme-billing-frontend/src");
	CHECK(compact_path("/short/path") == "/short/path");
	CHECK(compact_paths("Searching C:/Users/jane.doe/dev/acme-billing-frontend/r for X") ==
		"Searching \xE2\x80\xA6/acme-billing-frontend/r for X");
	CHECK(compact_paths("cd \"/Users/me/dev/very/long/folder/name/here/repo\" && ls") == "cd \"\xE2\x80\xA6/here/repo\" && ls");
	CHECK(compact_paths("no paths: a/b and 1/2") == "no paths: a/b and 1/2");
	const std::string step = compact_step("Running cd C:/Users/jane.doe/dev; grep -rll \"X-Event-Token\\|EventToken\" acme");
	CHECK(step.starts_with("Running ") && step.find("jane.doe") == std::string::npos && step.size() < 60);
	CHECK(compact_step("Investigação p1: modal de autorização em loop") == "Investigação p1: modal de autorização em loop"); // UTF-8 untouched

	const ed::fs::path home = "/home/me", cwd = "/home/me/repo";
	CHECK(normalize_tool_path("~/worktrees/a/b.ts", cwd, home) == ed::fs::path("/home/me/worktrees/a/b.ts"));
	CHECK(normalize_tool_path("src/x.c", cwd, home) == ed::fs::path("/home/me/repo/src/x.c"));
	CHECK(normalize_tool_path("../other/y.c", cwd, home) == ed::fs::path("/home/me/other/y.c"));
	const auto dirs = bash_dirs("W=~/worktrees/fin/ISSUE-1; cd \"$W\" && git -C ~/worktrees/fin/ISSUE-1 commit -m x; cd /tmp/x && pushd 'a b'");
	// only where it works: git -C x commit; a cd followed by nothing that changes it is no work there
	CHECK(dirs.size() == 1 && dirs[0] == "~/worktrees/fin/ISSUE-1");
	CHECK(bash_dirs("cd ~/dev/custom_editor && grep -rn foo src | head; ls ~/dev/other").empty());
	CHECK(bash_dirs("cd ~/dev/api && git add -A && git commit -m x").size() == 1);
	CHECK(bash_dirs("cd ~/dev/api && git -C ~/dev/web status").empty());
	// a look in another repository is no work there
	CHECK(bash_dirs("git -C ~/dev/other status --short | head -3; git -C ~/dev/other -c color.ui=never log -1").empty());

	// grouping: two repositories (one twice), a folder, a file outside git
	int asked = 0;
	const auto top = [&](const ed::fs::path& d) -> ed::fs::path {
		++asked;
		const std::string g = d.generic_string();
		if (g.starts_with("/r/a")) return "/r/a";
		if (g.starts_with("/w/b")) return "/w/b";
		return {};
	};
	const auto groups = group_by_root({ { "/r/a/x.c", false }, { "/notes/n.md", false }, { "/w/b/y.ts", false }, { "/r/a/z.c", false },
		{ "/w/b", true }, { "/r/a/x.c", false } }, top);
	CHECK(groups.size() == 3);
	CHECK(groups[0].root == ed::fs::path("/r/a") && groups[0].files.size() == 2);
	CHECK(groups[1].root == ed::fs::path("/w/b") && groups[1].files.size() == 1);
	CHECK(groups[2].root.empty() && groups[2].files.size() == 1);
	CHECK(asked == 3); // /r/a, /notes, /w/b: each folder asked once

	// file links in Claude's text
	auto one = [](std::string_view token) {
		LinkCandidate c;
		const bool ok = parse_link(token, c);
		return std::make_pair(ok, c);
	};
	{
		const auto [ok, c] = one("C:/Users/x/worktrees/fin/menu.ts:32-36");
		CHECK(ok && c.path == "C:/Users/x/worktrees/fin/menu.ts" && c.line == 32 && c.end_line == 36 && c.column == 0);
	}
	{
		const auto [ok, c] = one("C:\\Users\\x\\docs\\plano-ISSUE-48171.md");
		CHECK(ok && c.path == "C:\\Users\\x\\docs\\plano-ISSUE-48171.md" && c.line == 0);
	}
	{
		const auto [ok, c] = one("~/notes/a.md:69");
		CHECK(ok && c.path == "~/notes/a.md" && c.line == 69);
	}
	{
		const auto [ok, c] = one("src/app/main.cpp:12:5");
		CHECK(ok && c.path == "src/app/main.cpp" && c.line == 12 && c.column == 5);
	}
	{
		const auto [ok, c] = one("/abs/file.h#L10-L20");
		CHECK(ok && c.path == "/abs/file.h" && c.line == 10 && c.end_line == 20);
	}
	{
		const auto [ok, c] = one("CommitGraph.tsx).");
		CHECK(ok && c.path == "CommitGraph.tsx");
	}
	CHECK(!one("https://example.com/a.ts").first);
	CHECK(!one("1.5").first);
	CHECK(!one("e.g.").first);
	// in a sentence: the underline covers the path and its line, not the punctuation after
	const std::string text = "- C:/Users/x/menu.ts:32-36\n- see `src/a.c`, and ~/n/b.md.";
	const auto found = find_link_candidates(text);
	CHECK(found.size() == 3);
	CHECK(found.size() == 3 && text.substr(found[0].from, found[0].to - found[0].from) == "C:/Users/x/menu.ts:32-36");
	CHECK(found.size() == 3 && text.substr(found[1].from, found[1].to - found[1].from) == "src/a.c");
	CHECK(found.size() == 3 && text.substr(found[2].from, found[2].to - found[2].from) == "~/n/b.md");
	// a folder starting with a dot under ~
	const std::string dotted = "see `~/.config/custom_editor/logs/activity.log` now";
	const auto in_dot = find_link_candidates(dotted);
	CHECK(in_dot.size() == 1 && dotted.substr(in_dot[0].from, in_dot[0].to - in_dot[0].from) == "~/.config/custom_editor/logs/activity.log");
}

// semantic tokens: relative positions, the legend, UTF-16 columns, kinds left to the language
void test_semantic_tokens() {
	const std::vector<std::string> types = { "keyword", "function", "parameter", "variable", "property", "class" };
	const std::vector<std::string> mods = { "declaration", "readonly" };
	// line 0: "fn run(x)" ; line 2: "  é.len MAX" (é is 2 UTF-8 bytes, 1 UTF-16 unit)
	const std::string text = "fn run(x)\n\n  \xC3\xA9.len MAX\n";
	ed::Json data = ed::Json::array();
	for (int v : { 0, 0, 2, 0, 0,   // fn: keyword -> left out
			   0, 3, 3, 1, 1,         // run: function
			   0, 4, 1, 2, 0,         // x: parameter
			   2, 4, 3, 4, 0,         // len: property, after "  é." = 4 UTF-16 units
			   0, 4, 3, 3, 2 })       // MAX: readonly variable in capitals -> constant
		data.push(v);
	const std::vector<int> out = ed::lsp::decode_semantic_tokens(data, types, mods, text, false);
	CHECK(out.size() == 16);
	if (out.size() == 16) {
		CHECK(out[0] == 0 && out[1] == 3 && out[2] == 6 && out[3] == R_TOKEN_FUNCTION);
		CHECK(out[4] == 0 && out[5] == 7 && out[6] == 8 && out[7] == R_TOKEN_PARAMETER);
		CHECK(out[8] == 2 && out[9] == 5 && out[10] == 8 && out[11] == R_TOKEN_PROPERTY);
		CHECK(out[12] == 2 && out[13] == 9 && out[14] == 12 && out[15] == R_TOKEN_CONSTANT);
	}
	// an unknown type index, a token past the end of its line: dropped
	ed::Json bad = ed::Json::array();
	for (int v : { 0, 0, 3, 99, 0, 5, 0, 4, 1, 0 }) bad.push(v);
	CHECK(ed::lsp::decode_semantic_tokens(bad, types, mods, text, false).empty());
}

// Mod+click: on the declaration itself (its references) or on a use (its definitions)
void test_definition_is_here() {
	const std::filesystem::path here = std::filesystem::temp_directory_path() / "acme" / "Acme.java";
	const std::filesystem::path other = std::filesystem::temp_directory_path() / "acme" / "Other.java";
	{
		// a stale index: the place one line off still lands on the word; a right one stays
		const ed::lsp::TextLines lines("#include <x>\n\nvoid AgentSession::set(int) {}\n\nint other;\n");
		const auto moved = ed::lsp::settle_on_word(lines, { 1, 5 }, "AgentSession");
		CHECK(moved.line == 2 && moved.column == 5);
		const auto kept = ed::lsp::settle_on_word(lines, { 2, 5 }, "AgentSession");
		CHECK(kept.line == 2 && kept.column == 5);
		const auto none = ed::lsp::settle_on_word(lines, { 4, 0 }, "Missing");
		CHECK(none.line == 4 && none.column == 0);
		CHECK(ed::lsp::settle_on_word(lines, { 1, 0 }, "Agent").line == 1); // not a whole word: left alone
	}
	const std::string uri = ed::lsp::path_to_uri(here), other_uri = ed::lsp::path_to_uri(other);
	const std::string line = "  static Object dao(String name) {";
	auto loc = [](const std::string& u, int l, int from, int to) {
		return ed::Json::parse(std::format(R"({{"uri":"{}","range":{{"start":{{"line":{},"character":{}}},"end":{{"line":{},"character":{}}}}}}})", u, l, from, l, to)).value();
	};
	// the cursor on "dao" (bytes 16..19) of line 7
	CHECK(ed::lsp::definition_is_here(loc(uri, 7, 16, 19), here, 7, 17, line, false));
	CHECK(ed::lsp::definition_is_here(loc(uri, 7, 16, 19), here, 7, 19, line, false));
	CHECK(!ed::lsp::definition_is_here(loc(uri, 7, 16, 19), here, 7, 4, line, false));  // "static": not on it
	CHECK(!ed::lsp::definition_is_here(loc(uri, 8, 16, 19), here, 7, 17, line, false));  // another line
	CHECK(!ed::lsp::definition_is_here(loc(other_uri, 7, 16, 19), here, 7, 17, line, false)); // another file
	// several (overloads): one of them here
	ed::Json many = ed::Json::array();
	many.push(loc(other_uri, 3, 2, 5));
	many.push(loc(uri, 7, 16, 19));
	CHECK(ed::lsp::definition_is_here(many, here, 7, 18, line, true));
	ed::Json elsewhere = ed::Json::array();
	elsewhere.push(loc(other_uri, 3, 2, 5));
	elsewhere.push(loc(other_uri, 9, 2, 5));
	CHECK(!ed::lsp::definition_is_here(elsewhere, here, 7, 18, line, true));
	// a LocationLink
	const auto link = ed::Json::parse(std::format(R"({{"targetUri":"{}","targetSelectionRange":{{"start":{{"line":7,"character":16}},"end":{{"line":7,"character":19}}}},"targetRange":{{"start":{{"line":7,"character":0}},"end":{{"line":9,"character":1}}}}}})", uri)).value();
	CHECK(ed::lsp::definition_is_here(link, here, 7, 16, line, false));
	CHECK(!ed::lsp::definition_is_here(ed::Json(), here, 7, 16, line, false));
	CHECK(!ed::lsp::definition_is_here(ed::Json::array(), here, 7, 16, line, false));
	// the peek's title
	CHECK(ed::lsp::locations_title("definition", 3) == "Definitions");
	CHECK(ed::lsp::locations_title("definition", 1) == "Definition");
	CHECK(ed::lsp::locations_title("references", 68) == "References");
	CHECK(ed::lsp::locations_title("implementations", 2) == "Implementations");
}

// language servers on a remote (docs/remote.md, phase 3): URIs mapped both ways at the wire
void test_remote_lsp_uris() {
	using namespace ed::lsp;
	const ed::fs::path file("ssh://acme-dev/srv/acme/main.go");
	const std::string prefix = remote_uri_prefix(file);
	CHECK(prefix == "file://ssh://acme-dev");
	CHECK(path_to_uri(file) == "file://ssh://acme-dev/srv/acme/main.go");
	CHECK(uri_to_path(path_to_uri(file)) == file);
	CHECK(remote_uri_prefix(ed::fs::path("/srv/acme")).empty());
	CHECK(remote_uri_prefix(ed::fs::path("ssh://alice@example.com:2222/x")) == "file://ssh://alice%40example.com:2222");
	CHECK(remote_host_path(ed::fs::path("ssh://acme-dev/srv/acme")) == "/srv/acme");
	CHECK(remote_host_path(ed::fs::path("ssh:/acme-dev/srv/acme")) == "/srv/acme"); // lexically_normal's spelling
	CHECK(remote_host_path(ed::fs::path("wsl://Ubuntu")) == "/");
	// editor -> server: every URI of the target, nothing else
	const std::string out = to_host_uris(
		R"({"textDocument":{"uri":"file://ssh://acme-dev/srv/acme/main.go"},"rootUri":"file://ssh://acme-dev/srv/acme","text":"x \"file://ssh://acme-dev/a\" y","other":"file://ssh://other/srv"})",
		prefix);
	CHECK(out == R"({"textDocument":{"uri":"file:///srv/acme/main.go"},"rootUri":"file:///srv/acme","text":"x \"file:///a\" y","other":"file://ssh://other/srv"})");
	// server -> editor: file:///, escaped slashes, Java's file:/; an authority stays
	const std::string in = to_editor_uris(
		R"({"uri":"file:///srv/acme/util.go","a":"file:\/\/\/srv\/b.go","j":"file:/srv/C.java","h":"file://localhost/x","t":"see file:///srv"})", prefix);
	CHECK(in == R"({"uri":"file://ssh://acme-dev/srv/acme/util.go","a":"file://ssh://acme-dev/srv\/b.go","j":"file://ssh://acme-dev/srv/C.java","h":"file://localhost/x","t":"see file:///srv"})");
	const auto parsed = ed::Json::parse(in);
	CHECK(parsed && uri_to_path((*parsed)["uri"].as_string()) == ed::fs::path("ssh://acme-dev/srv/acme/util.go"));
	CHECK(parsed && uri_to_path((*parsed)["a"].as_string()) == ed::fs::path("ssh://acme-dev/srv/b.go"));
	CHECK(to_host_uris("{}", "") == "{}" && to_editor_uris(R"("file:///x")", "") == R"("file:///x")");
}

void test_claude_history() {
	using namespace ed::session;
	// a fake disk for the decoder
	const std::set<std::string> dirs = { "/Users", "/Users/me", "/Users/me/dev", "/Users/me/dev/c_custom_editor",
		"/Users/me/dev/git-crab", "/Users/me/.config", "/Users/me/my app", "C:/Users", "C:/Users/me", "C:/Users/me/dev",
		"C:/Users/me/dev/acme-billing-backend", "/Users/me/dev/site.com" };
	auto is_dir = [&](const std::string& p) { return dirs.count(p) > 0; };
	CHECK(decode_project_folder("-Users-me-dev-c-custom-editor", is_dir) == "/Users/me/dev/c_custom_editor");
	CHECK(decode_project_folder("-Users-me-dev-git-crab", is_dir) == "/Users/me/dev/git-crab");
	CHECK(decode_project_folder("-Users-me--config", is_dir) == "/Users/me/.config");
	CHECK(decode_project_folder("-Users-me-my-app", is_dir) == "/Users/me/my app");
	CHECK(decode_project_folder("-Users-me-dev-site-com", is_dir) == "/Users/me/dev/site.com");
	CHECK(decode_project_folder("C--Users-me-dev-acme-billing-backend", is_dir) == "C:/Users/me/dev/acme-billing-backend");
	// a folder that is gone: one folder per part after what exists
	CHECK(decode_project_folder("-Users-me-gone-away", is_dir) == "/Users/me/gone/away");
	// the cwd recorded in the transcript wins over the decoding
	CHECK(transcript_cwd("{\"type\":\"summary\"}\n{\"type\":\"user\",\"cwd\":\"/Users/me/dev/x\",\"message\":{}}\n") == "/Users/me/dev/x");
	CHECK(transcript_cwd("{\"type\":\"summary\"}\n").empty());
	CHECK(relative_time(1000, 990) == "just now");
	CHECK(relative_time(10000, 10000 - 5 * 60) == "5 min ago");
	CHECK(relative_time(100000, 100000 - 2 * 3600) == "2 h ago");
	CHECK(relative_time(10000000, 10000000 - 3 * 86400) == "3 d ago");
	CHECK(relative_time(100000000, 100000000 - 70 * 86400) == "2 mo ago");
	CHECK(relative_time(5, 0).empty());
	CHECK(fuzzy_rank("crab", "fix the git-crab graph") > 0);
	CHECK(fuzzy_rank("xyz", "git-crab") < 0);
	CHECK(fuzzy_rank("gc", "git-crab") > fuzzy_rank("gc", "logic"));          // starts of words
	CHECK(fuzzy_rank("graph", "graph view") > fuzzy_rank("graph", "g r a p h")); // runs
	CHECK(fuzzy_rank("", "anything") == 0);
}

// Rsyntax_tokenize_line (Raven patch 0010): what the diff view colors with
void test_syntax_tokenize() {
	RInitDesc desc{};
	desc.backend = R_BACKEND_NULL;
	desc.headless = R_TRUE;
	if (!Rinit_ex(&desc)) {
		CHECK(false);
		return;
	}
	RTokenSpan spans[64];
	int count = 0;
	auto token_at = [&](int byte) {
		for (int i = 0; i < count; ++i) {
			if (byte >= spans[i].start && byte < spans[i].end) return spans[i].token;
		}
		return R_TOKEN_TEXT;
	};
	// C: a type, a function, a number, a comment that goes on to the next line
	const char* c1 = "int square(int x) { return 42; } /* open";
	int state = Rsyntax_tokenize_line("C", c1, static_cast<int>(std::strlen(c1)), 0, spans, 64, &count);
	CHECK(count > 0);
	CHECK(token_at(0) == R_TOKEN_TYPE);     // int (a type for C's lexer)
	CHECK(token_at(4) == R_TOKEN_FUNCTION); // square
	CHECK(token_at(27) == R_TOKEN_NUMBER);  // 42
	CHECK(state != 0);                      // inside the comment
	const char* c2 = "still comment */ int y;";
	state = Rsyntax_tokenize_line("C", c2, static_cast<int>(std::strlen(c2)), state, spans, 64, &count);
	CHECK(token_at(0) == R_TOKEN_COMMENT);
	CHECK(token_at(17) == R_TOKEN_TYPE);    // int, after the comment closed
	// TypeScript by its extension: a string and a keyword
	const char* ts = "const name = \"x\";";
	Rsyntax_tokenize_line("ts", ts, static_cast<int>(std::strlen(ts)), 0, spans, 64, &count);
	CHECK(token_at(0) == R_TOKEN_KEYWORD);
	CHECK(token_at(13) == R_TOKEN_STRING);
	// an unknown language: nothing, state 0
	CHECK(Rsyntax_tokenize_line("no-such-language", ts, 5, 0, spans, 64, &count) == 0 && count == 0);
	Rshutdown();
}


// the workspace scan: breadth-first, batches, skipped folders, the limit, the disk cache;
// and the Changes parser fed by one `git diff --raw --numstat`
void test_file_index(const ed::fs::path& dir) {
	namespace fi = ed::file_index;
	const ed::fs::path root = dir / "index_tree";
	ed::fs::create_directories(root / "a" / "deep" / "deeper");
	ed::fs::create_directories(root / "b");
	ed::fs::create_directories(root / "node_modules" / "x");
	ed::files::write(root / "top.txt", "t");
	ed::files::write(root / "a" / "deep" / "deeper" / "z.txt", "z");
	ed::files::write(root / "b" / "y.txt", "y");
	ed::files::write(root / "node_modules" / "x" / "m.js", "m");
	auto skip = [](std::string_view name) { return name == "node_modules"; };
	std::vector<ed::IndexEntry> all;
	int batches = 0;
	const size_t total = fi::scan({ { root, "", 0, "", 0 } }, 1000, skip, [&](std::vector<ed::IndexEntry>&& batch) {
		++batches;
		for (auto& e : batch) all.push_back(std::move(e));
		return true;
	}, 10.0, 2);
	CHECK(total == all.size());
	CHECK(batches >= 3); // two entries a batch
	// breadth-first: every top-level entry before any deeper one
	size_t last_top = 0, first_deep = all.size();
	for (size_t i = 0; i < all.size(); ++i) {
		if (all[i].depth == 0) last_top = i;
		else first_deep = std::min(first_deep, i);
	}
	CHECK(last_top < first_deep);
	auto has = [&](const std::string& p) { return std::any_of(all.begin(), all.end(), [&](const ed::IndexEntry& e) { return e.path == p; }); };
	CHECK(has("a/deep/deeper/z.txt"));
	CHECK(has("node_modules"));        // listed...
	CHECK(!has("node_modules/x"));     // ...not descended
	// the limit stops the scan
	size_t limited = 0;
	fi::scan({ { root, "", 0, "", 0 } }, 3, skip, [&](std::vector<ed::IndexEntry>&& batch) { limited += batch.size(); return true; });
	CHECK(limited == 3);
	// stopping from the callback
	int calls = 0;
	fi::scan({ { root, "", 0, "", 0 } }, 1000, skip, [&](std::vector<ed::IndexEntry>&&) { return ++calls < 1; }, 10.0, 1);
	CHECK(calls == 1);
	// several roots: the root's own row, prefixed paths
	std::vector<ed::IndexEntry> multi;
	fi::scan({ { root / "a", "alpha/", 0, "alpha", 1 }, { root / "b", "beta/", 1, "beta", 1 } }, 1000, skip,
		[&](std::vector<ed::IndexEntry>&& batch) { for (auto& e : batch) multi.push_back(std::move(e)); return true; });
	CHECK(multi.size() >= 2 && multi[0].path == "alpha" && multi[0].is_dir && multi[1].path == "beta");
	CHECK(std::any_of(multi.begin(), multi.end(), [](const ed::IndexEntry& e) { return e.path == "beta/y.txt" && e.root == 1 && e.depth == 1; }));
	// the cache: what is saved comes back the same; a foreign file is refused
	const ed::fs::path cache = dir / "index_cache.txt";
	CHECK(fi::save(cache, all));
	const auto loaded = fi::load(cache);
	CHECK(loaded && loaded->size() == all.size());
	if (loaded && loaded->size() == all.size()) {
		bool same = true;
		for (size_t i = 0; i < all.size(); ++i) {
			const auto& x = all[i];
			const auto& y = (*loaded)[i];
			same = same && x.path == y.path && x.is_dir == y.is_dir && x.depth == y.depth && x.root == y.root;
		}
		CHECK(same);
	}
	ed::files::write(dir / "not_a_cache.txt", "hello\n");
	CHECK(!fi::load(dir / "not_a_cache.txt"));
	CHECK(fi::cache_file("/a/b") != fi::cache_file("/a/c"));
	// git diff --raw --numstat -z, plus ls-files --others -z
	const std::string raw = std::string(":100644 100644 aaa bbb M\0src/a.c\0:000000 100644 000 ccc A\0b.c\0:100644 000000 ddd 000 D\0old.c\0", 93) +
		std::string("3\t1\tsrc/a.c\0" "5\t0\tb.c\0" "0\t9\told.c\0", 30);
	const auto files = ed::session::parse_raw_numstat(raw, std::string("new.txt\0", 8));
	CHECK(files.size() == 4);
	auto find = [&](const std::string& p) { return std::find_if(files.begin(), files.end(), [&](const ed::session::ReviewFile& f) { return f.path == p; }); };
	CHECK(find("src/a.c") != files.end() && find("src/a.c")->status == 'M' && find("src/a.c")->added == 3 && find("src/a.c")->removed == 1);
	CHECK(find("b.c") != files.end() && find("b.c")->status == 'A' && find("b.c")->added == 5);
	CHECK(find("old.c") != files.end() && find("old.c")->status == 'D' && find("old.c")->removed == 9);
	CHECK(find("new.txt") != files.end() && find("new.txt")->status == '?');
}


// git in a test folder (identity given: CI machines have none)
std::string git_in(const ed::fs::path& dir, std::vector<std::string> args) {
	std::vector<std::string> argv = { "git", "-c", "user.email=t@t", "-c", "user.name=t", "-c", "commit.gpgsign=false" };
	argv.insert(argv.end(), args.begin(), args.end());
	std::string out = ed::Process::run(argv, dir).out;
	while (!out.empty() && (out.back() == '\n' || out.back() == '\r')) out.pop_back();
	return out;
}

void commit_line(const ed::fs::path& dir, const std::string& file, const std::string& line) {
	std::string text;
	ed::files::read(dir / file, text);
	ed::files::write(dir / file, text + line + "\n");
	git_in(dir, { "add", "-A" });
	git_in(dir, { "commit", "-q", "-m", line });
}

void test_review(const ed::fs::path& dir) {
	using namespace ed::session;
	// tab titles of a ticket's worktree
	CHECK(folder_title("/w/worktrees/ISSUE-41111-integracao", { "/w/api" }) == "ISSUE-41111-integracao");
	CHECK(folder_title("/w/api/", { "/w/api" }).empty()); // the workspace root: the prompt names it
	CHECK(folder_title("C:/Users/g/worktrees/front/x", { "C:/Users/g/dev" }) == "x");
	CHECK(folder_title("/home/me/dev/git-crab", {}) == "git-crab");
	// test files
	CHECK(is_test_path("src/test/java/a/FooTest.java"));
	CHECK(is_test_path("app/FooTests.java") && is_test_path("app/FooIT.java"));
	CHECK(is_test_path("web/a.spec.ts") && is_test_path("web/a.test.tsx") && is_test_path("x/__tests__/b.js"));
	CHECK(is_test_path("pkg/a_test.go") && is_test_path("py/test_a.py") && is_test_path("tests/x.txt"));
	CHECK(!is_test_path("src/main/java/a/Foo.java") && !is_test_path("web/contest.ts") && !is_test_path("latest/a.ts"));
	// untracked entries that are no files of the repository
	CHECK(skip_untracked("worktrees/x/") && skip_untracked("web/node_modules/a/i.js") && skip_untracked("target/a.class"));
	CHECK(!skip_untracked("src/new.ts") && !skip_untracked("builder/a.ts"));
	// versions
	CHECK(version_less("origin/release/1.9.9", "origin/release/1.10.2"));
	CHECK(!version_less("origin/release/1.10.0", "origin/release/1.9.0"));
	CHECK(version_less("release/2", "release/2.1"));
	// <task-notification> in a user turn
	{
		const auto pieces = split_task_notifications(
			"before\n<task-notification>\n<task-id>b3s</task-id>\n<status>killed</status>\n<summary>Background command &quot;npm&quot; was stopped</summary>\n"
			"<output-file>/tmp/x/b3s.output</output-file>\n<usage><subagent_tokens>21400</subagent_tokens><tool_uses>12</tool_uses><duration_ms>125000</duration_ms></usage>\n"
			"</task-notification>\nafter");
		CHECK(pieces.size() == 3);
		if (pieces.size() == 3) {
			CHECK(!pieces[0].note && pieces[0].text == "before" && pieces[2].text == "after");
			CHECK(pieces[1].note && pieces[1].task.task_id == "b3s" && pieces[1].task.status == "killed");
			CHECK(pieces[1].task.summary == "Background command \"npm\" was stopped" && pieces[1].task.output_file == "/tmp/x/b3s.output");
			CHECK(pieces[1].task.tokens == 21400 && pieces[1].task.tool_uses == 12 && pieces[1].task.duration_ms == 125000);
			CHECK(describe_task(pieces[1].task) == "killed \xC2\xB7 2m 05s \xC2\xB7 21.4k tokens \xC2\xB7 12 tools");
		}
		const auto partial = split_task_notifications("<task-notification><task-id>t1</task-id><status>completed</status>");
		CHECK(partial.size() == 1 && partial[0].note && partial[0].task.task_id == "t1" && partial[0].task.tokens == -1);
		Conversation c;
		c.add_user("<task-notification><task-id>t2</task-id><status>completed</status></task-notification>");
		CHECK(c.size() == 1 && c.title().empty());
	}
	// the base of a branch: the newest merge-base with the base branches
	const ed::fs::path repo = dir / "review_repo";
	ed::fs::create_directories(repo);
	git_in(repo, { "init", "-q", "-b", "main" });
	commit_line(repo, "a.txt", "c1");
	const std::string c1 = git_in(repo, { "rev-parse", "HEAD" });
	git_in(repo, { "update-ref", "refs/remotes/origin/release/1.9.0", c1 });
	commit_line(repo, "a.txt", "c2");
	const std::string c2 = git_in(repo, { "rev-parse", "HEAD" });
	git_in(repo, { "update-ref", "refs/remotes/origin/develop", c2 });
	// release/1.10.0 branches from c1 (not in the feature's history)
	git_in(repo, { "checkout", "-q", "-b", "rel", c1 });
	commit_line(repo, "r.txt", "r1");
	git_in(repo, { "update-ref", "refs/remotes/origin/release/1.10.0", git_in(repo, { "rev-parse", "HEAD" }) });
	// the feature: 3 commits on develop
	git_in(repo, { "checkout", "-q", "-b", "fix/ISSUE-48434", c2 });
	commit_line(repo, "b.txt", "f1");
	commit_line(repo, "b.txt", "f2");
	commit_line(repo, "b.txt", "f3");
	const ReviewBase base = choose_review_base(repo, { "origin/master", "origin/develop", "origin/release/*" });
	CHECK(base.commit == c2);
	CHECK(base.label.starts_with("origin/develop @ "));
	const ReviewBase release = choose_review_base(repo, { "origin/release/*" });
	CHECK(release.label.starts_with("origin/release/1.10.0"));
	CHECK(git_in(repo, { "diff", "--numstat", base.commit }) == "3\t0\tb.txt");
	CHECK(choose_review_base(repo, { "origin/nope" }).commit.empty());
	// on the base branch itself, everything pushed: no base (the session's start is used instead)
	git_in(repo, { "checkout", "-q", "-b", "dev-local", c2 });
	CHECK(choose_review_base(repo, { "origin/develop", "origin/release/*" }).commit.empty());
	git_in(repo, { "checkout", "-q", "fix/ISSUE-48434" });
	// untracked: a nested worktree and dependencies are not files of the repository
	git_in(repo, { "worktree", "add", "-q", "worktrees/x", "-b", "wt" });
	ed::fs::create_directories(repo / "worktrees" / "x" / "node_modules");
	ed::files::write(repo / "worktrees" / "x" / "n.txt", "n\n");
	ed::fs::create_directories(repo / "node_modules" / "p");
	ed::files::write(repo / "node_modules" / "p" / "i.js", "x\n");
	ed::files::write(repo / "new.txt", "n\n");
	const std::string others = ed::Process::run({ "git", "ls-files", "--others", "--exclude-standard", "--full-name", "-z", "--", "." }, repo).out;
	std::vector<ReviewFile> list = parse_raw_numstat("", others);
	std::erase_if(list, [](const ReviewFile& f) { return f.status == '?' && skip_untracked(f.path); });
	CHECK(list.size() == 1 && !list.empty() && list[0].path == "new.txt");
}


void test_places(const ed::fs::path& dir) {
	using namespace ed::session;
	namespace fs = ed::fs;
	// labels: the branch first, cut in the middle; the repository, the kind and the base under it
	const std::string long_branch = "fix/ISSUE-48434-make-the-very-long-branch-name-fit-integration";
	const std::string cut = middle_ellipsis(long_branch, 32);
	CHECK(cut.starts_with("fix/ISSUE-48434") && cut.ends_with("integration") && cut.find("\xE2\x80\xA6") != std::string::npos);
	CHECK(middle_ellipsis("fix/a", 24) == "fix/a");
	CHECK(middle_ellipsis("\xC3\xA1\xC3\xA9\xC3\xAD\xC3\xB3\xC3\xBA\xC3\xA7", 4) == "\xC3\xA1\xC3\xA9\xE2\x80\xA6\xC3\xA7"); // UTF-8 safe
	PlaceLabel wt = place_label("fix/ISSUE-48434", "1a2b3c4d", "api", true, "origin/develop @ 7dd0f51");
	CHECK(wt.title == "fix/ISSUE-48434" && wt.detail == "api \xC2\xB7 worktree \xC2\xB7 vs origin/develop" && !wt.main_checkout);
	PlaceLabel main = place_label("develop", "", "api", false, "");
	CHECK(main.title == "develop" && main.detail == "api \xC2\xB7 main checkout" && main.main_checkout);
	CHECK(place_label("HEAD", "1a2b3c4d9", "api", true, "").title == "1a2b3c4"); // detached: its sha
	// never places: the home folder (dotfiles repository) and the roots of drives
	CHECK(never_a_place("/home/me", "/home/me") && never_a_place("/home/me/", "/home/me"));
	CHECK(never_a_place("/", "/home/me") && never_a_place("C:/", "C:/Users/g") && never_a_place("C:", "C:/Users/g"));
	CHECK(!never_a_place("/home/me/dev/api", "/home/me") && !never_a_place("C:/Users/g/worktrees/x", "C:/Users/g"));
	// a dotfiles home repository holding a "worktrees" folder (no .git) of worktrees, and two repositories
	auto git = [](const fs::path& at, std::vector<std::string> args) {
		args.insert(args.begin(), "git");
		std::string out = ed::Process::run(args, at).out;
		while (!out.empty() && (out.back() == '\n' || out.back() == '\r')) out.pop_back();
		return out;
	};
	auto commit = [&](const fs::path& repo, const std::string& file, const std::string& text) {
		ed::files::write(repo / file, text);
		git(repo, { "add", "-A" });
		git(repo, { "-c", "user.email=t@t", "-c", "user.name=t", "commit", "-q", "-m", file });
	};
	const fs::path home = dir / "home";
	fs::create_directories(home / "dev" / "api");
	fs::create_directories(home / "dev" / "web");
	git(home, { "init", "-q" });
	commit(home, ".bashrc", "x\n");
	for (const char* name : { "api", "web" }) {
		const fs::path r = home / "dev" / name;
		git(r, { "init", "-q" });
		commit(r, "a.txt", "1\n");
	}
	fs::create_directories(home / "worktrees");
	git(home / "dev" / "api", { "worktree", "add", "-q", (home / "worktrees" / "api-fix").string(), "-b", "fix/ISSUE-48434" });
	commit(home / "worktrees" / "api-fix", "b.txt", "1\n2\n");
	ed::files::write(home / "worktrees" / "api-fix" / "new.txt", "n\n");
	ed::files::write(home / "dev" / "web" / "a.txt", "1\n2\n3\n");
	CHECK(has_own_git(home / "worktrees" / "api-fix") && has_own_git(home / "dev" / "api") && !has_own_git(home / "worktrees"));
	// places resolve like the Changes pane: never the home repository; a folder only lying under a
	// repository does not make it a place
	auto top = [&](const fs::path& d) {
		const std::string t = git(d, { "rev-parse", "--show-toplevel" });
		const fs::path root = t.empty() ? fs::path() : fs::path(t);
		return root.empty() || never_a_place(root, home) ? fs::path() : root;
	};
	auto counts = [&](const fs::path& root, const fs::path& d) {
		if (ed::files::same_path(root, d)) return true;
		const std::string rel = ed::files::relative_to(d, root);
		return ed::Process::run({ "git", "rev-parse", "--verify", "-q", "HEAD:" + rel }, root).exit_code == 0;
	};
	std::vector<TouchedPath> touched = {
		{ home / "worktrees", true },                         // cd ~/worktrees
		{ home / "worktrees" / "api-fix" / "b.txt", false },  // edits in the worktree
		{ home / "dev" / "web" / "a.txt", false },            // and in another repository
	};
	const auto groups = group_by_root(touched, top, counts);
	CHECK(groups.size() == 2);
	bool worktree_place = false, web_place = false, home_place = false;
	for (const TouchedGroup& g : groups) {
		worktree_place = worktree_place || ed::files::same_path(g.root, fs::weakly_canonical(home / "worktrees" / "api-fix"));
		web_place = web_place || ed::files::same_path(g.root, fs::weakly_canonical(home / "dev" / "web"));
		home_place = home_place || ed::files::same_path(g.root, fs::weakly_canonical(home));
	}
	CHECK(worktree_place && web_place && !home_place);
	// a parent repository never counts the files of a nested repository / worktree as its own,
	// even listed one by one (git did not recognize it)
	std::vector<ReviewFile> listed;
	for (const char* p : { "worktrees/api-fix/new.txt", "worktrees/api-fix/b.txt", "dev/web/a.txt", "notes.txt" }) {
		ReviewFile f;
		f.path = p;
		f.status = '?';
		listed.push_back(f);
	}
	drop_nested_repos(home, listed);
	CHECK(listed.size() == 1 && !listed.empty() && listed[0].path == "notes.txt");
	// the real diffs: the worktree's branch (+2 b.txt, +1 new.txt untracked) and web (+2)
	CHECK(git(home / "worktrees" / "api-fix", { "diff", "--numstat", "HEAD~1" }) == "2\t0\tb.txt");
	CHECK(git(home / "dev" / "web", { "diff", "--numstat" }) == "2\t0\ta.txt");
}

void test_panels(const ed::fs::path& dir) {
	using namespace ed::panels;
	// a valid panel, every field
	const char* full = R"({"version":1,"title":"Pipeline","generated_at":"2026-11-23T14:02:11Z",
		"items":[
			{"id":"b","label":"done one","state":"done"},
			{"id":"a","label":"main","subtitle":"sub","detail":"status","state":"attention","message":"decide",
			 "actions":[{"id":"decidir-eu","label":"Decidir eu"},{"id":"noid"}],
			 "files":[{"label":"X.java","path":"C:/abs/X.java","line":212,"line_end":230},{"path":"/abs/y.ts"}],
			 "scope_paths":["C:/abs/pasta"],"link":{"label":"MR 412","url":"https://x"},"updated_at":"t","future_field":{"x":1}},
			{"id":"c","label":"broken","state":"error"},
			{"id":"r","label":"run","state":"running"}],
		"footer":{"label":"feito hoje: 2","entries":[{"label":"13:40 x","path":"C:/abs/e.md"}]}})";
	PanelState p = parse_panel(full);
	CHECK(p.status == PanelState::Status::Ok);
	CHECK(p.version == 1 && p.title == "Pipeline" && p.warning.empty());
	CHECK(p.items.size() == 4);
	CHECK(p.items[0].id == "a" && p.items[1].id == "c" && p.items[2].id == "r" && p.items[3].id == "b"); // attention, error, running, done
	CHECK(p.attention() == 1);
	CHECK(p.items[0].actions.size() == 2 && p.items[0].actions[1].label == "noid");
	CHECK(p.items[0].files.size() == 2 && p.items[0].files[0].line == 212 && p.items[0].files[0].line_end == 230 && p.items[0].files[1].label == "y.ts");
	CHECK(p.items[0].scope_paths.size() == 1 && p.items[0].link_url == "https://x" && p.items[0].message == "decide");
	CHECK(p.footer_label == "feito hoje: 2" && p.footer.size() == 1);
	// invalid
	CHECK(parse_panel("{not json").status == PanelState::Status::Invalid);
	CHECK(parse_panel("[1,2]").status == PanelState::Status::Invalid);
	CHECK(parse_panel(R"({"items":[]})").status == PanelState::Status::Invalid); // no version
	// unknown fields, items without required fields, a newer version
	PanelState newer = parse_panel(R"({"version":2,"new_thing":true,"items":[{"id":"x","label":"ok","state":"idle"},{"id":"y","state":"idle"},{"id":"z","label":"z","state":"weird"}]})");
	CHECK(newer.status == PanelState::Status::Ok && newer.items.size() == 1 && !newer.warning.empty());
	// a missing file
	CHECK(load_panel((dir / "no-such-panel.json").string()).status == PanelState::Status::Missing);
	CHECK(load_panel("").status == PanelState::Status::Missing);
	// the action's argv and the exit contract
	const std::vector<std::string> argv = action_argv({ "node", "C:/x/acao.js" }, "decidir-eu", "item 1");
	CHECK(argv.size() == 4 && argv[2] == "decidir-eu" && argv[3] == "item 1");
	CHECK(classify_action(true, 0, "a\nlast line\n", "").kind == ActionOutcome::Kind::Done);
	CHECK(classify_action(true, 0, "a\nlast line\n", "").text == "last line");
	CHECK(classify_action(true, 3, "talk about X\n", "").kind == ActionOutcome::Kind::Conversation);
	CHECK(classify_action(true, 1, "", "boom\n").kind == ActionOutcome::Kind::Failed && classify_action(true, 1, "", "boom\n").text == "boom");
	CHECK(classify_action(false, -1, "", "").kind == ActionOutcome::Kind::Failed);
	// the executor with a fake script: echoes its arguments, exits 0, 1, 3
#ifdef _WIN32
	const ed::fs::path script = dir / "fake_action.cmd";
	ed::files::write(script, "@echo off\r\necho args %1 %2\r\necho oops 1>&2\r\nexit /b %FAKE_EXIT%\r\n");
	auto run = [&](int code) {
		_putenv_s("FAKE_EXIT", std::to_string(code).c_str());
		return ed::Process::run(action_argv({ "cmd", "/c", script.string() }, "act", "item"), dir);
	};
#else
	const ed::fs::path script = dir / "fake_action.sh";
	ed::files::write(script, "#!/bin/sh\necho \"args $1 $2\"\necho oops >&2\nexit $FAKE_EXIT\n");
	auto run = [&](int code) {
		setenv("FAKE_EXIT", std::to_string(code).c_str(), 1);
		return ed::Process::run(action_argv({ "sh", script.string() }, "act", "item"), dir);
	};
#endif
	for (int code : { 0, 1, 3 }) {
		const ed::ProcessResult r = run(code);
		const ActionOutcome o = classify_action(r.started, r.exit_code, r.out, r.err);
		CHECK(r.started && r.exit_code == code);
		CHECK(r.out.find("args act item") != std::string::npos);
		if (code == 0) CHECK(o.kind == ActionOutcome::Kind::Done && o.text.find("args act item") == 0);
		if (code == 1) CHECK(o.kind == ActionOutcome::Kind::Failed && o.text.find("oops") != std::string::npos);
		if (code == 3) CHECK(o.kind == ActionOutcome::Kind::Conversation && o.text.find("args act item") == 0);
	}
	// the Claude integration's event log: one item per session, the last event wins
	const char* log = "{\"session\":\"s1\",\"cwd\":\"/w/a\",\"event\":\"Notification\",\"time\":\"t1\",\"message\":\"needs you\"}\n"
					  "{\"session\":\"s2\",\"cwd\":\"/w/b\",\"event\":\"Stop\",\"time\":\"t2\",\"message\":\"\"}\n"
					  "garbage line\n"
					  "{\"session\":\"s1\",\"cwd\":\"/w/a\",\"event\":\"Stop\",\"time\":\"t3\",\"message\":\"\"}\n"
					  "{\"session\":\"s3\",\"cwd\":\"/w/c\",\"event\":\"Notification\",\"time\":\"t4\",\"message\":\"permission\"}\n";
	const PanelState c = claude_events_panel(log);
	CHECK(c.items.size() == 3 && c.attention() == 1);
	CHECK(c.items[0].id == "s3" && c.items[0].state == ItemState::Attention && c.items[0].message == "permission");
	CHECK(c.items[1].state == ItemState::Done && c.items[1].id == "s1"); // its Stop came after its Notification
	CHECK(c.items[0].scope_paths.size() == 1 && c.items[0].scope_paths[0] == "/w/c" && c.items[0].label == "c");
	CHECK(!c.items[0].actions.empty() && c.items[0].actions[0].id == "focus");
}

// one rule for every PLACE, Windows-style paths too; and the label's base is never cut
void test_place_rule(const ed::fs::path& dir) {
	using namespace ed::session;
	CHECK(same_folder("C:\\Users\\g\\worktrees\\", "c:/Users/g/worktrees"));
	CHECK(same_folder("C:/Users/G", "c:\\users\\g") && !same_folder("C:/Users/g", "C:/Users/g/worktrees"));
	PlaceFacts ok;
	ok.has_git_entry = ok.work_tree = ok.has_commits = true;
	ok.toplevel = "C:/Users/g/worktrees/api/ISSUE-1";
	CHECK(place_rule("C:\\Users\\g\\worktrees\\api\\ISSUE-1", "C:\\Users\\g", ok));
	// the "worktrees" folder inside a dotfiles home: git's top is the home -> no place
	PlaceFacts above = ok;
	above.toplevel = "C:/Users/g";
	CHECK(!place_rule("C:/Users/g/worktrees", "C:\\Users\\g", above));
	CHECK(!place_rule("C:/Users/g", "C:\\Users\\g\\", above)); // the home itself
	PlaceFacts no_git = ok;
	no_git.has_git_entry = false;
	no_git.toplevel = "C:/Users/g/worktrees";
	CHECK(!place_rule("C:/Users/g/worktrees", "C:/Users/g", no_git)); // no .git of its own
	PlaceFacts container = ok;
	container.toplevel = "C:/Users/g/worktrees";
	container.has_commits = false;
	container.has_nested = true;
	CHECK(!place_rule("C:/Users/g/worktrees", "C:/Users/g", container)); // `git init` in a folder of checkouts
	container.has_nested = false;
	CHECK(place_rule("C:/Users/g/worktrees", "C:/Users/g", container)); // a fresh repository is a place
	PlaceFacts bare = ok;
	bare.work_tree = false;
	CHECK(!place_rule("C:/Users/g/worktrees/api/ISSUE-1", "C:/Users/g", bare));
	PlaceFacts drive = ok;
	drive.toplevel = "C:/";
	CHECK(!place_rule("C:\\", "C:/Users/g", drive));
	// real repositories: a home that is a repository with a "worktrees" folder in it (no .git) holding
	// a worktree; the folder is no place, the worktree is
	const ed::fs::path home = dir / "place_home";
	std::error_code error;
	ed::fs::remove_all(home, error);
	ed::fs::create_directories(home / "worktrees", error);
	auto git = [](const ed::fs::path& in, std::vector<std::string> args) {
		args.insert(args.begin(), "git");
		return ed::Process::run(args, in);
	};
	git(home, { "init", "-q" });
	git(home, { "-c", "user.email=t@t", "-c", "user.name=t", "commit", "-q", "--allow-empty", "-m", "home" });
	const ed::fs::path app = home / "app";
	ed::fs::create_directories(app, error);
	ed::files::write(app / "a.txt", "a\n");
	git(app, { "init", "-q" });
	git(app, { "add", "." });
	git(app, { "-c", "user.email=t@t", "-c", "user.name=t", "commit", "-q", "-m", "init" });
	git(app, { "worktree", "add", "-q", "-b", "fix/x", ed::files::generic(home / "worktrees" / "fix-x") });
	CHECK(place_of_dir(home / "worktrees", home).empty());
	CHECK(!place_of_dir(home / "worktrees" / "fix-x", home).empty());
	CHECK(!place_of_dir(app, home).empty());
	CHECK(place_of_dir(home, home).empty());
	ed::fs::remove_all(home, error);

	// the base first: the repository's name shrinks, then "worktree" turns into a glyph
	auto measure = [](std::string_view t) {
		float n = 0;
		for (unsigned char c : t) n += (c & 0xC0) != 0x80; // one unit per character
		return n;
	};
	const std::string repo = "acme-billing-backend";
	const std::string full = fit_place_detail(repo, true, "origin/develop @ 1a2b3c4", 200, measure);
	CHECK(full == repo + " \xC2\xB7 worktree \xC2\xB7 vs origin/develop");
	const std::string tight = fit_place_detail(repo, true, "origin/develop", 40, measure);
	CHECK(tight.ends_with("vs origin/develop") && tight.find("worktree") != std::string::npos); // the name shrank first
	CHECK(tight.starts_with("\xE2\x80\xA6")); // its end stays ("…-backend", "…ackend")
	const std::string tighter = fit_place_detail(repo, true, "origin/develop", 24, measure);
	CHECK(tighter.ends_with("vs origin/develop") && tighter.find("worktree") == std::string::npos); // then the glyph
	CHECK(fit_place_detail(repo, true, "origin/develop", 5, measure) == "vs origin/develop"); // never cut
	CHECK(fit_place_detail("api", false, "", 100, measure) == "api \xC2\xB7 main checkout");
}

// a place lookup for the tests: "repo*" folders are places, "sub" belongs to its parent's
ed::fs::path fake_place(const ed::fs::path& dir, const ed::fs::path&) {
	const std::string name = dir.filename().string();
	if (name.rfind("repo", 0) == 0) return dir;
	if (name == "sub" && dir.parent_path().filename().string().rfind("repo", 0) == 0) return dir.parent_path();
	return {};
}

void test_session_workspace(const ed::fs::path& dir) {
	using namespace ed::session;
	// the start screen: arguments open project mode, none the session picker
	CHECK(start_mode({}) == StartMode::Picker);
	CHECK(start_mode({ "--verbose" }) == StartMode::Picker);
	CHECK(start_mode({ "/home/x/dev/app" }) == StartMode::Project);
	CHECK(start_mode({ "-v", "C:/work/main.c" }) == StartMode::Project);

	// places: the session's own first, then the touched ones, no duplicates, no removed, no non-git
	const ed::fs::path home = dir / "home";
	const ed::fs::path dev = home / "dev";
	std::error_code error;
	ed::fs::create_directories(dev / "repoA" / "sub", error);
	ed::fs::create_directories(dev / "plain", error);
	auto places = session_places_with(&fake_place, dev / "repoA" / "sub", { dev / "repoB", dev / "notrepo", dev / "repoA", dev / "repoC" },
		{ dev / "repoC" }, home);
	CHECK(places.size() == 2);
	CHECK(places.size() == 2 && places[0] == dev / "repoA" && places[1] == dev / "repoB");
	// a removed place stays out even when the session runs in it... unless nothing else is left
	places = session_places_with(&fake_place, dev / "repoA", { dev / "repoB" }, { dev / "repoB" }, home);
	CHECK(places.size() == 1 && places[0] == dev / "repoA");
	// a session in a folder that is no repository and touched none: that folder, so the explorer shows something
	places = session_places_with(&fake_place, dev / "plain", {}, {}, home);
	CHECK(places.size() == 1 && places[0] == dev / "plain");
	// ...but never the home folder nor a drive's root
	CHECK(session_places_with(&fake_place, home, {}, {}, home).empty());
	CHECK(session_places_with(&fake_place, dev / "plain" / "missing", {}, {}, home).empty());
	// a session above its repositories (~/dev): only what it touched
	places = session_places_with(&fake_place, dev, { dev / "repoB" / "sub", dev / "repoA" }, {}, home);
	CHECK(places.size() == 2 && places[0] == dev / "repoB" && places[1] == dev / "repoA");

	// removed places persist
	const ed::fs::path removed_file = dir / "sw" / "k.removed";
	CHECK(save_removed_to(removed_file, { "C:/Users/x/worktrees/a", "/home/x/dev/b" }));
	const auto removed = load_removed_from(removed_file);
	CHECK(removed.size() == 2 && removed[0] == ed::fs::path("C:/Users/x/worktrees/a") && removed[1] == ed::fs::path("/home/x/dev/b"));
	CHECK(load_removed_from(dir / "sw" / "none.removed").empty());

	// a session's workspace file: named by its key (made safe), recognized, and back to the key
	const ed::fs::path f = session_workspace_file("h-1111-aaaa");
	CHECK(f.filename() == "h-1111-aaaa.ced-workspace");
	CHECK(is_session_workspace(f));
	CHECK(session_key_of(f) == "h-1111-aaaa");
	CHECK(session_workspace_file("a/b:c").filename() == "a_b_c.ced-workspace");
	CHECK(!is_session_workspace(dir / "mono.ced-workspace"));
	CHECK(session_key_of(dir / "mono.ced-workspace").empty());
}

void test_toml_edit() {
	using namespace ed::toml_edit;
	const std::string base =
		"# my settings\n"
		"theme = \"ObsidianGlass\"\n"
		"\n"
		"[editor]\n"
		"tab_size = 4   # spaces\n"
		"use_spaces = false\n"
		"unknown_key = 1\n"
		"\n"
		"[[panels]]\n"
		"id = \"a\"\n"
		"title = \"A\"\n"
		"\n"
		"[font]\n"
		"size = 14\n";
	// replace in place, the comment stays, nothing else moves
	std::string t = set(base, "editor", "tab_size", "2");
	CHECK(t.find("tab_size = 2  # spaces\n") != std::string::npos);
	CHECK(t.find("unknown_key = 1") != std::string::npos);
	CHECK(t.find("# my settings") == 0);
	// top-level key
	t = set(t, "", "theme", quote("RavenDark"));
	CHECK(t.find("theme = \"RavenDark\"") != std::string::npos);
	// missing key: appended to its section, before the next table
	t = set(t, "editor", "format_on_save", boolean(true));
	const size_t fos = t.find("format_on_save = true");
	CHECK(fos != std::string::npos && fos < t.find("[[panels]]"));
	// keys of a [[panels]] block are not the [editor] ones
	t = set(t, "font", "size", number(15.5));
	CHECK(t.find("size = 15.5") != std::string::npos);
	// missing section: appended
	t = set(t, "review", "base_branches", string_array({ "origin/main", "origin/develop" }));
	CHECK(t.find("[review]\nbase_branches = [\"origin/main\", \"origin/develop\"]") != std::string::npos);
	// a value with '#' inside quotes is not a comment
	std::string q = set("[x]\nk = \"a#b\"  # note\n", "x", "k", quote("c"));
	CHECK(q == "[x]\nk = \"c\"  # note\n");
	// table arrays replaced where they were
	t = set_table_array(t, "panels", { "id = \"b\"\ntitle = \"B\"" });
	CHECK(t.find("id = \"a\"") == std::string::npos);
	CHECK(t.find("[[panels]]\nid = \"b\"\ntitle = \"B\"\n") != std::string::npos);
	CHECK(t.find("[[panels]]") < t.find("[font]"));
	t = set_table_array(t, "panels", {});
	CHECK(t.find("[[panels]]") == std::string::npos);
	CHECK(t.find("\n\n\n\n") == std::string::npos);
	// keys
	const auto k = keys(base);
	CHECK(k.count("theme") == 1 && k.count("editor.tab_size") == 1 && k.count("font.size") == 1);
	CHECK(k.count("panels.id") == 0 && k.count("id") == 0);
	// empty file
	CHECK(set("", "editor", "tab_size", "2") == "\n[editor]\ntab_size = 2\n");
	CHECK(set("", "", "theme", quote("X")) == "theme = \"X\"\n");
}

// AI CHANGES: baselines from a transcript's tool results
std::string ai_use(const std::string& id, const std::string& name, const std::string& path) {
	ed::Json input = ed::Json::object({ { "file_path", path } });
	ed::Json item = ed::Json::object({ { "type", "tool_use" }, { "id", id }, { "name", name }, { "input", std::move(input) } });
	ed::Json content = ed::Json::array();
	content.push(std::move(item));
	return ed::Json::object({ { "type", "assistant" }, { "message", ed::Json::object({ { "content", std::move(content) } }) } }).dump();
}
std::string ai_result(const std::string& id, const std::string& time, ed::Json result, bool error = false) {
	ed::Json item = ed::Json::object({ { "type", "tool_result" }, { "tool_use_id", id }, { "is_error", error } });
	ed::Json content = ed::Json::array();
	content.push(std::move(item));
	return ed::Json::object({ { "type", "user" }, { "timestamp", time }, { "message", ed::Json::object({ { "content", std::move(content) } }) },
						 { "toolUseResult", std::move(result) } })
		.dump();
}
ed::Json ai_patch(int old_start, int old_lines, int new_start, int new_lines, std::initializer_list<const char*> lines) {
	ed::Json l = ed::Json::array();
	for (const char* x : lines) l.push(x);
	ed::Json hunk = ed::Json::object({ { "oldStart", old_start }, { "oldLines", old_lines }, { "newStart", new_start }, { "newLines", new_lines },
		{ "lines", std::move(l) } });
	ed::Json patch = ed::Json::array();
	patch.push(std::move(hunk));
	return patch;
}

// Windows sessions: paths written every way, CRLF files, worktrees made by the user's orchestrator
void test_windows_worktrees(const ed::fs::path& dir) {
	using namespace ed::session;
	using ed::files::windows_path;
	CHECK(windows_path("/c/Users/g/worktrees/x") == "C:/Users/g/worktrees/x");
	CHECK(windows_path("/mnt/d/src") == "D:/src");
	CHECK(windows_path("/cygdrive/c/a") == "C:/a");
	CHECK(windows_path("\\\\?\\C:\\Users\\g\\x.java") == "C:/Users/g/x.java");
	CHECK(windows_path("c:\\Users\\g") == "C:/Users/g");
	CHECK(windows_path("/c") == "C:/");
	CHECK(windows_path("/usr/bin") == "/usr/bin");   // not a drive
	CHECK(windows_path("/cache/x") == "/cache/x");   // a word, not a drive letter
	// commands: worktrees made, folders gone to (Git Bash and PowerShell)
	auto has = [](const std::vector<std::string>& v, const std::string& x) { return std::find(v.begin(), v.end(), x) != v.end(); };
	const auto d1 = bash_dirs("git -C /c/Users/g/dev/api worktree add -b fix/ISSUE-1 /c/Users/g/worktrees/api/ISSUE-1-backend origin/develop");
	CHECK(has(d1, "/c/Users/g/worktrees/api/ISSUE-1-backend"));
	const auto d2 = bash_dirs("Set-Location -Path 'C:\\Users\\g\\worktrees\\api\\x'; git commit -am fix");
	CHECK(has(d2, "C:\\Users\\g\\worktrees\\api\\x"));
	CHECK(bash_dirs("Set-Location C:\\Users\\g\\dev\\other; mvn test").empty()); // a build is no git work there
	const auto d3 = bash_dirs("git worktree add ../wt/y && cd ../wt/y");
	CHECK(has(d3, "../wt/y"));
	// what a command printed: git-wt's path, git worktree add's line
	const auto p1 = printed_paths("Created worktree 'fix/ISSUE-1' at C:/Users/g/worktrees/api/ISSUE-1-backend.\nswitched");
	CHECK(has(p1, "C:/Users/g/worktrees/api/ISSUE-1-backend"));
	const auto p2 = printed_paths("Preparing worktree (new branch 'x') at '/c/Users/g/worktrees/api/x'");
	CHECK(has(p2, "/c/Users/g/worktrees/api/x"));
	// CRLF files, hunks without '\r', no originalFile: undone from the file on disk
	AiChangeLog log;
	log.apply_line(ai_use("w1", "Edit", "C:/w/A.java"));
	log.apply_line(ai_result("w1", "2026-01-01T00:00:01Z", ed::Json::object({ { "filePath", "C:/w/A.java" }, { "originalFile", nullptr },
		{ "structuredPatch", ai_patch(2, 1, 2, 2, { " class A {", "+  int x;", " }" }) } })));
	const AiBaseline crlf = ai_baseline(log.files()[0], std::string("class A {\r\n  int x;\r\n}\r\n"));
	CHECK(crlf.known);
	CHECK(crlf.known && crlf.text.find("int x") == std::string::npos);
	// a Bash result naming a worktree: kept as a candidate
	{
		// the command's text rides in the Bash call's input
		ed::Json input = ed::Json::object({ { "command", "git-wt switch --create fix/z" } });
		ed::Json item = ed::Json::object({ { "type", "tool_use" }, { "id", "w2" }, { "name", "Bash" }, { "input", std::move(input) } });
		ed::Json content = ed::Json::array();
		content.push(std::move(item));
		log.apply_line(ed::Json::object({ { "type", "assistant" }, { "message", ed::Json::object({ { "content", std::move(content) } }) } }).dump());
	}
	log.apply_line(ai_result("w2", "2026-01-01T00:00:02Z", ed::Json::object({ { "stdout", "Created worktree at /c/Users/g/worktrees/api/z" } })));
	CHECK(has(log.printed_paths(), "/c/Users/g/worktrees/api/z"));
	// a listing names worktrees it never worked in: not kept
	{
		ed::Json input = ed::Json::object({ { "command", "git worktree list" } });
		ed::Json item = ed::Json::object({ { "type", "tool_use" }, { "id", "w3" }, { "name", "Bash" }, { "input", std::move(input) } });
		ed::Json content = ed::Json::array();
		content.push(std::move(item));
		log.apply_line(ed::Json::object({ { "type", "assistant" }, { "message", ed::Json::object({ { "content", std::move(content) } }) } }).dump());
	}
	log.apply_line(ai_result("w3", "2026-01-01T00:00:03Z", ed::Json::object({ { "stdout", "/c/Users/g/worktrees/api/other  abc [x] worktree" } })));
	CHECK(!has(log.printed_paths(), "/c/Users/g/worktrees/api/other"));
	// saved places: the user's stay; the editor's come back only by work; an older session keeps none
	using ed::session::kept_saved_places;
	const std::vector<ed::fs::path> saved = { "/d/api", "/d/custom_editor", "/w/wt" };
	const auto kept = kept_saved_places(saved, std::vector<ed::fs::path>{ "/d/custom_editor", "/w/wt" });
	CHECK(kept.size() == 1 && kept[0] == ed::fs::path("/d/api"));
	CHECK(kept_saved_places(saved, std::nullopt).empty());
	// a linked worktree (its .git is a file) is a place of its own
	const ed::fs::path repo = dir / "wt_repo", wt = dir / "wt_trees" / "ISSUE-2-backend";
	ed::fs::create_directories(repo);
	git_in(repo, { "init", "-q" });
	commit_line(repo, "a.txt", "one");
	git_in(repo, { "worktree", "add", "-q", "-b", "fix/ISSUE-2", wt.string() });
	CHECK(ed::fs::is_regular_file(wt / ".git"));
	const ed::fs::path placed = place_of_dir(wt, dir / "nohome");
	CHECK(!placed.empty() && ed::fs::equivalent(placed, wt)); // (a temp folder may be a symlink: /var -> /private/var)
}

void test_ai_changes() {
	using namespace ed::session;
	const std::string a = "/w/a.txt", b = "/w/b.txt", c = "/w/c.txt", d = "/w/d.txt";
	AiChangeLog log;
	// a: two edits, the first records the file before it: the baseline is that, not the second's
	log.apply_line(ai_use("t1", "Edit", a));
	log.apply_line(ai_result("t1", "2026-01-01T00:00:01Z", ed::Json::object({ { "filePath", a }, { "originalFile", "one\ntwo\nthree\n" },
		{ "structuredPatch", ai_patch(2, 1, 2, 1, { " one", "-two", "+TWO", " three" }) } })));
	log.apply_line(ai_use("t2", "Edit", a));
	log.apply_line(ai_result("t2", "2026-01-01T00:00:02Z", ed::Json::object({ { "filePath", a }, { "originalFile", "one\nTWO\nthree\n" },
		{ "structuredPatch", ai_patch(3, 1, 3, 1, { " TWO", "-three", "+3" }) } })));
	// b: created by Write
	log.apply_line(ai_use("t3", "Write", b));
	log.apply_line(ai_result("t3", "2026-01-01T00:00:03Z", ed::Json::object({ { "type", "create" }, { "filePath", b }, { "content", "new\nfile\n" },
		{ "structuredPatch", ed::Json::array() } })));
	// c: no originalFile (newer Claude Code): undone from the file on disk
	log.apply_line(ai_use("t4", "Edit", c));
	log.apply_line(ai_result("t4", "2026-01-01T00:00:04Z", ed::Json::object({ { "filePath", c }, { "originalFile", nullptr },
		{ "structuredPatch", ai_patch(1, 2, 1, 3, { " x", "+inserted", " y" }) } })));
	// d: a MultiEdit (originalFileContents) and a failed edit (ignored)
	log.apply_line(ai_use("t5", "MultiEdit", d));
	log.apply_line(ai_result("t5", "2026-01-01T00:00:05Z", ed::Json::object({ { "filePath", d }, { "originalFileContents", "k\nl\n" },
		{ "structuredPatch", ai_patch(1, 2, 1, 2, { "-k", "+K", " l" }) } })));
	log.apply_line(ai_use("t6", "Edit", "/w/failed.txt"));
	log.apply_line(ai_result("t6", "2026-01-01T00:00:06Z", ed::Json::object({ { "filePath", "/w/failed.txt" } }), true));
	log.apply_line(ai_use("t7", "Bash", ""));
	CHECK(log.ran_commands());
	CHECK(log.files().size() == 4);
#ifdef _WIN32
	// "/w/a.txt" is MSYS's spelling of W:\a.txt there: the log keeps the Windows path
	CHECK(log.files()[0].path == ed::files::generic(ed::fs::path(ed::files::windows_path(a))) && log.files()[0].steps.size() == 2);
#else
	CHECK(log.files()[0].path == a && log.files()[0].steps.size() == 2);
#endif
	const AiBaseline ba = ai_baseline(log.files()[0], std::string("one\nTWO\n3\n"));
	CHECK(ba.known && !ba.absent && ba.text == "one\ntwo\nthree\n");
	const AiBaseline bb = ai_baseline(log.files()[1], std::string("new\nfile\n"));
	CHECK(bb.known && bb.absent);
	CHECK(log.files()[1].added == 2);
	const AiBaseline bc = ai_baseline(log.files()[2], std::string("x\ninserted\ny\nz\n"));
	CHECK(bc.known && bc.text == "x\ny\nz\n");
	// the file moved under the hunk (edited outside the session): found nearby
	const AiBaseline moved = ai_baseline(log.files()[2], std::string("top\nx\ninserted\ny\n"));
	CHECK(moved.known && moved.text == "top\nx\ny\n");
	// the hunk is gone from the file: no baseline
	CHECK(!ai_baseline(log.files()[2], std::string("x\ny\n")).known);
	CHECK(!ai_baseline(log.files()[2], std::nullopt).known);
	const AiBaseline bd = ai_baseline(log.files()[3], std::string("K\nl\n"));
	CHECK(bd.known && bd.text == "k\nl\n");
	CHECK(ai_steps_diff(log.files()[2], "c.txt").find("+inserted") != std::string::npos);

	// an earlier step that comes later (a subagent's transcript is read after the main one):
	// the earliest content-before wins, the steps before it are undone from it
	AiChangeLog late;
	late.apply_line(ai_use("u2", "Edit", a));
	late.apply_line(ai_result("u2", "2026-01-01T00:00:09Z", ed::Json::object({ { "filePath", a }, { "originalFile", "B\n" },
		{ "structuredPatch", ai_patch(1, 1, 1, 1, { "-B", "+C" }) } })));
	late.apply_line(ai_use("u1", "Edit", a));
	late.apply_line(ai_result("u1", "2026-01-01T00:00:01Z", ed::Json::object({ { "filePath", a }, { "originalFile", nullptr },
		{ "structuredPatch", ai_patch(1, 1, 1, 1, { "-A", "+B" }) } })));
	CHECK(ai_baseline(late.files()[0], std::string("C\n")).text == "A\n");
	// the stream's results (no timestamp, "tool_use_result")
	AiChangeLog stream;
	stream.apply_line(ai_use("s1", "Edit", a));
	stream.apply_line(R"({"type":"user","message":{"content":[{"type":"tool_result","tool_use_id":"s1"}]},"tool_use_result":{"filePath":"/w/a.txt","originalFile":"q\n","structuredPatch":[]}})");
	CHECK(stream.files().size() == 1 && ai_baseline(stream.files()[0], std::string("r\n")).text == "q\n");
}

double g_fake_now = 1000.0;
double fake_now() { return g_fake_now; }

void test_image_previews() {
	using namespace ed::session;
	// sizes: shape kept, never larger, a 4:3 box when unknown, very long pictures cut
	const Extent e = fit_extent(2880, 1800, 900.0f, 600.0f);
	CHECK(std::fabs(e.width - 900.0f) < 0.5f && std::fabs(e.height - 562.5f) < 0.5f);
	const Extent small = fit_extent(100, 50, 900.0f, 600.0f);
	CHECK(small.width == 100.0f && small.height == 50.0f);
	CHECK(fit_extent(0, 10, 100.0f, 100.0f).width == 0.0f);
	CHECK(thumbnail_width(0, 0, 72.0f) == 96.0f);
	CHECK(thumbnail_width(1600, 900, 72.0f) == 128.0f);
	CHECK(thumbnail_width(10000, 100, 72.0f) == 216.0f); // 3:1 at most
	CHECK(thumbnail_width(100, 10000, 72.0f) == 29.0f);  // 0.4 at least
	// base64 both ways
	const std::string bytes("\x89PNG\r\n\x1a\n\x00\xff", 10);
	CHECK(base64_decode(base64(bytes)) == bytes);
	CHECK(base64_decode("aGVs\nbG8=") == std::string("hello"));
	CHECK(!base64_decode("@@@").has_value());
	// a transcript's message with an image: one user block with its picture, text kept
	Conversation c;
	c.apply_line(R"({"type":"user","message":{"role":"user","content":[{"type":"image","source":{"type":"base64","media_type":"image/png","data":"aGVsbG8="}},{"type":"text","text":"what is this?\n[image: shot.png]"}]}})");
	CHECK(c.size() == 1 && c.blocks()[0].kind == Block::Kind::User);
	CHECK(c.blocks()[0].text == "what is this?" && c.blocks()[0].images.size() == 1);
	CHECK(c.blocks()[0].images[0]->base64 && c.blocks()[0].images[0]->media_type == "image/png");
	CHECK(c.title() == "what is this?");
	// images alone: a message of their own
	Conversation d;
	d.apply_line(R"({"type":"user","message":{"role":"user","content":[{"type":"image","source":{"type":"base64","media_type":"image/jpeg","data":"AAAA"}},{"type":"image","source":{"type":"base64","media_type":"image/png","data":"AAAA"}}]}})");
	CHECK(d.size() == 1 && d.blocks()[0].images.size() == 2 && d.blocks()[0].text.empty());
	CHECK(without_image_lines("a\n[image: x.png]\nb") == "a\nb");
}

void test_tool_labels() {
	using namespace ed::session;
	auto J = [](const char* text) { return *ed::Json::parse(text); };
	// a description wins
	CHECK(tool_label("Bash", J(R"({"command":"cd /w; grep -n x a.cpp","description":"Locate summary line builders"})"), "/w") == "Locate summary line builders");
	// cd dropped, flags dropped, paths below the session shown relative
	CHECK(command_label("cd /w/proj; grep -n \"back as before\" /w/proj/src/a.cpp", "/w/proj") == "grep \"back as before\" src/a.cpp");
	CHECK(command_label("cd /w && sed -n 1420,1440p src/session/agent_view.cpp") == "sed 1420,1440p src/session/agent_view.cpp");
	// a here-document to an interpreter
	CHECK(command_label("cd /w; python3 - <<'EOF'\np='x'\nprint(p)\nEOF") == "python3 script");
	CHECK(command_label("python3 -c 'print(1)'") == "python3 inline script");
	// git's options with values, a pipe: the first command
	CHECK(command_label("cd /w; git -c user.name=x -c user.email=y commit -q -m \"msg\"") == "git commit");
	CHECK(command_label("git log --oneline -3 | head -1") == "git log");
	CHECK(command_label("cmake --build build -j8 2>&1 | grep error") == "cmake --build build");
	CHECK(command_label("FOO=1 timeout 30 go test ./...") == "go test ./...");
	// Windows: cd /d, Set-Location, a program with its extension, a shell's command string
	CHECK(command_label("cd /d C:\\work\\api && mvnw.cmd -q compile") == "mvnw -q compile" || command_label("cd /d C:\\work\\api && mvnw.cmd -q compile") == "mvnw compile");
	CHECK(command_label("Set-Location C:\\w; Get-ChildItem -Recurse src") == "Get-ChildItem src");
	CHECK(command_label("bash -c \"cd /w && make test\"") == "make test");
	// the other tools
	CHECK(tool_label("Read", J(R"({"file_path":"/w/src/agent_view.cpp","offset":1420,"limit":21})")) == "Read agent_view.cpp:1420\xE2\x80\x93" "1440");
	CHECK(tool_label("Read", J(R"({"file_path":"/w/a.cpp"})")) == "Read a.cpp");
	CHECK(tool_label("Edit", J(R"({"file_path":"/w/a.cpp","old_string":"x","new_string":"a\nb\nc"})")) == "Edit a.cpp (+3 \xE2\x88\x92" "1)");
	CHECK(tool_label("Grep", J(R"({"pattern":"foo","path":"/w/src"})"), "/w") == "Search \"foo\" in src");
	CHECK(tool_label("WebFetch", J(R"({"url":"https://example.com/a/b"})")) == "Fetch example.com");
	CHECK(tool_label("Agent", J(R"({"description":"Review M4","subagent_type":"code-reviewer"})")) == "Agent: Review M4 (code-reviewer)");
	CHECK(tool_label("mcp__odin__mark_for_review", J(R"({})")) == "mark for review");
}

void test_tool_groups() {
	using namespace ed::session;
	auto tool = [](const char* id, Block::State st, const char* name = "Bash") {
		Block b;
		b.kind = Block::Kind::Tool;
		b.tool_id = id;
		b.tool_name = name;
		b.label = id;
		b.state = st;
		return b;
	};
	Block text;
	text.kind = Block::Kind::Text;
	Block think;
	think.kind = Block::Kind::Thinking;
	using S = Block::State;
	// three steps (thinking between) then text, then one step alone
	std::vector<Block> blocks = { tool("a", S::Done), think, tool("b", S::Done), tool("c", S::Done), text, tool("d", S::Done) };
	auto g = group_tools(blocks);
	CHECK(g.size() == 1 && g[0].first == 0 && g[0].end == 4 && g[0].steps == 3 && !g[0].failed && !g[0].running && g[0].shown == 0);
	// a failure is named first; the last running: the group runs and names it
	blocks = { tool("a", S::Done), tool("b", S::Failed), tool("c", S::Running) };
	g = group_tools(blocks);
	CHECK(g.size() == 1 && g[0].failed && g[0].running && g[0].shown == 2);
	blocks = { tool("a", S::Done), tool("b", S::Failed) };
	g = group_tools(blocks);
	CHECK(g.size() == 1 && g[0].failed && g[0].shown == 1);
	// the plan, an agent, a background command split groups and stay alone
	Block bg = tool("bg", S::Running);
	bg.input_json = R"({"command":"sleep 9","run_in_background":true})";
	blocks = { tool("a", S::Done), tool("p", S::Done, "TodoWrite"), tool("b", S::Done), bg, tool("c", S::Done), tool("e", S::Done, "Agent") };
	CHECK(group_tools(blocks).empty());
	// thinking at the end is not part of it
	blocks = { tool("a", S::Done), tool("b", S::Done), think };
	g = group_tools(blocks);
	CHECK(g.size() == 1 && g[0].end == 2);
}

void test_place_scope() {
	using ed::WorkspaceRoots;
	using ed::place_scope_key;
	using ed::place_in_scope;
	// several roots: a root's shown name; a folder inside one; a worktree outside them (absolute)
	const WorkspaceRoots roots({ ed::fs::path("/w/pagamentos/api"), ed::fs::path("/w/pagamentos/billing") });
	CHECK(place_scope_key(roots, {}).empty());
	const std::string api = place_scope_key(roots, "/w/pagamentos/api");
	CHECK(api == "api");
	CHECK(place_scope_key(roots, "/w/pagamentos/api/src") == "api/src");
	CHECK(place_scope_key(roots, "/home/u/worktrees/billing-fix") == "/home/u/worktrees/billing-fix");
	// one root: itself is everything
	const WorkspaceRoots one({ ed::fs::path("/w/svc") });
	CHECK(place_scope_key(one, "/w/svc").empty());
	CHECK(place_scope_key(one, "/w/svc/mod") == "mod");
	// entries in scope: the folder itself and below it, never a sibling with the same prefix
	CHECK(place_in_scope("", "anything/at/all"));
	CHECK(place_in_scope("api", "api") && place_in_scope("api", "api/main.go"));
	CHECK(!place_in_scope("api", "api-gateway/main.go") && !place_in_scope("api", "billing/x"));
	CHECK(place_in_scope("/home/u/worktrees/billing-fix", "/home/u/worktrees/billing-fix/pom.xml"));
	CHECK(!place_in_scope("/home/u/worktrees/billing-fix", "/home/u/worktrees/billing-fix2/pom.xml"));
	// Windows paths, '/' separated as the index keeps them
	CHECK(place_in_scope("C:/Users/g/worktrees/api-fix", "C:/Users/g/worktrees/api-fix/src/A.java"));
	CHECK(!place_in_scope("C:/Users/g/worktrees/api-fix", "C:/Users/g/worktrees/api-fixes/src/A.java"));
}

void test_file_look() {
	using ed::file_look;
	auto icon = [](std::string_view name, bool dir = false, bool open = false) { return std::string(file_look(name, dir, open).icon); };
	CHECK(icon("main.go") == "play_circle" && icon("Main.java") == "play_circle" && icon("main.odin") == "play_circle");
	CHECK(icon("editor.toml") == "gear" && icon("application.yml") == "gear" && icon(".env.local") == "gear" && icon("pom.xml") == "gear");
	CHECK(icon("build.bat") == "terminal" && icon("run.ps1") == "terminal" && icon("Makefile") == "terminal");
	CHECK(icon("README.md") == "doc" && icon("notes.txt") == "doc");
	CHECK(icon("forward_lit.frag") == "grid" && icon("sdf_text_frag.glsl") == "grid");
	CHECK(icon("handler_test.go") == "flask" && icon("UserServiceTest.java") == "flask" && icon("a.spec.ts") == "flask");
	CHECK(icon("shot.PNG") == "image" && icon("render.odin") == "code" && icon("Service.java") == "code" && icon("blob") == "file");
	CHECK(icon("deps", true) == "package" && icon("vendor", true) == "package" && icon("src", true) == "folder" && icon("src", true, true) == "folder_open");
	CHECK(file_look("build.bat", false, false).tint != 0);
}

void test_workflow() {
	using namespace ed::team;
	const ed::fs::path root = temp_dir() / "wf";
	const ed::fs::path home = root / "home", claude = home / ".claude", proj = root / "proj";
	std::error_code ec;
	for (const auto& d : { claude / "agents", claude / "skills" / "dev-ia-plan", claude / "scripts", proj / ".claude" / "agents" })
		ed::fs::create_directories(d, ec);
	auto put = [](const ed::fs::path& f, std::string_view text) { ed::files::write(f, std::string(text)); };
	// an Pipeline-like setup: the main session orchestrates, agents end with STATUS lines
	put(claude / "CLAUDE.md",
		"# Pipeline\nVoce e o orquestrador: planeja, delega e coordena subagents. Nao escreve codigo.\n"
		"O orquestrador commita (1 commit por milestone).\n@regras.md\n"
		"Cada agent termina com ## STATUS: READY | BLOCKED | ERROR.\nplan-reviewer: APPROVED | CHANGES_REQUESTED\n");
	put(claude / "regras.md", "Regra importada: nunca push --force.\n");
	put(claude / "agents" / "planner.md", "---\nname: planner\ndescription: produz o plano\nmodel: opus\n---\nx\n");
	put(proj / ".claude" / "agents" / "backend.md", "---\nname: backend\ndescription: executa uma milestone\n---\nx\n");
	put(claude / "settings.json", R"({"hooks":{"SubagentStop":[{"matcher":"^planner$","hooks":[{"type":"command","command":"node hooks/validar-plano.js"}]}]}})");
	put(claude / "scripts" / "checar-merge.js", "x");
	const SetupText setup = collect_setup(claude, { proj }, home);
	CHECK(setup.text.find("Voce e o orquestrador") != std::string::npos);
	CHECK(setup.text.find("Regra importada") != std::string::npos); // the @-import, one level
	CHECK(setup.text.find("- planner (model opus): produz o plano") != std::string::npos);
	CHECK(setup.text.find("- backend: executa uma milestone") != std::string::npos);
	CHECK(setup.text.find("dev-ia-plan") != std::string::npos);
	CHECK(setup.text.find("SubagentStop [^planner$]: node hooks/validar-plano.js") != std::string::npos);
	CHECK(setup.text.find("checar-merge.js") != std::string::npos);
	CHECK(setup.hash.size() == 16 && collect_setup(claude, { proj }, home).hash == setup.hash);
	CHECK(collect_setup(claude, { proj }, home, 200).text.size() < 400); // bounded
	// the heuristic: an orchestrator, and its status words
	const WorkflowProfile h = heuristic_profile(setup.text);
	CHECK(h.has_orchestrator && h.orchestrator == "claude-md" && h.source == "heuristic");
	auto has = [](const std::vector<std::string>& v, std::string_view w) { return std::find(v.begin(), v.end(), w) != v.end(); };
	CHECK(has(h.vocab.ok, "READY") && has(h.vocab.ok, "APPROVED") && has(h.vocab.warn, "BLOCKED") && has(h.vocab.warn, "CHANGES_REQUESTED"));
	CHECK(has(h.vocab.error, "ERROR") && !has(h.vocab.ok, "OK"));
	CHECK(!heuristic_profile("# My notes\nUse tabs.\n").has_orchestrator);
	// the review's answer: in the `claude -p --output-format json` envelope, in a fence, with prose, partial
	const std::string answer = R"({"has_orchestrator":true,"orchestrator":"claude-md","summary":"Pipeline","git":{"who_commits":"o orquestrador","rules":["sem force"]},)"
		R"("stages":[{"name":"plan","agents":["planner","plan-reviewer"],"loop_with":"plan-reviewer","max_rounds":5},{"agents":["x"]}],)"
		R"("status_vocab":{"ok":["READY"],"warn":["BLOCKED"],"error":["ERROR"]},"agents":[{"name":"planner","role":"plano","model":"opus"},{"role":"no name"}]})";
	const ed::Json envelope = ed::Json::object({ { "type", "result" }, { "result", answer } });
	const auto p1 = parse_profile(envelope.dump());
	CHECK(p1 && p1->has_orchestrator && p1->git.who_commits == "o orquestrador" && p1->git.rules.size() == 1);
	CHECK(p1 && p1->stages.size() == 1 && p1->stages[0].max_rounds == 5 && p1->stages[0].loop_with == "plan-reviewer");
	CHECK(p1 && p1->agents.size() == 1 && p1->agents[0].model == "opus");
	const auto p2 = parse_profile("Here it is:\n```json\n{\"summary\": \"a {brace} inside\", \"has_orchestrator\": false}\n```\nDone.");
	CHECK(p2 && !p2->has_orchestrator && p2->summary == "a {brace} inside" && p2->orchestrator == "none");
	CHECK(!parse_profile("no json here") && !parse_profile(R"({"unrelated": 1})"));
	// round trip, with the editor's own fields
	WorkflowProfile edited = *p1;
	edited.source = "edited";
	edited.approved = true;
	edited.hash = "abc";
	const auto back = parse_profile(profile_json(edited));
	CHECK(back && back->approved && back->source == "edited" && back->hash == "abc" && back->stages.size() == 1);
	// the mode and Maestro's prompt
	CHECK(adaptive_mode("auto", &h) && !adaptive_mode("auto", nullptr) && adaptive_mode("claude-md", nullptr) && !adaptive_mode("maestro", &h));
	const Teammate maestro = builtin_team().front();
	const std::string thin = adaptive_maestro_prompt(maestro, "## Your team\n- `planner`: produz o plano\n");
	CHECK(thin.find("CLAUDE.md defines your workflow") != std::string::npos && thin.find("`planner`") != std::string::npos);
	CHECK(thin.find("Never use the engine's built-in agents") == std::string::npos); // no ban on the built-in agents
	CHECK(thin.find("does not load") == std::string::npos);                          // Claude Code loads its CLAUDE.md itself
	// Kiro's setup followed by a Codex session: named as it is, read first
	WorkflowOn kiro_codex;
	kiro_codex.source = setup_source("kiro", "Kiro");
	kiro_codex.config_engine = "kiro";
	kiro_codex.session_engine = "codex";
	kiro_codex.session_name = "Codex";
	const std::string on_codex = adaptive_maestro_prompt(maestro, "## Your team\n", kiro_codex);
	CHECK(on_codex.find("The user's Kiro steering defines your workflow") != std::string::npos && on_codex.find("CLAUDE.md") == std::string::npos);
	CHECK(on_codex.find("main Codex session") != std::string::npos && on_codex.find("Codex does not load the user's Kiro steering") != std::string::npos);
	CHECK(on_codex.find("Claude Code") == std::string::npos);
	// the setup's source as the texts name it; the review and the heuristic name it too
	CHECK(setup_source("claude") == "CLAUDE.md" && setup_source("kiro", "Kiro") == "Kiro steering" && setup_source("x", "Mine") == "Mine instructions");
	// the instructions files the engine reads (its profile's): "AGENTS.md", "GEMINI.md or AGENTS.md"
	CHECK(setup_source("codex", "Codex", { "AGENTS.md" }) == "AGENTS.md" && setup_source("agy", "Antigravity", { "GEMINI.md", "AGENTS.md" }) == "GEMINI.md or AGENTS.md");
	{
		// any engine's setup from its parts (engine::Setup::setup_text): instructions with their imports, agents, skills, servers
		ed::fs::create_directories(home / ".codex", ec);
		put(home / ".codex" / "AGENTS.md", "# Codex rules\nAlways test.\n@more.md\n");
		put(home / ".codex" / "more.md", "Imported rule.\n");
		SetupParts parts;
		parts.instructions = { { "The user's global AGENTS.md", home / ".codex" / "AGENTS.md" }, { "Project AGENTS.md", proj / "AGENTS.md" } };
		parts.agents = { { "writer", "Writes\ndocs" } };
		parts.skills = { "lint" };
		parts.mcp_servers = { "railway" };
		const SetupText codex_setup = collect_parts(parts, home);
		CHECK(codex_setup.text.find("## The user's global AGENTS.md") != std::string::npos && codex_setup.text.find("Imported rule.") != std::string::npos);
		CHECK(codex_setup.text.find("- writer: Writes docs") != std::string::npos && codex_setup.text.find("lint") != std::string::npos);
		CHECK(codex_setup.text.find("railway") != std::string::npos && codex_setup.text.find("Project AGENTS.md") == std::string::npos); // a missing file: nothing
		CHECK(codex_setup.hash.size() == 16 && codex_setup.hash != setup.hash);
	}
	CHECK(review_instructions().find("Claude Code setup (their CLAUDE.md files") != std::string::npos);
	const std::string kiro_review = review_instructions("Kiro", "Kiro steering");
	CHECK(kiro_review.find("Kiro setup (their Kiro steering files") != std::string::npos && kiro_review.find("the language the Kiro steering is written in") != std::string::npos);
	CHECK(kiro_review.find("CLAUDE.md") == std::string::npos && kiro_review.find("\"orchestrator\": \"claude-md\" or \"none\"") != std::string::npos);
	CHECK(h.summary.find("Your CLAUDE.md runs its own orchestrator") == 0);
	CHECK(heuristic_profile(setup.text, "Kiro steering").summary.find("Your Kiro steering runs its own orchestrator") == 0);
	CHECK(thin.find("never run git commit") == std::string::npos);            // no git hand-off rule
	CHECK(thin.find("ask_user") == std::string::npos);
	CHECK(maestro.instructions.find("never run git commit") != std::string::npos); // the full Maestro keeps them
	// the status a report ends with
	const StatusVocab v = h.vocab;
	auto st = [&](std::string_view r) { return status_of(r, v); };
	CHECK(st("work done\n\n## STATUS: READY\n").kind == StatusKind::Ok && st("## STATUS: READY").word == "READY");
	CHECK(st("STATUS: **BLOCKED** — needs a decision").kind == StatusKind::Warn);
	CHECK(st("findings...\nCHANGES_REQUESTED\n").kind == StatusKind::Warn);
	CHECK(st("# BLOCKED\nwhat is missing").kind == StatusKind::Warn);
	CHECK(st("veredito:\n**CONCORDA**").kind == StatusKind::Ok);
	CHECK(st("REPROVADO\ncenario 2 falhou").kind == StatusKind::Error);
	CHECK(st("STATUS: ERROR").kind == StatusKind::Error);
	CHECK(st("All good, nothing to report.").kind == StatusKind::None);
	CHECK(st("the READY state of the queue").kind == StatusKind::None); // a word inside a sentence is no status
}

void test_claude_config() {
	using namespace ed::team;
	const ed::fs::path root = temp_dir() / "cc";
	const ed::fs::path claude = root / "home" / ".claude", proj = root / "proj", plug = root / "plugins" / "kit";
	std::error_code ec;
	for (const auto& d : { claude / "agents", claude / "skills" / "deploy", claude / "plugins", proj / ".claude" / "agents", plug / "agents",
			 plug / "skills" / "lint", root / "plugins" / "off" / "agents", root / "plugins" / "custom" / "agents" })
		ed::fs::create_directories(d, ec);
	auto put = [](const ed::fs::path& f, std::string_view text) { ed::files::write(f, std::string(text)); };
	// the user's agents: a plain one, a YAML block description, a malformed one, one without a description
	put(claude / "agents" / "sql-tuner.md", "---\nname: sql-tuner\ndescription: Tunes slow SQL queries\ntools: Read, Bash\n---\nBody\n");
	put(claude / "agents" / "docs.md", "---\nname: docs-writer\ndescription: |\n  Writes docs.\n  Keeps them short.\nmodel: haiku\n---\nx\n");
	put(claude / "agents" / "broken.md", "no frontmatter here");
	put(claude / "agents" / "nodesc.md", "---\nname: nodesc\n---\n");
	// the project overrides the user's agent of the same name
	put(proj / ".claude" / "agents" / "sql.md", "---\nname: sql-tuner\ndescription: Project SQL tuner\n---\n");
	// plugins: enabled, disabled, and the editor's own (left out)
	put(plug / "agents" / "builder.md", "---\nname: builder\ndescription: Builds things\n---\n");
	put(plug / "skills" / "lint" / "SKILL.md", "---\nname: lint\ndescription: Lints code\n---\n");
	put(plug / ".mcp.json", R"({"mcpServers":{"kitsrv":{"command":"x"}}})");
	put(root / "plugins" / "off" / "agents" / "a.md", "---\nname: hidden\ndescription: Off\n---\n");
	put(root / "plugins" / "custom" / "agents" / "revi.md", "---\nname: revi\ndescription: Ours\n---\n");
	put(claude / "plugins" / "installed_plugins.json",
		std::format(R"({{"version":2,"plugins":{{"kit@m":[{{"installPath":"{}"}}],"off@m":[{{"installPath":"{}"}}],"custom-editor-events@c":[{{"installPath":"{}"}}],"odin@odin":[{{"installPath":"{}"}}]}}}})",
			plug.generic_string(), (root / "plugins" / "off").generic_string(), (root / "plugins" / "custom").generic_string(),
			(root / "plugins" / "custom").generic_string()));
	put(claude / "settings.json", R"({"enabledPlugins":{"kit@m":true,"off@m":false}})");
	put(claude / "skills" / "deploy" / "SKILL.md", "---\nname: deploy\ndescription: Deploys to prod\n---\n");
	put(root / "home" / ".claude.json", std::format(R"({{"mcpServers":{{"railway":{{}}}},"projects":{{"{}":{{"mcpServers":{{"db":{{}}}}}}}}}})", proj.generic_string()));
	const ClaudeSetup setup = discover(claude, root / "home" / ".claude.json", { proj });
	auto agent = [&](std::string_view id) -> const Teammate* {
		for (const auto& t : setup.agents)
			if (t.id == id) return &t;
		return nullptr;
	};
	CHECK(setup.agents.size() == 3);
	CHECK(agent("sql-tuner") && agent("sql-tuner")->scope == Scope::Project && agent("sql-tuner")->description == "Project SQL tuner");
	CHECK(agent("docs-writer") && agent("docs-writer")->description == "Writes docs.\nKeeps them short." && agent("docs-writer")->model == "haiku");
	CHECK(agent("kit:builder") && agent("kit:builder")->scope == Scope::Plugin && agent("kit:builder")->plugin == "kit");
	CHECK(!agent("off:hidden") && !agent("custom-editor-events:revi") && !agent("odin:revi") && !agent("nodesc"));
	CHECK(setup.skills.size() == 2);
	CHECK(std::find(setup.mcp_servers.begin(), setup.mcp_servers.end(), "railway") != setup.mcp_servers.end());
	CHECK(std::find(setup.mcp_servers.begin(), setup.mcp_servers.end(), "db") != setup.mcp_servers.end());
	CHECK(std::find(setup.mcp_servers.begin(), setup.mcp_servers.end(), "kitsrv (kit)") != setup.mcp_servers.end());
	// faces: the same name, the same face; a taken one is not given again
	const Look a = assign_look("sql-tuner", {}), b = assign_look("sql-tuner", {});
	CHECK(a.mascot == b.mascot && a.color == b.color && mascot(a.mascot) != nullptr);
	const Look c = assign_look("sql-tuner", { a });
	CHECK(!(c.mascot == a.mascot && c.color == a.color));
	// Maestro's roster: every enabled agent with what it is for, the skills, the MCP servers; bounded
	std::vector<Teammate> roster = builtin_team();
	for (const auto& t : setup.agents) roster.push_back(t);
	roster[2].enabled = false; // fixo off
	const std::string section = maestro_section(roster, setup.skills, setup.mcp_servers);
	CHECK(section.find("`sql-tuner`") != std::string::npos && section.find("Project SQL tuner") != std::string::npos);
	CHECK(section.find("`kit:builder`") != std::string::npos && section.find("`revi`") != std::string::npos);
	CHECK(section.find("`fixo`") == std::string::npos && section.find("`maestro`") == std::string::npos);
	CHECK(section.find("deploy: Deploys to prod") != std::string::npos && section.find("railway") != std::string::npos);
	CHECK(section.find("CLAUDE.md") != std::string::npos);
	CHECK(maestro_section(roster, {}, {}, "odin:").find("`odin:revi`") != std::string::npos);
	CHECK(section.find("Delegate with the Agent tool") != std::string::npos && section.find("### The user's own agents (~/.claude/agents)") != std::string::npos);
	CHECK(section.find("Same engine as you (Claude Code)") != std::string::npos);
	// a Codex session reading Kiro's team: no Agent tool, no CLAUDE.md, Kiro's folders, bots without an engine on Codex
	{
		std::vector<Teammate> mixed = roster;
		Teammate on_claude;
		on_claude.id = on_claude.name = "impl";
		on_claude.description = "Implements";
		on_claude.engine = "claude";
		on_claude.scope = Scope::User;
		mixed.push_back(on_claude);
		RosterFor codex;
		codex.session_engine = "codex";
		codex.session_name = "Codex";
		codex.config_engine = "kiro";
		codex.config_name = "Kiro";
		codex.config_folder = ".kiro";
		const std::vector<EngineSkills> engines = { { "codex", "Codex", { { "lint", "Lints", "user" } } } };
		const std::string on_codex = maestro_section(mixed, setup.skills, setup.mcp_servers, {}, engines, codex);
		CHECK(on_codex.find("Agent tool") == std::string::npos && on_codex.find("CLAUDE.md") == std::string::npos);
		CHECK(on_codex.find("Delegate with the editor's `delegate` MCP tool") != std::string::npos);
		CHECK(on_codex.find("### The user's own agents (~/.kiro/agents)") != std::string::npos && on_codex.find("### This project's agents (.kiro/agents)") != std::string::npos);
		CHECK(on_codex.find(".claude/agents") == std::string::npos && on_codex.find("Same engine as you (Claude Code)") == std::string::npos);
		CHECK(on_codex.find("runs on yours (Codex)") != std::string::npos);
		CHECK(on_codex.find("### Codex: you and bots on Codex\n- lint: Lints") != std::string::npos && on_codex.find("(Skill tool)") == std::string::npos);
		CHECK(on_codex.find("Bots on other engines: `impl` (claude).") != std::string::npos); // Claude Code is another engine here
		CHECK(on_codex.find("`sql-tuner`") != std::string::npos);
	}
	// an Antigravity session reading its own team: its own agents by its subagent tool, the rest by `delegate`; its
	// folders as it names them; its instructions files said to be in effect
	{
		RosterFor agy;
		agy.session_engine = agy.config_engine = "agy";
		agy.session_name = agy.config_name = "Antigravity";
		agy.config_folder = ".odin";
		agy.user_agents = "~/.gemini/config/agents";
		agy.project_agents = ".agents/agents";
		agy.native_subagents = true;
		agy.instructions = "GEMINI.md or AGENTS.md";
		const std::string on_agy = maestro_section(roster, setup.skills, setup.mcp_servers, {}, {}, agy);
		CHECK(on_agy.find("are Antigravity's own: hand work to them with your own subagent tool") != std::string::npos);
		CHECK(on_agy.find("Any other bot: the editor's `delegate` MCP tool") != std::string::npos && on_agy.find("Agent tool") == std::string::npos);
		CHECK(on_agy.find("### The user's own agents (~/.gemini/config/agents)") != std::string::npos && on_agy.find(".claude") == std::string::npos);
		CHECK(on_agy.find("One of Antigravity's own agents: prefer your own subagent tool") != std::string::npos);
		CHECK(on_agy.find("The user's GEMINI.md or AGENTS.md files are Antigravity's own instructions") != std::string::npos && on_agy.find("CLAUDE.md") == std::string::npos);
		// Codex has no subagents of its own: `delegate` only
		agy.native_subagents = false;
		CHECK(maestro_section(roster, {}, {}, {}, {}, agy).find("subagent tool") == std::string::npos);
	}
	std::vector<Teammate> many;
	for (int i = 0; i < 200; ++i) {
		Teammate t;
		t.id = std::format("a{}", i);
		t.name = t.id;
		t.description = std::string(1000, 'x');
		t.scope = Scope::User;
		many.push_back(t);
	}
	const std::string big = maestro_section(many, {}, {});
	CHECK(big.size() < 20000 && big.find("140 more") != std::string::npos);
	// --agents: the editor's own only; one the user's agent shadows is left out; Maestro carries the roster
	std::vector<Teammate> team = builtin_team();
	Teammate users_revi;
	users_revi.id = "revi";
	users_revi.description = "user's own reviewer";
	users_revi.scope = Scope::User;
	team.push_back(users_revi);
	team.push_back(*agent("kit:builder"));
	const auto json = ed::Json::parse(agents_json(team, {}, "## Your team\n- `kit:builder`"));
	CHECK(json && (*json)["maestro"]["prompt"].as_string().find("kit:builder") != std::string::npos);
	CHECK(json && !(*json)["revi"].is_object() && (*json)["fixo"].is_object() && !(*json)["kit:builder"].is_object());
	// plain Markdown for the user's own agent files (no editor keys)
	const std::string plain = to_markdown(*agent("docs-writer"), false);
	CHECK(plain.find("mascot:") == std::string::npos && plain.find("name: docs-writer") != std::string::npos);
	// attribution: a plugin's agent by its full name; the editor's plugin prefix still finds the editor's
	CHECK(match_agent(team, "kit:builder") && match_agent(team, "kit:builder")->scope == Scope::Plugin);
	CHECK(match_agent(team, "custom-editor-events:fixo") && match_agent(team, "custom-editor-events:fixo")->id == "fixo");
	CHECK(match_agent(team, "odin:fixo") && match_agent(team, "odin:fixo")->id == "fixo");
}

void test_teammates() {
	using namespace ed::team;
	const auto team = builtin_team();
	CHECK(team.size() == 7 && team[0].id == "maestro" && team[0].orchestrator);
	// Markdown round trip, with the editor's keys
	Teammate t = team[1];
	t.color = "#ff0000";
	t.tone = Tone::Serious;
	const auto back = parse_markdown(to_markdown(t));
	CHECK(back && back->id == "revi" && back->name == "Revi" && back->color == "#ff0000" && back->tone == Tone::Serious);
	CHECK(back && back->tools.size() == 4 && back->tools[0] == "Read" && back->description == t.description);
	CHECK(back && back->instructions == t.instructions + "\n" && back->mascot == "revi" && back->emoji == t.emoji);
	// a plain Claude Code agent file (CRLF, quoted description, no editor keys): a face is picked
	const auto plain = parse_markdown("---\r\nname: api-checker\r\ndescription: \"Checks the API\"\r\ntools: [Read, Grep]\r\n---\r\nBody\r\n");
	CHECK(plain && plain->id == "api-checker" && plain->description == "Checks the API" && plain->tools.size() == 2 && plain->instructions == "Body\n");
	CHECK(plain && mascot(plain->mascot) != nullptr && parse_hex(plain->color).has_value());
	CHECK(!parse_markdown("no frontmatter"));
	// skills: the frontmatter's list (inline, a YAML list, a comma line), written back in both formats
	const auto inline_skills = parse_markdown("---\nname: revisor\ndescription: Reviews\nskills: [lint, \"deploy\"]\n---\nBody\n");
	CHECK(inline_skills && (inline_skills->skills == std::vector<std::string>{ "lint", "deploy" }));
	const auto yaml_skills = parse_markdown("---\nname: revisor\ndescription: Reviews\nskills:\n  - lint\n  - deploy\ntools: Read\n---\nBody\n");
	CHECK(yaml_skills && (yaml_skills->skills == std::vector<std::string>{ "lint", "deploy" }) && yaml_skills->tools.size() == 1);
	Teammate sk = team[1];
	sk.skills = { "lint", "deploy" };
	CHECK(to_markdown(sk).find("skills: lint, deploy\n") != std::string::npos && to_markdown(sk, false).find("skills: lint, deploy\n") != std::string::npos);
	const auto sk_back = parse_markdown(to_markdown(sk, false));
	CHECK(sk_back && sk_back->skills == sk.skills);
	CHECK(to_markdown(team[1]).find("skills:") == std::string::npos);
	// checked against the engine's skills: a missing one is flagged, never an error; unknown skills: nothing checked
	const EngineSkills agy{ "agy", "Antigravity", { { "lint", "Lints the code", "global" }, { "fmt", "Formats", "global" } } };
	const EngineSkills claude{ "claude", "Claude Code", { { "kit:deploy", "Deploys", "kit" } } };
	CHECK(skills_of({ agy, claude }, "agy") && skills_of({ agy, claude }, "agy")->name == "Antigravity" && !skills_of({ agy }, "codex"));
	CHECK(has_skill(claude, "deploy") && has_skill(claude, "KIT:deploy") && !has_skill(agy, "deploy"));
	CHECK((missing_skills(sk, &agy) == std::vector<std::string>{ "deploy" }) && missing_skills(sk, &claude) == std::vector<std::string>{ "lint" });
	CHECK(missing_skills(sk, nullptr).empty() && declared_skills_text(sk, nullptr) == "lint, deploy");
	CHECK(declared_skills_text(sk, &agy) == "lint, deploy (not on Antigravity)");
	// the handoff: the declared ones first, the engine's others after, the missing one called out
	const std::string h = skills_handoff(sk, agy);
	CHECK(h.find("Skills available to you on Antigravity:\n- lint: Lints the code\n- fmt: Formats\n") != std::string::npos);
	CHECK(h.find("Not available to you on Antigravity: deploy.") != std::string::npos && h.find("another way") != std::string::npos);
	// Claude Code lists its own: only the declared ones there
	const std::string hc = skills_handoff(sk, claude, false);
	CHECK(hc.find("- kit:deploy: Deploys") != std::string::npos && hc.find("Not available to you on Claude Code: lint.") != std::string::npos);
	CHECK(skills_handoff(team[1], claude, false).empty() && !skills_handoff(team[1], agy).empty());
	// --agents JSON: project teammates left to Claude Code; the prompt carries tone, signature, notes
	std::vector<Teammate> mixed = { team[0], team[1] };
	mixed[1].scope = Scope::Project;
	const auto json = ed::Json::parse(agents_json(mixed, { { "/n/maestro.md", "likes short answers" }, {} }));
	CHECK(json && (*json)["maestro"].is_object() && !(*json)["revi"].is_object());
	CHECK(json && (*json)["maestro"]["prompt"].as_string().find("likes short answers") != std::string::npos);
	CHECK(json && (*json)["maestro"]["prompt"].as_string().find("remember") != std::string::npos);
	CHECK(tone_instruction(Tone::Serious).find("No emoji") != std::string::npos);
	// attribution
	CHECK(match_agent(team, "custom-editor-events:revi") == &team[1] && match_agent(team, "fixo") == &team[2] && !match_agent(team, "general-purpose"));
	const auto d = decisions_in("ok\n- Decision: keep develop's route because it covers both\nDecisão: usar o cache\n");
	CHECK(d.size() == 2 && d[0].starts_with("keep develop") && d[1] == "usar o cache");
	// lint: one responsibility, a vague description, every tool
	Teammate wide;
	wide.id = "x";
	wide.name = "X";
	wide.role = "reviews and fixes and deploys";
	wide.description = "does stuff";
	const auto issues = lint(wide);
	CHECK(issues.size() >= 3);
	CHECK(lint(team[1]).size() <= 1);
	// colors
	const auto red = parse_hex("#ff0000");
	CHECK(red && to_hex(*red) == "#ff0000" && to_hex(shade(*red, 0.2f)) != "#ff0000");
	const std::string svg = recolor_svg("<a fill=\"#F472B6\"/><b fill=\"#38bdf8\"/>", "no", "#2255ff");
	CHECK(svg.find("#2255ff") != std::string::npos && svg.find("#38bdf8") != std::string::npos && svg.find("F472B6") == std::string::npos);
	CHECK(make_id("N\xC3\xB3 Conflitos") == "n-conflitos" && make_id("Revi") == "revi");
	// desktop notifications: the teammate in the title, its mascot where the system takes a picture
	const auto argv = ed::session::notify_argv("Revi \xC2\xB7 api", "done", "/c/revi-f5b947.png");
	CHECK(!argv.empty());
#if defined(_WIN32)
	CHECK(argv.back().find("ToastImageAndText02") != std::string::npos && argv.back().find("file:///") != std::string::npos);
#elif defined(__APPLE__)
	CHECK(argv[0] == "osascript" && argv[2].find("Revi") != std::string::npos);
#else
	CHECK(std::find(argv.begin(), argv.end(), "-i") != argv.end());
#endif
}

void test_turns() {
	using namespace ed::session;
	using S = Block::State;
	auto make = [](Block::Kind kind, std::string name = {}, S st = Block::State::Done, std::string id = {}) {
		Block b;
		b.kind = kind;
		b.tool_name = std::move(name);
		b.tool_id = std::move(id);
		b.state = st;
		return b;
	};
	using K = Block::Kind;
	// user, thinking, 2 steps (one failed), a hand-off, text, a step, text, the result; then a second turn
	Block result = make(K::Result);
	result.text = "\xE2\x9C\x93 Done \xC2\xB7 2 turns \xC2\xB7 16.5 s \xC2\xB7 $0.41 \xC2\xB7 12.3k in / 845 out";
	std::vector<Block> blocks = { make(K::User), make(K::Thinking), make(K::Tool, "Bash", S::Done, "t1"), make(K::Tool, "Read", S::Failed, "t2"),
		make(K::Tool, "Agent", S::Done, "t3"), make(K::Text), make(K::Tool, "TodoWrite", S::Done, "t4"), make(K::Text), result, make(K::User),
		make(K::Tool, "Bash", S::Running, "t5") };
	const auto turns = turns_of(blocks);
	CHECK(turns.size() == 2);
	if (turns.size() == 2) {
		const TurnInfo& t = turns[0];
		CHECK(t.first == 1 && t.end == 9 && t.answer == 7 && t.result == 8);
		CHECK(t.steps == 2 && t.failed == 1 && t.thoughts == 1 && t.handoffs == 1 && t.finished());
		const std::string footer = turn_footer(t, blocks);
		CHECK(footer.find("2 steps") != std::string::npos && footer.find("1 failed") != std::string::npos);
		CHECK(footer.find("thought") != std::string::npos && footer.find("1 hand-off") != std::string::npos);
		CHECK(footer.find("16.5 s") != std::string::npos && footer.find("$0.41") != std::string::npos && footer.find("turns") == std::string::npos);
		CHECK(turns[1].first == 10 && turns[1].answer == TurnInfo::kNone && turns[1].running == 1 && !turns[1].finished());
	}
	// folded: thinking, tools, the result; a background task's card only once it ended
	CHECK(folded_step(make(K::Thinking)) && folded_step(make(K::Tool, "Bash")) && folded_step(result));
	CHECK(!folded_step(make(K::Text)) && !folded_step(make(K::Approval)) && !folded_step(make(K::Error)));
	CHECK(!folded_step(make(K::Tool, "Agent", S::Running, "task-x")) && folded_step(make(K::Tool, "Agent", S::Done, "task-x")));
	std::vector<Block> bg = { make(K::User), make(K::Tool, "Agent", S::Done, "task-a"), make(K::Tool, "Agent", S::Failed, "task-b"), make(K::Text) };
	const auto bt = turns_of(bg);
	CHECK(bt.size() == 1 && bt[0].background == 2 && bt[0].failed == 1 && turn_footer(bt[0], bg).find("2 background tasks") != std::string::npos);
}

void test_teammate_reports() {
	using namespace ed::session;
	auto reports = [](const Conversation& c) {
		std::vector<const Block*> out;
		for (const Block& b : c.blocks())
			if (b.kind == Block::Kind::Text && !b.agent.empty()) out.push_back(&b);
		return out;
	};
	// a foreground agent: its tool_result is its report, after the hand-off
	{
		Conversation c;
		c.apply_line(R"({"type":"assistant","message":{"id":"m1","content":[{"type":"tool_use","id":"g1","name":"Agent","input":{"description":"Commit the README","subagent_type":"gito","prompt":"..."}}]},"parent_tool_use_id":null})");
		c.apply_line(R"j({"type":"user","message":{"content":[{"type":"tool_result","tool_use_id":"g1","content":[{"type":"text","text":"Committed abc123 and pushed to main.\nagentId: a9 (use SendMessage to continue)"}]}]},"parent_tool_use_id":null})j");
		const auto r = reports(c);
		CHECK(r.size() == 1 && r[0]->agent == "gito" && r[0]->agent_task == "Commit the README");
		CHECK(r.size() == 1 && r[0]->text == "Committed abc123 and pushed to main.");
		CHECK(r.size() == 1 && r[0]->state == Block::State::Done);
	}
	// a background agent: "launched" is no report; the notification's <result> is, where it arrived
	{
		Conversation c;
		c.apply_line(R"({"type":"assistant","message":{"id":"m1","content":[{"type":"tool_use","id":"g2","name":"Agent","input":{"description":"Push it","subagent_type":"custom-editor-events:gito","run_in_background":true,"prompt":"..."}}]},"parent_tool_use_id":null})");
		c.apply_line(R"j({"type":"user","message":{"content":[{"type":"tool_result","tool_use_id":"g2","content":[{"type":"text","text":"Async agent launched successfully.\nagentId: b1"}]}]},"parent_tool_use_id":null})j");
		CHECK(reports(c).empty());
		c.apply_line(R"({"type":"result","subtype":"success","is_error":false,"result":"ok"})");
		c.apply_line(R"j({"type":"user","message":{"role":"user","content":"<task-notification>\n<task-id>b1</task-id>\n<tool-use-id>g2</tool-use-id>\n<status>completed</status>\n<summary>Agent \"Push it\" finished</summary>\n<result>🐸 Gito: pushed 06352f8 to main.</result>\n</task-notification>"}})j");
		c.apply_line(R"({"type":"assistant","message":{"id":"m2","content":[{"type":"text","text":"Gito pushed it."}]},"parent_tool_use_id":null})");
		const auto r = reports(c);
		CHECK(r.size() == 1 && r[0]->agent == "custom-editor-events:gito" && r[0]->text == "🐸 Gito: pushed 06352f8 to main.");
		// order: the report before Maestro's answer to it; the turn's answer is Maestro's text
		size_t report_at = 0, answer_at = 0;
		for (size_t i = 0; i < c.blocks().size(); ++i) {
			if (c.blocks()[i].kind != Block::Kind::Text) continue;
			if (c.blocks()[i].agent.empty()) answer_at = i;
			else report_at = i;
		}
		CHECK(report_at < answer_at);
		const auto turns = turns_of(c.blocks());
		CHECK(!turns.empty() && turns.back().answer == answer_at);
	}
	// the live stream's task_notification (its summary is the final text), failed in red
	{
		Conversation c;
		c.apply_line(R"({"type":"assistant","message":{"id":"m1","content":[{"type":"tool_use","id":"g3","name":"Agent","input":{"description":"Push","subagent_type":"gito","run_in_background":true,"prompt":"..."}}]},"parent_tool_use_id":null})");
		c.apply_line(R"({"type":"system","subtype":"task_notification","task_id":"b3","tool_use_id":"g3","status":"failed","summary":"Push rejected: fetch first."})");
		const auto r = reports(c);
		CHECK(r.size() == 1 && r[0]->state == Block::State::Failed && r[0]->text == "Push rejected: fetch first.");
	}
	CHECK(clean_agent_report("Done.\n<usage>tokens: 3</usage>") == "Done.");
}


void test_clips() {
	using namespace ed::session;
	ClipList list;
	CHECK(list.add(Clip{ .text = "   \n" }).empty()); // nothing to keep
	const std::string a = list.add(Clip{ .text = "```gherkin\nCenario: login ok\n```", .source = "Revi", .created = 100 });
	const std::string b = list.add(Clip{ .text = "SELECT 1;", .label = "probe", .created = 200 });
	CHECK(!a.empty() && !b.empty() && a != b);
	CHECK(list.items().size() == 2 && list.items()[0].id == b); // newest first
	CHECK(list.find(a)->title() == "Cenario: login ok");      // the fence skipped
	CHECK(list.find(b)->title() == "probe");
	CHECK(list.edit(a, "Cenario: login falha", "") && list.find(a)->text == "Cenario: login falha");
	CHECK(!list.edit(a, "  ", "x"));
	// JSON round trip
	ClipList back;
	back.from_json(list.to_json());
	CHECK(back.items().size() == 2 && back.items()[0].label == "probe" && back.items()[1].source == "Revi" && back.items()[1].created == 100);
	CHECK(list.remove(b) && !list.remove(b) && list.items().size() == 1);
	// bounds: the text cut, the oldest dropped
	ClipList big;
	big.add(Clip{ .text = std::string(ClipList::kMaxBytes + 10, 'x') });
	CHECK(big.items()[0].text.size() == ClipList::kMaxBytes);
	for (size_t i = 0; i < ClipList::kMaxClips + 5; ++i) big.add(Clip{ .text = std::format("clip {}", i) });
	CHECK(big.items().size() == ClipList::kMaxClips && big.items()[0].text == std::format("clip {}", ClipList::kMaxClips + 4));
	// a broken file: an empty list, no crash
	ClipList broken;
	broken.from_json("{ not json");
	CHECK(broken.items().empty());
	broken.from_json(R"({"clips":[{"text":"ok"},{"no":"text"},5]})");
	CHECK(broken.items().size() == 1 && broken.items()[0].text == "ok" && !broken.items()[0].id.empty());
	// persisted next to the session's workspace file
	const ed::fs::path dir = ed::fs::temp_directory_path() / "ce_clips_test";
	ed::fs::remove_all(dir);
	ClipList saved(dir / "s.clips.json");
	saved.add(Clip{ .text = "keep me" });
	CHECK(saved.save());
	ClipList loaded(dir / "s.clips.json");
	loaded.load();
	CHECK(loaded.items().size() == 1 && loaded.items()[0].text == "keep me");
	ed::fs::remove_all(dir);
	CHECK(clips_file("h-1234").filename().string() == "h-1234.clips.json");
}

void test_engine_events() {
	using namespace ed::session;
	using ed::engine::Event;
	// an engine with its own wire format: typed events, mapped onto the same model
	ed::test::FakeEngineSession fake;
	Conversation c;
	fake.on_events = [&](std::vector<Event> events) {
		for (const Event& e : events) c.apply(e);
	};
	auto ev = [](Event::Kind kind) {
		Event e;
		e.kind = kind;
		return e;
	};
	Event init = ev(Event::Kind::Init);
	init.session_id = "s-1";
	init.model = "fake-1";
	fake.on_start.push_back(init);
	std::vector<Event> turn;
	Event tool = ev(Event::Kind::ToolStarted);
	tool.id = "t1";
	tool.name = "Read";
	tool.json = ed::Json::object({ { "file_path", "/w/a.go" } });
	turn.push_back(tool);
	Event done = ev(Event::Kind::ToolFinished);
	done.id = "t1";
	done.text = "package a";
	turn.push_back(done);
	Event bg = ev(Event::Kind::TaskStarted);
	bg.id = "task-1";
	bg.tool_id = "a1";
	bg.name = "Review";
	bg.agent_type = "revi";
	bg.background = true;
	turn.push_back(bg);
	Event text = ev(Event::Kind::Text);
	text.id = "m1";
	text.text = "Read it; Revi reviews in the background.";
	turn.push_back(text);
	Event result = ev(Event::Kind::TurnResult);
	result.cost_usd = 0.01;
	result.duration_ms = 1200;
	turn.push_back(result);
	fake.turns.push_back(turn);
	CHECK(fake.start({}));
	CHECK(c.info().session_id == "s-1");
	c.add_user("read a.go", {});
	fake.send("read a.go", {});
	CHECK(fake.sent.size() == 1);
	size_t tools = 0, texts = 0;
	for (const Block& b : c.blocks()) {
		if (b.kind == Block::Kind::Tool && b.tool_name == "Read" && b.state == Block::State::Done) ++tools;
		if (b.kind == Block::Kind::Text && b.text.find("Revi reviews") != std::string::npos) ++texts;
	}
	CHECK(tools == 1 && texts == 1);
	CHECK(c.activity().running() == 1);
	CHECK(c.take_turn_finished());
	// the background task ends with a report
	Event end = ev(Event::Kind::TaskEnded);
	end.id = "task-1";
	end.tool_id = "a1";
	end.text = "Approved.";
	c.apply(end);
	CHECK(c.activity().running() == 0);
}

// Mod+F in the chat: the blocks' sources as lines, mapped back to (block, byte)
void test_chat_search() {
	using namespace ed::session;
	std::vector<Block> blocks(4);
	blocks[0].kind = Block::Kind::User;
	blocks[0].text = "quero ver a tabela";
	blocks[1].kind = Block::Kind::Text;
	blocks[1].text = "| Melhoria | Status |\n|---|---|\n| ISSUE-44311 | Conclu\xC3\xAD" "do |\n\nfeito";
	blocks[2].kind = Block::Kind::Tool;
	blocks[2].result = "BUILD SUCCESS\nTests run: 38";
	blocks[3].kind = Block::Kind::Approval;
	blocks[3].tool_arg = "go test ./...";
	blocks[3].text = "Allow?";
	const auto lines = search_lines(blocks);
	CHECK(lines.size() == 9); // 1 + 4 (blank skipped) + 2 + 2
	CHECK(lines[0].block == 0 && lines[0].text == "quero ver a tabela");
	CHECK(lines[3].block == 1 && lines[3].text.find("ISSUE-44311") != std::string::npos);
	// a match inside a table cell maps to its byte in the block's source
	const std::string& row = lines[3].text;
	const int col = static_cast<int>(row.find("ISSUE"));
	size_t block = 99, offset = 99;
	search_to_source(lines, 3, col, block, offset);
	CHECK(block == 1 && blocks[1].text.substr(offset, 11) == "ISSUE-44311");
	int line = -1, column = -1;
	source_to_search(lines, block, offset, line, column);
	CHECK(line == 3 && column == col);
	// accents kept as bytes; the tool output and the approval are searchable
	CHECK(lines[3].text.find("Conclu\xC3\xAD" "do") != std::string::npos);
	CHECK(lines[5].block == 2 && lines[5].text == "BUILD SUCCESS");
	CHECK(lines[7].block == 3 && lines[7].text == "go test ./...");
	// out of range: safe
	search_to_source(lines, 99, 0, block, offset);
	CHECK(block == 0 && offset == 0);
}

void test_activity_launch_order() {
	using namespace ed::session;
	// the order Claude Code sends for a background agent: call, level set, task_started, result, progress
	Conversation c;
	const Activity& a = c.activity();
	c.apply_line(R"({"type":"assistant","message":{"id":"m1","content":[{"type":"tool_use","id":"tu1","name":"Agent","input":{"description":"Richer viewer","subagent_type":"fork","run_in_background":true,"prompt":"..."}}]},"parent_tool_use_id":null})");
	c.apply_line(R"({"type":"system","subtype":"background_tasks_changed","tasks":[{"task_id":"a82","task_type":"local_agent","subagent_type":"fork","description":"Richer viewer"}]})");
	c.apply_line(R"({"type":"system","subtype":"task_started","task_id":"a82","tool_use_id":"tu1","description":"Richer viewer","subagent_type":"fork","is_backgrounded":true,"task_type":"local_agent"})");
	c.apply_line(R"j({"type":"user","message":{"content":[{"type":"tool_result","tool_use_id":"tu1","content":[{"type":"text","text":"Async agent launched successfully.\nagentId: a82 (internal ID)"}]}]},"parent_tool_use_id":null})j");
	c.apply_line(R"({"type":"system","subtype":"task_progress","task_id":"a82","tool_use_id":"tu1","description":"Running Pull"})");
	CHECK(a.tasks().size() == 1);
	CHECK(a.running_agents() == 1);
}


// Skills in the stream (Claude Code 2.1 shapes): the main agent's Skill call and its body, a
// transcript's (isMeta, sourceToolUseID, the tools it allows), a subagent's plugin skill, the
// user's /name (a transcript's tags, the composer's words), a skill that fails
void test_skill_detection() {
	using namespace ed::session;
	auto skills_of = [](const Conversation& c) {
		std::vector<const Block*> out;
		for (const Block& b : c.blocks()) {
			if (b.kind == Block::Kind::Skill) out.push_back(&b);
		}
		return out;
	};
	auto users_of = [](const Conversation& c) {
		size_t n = 0;
		for (const Block& b : c.blocks()) n += b.kind == Block::Kind::User ? 1 : 0;
		return n;
	};
	{
		// stream-json, the main agent: streamed call (loading), whole message, result, synthetic body
		Conversation c;
		c.apply_line(R"({"type":"system","subtype":"init","session_id":"s1","cwd":"/w/app","model":"m","permissionMode":"default"})");
		c.add_user("write the notes");
		c.apply_line(R"({"type":"stream_event","event":{"type":"message_start","message":{"id":"m1"}}})");
		c.apply_line(R"({"type":"stream_event","event":{"type":"content_block_start","index":0,"content_block":{"type":"tool_use","id":"toolu_1","name":"Skill","input":{}}}})");
		c.apply_line(R"({"type":"stream_event","event":{"type":"content_block_delta","index":0,"delta":{"type":"input_json_delta","partial_json":"{\"skill\":\"release-notes\",\"args\":\"v2.1\"}"}}})");
		CHECK(skills_of(c).size() == 1 && skills_of(c)[0]->state == Block::State::Running && skills_of(c)[0]->tool_arg == "release-notes");
		CHECK(c.activity().label(ed::session::Activity::now()).starts_with("Loading a skill\xE2\x80\xA6"));
		c.apply_line(R"({"type":"assistant","message":{"id":"m1","content":[{"type":"tool_use","id":"toolu_1","name":"Skill","input":{"skill":"release-notes","args":"v2.1"},"caller":{"type":"direct"}}]},"parent_tool_use_id":null})");
		CHECK(skills_of(c).size() == 1 && skills_of(c)[0]->skill_args == "v2.1");
		CHECK(c.activity().label(ed::session::Activity::now()).starts_with("Loading skill release-notes\xE2\x80\xA6"));
		c.apply_line(R"({"type":"user","message":{"role":"user","content":[{"type":"tool_result","tool_use_id":"toolu_1","content":"Launching skill: release-notes"}]},"parent_tool_use_id":null,"isSynthetic":false,"tool_use_result":{"success":true,"commandName":"release-notes"}})");
		CHECK(skills_of(c)[0]->state == Block::State::Done && skills_of(c)[0]->text.empty());
		c.apply_line(R"({"type":"user","message":{"role":"user","content":[{"type":"text","text":"Base directory for this skill: /home/dev/.claude/skills/release-notes\n\n# Release notes\n\nGroup the merged changes."}]},"parent_tool_use_id":null,"isSynthetic":true})");
		const auto s = skills_of(c);
		CHECK(s.size() == 1 && s[0]->skill_dir == "/home/dev/.claude/skills/release-notes");
		CHECK(s[0]->text == "# Release notes\n\nGroup the merged changes.");
		CHECK(users_of(c) == 1); // the body is no message of the user
		// Mod+F finds the body; the footer counts the skill
		bool found = false;
		for (const SearchLine& l : search_lines(c.blocks())) found = found || l.text.find("Group the merged") != std::string::npos;
		CHECK(found);
		c.apply_line(R"({"type":"assistant","message":{"id":"m2","content":[{"type":"text","text":"Done."}]}})");
		c.apply_line(R"({"type":"result","subtype":"success","num_turns":1,"duration_ms":1000,"total_cost_usd":0.01,"usage":{}})");
		const auto turns = turns_of(c.blocks());
		CHECK(!turns.empty() && turns.back().skills == 1);
		CHECK(turn_footer(turns.back(), c.blocks()).find("\xF0\x9F\xA7\xA9 1 skill") != std::string::npos);
		CHECK(!folded_step(*s[0]) && !groupable_tool(*s[0]));
	}
	{
		// a transcript: isMeta + sourceToolUseID, then the tools it allows
		Conversation t;
		t.apply_line(R"({"type":"user","message":{"role":"user","content":"deploy it"}})");
		t.apply_line(R"({"type":"assistant","message":{"id":"x1","content":[{"type":"tool_use","id":"toolu_9","name":"Skill","input":{"skill":"ship-it","args":"staging"}}]}})");
		t.apply_line(R"j({"type":"user","message":{"role":"user","content":[{"type":"tool_result","tool_use_id":"toolu_9","content":"Launching skill: ship-it"}]},"toolUseResult":{"success":true,"commandName":"ship-it","allowedTools":["Bash(make:*)"]},"sourceToolAssistantUUID":"a"})j");
		// an unrelated meta line between them is not the body
		t.apply_line(R"({"type":"user","isMeta":true,"message":{"role":"user","content":[{"type":"text","text":"<system-reminder>x</system-reminder>"}]}})");
		t.apply_line(R"({"type":"user","isMeta":true,"turnCompanion":true,"sourceToolUseID":"toolu_9","message":{"role":"user","content":[{"type":"text","text":"Base directory for this skill: /w/app/.claude/skills/ship-it\n\nShip it."}]}})");
		t.apply_line(R"j({"type":"attachment","attachment":{"type":"command_permissions","allowedTools":["Bash(make:*)","Read"]}})j");
		const auto s = skills_of(t);
		CHECK(s.size() == 1 && s[0]->text == "Ship it." && s[0]->skill_args == "staging");
		CHECK(s[0]->skill_tools.size() == 2 && s[0]->skill_tools[0] == "Bash(make:*)");
		CHECK(users_of(t) == 1);
	}
	{
		// a subagent's plugin skill: its card in the main chat, as that teammate
		Conversation c;
		c.add_user("review");
		c.apply_line(R"({"type":"assistant","message":{"id":"m1","content":[{"type":"tool_use","id":"ag_1","name":"Agent","input":{"description":"Check the style","subagent_type":"reviewer","prompt":"..."}}]},"parent_tool_use_id":null})");
		c.apply_line(R"({"type":"assistant","message":{"id":"m2","content":[{"type":"tool_use","id":"toolu_s","name":"Skill","input":{"skill":"lint-kit:check-style"}}]},"parent_tool_use_id":"ag_1"})");
		auto s = skills_of(c);
		CHECK(s.size() == 1 && s[0]->agent == "reviewer" && s[0]->agent_task == "Check the style" && s[0]->state == Block::State::Running);
		c.apply_line(R"({"type":"user","message":{"role":"user","content":[{"type":"tool_result","tool_use_id":"toolu_s","content":"Launching skill: lint-kit:check-style"}]},"parent_tool_use_id":"ag_1","isSynthetic":false})");
		c.apply_line(R"({"type":"user","message":{"role":"user","content":[{"type":"text","text":"Base directory for this skill: /home/dev/.claude/plugins/cache/tools/lint-kit/1.2.0/skills/check-style\n\nRun the formatter."}]},"parent_tool_use_id":"ag_1","isSynthetic":true})");
		s = skills_of(c);
		CHECK(s.size() == 1 && s[0]->state == Block::State::Done && s[0]->text == "Run the formatter.");
		const SkillScope scope = skill_scope(s[0]->tool_arg, s[0]->skill_dir, "/home/dev/.claude", "/home/dev/.config/odin/skills");
		CHECK(scope.kind == "plugin" && scope.plugin == "lint-kit" && scope.label() == "plugin lint-kit");
		CHECK(users_of(c) == 1);
	}
	{
		// the user's /name: a transcript's tags, then the body without a Skill call
		Conversation t;
		t.apply_line(R"({"type":"user","message":{"role":"user","content":"<command-message>tidy</command-message>\n<command-name>/tidy</command-name>\n<command-args>src</command-args>"}})");
		t.apply_line(R"({"type":"user","isMeta":true,"message":{"role":"user","content":[{"type":"text","text":"Base directory for this skill: /w/app/.claude/skills/tidy\n\nTidy the folder."}]}})");
		auto s = skills_of(t);
		CHECK(s.size() == 1 && s[0]->skill_slash && s[0]->tool_arg == "tidy" && s[0]->skill_args == "src" && s[0]->state == Block::State::Done);
		CHECK(users_of(t) == 0);
		// live: the composer's "/tidy lib", then Claude Code's synthetic body
		Conversation c;
		c.add_user("/tidy lib");
		c.apply_line(R"({"type":"user","message":{"role":"user","content":[{"type":"text","text":"Base directory for this skill: /w/app/.claude/skills/tidy\n\nTidy the folder.\n\nARGUMENTS: lib"}]},"parent_tool_use_id":null,"isSynthetic":true})");
		s = skills_of(c);
		CHECK(s.size() == 1 && s[0]->skill_slash && s[0]->tool_arg == "tidy" && s[0]->skill_args == "lib");
		CHECK(users_of(c) == 1);
		// /compact's summary is synthetic too, without the folder line: a message as before
		Conversation k;
		k.add_user("/compact");
		k.apply_line(R"({"type":"user","message":{"role":"user","content":[{"type":"text","text":"This session is being continued from a previous conversation."}]},"isSynthetic":true})");
		CHECK(skills_of(k).empty());
	}
	{
		// a skill that fails: no body expected, the error kept without its tags
		Conversation c;
		c.add_user("go");
		c.apply_line(R"({"type":"assistant","message":{"id":"m1","content":[{"type":"tool_use","id":"toolu_f","name":"Skill","input":{"skill":"/nope"}}]}})");
		c.apply_line(R"({"type":"user","message":{"role":"user","content":[{"type":"tool_result","tool_use_id":"toolu_f","content":"<tool_use_error>Unknown skill: nope</tool_use_error>","is_error":true}]}})");
		const auto s = skills_of(c);
		CHECK(s.size() == 1 && s[0]->tool_arg == "nope" && s[0]->state == Block::State::Failed && s[0]->result == "Unknown skill: nope");
		c.apply_line(R"({"type":"result","subtype":"success","num_turns":1,"duration_ms":1,"usage":{}})");
		CHECK(turns_of(c.blocks()).back().failed == 1);
	}
	{
		std::string name, args;
		CHECK(parse_command_tags("<command-message>x</command-message>\n<command-name>/plug:x</command-name>", name, args) && name == "plug:x" && args.empty());
		CHECK(!parse_command_tags("hello", name, args));
		const auto [dir, body] = split_skill_body("Base directory for this skill: C:\\Users\\a\\.claude\\skills\\x\r\n\r\nBody");
		CHECK(dir == "C:\\Users\\a\\.claude\\skills\\x" && body == "Body");
	}
}

void test_skill_details(const ed::fs::path& root) {
	using namespace ed::session;
	// where a skill comes from, by its folder
	const ed::fs::path claude = root / "home" / ".claude", editor = root / "config" / "skills";
	CHECK(skill_scope("x", (claude / "skills" / "x").generic_string(), claude, editor).kind == "user");
	CHECK(skill_scope("x", (editor / "x").generic_string(), claude, editor).kind == "editor");
	CHECK(skill_scope("x", "/srv/app/.claude/skills/x", claude, editor).kind == "project");
	CHECK(skill_scope("x", "/home/other/.claude/skills/x", claude, editor).kind == "user"); // a remote home
	CHECK(skill_scope("run", "/private/tmp/claude-501/bundled-skills/2.1.296/abc/run", claude, editor).label() == "built-in");
	CHECK(skill_scope("plug:x", "", claude, editor).label() == "plugin plug");
	CHECK(skill_scope("x", "", claude, editor).kind.empty());
	// a SKILL.md: frontmatter (a folded description, allowed-tools as a list and as a line)
	const SkillDoc d = parse_skill_md("---\nname: release-notes\ndescription: >\n  Write the notes\n  of a release\nallowed-tools: Bash(git log:*), Read\n---\n\n# Notes\nBody\n");
	CHECK(d.has_frontmatter && d.name == "release-notes" && d.description == "Write the notes of a release");
	CHECK(d.allowed_tools.size() == 2 && d.allowed_tools[0] == "Bash(git log:*)" && d.allowed_tools[1] == "Read");
	CHECK(d.body == "# Notes\nBody\n");
	const SkillDoc l = parse_skill_md("---\nname: a\nallowed-tools:\n  - Grep\n  - \"Bash(npm test)\"\n---\nx");
	CHECK(l.allowed_tools.size() == 2 && l.allowed_tools[1] == "Bash(npm test)" && l.body == "x");
	CHECK(parse_skill_md("# no frontmatter").body == "# no frontmatter");
	// a skill on this machine: its files, its frontmatter; the index finds it by name or folder
	const ed::fs::path dir = claude / "skills" / "release-notes";
	ed::fs::create_directories(dir / "templates");
	ed::files::write(dir / "SKILL.md", "---\nname: release-notes\ndescription: Write the notes of a release\nallowed-tools: Bash(git log:*)\n---\n# Notes\n");
	ed::files::write(dir / "templates" / "notes.md", "x");
	ed::files::write(dir / ".hidden", "x");
	const auto index = ed::hub::all_skills(claude, {}, editor);
	CHECK(index.size() == 1 && find_skill(index, "release-notes", "") == &index[0]);
	CHECK(find_skill(index, "", dir.generic_string()) == &index[0] && !find_skill(index, "other", ""));
	CHECK(skill_files(dir) == std::vector<std::string>{ "templates/notes.md" });
	Block b;
	b.kind = Block::Kind::Skill;
	b.tool_arg = "release-notes";
	b.skill_dir = dir.string();
	b.text = "# Notes (as the stream gave it)";
	b.state = Block::State::Done;
	SkillDetails sd = skill_details(b, index, claude, editor);
	CHECK(sd.local && sd.scope.label() == "user" && sd.description == "Write the notes of a release");
	CHECK(sd.markdown == "# Notes\n" && !sd.from_stream && sd.files.size() == 1 && sd.allowed_tools.size() == 1 && sd.state == "loaded");
	// not here (a remote session's): what the stream said
	b.tool_arg = "remote-only";
	b.skill_dir = "/home/far/.claude/skills/remote-only";
	sd = skill_details(b, index, claude, editor);
	CHECK(!sd.local && sd.from_stream && sd.markdown == b.text && sd.scope.label() == "user" && sd.files.empty());
}

// a fake `claude` that uses skills (tests/fakes/fake_claude_skill.py): its lines, as the session reads them
void test_fake_claude_skill(const ed::fs::path& root) {
	using namespace ed::session;
	std::string python = ed::Process::which("python3");
	if (python.empty()) python = ed::Process::which("python");
	if (!python.empty() && ed::Process::run({ python, "-c", "print(42)" }, root).out.find("42") == std::string::npos) python.clear();
	if (python.empty()) {
		std::printf("(no python: the fake claude is not run)\n");
		return;
	}
	const ed::fs::path home = root / "fakehome";
	ed::fs::create_directories(home);
	auto run = [&](const std::string& prompt) {
		const std::string script = (ed::fs::path(FAKES_DIR) / "fake_claude_skill.py").string();
		const std::string input = user_message_line(prompt);
		// HOME: where it would keep its transcript (FAKE_NO_TRANSCRIPT: it keeps none)
		const auto r = ed::Process::run({ python, script, "-p", "--input-format", "stream-json", "--output-format", "stream-json", "--verbose" }, root,
			input);
		Conversation c;
		c.add_user(prompt);
		size_t at = 0;
		while (at < r.out.size()) {
			const size_t eol = r.out.find('\n', at);
			c.apply_line(std::string_view(r.out).substr(at, eol == std::string::npos ? std::string::npos : eol - at));
			if (eol == std::string::npos) break;
			at = eol + 1;
		}
		return c;
	};
#ifdef _WIN32
	_putenv_s("FAKE_NO_TRANSCRIPT", "1");
	_putenv_s("FAKE_SKILLS_HOME", home.string().c_str());
#else
	setenv("FAKE_NO_TRANSCRIPT", "1", 1);
	setenv("FAKE_SKILLS_HOME", home.string().c_str(), 1);
#endif
	const Conversation c = run("write the release notes");
	std::vector<const Block*> s;
	for (const Block& b : c.blocks()) {
		if (b.kind == Block::Kind::Skill) s.push_back(&b);
	}
	CHECK(s.size() == 3);
	if (s.size() == 3) {
		CHECK(s[0]->tool_arg == "release-notes" && s[0]->skill_args == "v2.1" && s[0]->state == Block::State::Done && s[0]->agent.empty());
		CHECK(s[0]->text.starts_with("# Release notes") && s[0]->skill_dir.ends_with("release-notes"));
		CHECK(s[1]->tool_arg == "lint-kit:check-style" && s[1]->agent == "reviewer" && s[1]->text.starts_with("# Check style"));
		CHECK(s[2]->tool_arg == "does-not-exist" && s[2]->state == Block::State::Failed && s[2]->result == "Unknown skill: does-not-exist");
	}
	size_t users = 0;
	for (const Block& b : c.blocks()) users += b.kind == Block::Kind::User ? 1 : 0;
	CHECK(users == 1);
	const auto turns = turns_of(c.blocks());
	CHECK(!turns.empty() && turns.back().skills == 3 && turns.back().finished());
	const Conversation slash = run("/tidy src");
	size_t slashed = 0;
	for (const Block& b : slash.blocks()) slashed += b.kind == Block::Kind::Skill && b.skill_slash && b.tool_arg == "tidy" && b.skill_args == "src" ? 1 : 0;
	CHECK(slashed == 1);
}

void test_agent_summary() {
	using namespace ed::session;
	CHECK(prompt_of_line(R"({"type":"user","message":{"role":"user","content":"Execute a Milestone 1"}})") == "Execute a Milestone 1");
	CHECK(prompt_of_line(R"({"type":"user","message":{"content":[{"type":"text","text":"Task two"}]}})") == "Task two");
	CHECK(prompt_of_line(R"({"type":"user","message":{"content":[{"type":"tool_result","tool_use_id":"x","content":"ok"}]}})").empty());
	Conversation c;
	c.apply_line(R"({"type":"assistant","message":{"id":"a1","content":[{"type":"tool_use","id":"r1","name":"Read","input":{"file_path":"/w/A.java"}}]}})");
	c.apply_line(R"({"type":"user","message":{"content":[{"type":"tool_result","tool_use_id":"r1","content":"x"}]}})");
	c.apply_line(R"({"type":"assistant","message":{"id":"a2","content":[{"type":"tool_use","id":"r2","name":"Read","input":{"file_path":"/w/A.java"}},{"type":"tool_use","id":"r3","name":"Read","input":{"file_path":"/w/B.java"}}]}})");
	c.apply_line(R"({"type":"assistant","message":{"id":"a3","content":[{"type":"tool_use","id":"e1","name":"Edit","input":{"file_path":"/w/A.java","old_string":"a\nb","new_string":"a\nc\nd"}}]}})");
	c.apply_line(R"({"type":"user","message":{"content":[{"type":"tool_result","tool_use_id":"e1","content":"ok"}]}})");
	c.apply_line(R"({"type":"assistant","message":{"id":"a4","content":[{"type":"tool_use","id":"b1","name":"Bash","input":{"command":"mvn -pl app -am test","description":"Run the tests"}}]}})");
	c.apply_line(R"({"type":"user","message":{"content":[{"type":"tool_result","tool_use_id":"b1","content":"[INFO] BUILD SUCCESS"}]}})");
	c.apply_line(R"({"type":"assistant","message":{"id":"a5","content":[{"type":"tool_use","id":"g1","name":"Grep","input":{"pattern":"EventToken","path":"/w"}}]}})");
	const AgentSummary s = summarize_agent(c);
	CHECK(s.reads == 2);
	CHECK(s.files.size() == 1 && s.files[0].path == "/w/A.java" && s.files[0].edits == 1);
	CHECK(s.added == 3 && s.removed == 2); // the step label counts the lines of old and new
	CHECK(s.commands == 1);
	CHECK(s.build.find("mvn") != std::string::npos && s.build_state == 2);
	CHECK(!s.now.empty()); // the Grep has no result yet
	c.apply_line(R"({"type":"assistant","message":{"id":"a6","content":[{"type":"text","text":"## Decisões\n- x\n## Surpresas\n- y\n## STATUS: READY"}]}})");
	const AgentSummary done = summarize_agent(c);
	const auto sections = report_sections(done.report);
	CHECK(sections.size() == 3 && sections[0] == "Decisões" && sections[1] == "Surpresas" && sections[2] == "STATUS: READY");
}

void test_activity_no_phantom() {
	using namespace ed::session;
	// a line of an agent's own agent (parent unknown) makes no task; nothing stays running forever
	Conversation c;
	const Activity& a = c.activity();
	c.apply_line(R"({"type":"assistant","message":{"id":"s9","content":[{"type":"tool_use","id":"x9","name":"Read","input":{"file_path":"/w/a.cpp"}}]},"parent_tool_use_id":"unknown-parent"})");
	CHECK(a.tasks().empty() && a.running() == 0);
	// a foreground agent still marked running when the turn ends: ended with the turn
	c.apply_line(R"({"type":"assistant","message":{"id":"m1","content":[{"type":"tool_use","id":"fg1","name":"Agent","input":{"description":"Look","subagent_type":"revi","prompt":"..."}}]},"parent_tool_use_id":null})");
	CHECK(a.running() == 1);
	c.apply_line(R"({"type":"result","subtype":"success","is_error":false,"result":"ok"})");
	CHECK(a.running() == 0);
}


void test_markdown_tables() {
	using namespace ed::session::md;
	auto row = table_row("| ISSUE-44311 | Admin: Cadastro | In Progress | 44312 ✅ Concluído |");
	CHECK(row.size() == 4 && row[0].text == "ISSUE-44311" && row[3].text == "44312 ✅ Concluído");
	CHECK(row[0].offset == 2);
	// no outer pipes, escaped pipe, code span with a pipe
	auto r2 = table_row("a \\| b | `x | y` | c");
	CHECK(r2.size() == 3 && r2[0].text == "a | b" && r2[1].text == "`x | y`" && r2[2].text == "c");
	// empty cells, missing trailing pipe
	auto r3 = table_row("| a || c");
	CHECK(r3.size() == 3 && r3[1].text.empty() && r3[2].text == "c");
	CHECK(table_row("no pipes here").empty());
	std::vector<Align> al;
	CHECK(table_separator("|---|:---:|---:|:--|", al) && al.size() == 4 && al[0] == Align::Left && al[1] == Align::Center &&
		al[2] == Align::Right && al[3] == Align::Left);
	CHECK(!table_separator("| a | b |", al));
	CHECK(!table_separator("|--x|", al));
	CHECK(table_start("| Melhoria | Assunto | Status |", "|---|---|---|"));
	CHECK(!table_start("| a | b |", "just text"));
	CHECK(horizontal_rule("---") && horizontal_rule(" * * * ") && horizontal_rule("___"));
	CHECK(!horizontal_rule("--") && !horizontal_rule("- a") && !horizontal_rule("-x-"));
	std::string_view rest;
	CHECK(task_item("[ ] write it", rest) == 1 && rest == "write it");
	CHECK(task_item("[x] done", rest) == 2 && rest == "done");
	CHECK(task_item("[y] no", rest) == 0 && task_item("plain", rest) == 0);
}

void test_activity_live_set() {
	using namespace ed::session;
	// background_tasks_changed is the level: in it = running, missing = ended; "paused" is not an end
	Conversation c;
	const Activity& a = c.activity();
	c.apply_line(R"({"type":"assistant","message":{"id":"m1","content":[{"type":"tool_use","id":"ag7","name":"Agent","input":{"description":"Places scope","subagent_type":"fork","run_in_background":true,"prompt":"..."}}]},"parent_tool_use_id":null})");
	c.apply_line(R"j({"type":"user","message":{"content":[{"type":"tool_result","tool_use_id":"ag7","content":[{"type":"text","text":"Async agent launched successfully.\nagentId: a7 (internal ID)"}]}]},"parent_tool_use_id":null})j");
	c.apply_line(R"({"type":"system","subtype":"background_tasks_changed","tasks":[{"task_id":"a7","task_type":"local_agent","subagent_type":"fork","description":"Places scope"},{"task_id":"n1","task_type":"local_bash","description":"inner","parent_task_id":"a7"}]})");
	CHECK(a.tasks().size() == 1 && a.running_agents() == 1);
	c.apply_line(R"({"type":"system","subtype":"task_updated","task_id":"a7","patch":{"status":"paused"}})");
	CHECK(a.running_agents() == 1);
	c.apply_line(R"({"type":"system","subtype":"background_tasks_changed","tasks":[]})");
	CHECK(a.running_agents() == 0 && a.tasks()[0].state == SideTask::State::Done);
	// a task the set names that no call announced: listed
	c.apply_line(R"({"type":"system","subtype":"background_tasks_changed","tasks":[{"task_id":"b9","task_type":"local_bash","description":"npm run watch"}]})");
	CHECK(a.running() == 1);
}

void test_activity_no_duplicate() {
	using namespace ed::session;
	// task_started without the tool call's id, before the call's result: one entry, not two
	Conversation c;
	const Activity& a = c.activity();
	c.apply_line(R"({"type":"assistant","message":{"id":"m1","content":[{"type":"tool_use","id":"ag9","name":"Agent","input":{"description":"Dialog in editor","subagent_type":"fork","run_in_background":true,"prompt":"..."}}]},"parent_tool_use_id":null})");
	c.apply_line(R"({"type":"system","subtype":"task_started","task_id":"a99","description":"Dialog in editor","task_type":"local_agent","is_backgrounded":true})");
	c.apply_line(R"j({"type":"user","message":{"content":[{"type":"tool_result","tool_use_id":"ag9","content":[{"type":"text","text":"Async agent launched successfully.\nagentId: a99 (internal ID)"}]}]},"parent_tool_use_id":null})j");
	CHECK(a.tasks().size() == 1 && a.running_agents() == 1 && a.tasks()[0].agent_type == "fork");
	// an entry made by a task event that matched nothing first: folded in by the agent id
	Conversation d;
	d.apply_line(R"({"type":"system","subtype":"task_started","task_id":"b1","description":"Other words","task_type":"local_agent"})");
	d.apply_line(R"({"type":"assistant","message":{"id":"m2","content":[{"type":"tool_use","id":"ag2","name":"Agent","input":{"description":"Review","subagent_type":"code-reviewer","run_in_background":true,"prompt":"..."}}]},"parent_tool_use_id":null})");
	d.apply_line(R"j({"type":"user","message":{"content":[{"type":"tool_result","tool_use_id":"ag2","content":[{"type":"text","text":"Async agent launched successfully.\nagentId: b1 (internal ID)"}]}]},"parent_tool_use_id":null})j");
	CHECK(d.activity().tasks().size() == 1 && d.activity().running_agents() == 1);
	CHECK(d.activity().tasks()[0].description == "Review");
}

void test_chat_time() {
	using namespace ed::session;
	CHECK(parse_iso_time("1970-01-01T00:00:00Z") == 0);
	CHECK(parse_iso_time("2026-11-24T23:16:20.123Z") == 1795562180);
	CHECK(parse_iso_time("2026-11-24T20:16:20-03:00") == 1795562180);
	CHECK(parse_iso_time("2024-02-29T12:00:00Z") == 1709208000);
	CHECK(parse_iso_time("not a time") == 0 && parse_iso_time("") == 0 && parse_iso_time("2026-13-01T00:00:00Z") == 0);
	const int64_t t = parse_iso_time("2026-11-24T23:16:20Z");
	const std::string today = chat_time(t, t + 60);
	CHECK(today.size() == 5 && today[2] == ':');      // "HH:MM" the same day
	CHECK(chat_time(t, t + 3 * 86400).find("Nov") != std::string::npos); // another day: its date too
	CHECK(chat_time(0, t).empty());
	// a transcript line's timestamp becomes its block's time
	Conversation c;
	c.apply_line(R"({"type":"assistant","timestamp":"2026-11-24T23:16:20.000Z","message":{"id":"m1","content":[{"type":"text","text":"hi"}]}})");
	CHECK(c.size() == 1 && c.blocks()[0].when == t);
}

void test_activity() {
	using ed::session::Activity;
	using ed::session::Conversation;
	using ed::session::SideTask;
	Activity::set_clock(&fake_now);
	g_fake_now = 1000.0;
	Conversation c;
	const Activity& a = c.activity();
	CHECK(!a.active() && a.label(g_fake_now).empty() && a.summary().empty());
	c.activity().begin_turn();
	CHECK(a.phase() == Activity::Phase::Working && a.summary() == "working");
	// thinking, from the partial stream
	c.apply_line(R"({"type":"stream_event","event":{"type":"message_start","message":{"id":"m1"}},"parent_tool_use_id":null})");
	c.apply_line(R"({"type":"stream_event","event":{"type":"content_block_start","index":0,"content_block":{"type":"thinking","thinking":""}},"parent_tool_use_id":null})");
	CHECK(a.phase() == Activity::Phase::Thinking);
	g_fake_now = 1012.0;
	CHECK(a.label(g_fake_now) == "Thinking\xE2\x80\xA6 12s");
	// a tool, its argument from the whole message
	c.apply_line(R"({"type":"stream_event","event":{"type":"content_block_start","index":1,"content_block":{"type":"tool_use","id":"t1","name":"Bash"}},"parent_tool_use_id":null})");
	c.apply_line(R"({"type":"assistant","message":{"id":"m1","content":[{"type":"tool_use","id":"t1","name":"Bash","input":{"command":"npm test"}}]},"parent_tool_use_id":null})");
	CHECK(a.phase() == Activity::Phase::Tool && a.tool() == "Bash");
	g_fake_now = 1053.0;
	CHECK(a.label(g_fake_now) == "Running npm test \xC2\xB7 41s");
	// a permission asked, then answered
	c.apply_line(R"({"type":"control_request","request_id":"r1","request":{"subtype":"can_use_tool","tool_name":"Bash","input":{"command":"rm -rf build"},"tool_use_id":"t1"}})");
	CHECK(a.phase() == Activity::Phase::Permission && a.summary() == "needs you");
	CHECK(a.label(g_fake_now).starts_with("Waiting for your permission"));
	c.activity().permission_answered();
	CHECK(a.phase() == Activity::Phase::Tool);
	c.apply_line(R"({"type":"user","message":{"content":[{"type":"tool_result","tool_use_id":"t1","content":"ok"}]},"parent_tool_use_id":null})");
	CHECK(a.phase() == Activity::Phase::Working);
	// a background agent: launched, its own steps (parent_tool_use_id), progress, its end
	c.apply_line(R"({"type":"assistant","message":{"id":"m2","content":[{"type":"tool_use","id":"ag1","name":"Agent","input":{"description":"Port the parser","subagent_type":"general-purpose","run_in_background":true,"prompt":"..."}}]},"parent_tool_use_id":null})");
	CHECK(a.tasks().size() == 1 && a.tasks()[0].kind == SideTask::Kind::Agent && a.tasks()[0].background);
	CHECK(a.tasks()[0].description == "Port the parser" && a.tasks()[0].agent_type == "general-purpose");
	c.apply_line(R"({"type":"system","subtype":"task_started","task_id":"a77","tool_use_id":"ag1","description":"Port the parser","task_type":"local_agent","is_backgrounded":true})");
	c.apply_line(R"j({"type":"user","message":{"content":[{"type":"tool_result","tool_use_id":"ag1","content":[{"type":"text","text":"Async agent launched successfully.\nagentId: a77 (internal ID)"}]}]},"parent_tool_use_id":null})j");
	CHECK(a.tasks()[0].state == SideTask::State::Running && a.tasks()[0].agent_id == "a77" && a.running_agents() == 1);
	const size_t blocks = c.size();
	c.apply_line(R"({"type":"assistant","message":{"id":"s1","content":[{"type":"tool_use","id":"x1","name":"Read","input":{"file_path":"/w/parser.cpp"}}]},"parent_tool_use_id":"ag1"})");
	CHECK(c.size() == blocks); // a subagent's message is not the main chat's
	CHECK(a.tasks()[0].doing == "Reading /w/parser.cpp");
	c.apply_line(R"({"type":"stream_event","event":{"type":"content_block_start","index":0,"content_block":{"type":"thinking"}},"parent_tool_use_id":"ag1"})");
	CHECK(a.tasks()[0].doing == "Thinking");
	CHECK(a.phase() == Activity::Phase::Working); // the main step did not change
	c.apply_line(R"({"type":"system","subtype":"task_progress","task_id":"a77","tool_use_id":"ag1","usage":{"total_tokens":21400,"tool_uses":12,"duration_ms":125000},"last_tool_name":"Edit"})");
	CHECK(a.tasks()[0].tokens == 21400 && a.tasks()[0].doing == "Editing");
	// the turn ends while the agent runs: waiting on it
	c.apply_line(R"({"type":"result","subtype":"success","is_error":false,"num_turns":3,"duration_ms":61000,"total_cost_usd":0.42,"usage":{"input_tokens":1000,"output_tokens":200}})");
	CHECK(a.phase() == Activity::Phase::Idle && a.active());
	auto card = [](const Conversation& conv, const char* id) -> const ed::session::Block* {
		for (const auto& b : conv.blocks()) {
			if (b.kind == ed::session::Block::Kind::Tool && b.tool_id == id) return &b;
		}
		return nullptr;
	};
	// the Agent call's card follows the agent, not "the call returned", and the turn's end does not fail it
	CHECK(card(c, "ag1") && card(c, "ag1")->state == ed::session::Block::State::Running && card(c, "ag1")->result == "running in the background");
	// the turn is over: which agent it waits on, and what that agent does now
	CHECK(a.label(g_fake_now) == "Waiting for bot (Port the parser) \xE2\x80\x94 Editing");
	CHECK(a.summary() == "1 bot running");
	CHECK(a.last_turn().starts_with("last turn 1m 01s") && a.last_turn().ends_with("$0.42"));
	// a background command
	c.activity().begin_turn();
	c.apply_line(R"({"type":"assistant","message":{"id":"m3","content":[{"type":"tool_use","id":"b1","name":"Bash","input":{"command":"make -j8","run_in_background":true}}]},"parent_tool_use_id":null})");
	c.apply_line(R"({"type":"user","message":{"content":[{"type":"tool_result","tool_use_id":"b1","content":"Command running in background with ID: bx9. Output is being written to: /tmp/bx9.output"}]},"parent_tool_use_id":null})");
	CHECK(a.tasks().size() == 2 && a.tasks()[1].kind == SideTask::Kind::Bash && a.tasks()[1].task_id == "bx9");
	CHECK(a.summary() == "working \xC2\xB7 1 bot");
	// ends: the system notification for the agent, the <task-notification> text for the command
	c.apply_line(R"({"type":"system","subtype":"task_notification","task_id":"a77","tool_use_id":"ag1","status":"completed","summary":"Parser ported","output_file":"/tmp/a77.output","usage":{"total_tokens":30000,"tool_uses":20,"duration_ms":200000}})");
	CHECK(a.tasks()[0].state == SideTask::State::Done && a.tasks()[0].summary == "Parser ported" && a.running_agents() == 0);
	CHECK(card(c, "ag1")->state == ed::session::Block::State::Done && card(c, "ag1")->result == "Parser ported");
	CHECK(Activity::describe(a.tasks()[0], g_fake_now) == "done \xC2\xB7 3m 20s \xC2\xB7 30.0k tokens \xC2\xB7 20 tools");
	c.apply_line(R"({"type":"user","message":{"role":"user","content":"<task-notification>\n<task-id>bx9</task-id>\n<tool-use-id>b1</tool-use-id>\n<status>failed</status>\n<summary>make failed</summary>\n</task-notification>"}})");
	CHECK(a.tasks()[1].state == SideTask::State::Failed && a.running() == 0);
	c.apply_line(R"({"type":"result","subtype":"success","is_error":false,"duration_ms":1000,"usage":{}})");
	CHECK(!a.active() && a.summary().empty());
	// a foreground agent: done with its tool result
	Conversation f;
	f.apply_line(R"({"type":"assistant","message":{"id":"m","content":[{"type":"tool_use","id":"fg","name":"Task","input":{"description":"Find uses","subagent_type":"Explore"}}]}})");
	CHECK(f.activity().running_agents() == 1 && !f.activity().tasks()[0].background);
	f.apply_line(R"({"type":"user","message":{"content":[{"type":"tool_result","tool_use_id":"fg","content":"Found 3 uses"}]}})");
	CHECK(f.activity().tasks()[0].state == SideTask::State::Done && f.activity().tasks()[0].summary == "Found 3 uses");
	// a saved transcript: what ran without an end is not "running"
	Conversation h;
	h.apply_line(R"({"type":"assistant","message":{"id":"m","content":[{"type":"tool_use","id":"bg","name":"Agent","input":{"description":"Long job","run_in_background":true}}]}})");
	h.settle();
	CHECK(h.activity().tasks()[0].state == SideTask::State::Unknown && !h.activity().active());
	CHECK(Activity::describe(h.activity().tasks()[0], g_fake_now) == "no end recorded");
	CHECK(card(h, "bg") && card(h, "bg")->state == ed::session::Block::State::Done && card(h, "bg")->result == "no end recorded");
	CHECK(Activity::elapsed(5) == "5s" && Activity::elapsed(125) == "2m 05s" && Activity::elapsed(3720) == "1h 02m");
	Activity::set_clock(nullptr);
}

void test_attachments(const ed::fs::path& dir) {
	using namespace ed::session;
	CHECK(base64("") == "");
	CHECK(base64("f") == "Zg==");
	CHECK(base64("fo") == "Zm8=");
	CHECK(base64("foo") == "Zm9v");
	CHECK(base64("foobar") == "Zm9vYmFy");
	CHECK(image_media_type("a/b.PNG") == "image/png");
	CHECK(image_media_type("x.jpeg") == "image/jpeg");
	CHECK(image_media_type("x.webp") == "image/webp");
	CHECK(image_media_type("x.svg").empty());
	// mentions: relative below the session's folder, absolute outside, quoted with spaces, folders end with '/'
	const ed::fs::path root = dir / "attach";
	ed::fs::create_directories(root / "src" / "my dir");
	ed::files::write(root / "src" / "main.go", "package main\n");
	CHECK(mention_for(root / "src" / "main.go", root) == "@src/main.go ");
	CHECK(mention_for(root / "src" / "my dir", root) == "@\"src/my dir/\" ");
	CHECK(mention_for(root / "src" / "main.go", root / "other") == "@" + ed::files::generic(root / "src" / "main.go") + " ");
#if defined(_WIN32) || defined(__APPLE__)
	// a session's folder spelled in another case (Claude reports its cwd its own way)
	std::string upper = ed::files::generic(root);
	for (char& c : upper) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
	CHECK(ed::files::relative_to(root / "src" / "main.go", ed::fs::path(upper)) == "src/main.go");
#endif
	// an image file: read for sending; anything else refused
	std::string error;
	ed::files::write(root / "shot.png", std::string("\x89PNG\r\n\x1a\n", 8) + "data");
	const auto file = image_from_file(root / "shot.png", error);
	CHECK(file && file->media_type == "image/png" && file->name == "shot.png" && file->data.size() == 12);
	CHECK(!image_from_file(root / "src" / "main.go", error) && !error.empty());
	// pixels: a PNG; too big for 5 MB (noise does not compress): halved until it fits
	std::vector<unsigned char> small(4 * 4 * 4, 200);
	const auto png = image_from_rgba(small.data(), 4, 4, "pasted-1.png", error);
	CHECK(png && png->data.compare(0, 8, std::string("\x89PNG\r\n\x1a\n", 8)) == 0 && png->width == 4);
	std::vector<unsigned char> noise(static_cast<size_t>(2400) * 2400 * 4);
	unsigned seed = 12345;
	for (auto& b : noise) {
		seed = seed * 1103515245u + 12345u;
		b = static_cast<unsigned char>(seed >> 16);
	}
	const auto big = image_from_rgba(noise.data(), 2400, 2400, "pasted-2.png", error);
	CHECK(big && big->data.size() <= kMaxImageBytes && big->width < 2400 && big->width >= 600);
	// the message: image blocks first, then the text; Claude Code reads @mentions in the text itself
	const auto line = ed::Json::parse(user_message_line("look @src/main.go", { *file }));
	CHECK(line && (*line)["type"].as_string() == "user");
	if (line) {
		const ed::Json& content = (*line)["message"]["content"];
		CHECK(content.is_array() && content.size() == 2);
		if (content.is_array() && content.size() == 2) {
			CHECK(content[0]["type"].as_string() == "image");
			CHECK(content[0]["source"]["type"].as_string() == "base64");
			CHECK(content[0]["source"]["media_type"].as_string() == "image/png");
			CHECK(content[0]["source"]["data"].as_string() == base64(file->data));
			CHECK(content[1]["type"].as_string() == "text" && content[1]["text"].as_string() == "look @src/main.go");
		}
	}
	// no image: the plain string content, as before
	const auto plain = ed::Json::parse(user_message_line("hi", {}));
	CHECK(plain && (*plain)["message"]["content"].as_string() == "hi");
}

void test_plan() {
	using ed::session::Activity;
	using ed::session::Conversation;
	using ed::session::PlanItem;
	Activity::set_clock(&fake_now);
	g_fake_now = 2000.0;
	// TodoWrite: the whole list each time
	Conversation c;
	const Activity& a = c.activity();
	CHECK(a.plan().empty() && a.plan_line().empty());
	c.apply_line(R"({"type":"assistant","message":{"id":"m1","content":[{"type":"tool_use","id":"w1","name":"TodoWrite","input":{"todos":[
		{"content":"M1 backend","status":"completed","activeForm":"Building M1"},
		{"content":"M4 code review","status":"in_progress","activeForm":"Reviewing M4"},
		{"content":"M5 frontend","status":"pending","activeForm":"Building M5"}]}}]}})");
	CHECK(a.plan().size() == 3 && a.plan_done() == 1);
	CHECK(a.plan_line() == "1/3 \xC2\xB7 Reviewing M4");
	CHECK(a.plan_current() && a.plan_current()->subject == "M4 code review");
	CHECK(a.summary() == "working \xC2\xB7 1/3 \xC2\xB7 Reviewing M4"); // the sessions list
	g_fake_now = 2130.0;
	// the next list: M4 done, M5 in progress; an unchanged item keeps its time
	c.apply_line(R"({"type":"assistant","message":{"id":"m2","content":[{"type":"tool_use","id":"w2","name":"TodoWrite","input":{"todos":[
		{"content":"M1 backend","status":"completed","activeForm":"Building M1"},
		{"content":"M4 code review","status":"completed","activeForm":"Reviewing M4"},
		{"content":"M5 frontend","status":"in_progress","activeForm":"Building M5"}]}}]}})");
	CHECK(a.plan_done() == 2 && a.plan()[0].since == 2000.0 && a.plan()[2].since == 2130.0);
	CHECK(a.plan_line() == "2/3 \xC2\xB7 Building M5");
	c.apply_line(R"({"type":"user","message":{"content":[{"type":"tool_result","tool_use_id":"w2","content":"Todos have been modified successfully."}]}})");
	CHECK(a.plan().size() == 3);
	// TaskCreate / TaskUpdate: one task at a time, its id from the result
	Conversation t;
	const Activity& b = t.activity();
	t.apply_line(R"({"type":"assistant","message":{"id":"m","content":[
		{"type":"tool_use","id":"c1","name":"TaskCreate","input":{"subject":"Port the parser","description":"...","activeForm":"Porting the parser"}},
		{"type":"tool_use","id":"c2","name":"TaskCreate","input":{"subject":"Write tests","description":"..."}}]}})");
	CHECK(b.plan().size() == 2 && b.plan()[0].id.empty());
	t.apply_line(R"({"type":"user","message":{"content":[{"type":"tool_result","tool_use_id":"c1","content":"Task #1 created successfully: Port the parser"},
		{"type":"tool_result","tool_use_id":"c2","content":"Task #2 created successfully: Write tests"}]}})");
	CHECK(b.plan()[0].id == "1" && b.plan()[1].id == "2");
	CHECK(b.plan_line() == "0/2 \xC2\xB7 Port the parser (next)");
	t.apply_line(R"({"type":"assistant","message":{"id":"m","content":[{"type":"tool_use","id":"u1","name":"TaskUpdate","input":{"taskId":"1","status":"in_progress"}}]}})");
	CHECK(b.plan()[0].status == PlanItem::Status::InProgress && b.plan_line() == "0/2 \xC2\xB7 Porting the parser");
	t.apply_line(R"({"type":"assistant","message":{"id":"m","content":[{"type":"tool_use","id":"u2","name":"TaskUpdate","input":{"taskId":"1","status":"completed"}},
		{"type":"tool_use","id":"u3","name":"TaskUpdate","input":{"taskId":"2","status":"in_progress","activeForm":"Writing tests"}}]}})");
	CHECK(b.plan_done() == 1 && b.plan_line() == "1/2 \xC2\xB7 Writing tests");
	// deleted: gone; a task created before what was read: known from its update
	t.apply_line(R"({"type":"assistant","message":{"id":"m","content":[{"type":"tool_use","id":"u4","name":"TaskUpdate","input":{"taskId":"2","status":"deleted"}},
		{"type":"tool_use","id":"u5","name":"TaskUpdate","input":{"taskId":"7","status":"in_progress","subject":"Ship it"}}]}})");
	CHECK(b.plan().size() == 2 && b.plan()[1].id == "7" && b.plan()[1].subject == "Ship it");
	// a failed create is dropped
	t.apply_line(R"({"type":"assistant","message":{"id":"m","content":[{"type":"tool_use","id":"c3","name":"TaskCreate","input":{"subject":"Nope"}}]}})");
	t.apply_line(R"({"type":"user","message":{"content":[{"type":"tool_result","tool_use_id":"c3","is_error":true,"content":"Error: no task list"}]}})");
	CHECK(b.plan().size() == 2);
	// a subagent's own list is not the session's plan
	t.apply_line(R"({"type":"assistant","message":{"id":"s","content":[{"type":"tool_use","id":"w9","name":"TodoWrite","input":{"todos":[{"content":"x","status":"pending"}]}}]},"parent_tool_use_id":"ag1"})");
	CHECK(b.plan().size() == 2);
	// all done
	t.apply_line(R"({"type":"assistant","message":{"id":"m","content":[{"type":"tool_use","id":"u6","name":"TaskUpdate","input":{"taskId":"7","status":"completed"}}]}})");
	CHECK(b.plan_line() == "2/2 done" && b.plan_current() == nullptr);
	// the plan cards say what changed, in one line
	CHECK(ed::session::tool_argument("TodoWrite", ed::Json::parse(R"({"todos":[{"content":"A","status":"completed"},{"content":"B","status":"in_progress","activeForm":"Doing B"},{"content":"C","status":"pending"}]})").value()) == "1/3 \xC2\xB7 Doing B");
	CHECK(ed::session::tool_argument("TaskUpdate", ed::Json::parse(R"({"taskId":"4","status":"completed"})").value()) == "#4 \xE2\x86\x92 completed");
	ed::session::TurnStats stats;
	stats.cost_usd = 32.4054;
	CHECK(ed::session::format_turn(stats).find("$32.41") != std::string::npos);
	Activity::set_clock(nullptr);
}

void test_builds() {
	using namespace ed::session;
	const auto& pats = BuildLog::patterns();
	std::string cwd = "/repo";
	// detection: programs by name, chained commands, cd before, prefixes
	CHECK(match_build("go test ./...", pats, cwd) == "go test ./...");
	cwd = "/repo";
	CHECK(match_build("cd backend && go build ./... 2>&1 | tail -20", pats, cwd) == "go build ./... 2>&1");
	cwd = "/repo";
	CHECK(match_build("cd backend && go build ./...", pats, cwd) == "go build ./..." && cwd == "/repo/backend");
	cwd = "/repo";
	CHECK(match_build("cd C:/work/api && ./mvnw -q compile", pats, cwd) == "./mvnw -q compile" && cwd == "C:/work/api");
	cwd = "/repo";
	CHECK(!match_build("mvnw.cmd test", pats, cwd).empty());
	CHECK(!match_build("gradlew.bat build --info", pats, cwd).empty());
	CHECK(!match_build("CGO_ENABLED=0 timeout 600 go test -run TestX ./pkg", pats, cwd).empty());
	CHECK(!match_build("git status; npm run build", pats, cwd).empty());
	CHECK(!match_build("yarn test", pats, cwd).empty());
	CHECK(match_build("go mod tidy", pats, cwd).empty());
	CHECK(match_build("git log --oneline", pats, cwd).empty());
	CHECK(match_build("echo 'go test'", pats, cwd).empty());
	CHECK(match_build("npm install", pats, cwd).empty());
	CHECK(!match_build("javac -d out src/Main.java", pats, cwd).empty());
	// verdicts
	CHECK(exit_code_of("Exit code 2\nfoo") == 2 && exit_code_of("ok") == -1);
	CHECK(judge("ok  \tgithub.com/x/y\t0.2s\n", false, -1) == Build::State::Passed);
	CHECK(judge("--- FAIL: TestX (0.00s)\nFAIL\n", false, -1) == Build::State::Failed);
	CHECK(judge("[INFO] BUILD FAILURE\n", false, 0) == Build::State::Failed);
	CHECK(judge("BUILD SUCCESSFUL in 3s\n", false, 0) == Build::State::Passed);
	CHECK(judge("", true, 1) == Build::State::Failed);
	CHECK(strip_ansi("\x1b[31mFAIL\x1b[0m\r\n") == "FAIL\n");

	// go build
	{
		const auto e = parse_build_errors("# example.com/api/internal\n./internal/handler.go:42:9: undefined: parseBody\ninternal/x.go:7: missing return\n");
		CHECK(e.size() == 2);
		CHECK(e.size() == 2 && e[0].path == "./internal/handler.go" && e[0].line == 42 && e[0].column == 9 && e[0].message == "undefined: parseBody");
		CHECK(e.size() == 2 && e[1].path == "internal/x.go" && e[1].line == 7 && e[1].column == 0);
	}
	// go test
	{
		const auto e = parse_build_errors("=== RUN   TestParse\n    parse_test.go:34: got 3, want 4\n--- FAIL: TestParse (0.00s)\nFAIL\nFAIL\texample.com/api\t0.012s\n");
		CHECK(e.size() == 2);
		CHECK(e.size() == 2 && e[0].path == "parse_test.go" && e[0].line == 34 && e[0].message == "got 3, want 4");
		CHECK(e.size() == 2 && e[1].path.empty() && e[1].message == "TestParse failed");
	}
	// Windows paths
	{
		const auto e = parse_build_errors("C:\\Users\\jane doe\\api\\main.go:3:2: \"fmt\" imported and not used\n");
		CHECK(e.size() == 1 && e[0].path == "C:\\Users\\jane doe\\api\\main.go" && e[0].line == 3 && e[0].column == 2);
		CHECK(resolve_build_path("C:\\a\\b.go", "/x") == "C:/a/b.go");
		CHECK(resolve_build_path("./b.go", "C:\\a") == "C:/a/b.go");
		CHECK(resolve_build_path("/abs/b.go", "/x") == "/abs/b.go");
	}
	// javac
	{
		const auto e = parse_build_errors("src/main/java/com/x/Main.java:12: error: cannot find symbol\n    foo();\n    ^\nsrc/A.java:3: warning: [deprecation] old\n1 error\n");
		CHECK(e.size() == 2 && e[0].path == "src/main/java/com/x/Main.java" && e[0].line == 12 && e[0].message == "cannot find symbol" && !e[0].warning);
		CHECK(e.size() == 2 && e[1].warning);
	}
	// maven (errors repeated in the summary: once)
	{
		const char* out = "[INFO] Compiling 12 source files\n"
						  "[ERROR] /home/u/api/src/main/java/com/x/Svc.java:[45,17] cannot find symbol\n"
						  "[WARNING] /home/u/api/src/main/java/com/x/Old.java:[9,3] deprecated\n"
						  "[ERROR] COMPILATION ERROR :\n"
						  "[ERROR] /home/u/api/src/main/java/com/x/Svc.java:[45,17] cannot find symbol\n"
						  "[INFO] BUILD FAILURE\n"
						  "[ERROR] Failed to execute goal org.apache.maven.plugins:maven-compiler-plugin:3.11.0:compile\n";
		const auto e = parse_build_errors(out);
		CHECK(e.size() == 2 && e[0].path == "/home/u/api/src/main/java/com/x/Svc.java" && e[0].line == 45 && e[0].column == 17 && e[0].message == "cannot find symbol");
		CHECK(e.size() == 2 && e[1].warning && e[1].line == 9);
		CHECK(judge(out, false, -1) == Build::State::Failed);
	}
	// maven on Windows, surefire
	{
		const auto e = parse_build_errors("[ERROR] C:\\work\\api\\src\\main\\java\\X.java:[7] ';' expected\n"
										  "[ERROR] Tests run: 5, Failures: 1, Errors: 0, Skipped: 0, Time elapsed: 0.2 s <<< FAILURE! - in com.x.SvcTest\n"
										  "[ERROR] Tests run: 9, Failures: 1, Errors: 0, Skipped: 0\n"
										  "\tat com.x.SvcTest.parse(SvcTest.java:31)\n");
		CHECK(e.size() == 2 && e[0].path == "C:\\work\\api\\src\\main\\java\\X.java" && e[0].line == 7 && e[0].column == 0 && e[0].message == "';' expected");
		CHECK(e.size() == 2 && e[1].path.empty() && e[1].message.find("com.x.SvcTest") != std::string::npos);
	}
	// gradle / kotlin
	{
		const auto e = parse_build_errors("> Task :app:compileKotlin FAILED\n"
										  "e: file:///C:/work/app/src/main/kotlin/App.kt:12:5 Unresolved reference: foo\n"
										  "e: file:///home/u/app/src/B.kt:3:1 Expecting member declaration\n"
										  "w: /home/u/app/src/C.kt: (4, 9): Parameter 'x' is never used\n"
										  "FAILURE: Build failed with an exception.\nBUILD FAILED in 4s\n");
		CHECK(e.size() == 3 && e[0].path == "C:/work/app/src/main/kotlin/App.kt" && e[0].line == 12 && e[0].column == 5 && e[0].message == "Unresolved reference: foo");
		CHECK(e.size() == 3 && e[1].path == "/home/u/app/src/B.kt" && e[1].line == 3);
		CHECK(e.size() == 3 && e[2].warning && e[2].line == 4 && e[2].column == 9 && e[2].message == "Parameter 'x' is never used");
	}
	CHECK(parse_build_errors("all good\nok  \texample.com/x\t0.1s\nhttps://x.org/a\n").empty());
	CHECK(short_command("go   test\n ./...", 40) == "go test ./...");
	CHECK(short_command(std::string(100, 'a'), 20).size() < 30);

	// the log: a foreground build, a subagent's background build, a command that is no build
	Activity::set_clock(&fake_now);
	g_fake_now = 50.0;
	Conversation c;
	c.apply_line(R"({"type":"system","subtype":"init","session_id":"s","cwd":"/repo"})");
	c.apply_line(R"({"type":"assistant","message":{"content":[{"type":"tool_use","id":"t1","name":"Bash","input":{"command":"go test ./...","description":"Run tests"}},{"type":"tool_use","id":"t0","name":"Bash","input":{"command":"ls"}}]}})");
	const BuildLog& log = c.builds();
	CHECK(log.builds().size() == 1 && log.running() == 1 && log.builds()[0].cwd == "/repo" && log.builds()[0].parent.empty());
	g_fake_now = 53.0;
	c.apply_line(R"({"type":"user","message":{"content":[{"type":"tool_result","tool_use_id":"t1","is_error":true,"content":"Exit code 1\n    a_test.go:9: boom\n--- FAIL: TestA (0.00s)\nFAIL"}]}})");
	CHECK(log.builds()[0].state == Build::State::Failed && log.builds()[0].exit_code == 1 && log.builds()[0].ended == 53.0);
	// a subagent (its lines carry the Agent call's id) runs maven in the background
	c.apply_line(R"({"type":"assistant","message":{"content":[{"type":"tool_use","id":"ag","name":"Agent","input":{"description":"Port","subagent_type":"general-purpose","run_in_background":true}}]}})");
	c.apply_line(R"({"type":"assistant","parent_tool_use_id":"ag","message":{"content":[{"type":"tool_use","id":"t2","name":"Bash","input":{"command":"cd api && ./mvnw -q compile","run_in_background":true}}]}})");
	CHECK(log.builds().size() == 2 && log.builds()[1].parent == "ag" && log.builds()[1].background && log.builds()[1].cwd == "/repo/api");
	c.apply_line(R"({"type":"user","parent_tool_use_id":"ag","message":{"content":[{"type":"tool_result","tool_use_id":"t2","content":"Command running in background with ID: b77. Output is being written to: /tmp/tasks/b77.output"}]}})");
	CHECK(log.builds()[1].state == Build::State::Running && log.builds()[1].output_file == "/tmp/tasks/b77.output");
	BuildLog copy = c.builds();
	CHECK(copy.set_output("t2", "[ERROR] /repo/api/X.java:[3,1] boom\n[INFO] BUILD FAILURE\n", false));
	CHECK(!copy.set_output("t2", "[ERROR] /repo/api/X.java:[3,1] boom\n[INFO] BUILD FAILURE\n", false));
	// a saved transcript's push (an old timestamp) is history: nothing is watched or surfaced for it;
	// a live one (no timestamp) is
	{
		Conversation h;
		h.apply_line(R"({"type":"assistant","timestamp":"2026-01-02T10:00:00Z","cwd":"/repo","message":{"content":[{"type":"tool_use","id":"p1","name":"Bash","input":{"command":"git push origin main"}},{"type":"tool_use","id":"d1","name":"Bash","input":{"command":"docker compose up -d"}}]}})");
		CHECK(h.builds().pipeline_triggers().size() == 1 && h.builds().pipeline_triggers()[0].started == 0.0);
		CHECK(h.builds().launches().size() == 1 && h.builds().launches()[0].started == 0.0);
		h.apply_line(R"({"type":"assistant","message":{"content":[{"type":"tool_use","id":"p2","name":"Bash","input":{"command":"git push origin main"}}]}})");
		CHECK(h.builds().pipeline_triggers().size() == 2 && h.builds().pipeline_triggers()[1].started == g_fake_now);
	}
	// a transcript's own folder wins over the session's
	Conversation t;
	t.apply_line(R"({"type":"assistant","cwd":"/other","message":{"content":[{"type":"tool_use","id":"t9","name":"Bash","input":{"command":"gradle build"}}]}})");
	CHECK(t.builds().builds().size() == 1 && t.builds().builds()[0].cwd == "/other");
	t.settle();
	CHECK(t.builds().builds()[0].state == Build::State::Stopped && t.builds().running() == 0);
	Activity::set_clock(nullptr);
}

void test_ask_user_question() {
	using namespace ed::session;
	const std::string input = R"j({"questions":[{"question":"Which approach?","header":"Approach","multiSelect":false,
		"options":[{"label":"Patch Raven (Recommended)","description":"fix at the source"},{"label":"Work around","description":"in the editor","preview":"code"}]},
		{"question":"Which platforms?","header":"OS","multiSelect":true,"options":[{"label":"Windows"},{"label":"macOS"},{"label":"Linux"}]}]})j";
	const auto qs = ask_questions(input);
	CHECK(qs.size() == 2);
	CHECK(qs[0].options.size() == 2 && qs[0].options[0].label == "Patch Raven" && qs[0].options[0].recommended);
	CHECK(!qs[0].options[1].recommended && qs[0].options[1].preview == "code");
	CHECK(qs[1].multi && qs[1].header == "OS");
	CHECK(ask_answer(qs[0], { 0 }, "") == "Patch Raven");
	CHECK(ask_answer(qs[1], { 0, 2 }, "") == "Windows, Linux");
	CHECK(ask_answer(qs[1], { 1 }, "  BSD too \n") == "macOS, BSD too");
	CHECK(ask_answer(qs[0], {}, "something else") == "something else");
	CHECK(ask_answer(qs[0], { 9 }, "").empty());
	const auto line = ed::Json::parse(question_response_line("r7", input, { { "Which approach?", "Patch Raven" }, { "Which platforms?", "Windows, Linux" } }));
	CHECK(line.has_value());
	const ed::Json& response = (*line)["response"];
	CHECK((*line)["type"].as_string() == "control_response" && response["request_id"].as_string() == "r7");
	const ed::Json& answer = response["response"];
	CHECK(answer["behavior"].as_string() == "allow");
	CHECK(answer["updatedInput"]["questions"].size() == 2); // the input goes back whole
	CHECK(answer["updatedInput"]["answers"]["Which approach?"].as_string() == "Patch Raven");
	CHECK(answer["updatedInput"]["answers"]["Which platforms?"].as_string() == "Windows, Linux");
	// an empty answer is left out
	const auto partial = ed::Json::parse(question_response_line("r8", input, { { "Which approach?", "" }, { "Which platforms?", "macOS" } }));
	CHECK(!(*partial)["response"]["response"]["updatedInput"]["answers"].has("Which approach?"));
}

void test_run_targets() {
	using namespace ed::run;
	using ed::Json;
	// YAML subset: maps, lists, "- key: value" items, flow lists, quotes, comments, anchors
	const Json y = parse_yaml(R"(# compose
services:
  api:
    build: ./backend   # the service
    ports:
      - "8080:80"
      - 9090:9090
    volumes:
      - ./backend:/app
      - data:/var/lib/data
      - type: bind
        source: ./config
        target: /etc/api
    depends_on: [db, cache]
    healthcheck:
      test: ["CMD", "curl", "-f", "http://localhost"]
  db:
    image: 'postgres:16'
    environment:
      POSTGRES_PASSWORD: "x # not a comment"
volumes:
  data: {}
)");
	CHECK(y["services"]["api"]["build"].as_string() == "./backend");
	CHECK(y["services"]["api"]["ports"].size() == 2);
	CHECK(y["services"]["api"]["ports"][0].as_string() == "8080:80");
	CHECK(y["services"]["api"]["volumes"][2]["target"].as_string() == "/etc/api");
	CHECK(y["services"]["api"]["depends_on"][1].as_string() == "cache");
	CHECK(y["services"]["db"]["image"].as_string() == "postgres:16");
	CHECK(y["services"]["db"]["environment"]["POSTGRES_PASSWORD"].as_string() == "x # not a comment");
	CHECK(y["volumes"]["data"].is_object());

	// services from the YAML, an override merged (ports added, image replaced)
	const auto services = compose_services_from_yaml(
		{ std::string(R"(services:
  api:
    build: ./backend
    ports: ["8080:80"]
    volumes:
      - ./backend:/app
      - data:/var/lib/data
      - type: bind
        source: ./config
        target: /etc/api
    healthcheck:
      test: ["CMD", "true"]
  db:
    image: postgres:16
)"),
			std::string(R"(services:
  api:
    ports:
      - "5005:5005"
)") },
		"/w/proj");
	CHECK(services.size() == 2);
	const ComposeService& api = services[0].name == "api" ? services[0] : services[1];
	CHECK(api.ports.size() == 2 && api.ports[1] == "5005:5005");
	CHECK(api.volumes.size() == 2); // the named volume has no host path
	CHECK(api.volumes[0].host == "/w/proj/backend" && api.volumes[0].container == "/app");
	CHECK(api.volumes[1].host == "/w/proj/config" && api.volumes[1].container == "/etc/api");
	CHECK(api.healthcheck);

	// `docker compose config --format json`: long syntax everywhere
	const auto config = Json::parse(R"({"name":"proj","services":{"web":{"build":{"context":"/w/proj/web"},
		"ports":[{"mode":"ingress","target":3000,"published":"3001","protocol":"tcp"}],
		"volumes":[{"type":"bind","source":"/w/proj/web/src","target":"/usr/src/app/src"},{"type":"volume","source":"cache","target":"/cache"}],
		"depends_on":{"api":{"condition":"service_healthy"}}}}})");
	CHECK(config.has_value());
	const auto web = compose_services(*config, "/w/proj");
	CHECK(web.size() == 1 && web[0].build == "/w/proj/web" && web[0].ports[0] == "3001:3000");
	CHECK(web[0].volumes.size() == 1 && web[0].depends_on.size() == 1 && web[0].depends_on[0] == "api");

	// a container's path on the host: the longest volume wins
	const std::vector<Volume> vols = { { "/w/proj/backend", "/app" }, { "/w/proj/shared", "/app/shared" } };
	CHECK(host_path("/app/internal/x.go", vols) == "/w/proj/backend/internal/x.go");
	CHECK(host_path("/app/shared/util.go", vols) == "/w/proj/shared/util.go");
	CHECK(host_path("/application/x.go", vols).empty());
	CHECK(host_path("/etc/x", vols).empty());

	// docker compose ps: one object per line (and an array)
	const auto ps = parse_compose_ps(
		"{\"Service\":\"api\",\"State\":\"running\",\"Health\":\"healthy\",\"ExitCode\":0,\"Publishers\":[{\"URL\":\"0.0.0.0\",\"TargetPort\":80,\"PublishedPort\":8080},{\"URL\":\"::\",\"TargetPort\":80,\"PublishedPort\":8080}]}\n"
		"{\"Service\":\"worker\",\"State\":\"exited\",\"ExitCode\":2,\"Publishers\":[]}\n");
	CHECK(ps.size() == 2 && ps[0].health == "healthy" && ps[0].ports.size() == 1 && ps[0].ports[0] == "8080->80");
	CHECK(ps[1].state == "exited" && ps[1].exit_code == 2);
	CHECK(parse_compose_ps(R"([{"Service":"db","State":"running"}])").size() == 1);

	// detection on a fake tree: compose (+ override), a Go module with two mains, Spring Boot
	// with Maven (wrapper) and Gradle (application plugin)
	std::map<std::string, std::string> tree = {
		{ "/w/p/docker-compose.yml", "services:\n  api:\n    build: .\n    volumes:\n      - ./:/app\n  db:\n    image: postgres\n" },
		{ "/w/p/docker-compose.override.yml", "services:\n  api:\n    ports: [\"8080:8080\"]\n" },
		{ "/w/p/go.mod", "module example.com/p\n" },
		{ "/w/p/main.go", "package main\n\nfunc main() {}\n" },
		{ "/w/p/.env", "PORT=8080\n# c\nexport DB_URL='postgres://x'\n" },
		{ "/w/p/cmd/worker/main.go", "// worker\npackage main\nfunc main() {}\n" },
		{ "/w/p/internal/lib.go", "package internal\nfunc main() {}\n" },
		{ "/w/p/svc/pom.xml", "<project><build><plugins><plugin><artifactId>spring-boot-maven-plugin</artifactId></plugin></plugins></build></project>" },
		{ "/w/p/svc/mvnw", "#!/bin/sh" },
		{ "/w/p/tool/build.gradle.kts", "plugins { application }\napplication { mainClass.set(\"x.Main\") }\n" },
		{ "/w/p/tool/gradlew", "#!/bin/sh" },
	};
	auto list = [&](const ed::fs::path& dir) {
		std::vector<std::pair<std::string, bool>> out;
		const std::string prefix = dir.generic_string() + "/";
		std::set<std::string> seen;
		for (const auto& [path, text] : tree) {
			if (!path.starts_with(prefix)) continue;
			const std::string rest = path.substr(prefix.size());
			const size_t slash = rest.find('/');
			const std::string name = rest.substr(0, slash);
			if (seen.insert(name).second) out.emplace_back(name, slash != std::string::npos);
		}
		return out;
	};
	auto read = [&](const ed::fs::path& file) -> std::optional<std::string> {
		const auto it = tree.find(file.generic_string());
		if (it == tree.end()) return std::nullopt;
		return it->second;
	};
	const auto targets = detect("/w/p", list, read, {}, false);
	auto by_name = [&](const std::string& name) -> const Target* {
		for (const Target& t : targets) {
			if (t.name == name) return &t;
		}
		return nullptr;
	};
	const Target* all = by_name("all services (compose)");
	const Target* api_t = by_name("api");
	CHECK(all && all->kind == Target::Kind::ComposeAll && all->compose_files.size() == 2);
	CHECK(api_t && api_t->service == "api" && api_t->ports.size() == 1 && api_t->ports[0] == "8080:8080");
	CHECK(api_t && api_t->volumes.size() == 1 && api_t->volumes[0].host == "/w/p" && api_t->volumes[0].container == "/app");
	const Target* go_root = by_name("go run .");
	const Target* go_worker = by_name("go run ./cmd/worker");
	CHECK(go_root && go_root->argv == std::vector<std::string>({ "go", "run", "." }) && go_root->cwd == "/w/p");
	CHECK(go_root && go_root->env.size() == 2 && go_root->env[1] == "DB_URL=postgres://x");
	CHECK(go_worker != nullptr);
	CHECK(!by_name("go run ./internal")); // package internal: no main
	const Target* maven = by_name("mvnw spring-boot:run (svc)");
	CHECK(maven && maven->argv.size() == 2 && maven->argv[0] == "/w/p/svc/mvnw" && maven->argv[1] == "spring-boot:run");
	const Target* gradle = by_name("gradlew run (tool)");
	CHECK(gradle && gradle->argv.back() == "run" && gradle->argv[0] == "/w/p/tool/gradlew");
	// Windows: the .cmd / .bat wrappers
	tree["/w/p/svc/mvnw.cmd"] = "@echo off";
	const auto win = detect("/w/p", list, read, {}, true);
	CHECK(std::any_of(win.begin(), win.end(), [](const Target& t) { return t.kind == Target::Kind::Maven && t.argv[0].ends_with("mvnw.cmd"); }));
	// docker compose config, when docker answers, wins over the YAML
	const auto with_docker = detect("/w/p", list, read, [&](const std::vector<ed::fs::path>& files) -> std::optional<Json> {
		CHECK(files.size() == 2);
		return config;
	}, false);
	CHECK(std::any_of(with_docker.begin(), with_docker.end(), [](const Target& t) { return t.service == "web"; }));

	// [[run]] targets, .env, a command line
	const auto user = user_targets(R"(
[editor]
tab_size = 4
[[run]]
name = "dev server"
command = "npm run dev -- --port 3000"
cwd = "web"
env = ["NODE_ENV=development"]
[[run]]
command = ["make", "run"]
)", "/w/p");
	CHECK(user.size() == 2 && user[0].name == "dev server" && user[0].argv.size() == 6 && user[0].cwd == "/w/p/web");
	CHECK(user[0].env.size() == 1 && user[1].name == "make" && user[1].argv[1] == "run");
	CHECK(split_command(R"(sh -c "echo 'a b'" x)") == std::vector<std::string>({ "sh", "-c", "echo 'a b'", "x" }));
	CHECK(parse_dotenv("A=1\nB=\"two words\"\nC=x # note\n  \n#x=1\n") == std::vector<std::string>({ "A=1", "B=two words", "C=x" }));

	// log lines -> places
	auto go_panic = log_locations("\t/app/internal/handler.go:42 +0x1d");
	CHECK(go_panic.size() == 1 && go_panic[0].path == "/app/internal/handler.go" && go_panic[0].line == 42);
	auto go_err = log_locations("main.go:10:5: undefined: foo");
	CHECK(go_err.size() == 1 && go_err[0].column == 5);
	auto frame = log_locations("\tat com.acme.api.PlanController.create(PlanController.java:87) ~[classes/:na]");
	CHECK(frame.size() == 1 && frame[0].path == "PlanController.java" && frame[0].line == 87 && frame[0].java_class == "com.acme.api.PlanController");
	CHECK(java_source_path(frame[0]) == "com/acme/api/PlanController.java");
	auto inner = log_locations("at com.acme.Outer$Inner.run(Outer.java:5)");
	CHECK(inner.size() == 1 && java_source_path(inner[0]) == "com/acme/Outer.java");
	auto kotlin = log_locations("e: file:///C:/w/app/src/Main.kt:12:3 Unresolved reference");
	CHECK(kotlin.size() == 1 && kotlin[0].path == "C:/w/app/src/Main.kt" && kotlin[0].line == 12 && kotlin[0].column == 3);
	CHECK(log_locations("GET http://example.com:8080/x 200").empty());
	CHECK(log_locations("Started Application in 2.1 seconds").empty());
	CHECK(without_timestamp("api-1  | 2026-11-24T18:00:01.123456789Z listening on :8080") == "api-1  | listening on :8080");
	CHECK(without_timestamp("2026-11-24T18:00:01Z hello") == "hello");
	CHECK(without_timestamp("plain line") == "plain line");
}

void test_docker() {
	using namespace ed::run;
	// docker ps -a --format '{{json .}}'
	const std::string ps =
		R"j({"Command":"\"/app\"","ID":"a1b2c3d4e5f6","Image":"shop-api","Labels":"com.docker.compose.project=shop,com.docker.compose.project.config_files=/w/shop/a.yml,/w/shop/b.yml,com.docker.compose.project.working_dir=/w/shop,com.docker.compose.service=api","Names":"shop-api-1","Ports":"0.0.0.0:8080->80/tcp, [::]:8080->80/tcp, 9090/tcp","RunningFor":"3 minutes ago","State":"running","Status":"Up 3 minutes (healthy)"})j" "\n"
		R"j({"ID":"0f0f0f0f0f0f","Image":"postgres:16","Labels":"","Names":"pg","Ports":"","RunningFor":"2 hours ago","State":"exited","Status":"Exited (137) 2 hours ago"})j" "\r\n"
		"not json\n"
		R"j({"ID":"777777777777","Image":"ghcr.io/acme/worker:1","Labels":"com.docker.compose.project=shop","Names":"shop-worker-1","Ports":"0.0.0.0:7000-7001->7000-7001/tcp","State":"running","Status":"Up 5 seconds (health: starting)"})j" "\n";
	const auto cs = parse_docker_ps(ps);
	CHECK(cs.size() == 3);
	CHECK(cs[0].name == "shop-api-1" && cs[0].project == "shop" && cs[0].service == "api" && cs[0].project_dir == "/w/shop");
	CHECK(cs[0].labels.at("com.docker.compose.project.config_files") == "/w/shop/a.yml,/w/shop/b.yml");
	CHECK(cs[0].health == "healthy" && cs[0].live() && !cs[0].problem());
	CHECK(cs[0].ports.size() == 1 && cs[0].ports[0] == "8080->80/tcp" && cs[0].host_ports == std::vector<int>{ 8080 });
	CHECK(cs[1].state == "exited" && cs[1].exit_code == 137 && cs[1].problem() && cs[1].project.empty());
	CHECK(cs[2].health == "starting" && cs[2].host_ports == std::vector<int>{ 7000 });
	CHECK(cs[1].rank() < cs[2].rank() && cs[2].rank() < cs[0].rank());
	CHECK(health_of("Up 1 second (unhealthy)") == "unhealthy" && health_of("Up 2 minutes").empty());
	CHECK(exit_code_of_status("Exited (0) 1 minute ago") == 0 && exit_code_of_status("Up 2 minutes") == -1);
	std::vector<const Container*> group = { &cs[0], &cs[2] };
	CHECK(group_summary("shop", group) == "shop (2) \xC2\xB7 1 healthy \xC2\xB7 1 starting");
	// docker stats --no-stream --format '{{json .}}'
	const auto st = parse_docker_stats(
		R"j({"BlockIO":"0B / 0B","CPUPerc":"0.53%","Container":"a1b2c3d4e5f6","ID":"a1b2c3d4e5f6","MemPerc":"0.52%","MemUsage":"41.2MiB / 7.6GiB","Name":"shop-api-1","NetIO":"1kB / 0B","PIDs":"9"})j" "\n"
		R"j({"CPUPerc":"--","ID":"x","MemUsage":"-- / --","Name":"--"})j" "\n");
	CHECK(st.size() == 1 && st[0].cpu == "0.53%" && st[0].memory == "41.2MiB / 7.6GiB" && st[0].name == "shop-api-1");
	// docker events --format '{{json .}}'
	auto e = parse_docker_event(
		R"j({"status":"die","id":"a1b2","from":"shop-api","Type":"container","Action":"die","Actor":{"ID":"a1b2","Attributes":{"exitCode":"1","name":"shop-api-1","com.docker.compose.project":"shop"}},"scope":"local","time":1})j");
	CHECK(e && e->action == "die" && e->exit_code == 1 && e->name == "shop-api-1" && e->project == "shop" && changes_list(*e));
	e = parse_docker_event(R"j({"Type":"container","Action":"health_status: unhealthy","Actor":{"ID":"a1b2","Attributes":{"name":"x"}}})j");
	CHECK(e && e->action == "health_status" && e->health == "unhealthy" && changes_list(*e));
	e = parse_docker_event(R"j({"Type":"container","Action":"exec_start: sh -c ls","Actor":{"ID":"a1b2","Attributes":{}}})j");
	CHECK(e && !changes_list(*e));
	CHECK(!parse_docker_event("garbage"));
	// docker inspect: bind mounts (Docker Desktop's host paths mapped back), named volumes left out
	const auto mounts = parse_inspect_mounts(
		R"j([{"Id":"a1","Mounts":[{"Type":"bind","Source":"/run/desktop/mnt/host/c/work/shop/api","Destination":"/app"},)j"
		R"j({"Type":"volume","Name":"pg","Source":"/var/lib/docker/volumes/pg/_data","Destination":"/var/lib/postgresql/data"},)j"
		R"j({"Type":"bind","Source":"/host_mnt/Users/me/shop/conf","Destination":"/etc/shop"}]}])j");
	CHECK(mounts.size() == 2 && mounts[0].host == "C:/work/shop/api" && mounts[0].container == "/app");
	CHECK(mounts[1].host == "/Users/me/shop/conf");
	CHECK(host_path("/app/src/main/java/com/acme/Api.java", mounts) == "C:/work/shop/api/src/main/java/com/acme/Api.java");
	// commands
	CHECK(docker_command_kind("docker build -t api .") == DockerCommand::Build);
	CHECK(docker_command_kind("cd backend && docker buildx build --platform linux/amd64 -t x .") == DockerCommand::Build);
	CHECK(docker_command_kind("docker compose build api") == DockerCommand::Build);
	CHECK(docker_command_kind("docker-compose -f a.yml up -d --build") == DockerCommand::Build);
	CHECK(docker_command_kind("docker compose up -d") == DockerCommand::Up);
	CHECK(docker_command_kind("docker --context remote run --rm -p 8080:80 nginx") == DockerCommand::Run);
	CHECK(docker_command_kind("docker start pg") == DockerCommand::Start);
	CHECK(docker_command_kind("docker ps -a") == DockerCommand::None);
	CHECK(docker_command_kind("echo 'docker build .'") == DockerCommand::None);
	DockerLaunch l = docker_launch("cd /w/shop && docker compose -p shop up -d --build api worker", "/home/me");
	CHECK(l.kind == DockerCommand::Up && l.compose && l.build && l.cwd == "/w/shop" && l.project == "shop");
	CHECK(l.services == std::vector<std::string>({ "api", "worker" }));
	l = docker_launch("docker build -t x . && docker run -d --name api -p 8080:80 x", "/w");
	CHECK(l.kind == DockerCommand::Run && l.name == "api" && l.build);
	l = docker_launch("sudo docker start pg redis", "/w");
	CHECK(l.kind == DockerCommand::Start && l.services == std::vector<std::string>({ "pg", "redis" }));
	l = docker_launch("cd infra; docker compose --project-directory ../stack up", "/w");
	CHECK(l.kind == DockerCommand::Up && l.cwd == "/w/infra/../stack");
	CHECK(compose_project_name("/home/me/My Shop.v2/") == "myshopv2");
	std::string cwd = "/repo";
	CHECK(ed::session::match_build("cd api && docker compose up -d --build", ed::session::BuildLog::patterns(), cwd) == "docker compose up -d --build" && cwd == "/repo/api");
	cwd = "/repo";
	CHECK(ed::session::match_build("docker compose up -d", ed::session::BuildLog::patterns(), cwd).empty());
	// BuildKit, plain progress, running
	const std::string running =
		"#0 building with \"default\" instance using docker driver\n"
		"#1 [internal] load build definition from Dockerfile\n#1 DONE 0.0s\n"
		"#4 [build 1/4] FROM docker.io/library/golang:1.22@sha256:abc\n#4 DONE 0.1s\n"
		"#5 [build 2/4] WORKDIR /app\n#5 CACHED\n"
		"#6 [build 3/4] COPY . .\n#6 DONE 0.3s\n"
		"#7 [build 4/4] RUN go build -o /out/api ./cmd/api\n#7 0.512 go: downloading x\n"
		"#8 [stage-1 1/2] FROM gcr.io/distroless/base\n#8 CACHED\n";
	BuildProgress p = parse_build_progress(running);
	CHECK(p.docker && !p.failed && p.total == 6 && p.step == 4 && p.cached == 2);
	CHECK(p.current == "[build 4/4] RUN go build -o /out/api ./cmd/api");
	CHECK(p.summary() == "step 5/6 \xC2\xB7 cached 2");
	// BuildKit, failed: the step, its own error, the Dockerfile's line
	const std::string failed = running +
		"#7 1.904 ./cmd/api/main.go:12:2: undefined: serve\n"
		"#7 ERROR: process \"/bin/sh -c go build -o /out/api ./cmd/api\" did not complete successfully: exit code: 1\n"
		"------\n > [build 4/4] RUN go build -o /out/api ./cmd/api:\n1.904 ./cmd/api/main.go:12:2: undefined: serve\n------\n"
		"Dockerfile:9\n--------------------\n   8 |     COPY . .\n   9 | >>> RUN go build -o /out/api ./cmd/api\n--------------------\n"
		"ERROR: failed to solve: process \"/bin/sh -c go build -o /out/api ./cmd/api\" did not complete successfully: exit code: 1\n";
	p = parse_build_progress(failed);
	CHECK(p.failed && p.failed_step == "[build 4/4] RUN go build -o /out/api ./cmd/api");
	CHECK(p.dockerfile == "Dockerfile" && p.dockerfile_line == 9);
	CHECK(p.error.starts_with("./cmd/api/main.go:12:2: undefined: serve\n") && p.error.find("did not complete successfully") != std::string::npos);
	CHECK(ed::session::judge(failed, false, 0) == ed::session::Build::State::Failed);
	// BuildKit, tty (compose): "=> CACHED [api build 2/3]", "=> ERROR [api build 3/3]"
	p = parse_build_progress(" => [api build 1/3] FROM docker.io/library/node:20  0.1s\n => CACHED [api build 2/3] WORKDIR /app  0.0s\n"
		" => ERROR [api build 3/3] RUN npm ci  2.3s\n------\n > [api build 3/3] RUN npm ci:\n2.101 npm ERR! missing package-lock.json\n------\n"
		"failed to solve: process \"/bin/sh -c npm ci\" did not complete successfully: exit code: 1\n");
	CHECK(p.docker && p.failed && p.total == 3 && p.cached == 1 && p.failed_step == "[api build 3/3] RUN npm ci");
	CHECK(p.error.starts_with("npm ERR! missing package-lock.json"));
	// the legacy builder
	p = parse_build_progress("Step 1/3 : FROM alpine\n ---> abc\nStep 2/3 : RUN apk add x\n ---> Using cache\n ---> def\n"
		"Step 3/3 : RUN make\n ---> Running in 123\nmake: *** No targets.  Stop.\n"
		"The command '/bin/sh -c make' returned a non-zero code: 2\n");
	CHECK(p.docker && p.failed && p.total == 3 && p.step == 2 && p.cached == 1 && p.failed_step == "Step 3/3 : RUN make");
	CHECK(p.error.find("No targets") != std::string::npos);
	CHECK(!parse_build_progress("go: downloading x\nok  example.com/api\n").docker);
}

void test_changes_diagnosis() {
	using namespace ed::session;
	// a session above its repositories (~/dev): home's subfolders are places, home itself is not
	CHECK(!never_a_place("C:/Users/jane.doe/dev/acme-backend", "C:/Users/jane.doe"));
	CHECK(!never_a_place("C:/Users/jane.doe/dev", "C:/Users/jane.doe"));
	CHECK(never_a_place("C:/Users/jane.doe", "C:/Users/jane.doe"));
	ChangesDiagnosis d;
	d.session = "k1";
	d.cwd = "C:/Users/g/dev";
	d.home = "C:/Users/g";
	ChangesDiagnosis::Touched t;
	t.raw = "/c/Users/g/dev/api/src/A.java";
	t.normalized = "C:/Users/g/dev/api/src/A.java";
	t.why = "edited by an agent";
	t.toplevel = "C:/Users/g/dev/api";
	t.place = "C:/Users/g/dev/api";
	d.touched.push_back(t);
	ChangesDiagnosis::Group g;
	g.root = "C:/Users/g/dev/api";
	g.branch = "fix/ISSUE-1";
	g.files = 3;
	d.groups.push_back(g);
	const std::string r = diagnosis_report(d);
	CHECK(r.find("C:/Users/g/dev/api/src/A.java") != std::string::npos);
	CHECK(r.find("place: C:/Users/g/dev/api") != std::string::npos);
	CHECK(r.find("files in the list 3") != std::string::npos);
	// no own group, nothing picked: every group is shown (not only the first)
	CHECK(r.find("every group is shown") != std::string::npos);
	d.groups[0].own = true;
	CHECK(diagnosis_report(d).find("ONE group is shown") != std::string::npos);
	ChangesDiagnosis empty;
	CHECK(diagnosis_report(empty).find("TOUCHED (0)") != std::string::npos);
}

void test_ci() {
	using namespace ed::ci;
	using ed::Json;
	// remotes
	Remote r = parse_remote("git@gitlab.acme.io:group/sub/repo.git", { "gitlab.acme.io" });
	CHECK(r.forge == Forge::GitLab && r.host == "gitlab.acme.io" && r.path == "group/sub/repo" && r.encoded() == "group%2Fsub%2Frepo");
	r = parse_remote("ssh://git@code.corp:2222/team/mono.git", { "code.corp" });
	CHECK(r.forge == Forge::GitLab && r.host == "code.corp" && r.path == "team/mono");
	r = parse_remote("https://user@github.com/owner/repo.git");
	CHECK(r.forge == Forge::GitHub && r.path == "owner/repo" && r.web() == "https://github.com/owner/repo");
	CHECK(parse_remote("https://code.corp/team/x").forge == Forge::None);
	CHECK(parse_remote("/local/path").forge == Forge::None);
	const auto hosts = config_hosts("git_protocol: ssh\nhosts:\n    gitlab.com:\n        token: x\n    code.corp:\n        api_host: code.corp\n        token: y\nother: 1\n");
	CHECK(hosts.size() == 2 && hosts[0] == "gitlab.com" && hosts[1] == "code.corp");
	const auto gh_hosts = config_hosts("github.com:\n    user: me\nghe.corp:\n    user: me\n");
	CHECK(gh_hosts.size() == 2 && gh_hosts[1] == "ghe.corp");
	// statuses
	CHECK(status_of("completed", "failure") == Status::Failed && status_of("in_progress") == Status::Running && status_of("manual") == Status::Manual);
	CHECK(status_of("waiting_for_resource") == Status::Pending && terminal(Status::Manual) && !terminal(Status::Running));
	// GitLab's pipelines list: GraphQL (stages, title, who, warnings), the duration never "now - created"
	{
		const std::string q = gl_pipelines_query("g/mono", 20, "abc\"d", "finished", "feat/x");
		CHECK(q.find("fullPath: \"g/mono\"") != std::string::npos && q.find("after: \"abc\\\"d\"") != std::string::npos);
		CHECK(q.find("scope: FINISHED") != std::string::npos && q.find("ref: \"feat/x\"") != std::string::npos);
		const auto j = Json::parse(R"({"data":{"project":{"pipelines":{"pageInfo":{"endCursor":"c2","hasNextPage":true},"nodes":[
			{"id":"gid://gitlab/Ci::Pipeline/459483","status":"SUCCESS","ref":"feat/a","sha":"2c550d91aa","source":"PUSH","duration":1063,"path":"/g/mono/-/pipelines/459483",
			 "detailedStatus":{"group":"success-with-warnings"},"user":{"username":"gm","name":"G M"},"commit":{"title":"guia rapido"},
			 "stages":{"nodes":[{"name":"build","detailedStatus":{"group":"success"}},{"name":"test","detailedStatus":{"group":"failed"}},{"name":"deploy","detailedStatus":{"group":"skipped"}}]}},
			{"id":"gid://gitlab/Ci::Pipeline/459480","status":"FAILED","ref":"feat/a","detailedStatus":{"group":"failed"},"stages":{"nodes":[]}}]}}}})");
		CHECK(j.has_value());
		PipelinePage page = gl_pipelines_page(*j, "https://gl");
		mark_latest(page.items);
		CHECK(page.more && page.cursor == "c2" && page.items.size() == 2);
		const Node& p0 = page.items[0];
		CHECK(p0.id == 459483 && p0.status == Status::Success && p0.warnings && p0.title == "guia rapido" && p0.user_name == "G M");
		CHECK(p0.url == "https://gl/g/mono/-/pipelines/459483" && p0.duration == 1063 && p0.children.size() == 3);
		CHECK(p0.children[1].status == Status::Failed && p0.children[2].status == Status::Skipped);
		CHECK(p0.latest && !page.items[1].latest && page.items[1].status == Status::Failed);
		CHECK(!gl_pipelines_page(*Json::parse(R"({"errors":[{"message":"bad field"}]})"), "").error.empty());
		// REST's list: no duration, no start: no time at all (it was "1049h 40m")
		const Node old = gl_pipeline(*Json::parse(R"({"id":1,"status":"success","created_at":"2026-10-01T10:00:00Z"})"));
		CHECK(old.duration == 0.0);
		const Node ended = gl_pipeline(*Json::parse(R"({"id":2,"status":"success","started_at":"2026-10-01T10:00:00Z","finished_at":"2026-10-01T10:17:43Z"})"));
		CHECK(ended.duration == 1063.0);
		CHECK(clock_text(1063) == "00:17:43" && clock_text(3 * 3600 + 5) == "03:00:05" && clock_text(0).empty());
	}
	// the recursive tree: a parent pipeline, a bridge to a child pipeline (same project), a bridge to another project, a cycle
	std::map<std::string, std::string> api_answers = {
		{ "projects/g%2Fmono/pipelines/100", R"({"id":100,"project_id":7,"status":"failed","ref":"feat/x","web_url":"https://gl/g/mono/-/pipelines/100","duration":754,"source":"push"})" },
		{ "projects/g%2Fmono/pipelines/100/jobs?per_page=100&page=1",
			R"([{"id":3,"name":"unit","stage":"test","status":"failed","allow_failure":false,"duration":30,"failure_reason":"script_failure"},
			    {"id":1,"name":"compile","stage":"build","status":"success","duration":60},
			    {"id":2,"name":"lint","stage":"test","status":"failed","allow_failure":true},
			    {"id":5,"name":"compile","stage":"build","status":"success","duration":61}])" },
		{ "projects/g%2Fmono/pipelines/100/bridges?per_page=100&page=1",
			R"([{"id":4,"name":"trigger-api","stage":"deploy","status":"running","downstream_pipeline":{"id":200,"project_id":7,"status":"running"}},
			    {"id":6,"name":"trigger-web","stage":"deploy","status":"success","downstream_pipeline":{"id":300,"project_id":9,"status":"success"}}])" },
		{ "projects/7/pipelines/200", R"({"id":200,"project_id":7,"status":"running","ref":"feat/x"})" },
		{ "projects/7/pipelines/200/jobs?per_page=100&page=1", R"([{"id":20,"name":"api-test","stage":"test","status":"running"}])" },
		{ "projects/7/pipelines/200/bridges?per_page=100&page=1", R"([{"id":21,"name":"loop","stage":"x","status":"success","downstream_pipeline":{"id":100,"project_id":7}}])" },
		{ "projects/9/pipelines/300", R"({"id":300,"project_id":9,"status":"success"})" },
		{ "projects/9/pipelines/300/jobs?per_page=100&page=1", R"([{"id":30,"name":"web-build","stage":"build","status":"success"}])" },
	};
	Api api = [&](const std::string& endpoint) -> std::optional<Json> {
		const auto it = api_answers.find(endpoint);
		if (it == api_answers.end()) return Json::array();
		return Json::parse(it->second);
	};
	const auto tree = gl_tree(api, "g%2Fmono", 100);
	CHECK(tree.has_value());
	if (tree) {
		CHECK(tree->children.size() == 3 && tree->children[0].name == "build" && tree->children[1].name == "test" && tree->children[2].name == "deploy");
		CHECK(tree->children[0].children.size() == 1 && tree->children[0].children[0].id == 5); // the retried compile: its newest run
		CHECK(tree->children[1].status == Status::Failed);                                    // unit failed (lint allowed to)
		const Node& deploy = tree->children[2];
		CHECK(deploy.status == Status::Running && deploy.children.size() == 2);
		const Node& api_bridge = deploy.children[0];
		CHECK(api_bridge.kind == Node::Kind::Bridge && api_bridge.down_id == 200 && api_bridge.children.size() == 2);
		// the cycle back to 100 is not followed
		bool cycle_stops = true;
		for (const Node& s : api_bridge.children)
			for (const Node& j : s.children)
				if (j.kind == Node::Kind::Bridge && !j.children.empty()) cycle_stops = false;
		CHECK(cycle_stops);
		CHECK(deploy.children[1].down_project == 9 && deploy.children[1].children.size() == 1);
		CHECK(find_job(*tree, 20) && find_job(*tree, 20)->path == "deploy/trigger-api/test/api-test");
		const auto failed = failed_jobs(*tree);
		CHECK(failed.size() == 1 && failed[0]->name == "unit");
		CHECK(verdict(*tree) == "\xE2\x9C\x95 pipeline #100 failed in unit \xC2\xB7 12m 34s");
		CHECK(default_open(tree->children[1]) && !default_open(tree->children[0]) && default_open(deploy));
		CHECK(tree_text(*tree).find("downstream pipeline 200 of project 7") != std::string::npos);
	}
	// GitHub: reusable-workflow jobs nested by name
	const auto view = Json::parse(R"({"databaseId":55,"status":"completed","conclusion":"failure","workflowName":"CI","headBranch":"main","url":"u",
		"createdAt":"2026-11-26T10:00:00Z","updatedAt":"2026-11-26T10:05:00Z",
		"jobs":[{"databaseId":1,"name":"build / compile","status":"completed","conclusion":"success","startedAt":"2026-11-26T10:00:00Z","completedAt":"2026-11-26T10:01:00Z","steps":[{"name":"checkout","number":1,"status":"completed","conclusion":"success"}]},
		        {"databaseId":2,"name":"build / test / unit","status":"completed","conclusion":"failure","steps":[]},
		        {"databaseId":3,"name":"lint","status":"completed","conclusion":"success","steps":[]}]})");
	CHECK(view.has_value());
	if (view) {
		const Node run = gh_run(*view);
		CHECK(run.status == Status::Failed && run.duration == 300 && run.children.size() == 2);
		CHECK(run.children[0].name == "build" && run.children[0].status == Status::Failed && run.children[0].children.size() == 2);
		CHECK(run.children[0].children[1].name == "test" && run.children[0].children[1].children[0].name == "unit");
		CHECK(run.children[0].children[0].children.size() == 1 && run.children[0].children[0].duration == 60);
	}
	// logs
	CHECK(clean_trace("section_start:1700:step_script\r\x1b[0K\x1b[32;1m$ go test\x1b[0;m\n10%\r50%\r100%\nsection_end:1700:step_script\r\x1b[0Kdone\n") == "$ go test\n100%\ndone\n");
	CHECK(tail_lines("a\nb\nc\nd\n", 2) == "c\nd\n");
	// triggers
	Trigger t = trigger_of("cd ../api && git push -u origin feat/x", "/w/mono");
	CHECK(t.kind == Trigger::Kind::Push && t.cwd == "/w/api" && t.ref == "feat/x");
	t = trigger_of("git -C /w/x push origin HEAD:refs/heads/rc", "/w");
	CHECK(t.kind == Trigger::Kind::Push && t.cwd == "/w/x" && t.ref == "rc");
	CHECK(trigger_of("git push --tags", "/w").kind == Trigger::Kind::None);
	CHECK(trigger_of("git status && git log", "/w").kind == Trigger::Kind::None);
	t = trigger_of("glab ci run -b develop --variables DEPLOY:true", "/w");
	CHECK(t.kind == Trigger::Kind::Run && t.forge == Forge::GitLab && t.ref == "develop");
	CHECK(trigger_of("glab ci retry 1234", "/w").kind == Trigger::Kind::Retry);
	CHECK(trigger_of("glab api -X POST projects/:id/pipeline -f ref=main", "/w").kind == Trigger::Kind::Run);
	t = trigger_of("gh workflow run deploy.yml --ref main -f env=qa", "/w");
	CHECK(t.kind == Trigger::Kind::Run && t.forge == Forge::GitHub && t.workflow == "deploy.yml" && t.ref == "main");
	t = trigger_of("gh run rerun 999 --failed", "/w");
	CHECK(t.kind == Trigger::Kind::Retry && t.id == 999);
	// links: what reads or waits on a pipeline
	Link l = link_of("cd ../mono && while ! glab ci status -b feat/x | grep -q success; do sleep 30; done", "", "/w/x");
	CHECK(l.found && !l.loose && l.forge == Forge::GitLab && l.ref == "feat/x" && l.cwd == "/w/mono");
	l = link_of("watch -n 20 glab ci get --pipeline-id 4321", "", "/w");
	CHECK(l.found && l.id == 4321);
	l = link_of("gh run watch 777 --exit-status", "", "/w");
	CHECK(l.found && l.forge == Forge::GitHub && l.id == 777);
	l = link_of("glab api projects/7/pipelines/555/jobs", "", "/w");
	CHECK(l.found && l.id == 555);
	l = link_of("curl -s https://gl.acme.io/g/mono/-/pipelines/888 > /dev/null", "", "/w");
	CHECK(l.found && l.id == 888 && l.forge == Forge::GitLab);
	l = link_of("git push -u origin feat/y", "", "/w");
	CHECK(l.found && l.ref == "feat/y" && !l.loose);
	l = link_of("sleep 600", "Wait for pipeline and run security snapshot", "/w");
	CHECK(l.found && l.loose && l.cwd == "/w");
	CHECK(link_of("sleep 600", "Wait for the CI", "/w").loose);
	CHECK(!link_of("go test ./...", "Run the unit tests", "/w").found);
	CHECK(!link_of("ls city", "Decide the ciphers", "/w").found);
	// a glance and its card
	if (tree) {
		const Glance g = glance(*tree);
		CHECK(g.id == 100 && g.status == Status::Failed && g.stages.size() == 3 && g.stages[1].status == Status::Failed);
		CHECK(g.downstream.size() == 2 && g.downstream[0].name == "trigger-api" && g.downstream[0].total >= 1);
		CHECK(g.running.size() == 1 && g.running[0].name == "api-test");
		CHECK(g.failed.size() == 1 && g.failed[0].name == "unit" && g.log_path == g.failed[0].path);
		Card c;
		c.key = "toolu_1";
		c.repo = "mono";
		c.host = "gl";
		c.g = g;
		c.done = true;
		c.errors = { "svc/a.go:12: undefined: x" };
		CHECK(c.title() == "#100 \xC2\xB7 feat/x \xC2\xB7 mono \xC2\xB7 gl");
		CHECK(c.state() == "failed in unit \xC2\xB7 12m 34s");
		const auto back = card_from(card_json(c));
		CHECK(back && back->key == "toolu_1" && back->g.id == 100 && back->g.status == Status::Failed && back->g.stages.size() == 3 &&
			back->g.downstream.size() == 2 && back->errors.size() == 1 && back->done && back->g.log_path == g.log_path);
		Card w;
		w.waiting = true;
		CHECK(w.state() == "waiting for its pipeline");
	}
	// merge requests
	auto mrs = gl_mrs(*Json::parse(R"([{"iid":12,"project_id":7,"title":"Feat","web_url":"https://gl/g/mono/-/merge_requests/12","author":{"username":"me"},
		"source_branch":"feat/x","target_branch":"develop","state":"opened","draft":true,"has_conflicts":true,"references":{"full":"g/mono!12"},"blocking_discussions_resolved":false}])"));
	CHECK(mrs.size() == 1 && mrs[0].iid == 12 && mrs[0].project_path == "g/mono" && mrs[0].draft && mrs[0].conflicts && mrs[0].unresolved == -1);
	gl_mr_detail(mrs[0], *Json::parse(R"({"iid":12,"project_id":7,"title":"Feat","draft":true,"has_conflicts":true,"source_branch":"feat/x","target_branch":"develop","diverged_commits_count":4,"head_pipeline":{"id":100,"status":"failed"},"description":"Does X"})"));
	gl_approvals(mrs[0], *Json::parse(R"({"approvals_required":2,"approved_by":[{"user":{"username":"a"}}]})"));
	gl_discussions(mrs[0], { *Json::parse(R"([
		{"id":"d1","notes":[{"system":false,"resolvable":true,"resolved":false,"author":{"username":"rev"},"body":"Rename this","created_at":"2026-11-26T10:00:00Z","position":{"new_path":"svc/a.go","new_line":42}},
		                    {"system":false,"resolvable":true,"resolved":false,"author":{"username":"me"},"body":"ok"}]},
		{"id":"d2","notes":[{"system":true,"body":"added 1 commit"}]},
		{"id":"d3","notes":[{"system":false,"resolvable":true,"resolved":true,"author":{"username":"rev"},"body":"fine"}]}])") });
	const MergeRequest& mr = mrs[0];
	CHECK(mr.behind == 4 && mr.pipeline == Status::Failed && mr.approvals == 1 && mr.approvals_required == 2);
	CHECK(mr.threads.size() == 2 && mr.unresolved == 1 && mr.threads[0].path == "svc/a.go" && mr.threads[0].line == 42 && mr.threads[0].notes.size() == 2);
	CHECK(badges(mr) == "Draft \xC2\xB7 \xE2\x9C\x93 1/2 \xC2\xB7 \xF0\x9F\x92\xAC 1 \xC2\xB7 \xE2\x9A\xA0 conflicts \xC2\xB7 \xE2\x9C\x95 pipeline \xC2\xB7 \xE2\x86\x93 4 behind");
	const std::string ctx = context_mr(mr);
	CHECK(ctx.find("`svc/a.go:42`") != std::string::npos && ctx.find("Rename this") != std::string::npos && ctx.find("fine") == std::string::npos);
	CHECK(mr_text(mr, true, true).find("[unresolved] svc/a.go:42") != std::string::npos);
	auto prs = gh_prs(*Json::parse(R"([{"number":5,"title":"T","url":"https://github.com/o/r/pull/5","author":{"login":"me"},"headRefName":"f","baseRefName":"main","isDraft":false,
		"mergeable":"CONFLICTING","reviewDecision":"CHANGES_REQUESTED","latestReviews":[{"author":{"login":"a"},"state":"APPROVED"}],"statusCheckRollup":[{"status":"COMPLETED","conclusion":"SUCCESS"},{"status":"IN_PROGRESS","conclusion":""}]}])"));
	CHECK(prs.size() == 1 && prs[0].project_path == "o/r" && prs[0].conflicts && prs[0].approvals == 1 && prs[0].pipeline == Status::Running);
	gh_threads(prs[0], *Json::parse(R"({"data":{"repository":{"pullRequest":{"reviewThreads":{"nodes":[{"id":"T1","isResolved":false,"path":"a.go","line":3,"comments":{"nodes":[{"author":{"login":"r"},"body":"why?","createdAt":"x"}]}}]}}}}})"));
	CHECK(prs[0].unresolved == 1 && prs[0].threads[0].id == "T1" && prs[0].threads[0].line == 3);
	const Node job = [] { Node j; j.name = "unit"; j.stage = "test"; j.url = "https://gl/j/3"; return j; }();
	Node pipe; pipe.id = 100; pipe.ref = "feat/x";
	const std::string jc = context_job(job, pipe, "/w/mono", "FAIL x\n", { "svc/a.go:42: undefined: y" });
	CHECK(jc.find("`unit`") != std::string::npos && jc.find("svc/a.go:42") != std::string::npos && jc.find("```\nFAIL x\n```") != std::string::npos);
	// words
	CHECK(duration_text(754) == "12m 34s" && duration_text(3720) == "1h 2m" && duration_text(45) == "45s");
	CHECK(iso_seconds("1970-01-01T00:01:00Z") == 60 && iso_seconds("1970-01-01T01:00:00+01:00") == 0 && iso_seconds("2026-11-26T10:00:00.500Z") > 0);
	CHECK(ago("1970-01-01T01:00:00Z", 10800) == "2h ago" && tail_lines("x", 3) == "x" && tail_lines("a\nb", 1) == "b");
	// GitLab's mini graph: the downstream pipelines after the stages; a GitLab without the field: asked without it
	{
		CHECK(gl_pipelines_query("g/m", 20, "", "", "").find("downstream { nodes") != std::string::npos);
		CHECK(gl_pipelines_query("g/m", 20, "", "", "", false).find("downstream") == std::string::npos);
		CHECK(gl_mr_pipelines_query("g/m", 3).find("mergeRequest(iid: \"3\")") != std::string::npos);
		const auto j = Json::parse(R"({"data":{"project":{"pipelines":{"nodes":[{"id":"gid://gitlab/Ci::Pipeline/10","detailedStatus":{"group":"running"},
			"stages":{"nodes":[{"name":"build","detailedStatus":{"group":"success"}}]},
			"downstream":{"nodes":[{"id":"gid://gitlab/Ci::Pipeline/11","path":"/g/api/-/pipelines/11","detailedStatus":{"group":"failed"},"project":{"name":"api","fullPath":"g/api"}}]}}]}}}})");
		const PipelinePage page = gl_pipelines_page(*j, "https://gl");
		CHECK(page.items.size() == 1 && page.items[0].children.size() == 2);
		const Node& d = page.items[0].children[1];
		CHECK(d.kind == Node::Kind::Pipeline && d.id == 11 && d.name == "api" && d.status == Status::Failed && d.url == "https://gl/g/api/-/pipelines/11");
		const auto mj = Json::parse(R"({"data":{"project":{"mergeRequest":{"pipelines":{"nodes":[{"id":"gid://gitlab/Ci::Pipeline/7","ref":"f","detailedStatus":{"group":"success"}},{"id":"gid://gitlab/Ci::Pipeline/6","ref":"f","detailedStatus":{"group":"failed"}}]}}}}})");
		const auto mps = gl_mr_pipelines(*mj, "https://gl");
		CHECK(mps.size() == 2 && mps[0].id == 7 && mps[0].latest && !mps[1].latest);
		// a row made like its tree: the stages' statuses (warnings), the bridges as downstream pipelines
		Node tree;
		tree.id = 10;
		tree.status = Status::Failed;
		tree.duration = 99;
		Node st;
		st.kind = Node::Kind::Stage;
		st.name = "test";
		st.path = "test";
		st.status = Status::Success;
		Node lint;
		lint.kind = Node::Kind::Job;
		lint.name = "lint";
		lint.path = "test/lint";
		lint.status = Status::Failed;
		lint.allow_failure = true;
		st.children.push_back(lint);
		Node br;
		br.kind = Node::Kind::Bridge;
		br.name = "trigger-api";
		br.path = "test/trigger-api";
		br.down_id = 11;
		br.status = Status::Running;
		Node inner;
		inner.kind = Node::Kind::Stage;
		inner.name = "unit";
		inner.path = "test/trigger-api/unit";
		br.children.push_back(inner);
		st.children.push_back(br);
		tree.children.push_back(st);
		Node row = page.items[0];
		sync_row(row, tree);
		CHECK(row.status == Status::Failed && row.duration == 99 && row.children.size() == 2);
		CHECK(row.children[0].warnings && row.children[1].kind == Node::Kind::Pipeline && row.children[1].id == 11 && row.children[1].status == Status::Running);
		CHECK(walk_find(tree, "test/trigger-api/unit") && walk_find(tree, "test/trigger-api/unit")->name == "unit" && walk_find(tree, "test/lint")->name == "lint");
		CHECK(!walk_find(tree, "test/nope") && !walk_find(tree, ""));
	}
	// an MR's files: GitLab's diffs (+/- counted), gh pr diff cut per file, a diff tab's text
	{
		MergeRequest mr;
		std::vector<Json> pages{ *Json::parse(R"([{"old_path":"a.go","new_path":"a.go","diff":"@@ -1,2 +1,2 @@\n-x\n+y\n+z\n ctx\n"},{"old_path":"n.go","new_path":"n.go","new_file":true,"diff":"@@ -0,0 +1 @@\n+new\n"}])") };
		gl_mr_changes(mr, pages);
		CHECK(mr.changes_read && mr.changes.size() == 2 && mr.changes[0].plus == 2 && mr.changes[0].minus == 1 && mr.changes[1].added);
		CHECK(change_diff(mr.changes[1]).starts_with("diff --git a/n.go b/n.go\nnew file mode 100644\n--- /dev/null\n+++ b/n.go\n@@"));
		MergeRequest old;
		gl_mr_changes(old, { *Json::parse(R"({"changes":[{"old_path":"x","new_path":"y","renamed_file":true,"diff":""}]})") });
		CHECK(old.changes.size() == 1 && old.changes[0].renamed && old.changes[0].new_path == "y");
		const auto split = split_diff("diff --git a/a.go b/a.go\nindex 1..2 100644\n--- a/a.go\n+++ b/a.go\n@@ -1 +1 @@\n-a\n+b\ndiff --git a/c.go b/c.go\ndeleted file mode 100644\n--- a/c.go\n+++ /dev/null\n@@ -1 +0,0 @@\n-c\n");
		CHECK(split.size() == 2 && split[0].plus == 1 && split[0].minus == 1 && split[0].diff.starts_with("@@") && split[1].deleted && split[1].minus == 1);
		// reviewers and who approved
		MergeRequest g = gl_mrs(*Json::parse(R"([{"iid":3,"reviewers":[{"username":"ana"},{"username":"bo"}],"created_at":"2026-11-01T00:00:00Z"}])"))[0];
		gl_approvals(g, *Json::parse(R"({"approvals_required":2,"approved_by":[{"user":{"username":"ana"}}]})"));
		CHECK(g.reviewers.size() == 2 && g.approved_by.size() == 1 && g.approved_by[0] == "ana" && g.approvals == 1 && !g.created_at.empty());
		g.changes = mr.changes;
		g.changes_read = true;
		gl_mr_detail(g, *Json::parse(R"({"iid":3,"title":"t","reviewers":[{"username":"ana"}]})"));
		CHECK(g.changes.size() == 2 && g.changes_read && g.approved_by.size() == 1 && g.reviewers.size() == 1);
	}
}

// Permission prompts of every agent (Claude Code 2.1.325's control_request shapes): a background
// agent's can_use_tool (agent_id) outlives the main turn's result; a foreground subagent's and the
// main agent's expire with it; control_cancel_request withdraws one; the same request_id twice is
// one card; an MCP elicitation is a card answered with accept / decline.
void test_background_permissions() {
	using namespace ed::session;
	Conversation c;
	c.apply_line(R"({"type":"system","subtype":"init","session_id":"s1","model":"opus","permissionMode":"default","cwd":"C:/Users/dev/app"})");
	// the main agent launches Backend in the background, and a foreground Explore
	c.apply_line(R"({"type":"assistant","message":{"id":"m1","content":[{"type":"tool_use","id":"ag1","name":"Agent","input":{"description":"Backend work","subagent_type":"backend","run_in_background":true,"prompt":"..."}},{"type":"tool_use","id":"ag2","name":"Agent","input":{"description":"Look around","subagent_type":"Explore","prompt":"..."}}]},"parent_tool_use_id":null})");
	c.apply_line(R"({"type":"system","subtype":"task_started","task_id":"a1b2c3","tool_use_id":"ag1","description":"Backend work","subagent_type":"backend","task_type":"local_agent","is_backgrounded":true})");
	c.apply_line(R"({"type":"system","subtype":"task_started","task_id":"f9e8d7","tool_use_id":"ag2","description":"Look around","subagent_type":"Explore","task_type":"local_agent","is_backgrounded":false})");
	c.apply_line(R"j({"type":"user","message":{"content":[{"type":"tool_result","tool_use_id":"ag1","content":[{"type":"text","text":"Async agent launched successfully.\nagentId: a1b2c3 (internal ID)"}]}]},"parent_tool_use_id":null})j");
	// Backend asks to run a command (a Windows path in it); the main agent and Explore ask too
	c.apply_line(R"({"type":"control_request","request_id":"p-bg","request":{"subtype":"can_use_tool","tool_name":"Bash","display_name":"Bash","input":{"command":"cd C:\\Users\\dev\\app && npm test","description":"Run tests"},"tool_use_id":"toolu_bg1","agent_id":"a1b2c3","permission_suggestions":[{"type":"addRules","rules":[{"toolName":"Bash","ruleContent":"npm test:*"}],"behavior":"allow","destination":"localSettings"}],"decision_reason":"This command requires approval"}})");
	c.apply_line(R"({"type":"control_request","request_id":"p-fg","request":{"subtype":"can_use_tool","tool_name":"Read","input":{"file_path":"C:/secret/x.txt"},"tool_use_id":"toolu_fg1","agent_id":"f9e8d7","blocked_path":"C:/secret/x.txt"}})");
	c.apply_line(R"({"type":"control_request","request_id":"p-main","request":{"subtype":"can_use_tool","tool_name":"Write","input":{"file_path":"C:/Users/dev/app/a.txt","content":"x"},"tool_use_id":"toolu_m1"}})");
	const int bg = c.approval_index("p-bg"), fg = c.approval_index("p-fg"), main = c.approval_index("p-main");
	CHECK(bg >= 0 && fg >= 0 && main >= 0 && c.pending_approvals() == 3);
	const Block& b = c.blocks()[static_cast<size_t>(bg)];
	CHECK(b.agent_id == "a1b2c3" && b.agent == "backend" && b.tool_name == "Bash");
	CHECK(b.tool_arg.find("C:\\Users\\dev\\app") != std::string::npos);
	CHECK(b.text == "This command requires approval" && !b.suggestions_json.empty());
	CHECK(c.blocks()[static_cast<size_t>(fg)].agent == "Explore" && c.blocks()[static_cast<size_t>(main)].agent.empty());
	// the same request again (a replayed frame, initialize's pending_permission_requests): one card
	const size_t n = c.size();
	c.apply_line(R"({"type":"control_request","request_id":"p-bg","request":{"subtype":"can_use_tool","tool_name":"Bash","input":{"command":"npm test"},"tool_use_id":"toolu_bg1","agent_id":"a1b2c3"}})");
	CHECK(c.size() == n);
	// the main turn ends: its own prompt and the foreground subagent's expire; Backend's still waits
	c.apply_line(R"({"type":"result","subtype":"success","is_error":false,"num_turns":2,"duration_ms":9000,"total_cost_usd":0.1,"usage":{"input_tokens":10,"output_tokens":5}})");
	CHECK(c.take_turn_finished());
	CHECK(c.blocks()[static_cast<size_t>(c.approval_index("p-bg"))].answer == Block::Answer::Pending);
	CHECK(c.blocks()[static_cast<size_t>(c.approval_index("p-fg"))].answer == Block::Answer::Expired);
	CHECK(c.blocks()[static_cast<size_t>(c.approval_index("p-main"))].answer == Block::Answer::Expired);
	CHECK(c.pending_approvals() == 1);
	// a teammate the activity does not know asks after the turn: pending too
	c.apply_line(R"({"type":"control_request","request_id":"p-tm","request":{"subtype":"can_use_tool","tool_name":"Edit","input":{"file_path":"C:/w/b.ts"},"tool_use_id":"toolu_tm","agent_id":"qa@team"}})");
	CHECK(c.pending_approvals() == 2 && c.blocks()[static_cast<size_t>(c.approval_index("p-tm"))].agent == "subagent");
	// Claude Code withdraws one
	c.apply_line(R"({"type":"control_cancel_request","request_id":"p-tm"})");
	CHECK(c.blocks()[static_cast<size_t>(c.approval_index("p-tm"))].answer == Block::Answer::Expired && c.pending_approvals() == 1);
	// another turn of the main agent ends while Backend still runs: its prompt survives again
	c.apply_line(R"({"type":"result","subtype":"success","is_error":false,"num_turns":1,"duration_ms":100,"total_cost_usd":0.0,"usage":{"input_tokens":1,"output_tokens":1}})");
	CHECK(c.blocks()[static_cast<size_t>(c.approval_index("p-bg"))].answer == Block::Answer::Pending);
	// an MCP server asks for input
	c.apply_line(R"({"type":"control_request","request_id":"e1","request":{"subtype":"elicitation","mcp_server_name":"jira","message":"Which project?","mode":"form","requested_schema":{"type":"object","properties":{"project":{"type":"string","enum":["WEB","API"]},"notify":{"type":"boolean"},"note":{"type":"string","default":"from the editor"}},"required":["project"]}}})");
	const int el = c.approval_index("e1");
	CHECK(el >= 0 && c.blocks()[static_cast<size_t>(el)].request_kind == "elicitation" && c.blocks()[static_cast<size_t>(el)].tool_name == "MCP jira");
	CHECK(c.blocks()[static_cast<size_t>(el)].tool_arg == "Which project?");
	const auto accept = ed::Json::parse(elicitation_response_line("e1", true, c.blocks()[static_cast<size_t>(el)].input_json));
	CHECK(accept && (*accept)["type"].as_string() == "control_response" && (*accept)["response"]["request_id"].as_string() == "e1");
	CHECK(accept && (*accept)["response"]["response"]["action"].as_string() == "accept");
	CHECK(accept && (*accept)["response"]["response"]["content"]["project"].as_string() == "WEB");
	CHECK(accept && (*accept)["response"]["response"]["content"]["note"].as_string() == "from the editor");
	CHECK(accept && (*accept)["response"]["response"]["content"]["notify"].is_bool());
	const auto decline = ed::Json::parse(elicitation_response_line("e1", false, "{}"));
	CHECK(decline && (*decline)["response"]["response"]["action"].as_string() == "decline" && (*decline)["response"]["response"]["content"].is_null());
	// Backend's answer goes back with its own request id and input
	const auto allow = ed::Json::parse(permission_response_line("p-bg", true, c.blocks()[static_cast<size_t>(c.approval_index("p-bg"))].input_json, "", false));
	CHECK(allow && (*allow)["response"]["response"]["updatedInput"]["command"].as_string() == "cd C:\\Users\\dev\\app && npm test");
	// the process ends: nothing asks any more
	c.settle();
	CHECK(c.pending_approvals() == 0);
}

// A background agent's prompt between turns, as Claude Code 2.1.337 sends it (captured from a real
// `claude -p` run): the main turn has ended ("LAUNCHED"), then the agent's can_use_tool (agent_id)
// comes. Later turns (the other agent's notification, the user's message) must not bury it: after
// each one it is the last block of the chat, still pending, and answered by its request id. The
// control lines go to the log as subtype / id / tool / agent only.
void test_background_prompt_stays_in_sight() {
	using namespace ed::session;
	Conversation c;
	c.apply_line(R"({"type":"system","subtype":"init","cwd":"/private/tmp/bgp/proj","session_id":"14748563-3380-4eb2-9a79-7b931df25585","model":"claude-haiku-5-5","permissionMode":"default"})");
	c.add_user("Launch exactly one background agent");
	c.apply_line(R"({"type":"assistant","message":{"model":"claude-haiku-5-5","id":"msg_011Cht2","type":"message","role":"assistant","content":[{"type":"tool_use","id":"toolu_01Q9UpcecpEKS7fkL5ZkE9qT","name":"Agent","input":{"description":"Touch marker file","subagent_type":"general-purpose","run_in_background":true,"prompt":"Run this exact Bash command and nothing else: touch /tmp/bgp/proj/made.txt"}}]},"parent_tool_use_id":null,"session_id":"14748563-3380-4eb2-9a79-7b931df25585"})");
	c.apply_line(R"({"type":"system","subtype":"background_tasks_changed","tasks":[{"task_id":"abc1534234df7ff53","run_id":"0mxhj07rc-e0283027","task_type":"local_agent","subagent_type":"general-purpose","description":"Touch marker file","start_time":1796905274000}]})");
	c.apply_line(R"({"type":"system","subtype":"task_started","task_id":"abc1534234df7ff53","run_id":"0mxhj07rc-e0283027","tool_use_id":"toolu_01Q9UpcecpEKS7fkL5ZkE9qT","description":"Touch marker file","subagent_type":"general-purpose","is_backgrounded":true,"spawn_depth":1,"task_type":"local_agent"})");
	c.apply_line(R"j({"type":"user","message":{"role":"user","content":[{"tool_use_id":"toolu_01Q9UpcecpEKS7fkL5ZkE9qT","type":"tool_result","content":[{"type":"text","text":"Async agent launched successfully.\nagentId: abc1534234df7ff53 (internal ID - do not mention to user.)"}]}]},"parent_tool_use_id":null})j");
	c.apply_line(R"({"type":"assistant","message":{"id":"msg_2","type":"message","role":"assistant","content":[{"type":"text","text":"LAUNCHED"}]},"parent_tool_use_id":null})");
	c.apply_line(R"({"type":"result","subtype":"success","is_error":false,"num_turns":2,"duration_ms":3105,"total_cost_usd":0.005,"usage":{"input_tokens":4,"output_tokens":259},"result":"LAUNCHED"})");
	CHECK(c.take_turn_finished());
	// the agent's prompt, 0.6 s after the result (the captured frame)
	const auto frame = ed::Json::parse(R"({"type":"control_request","request_id":"89abe1a8-d9f2-487a-a774-ac3f758b47c7","request":{"subtype":"can_use_tool","tool_name":"Bash","display_name":"Bash","input":{"command":"touch /tmp/bgp/proj/made.txt","description":"Create empty file made.txt in /tmp/bgp/proj"},"description":"Create empty file made.txt in /tmp/bgp/proj","permission_suggestions":[{"type":"addRules","rules":[{"toolName":"Bash","ruleContent":"touch /tmp/bgp/proj/made.txt"}],"behavior":"allow","destination":"localSettings"},{"type":"addDirectories","directories":["/tmp/bgp/proj"],"destination":"session"},{"type":"setMode","mode":"acceptEdits","destination":"session"}],"blocked_path":"/tmp/bgp/proj/made.txt","tool_use_id":"toolu_01XRfbnWZ4NvyFn6g1Np1RgU","agent_id":"abc1534234df7ff53"}})");
	CHECK(frame.has_value());
	c.apply(*frame);
	const std::string id = "89abe1a8-d9f2-487a-a774-ac3f758b47c7";
	CHECK(c.pending_approvals() == 1 && c.approval_index(id) == static_cast<int>(c.size()) - 1);
	{
		const Block& b = c.blocks()[static_cast<size_t>(c.approval_index(id))];
		CHECK(b.agent_id == "abc1534234df7ff53" && b.agent == "general-purpose" && b.tool_name == "Bash");
	}
	// what the log says of it: no command, no description
	const std::string logged = control_log_line("in", *frame);
	CHECK(logged == "claude control in: control_request can_use_tool request=" + id + " tool=Bash agent=abc1534234df7ff53");
	CHECK(logged.find("touch") == std::string::npos);
	CHECK(control_log_line("in", *ed::Json::parse(R"({"type":"assistant","message":{}})")).empty());
	// another background agent's notification starts a turn of the main agent; its answer streams in
	c.apply_line(R"({"type":"system","subtype":"task_notification","task_id":"zz9","tool_use_id":"toolu_other","status":"completed","summary":"Other work done"})");
	c.apply_line(R"({"type":"stream_event","event":{"type":"message_start","message":{"id":"msg_3"}},"parent_tool_use_id":null})");
	c.apply_line(R"({"type":"stream_event","event":{"type":"content_block_start","index":0,"content_block":{"type":"text","text":""}},"parent_tool_use_id":null})");
	c.apply_line(R"({"type":"stream_event","event":{"type":"content_block_delta","index":0,"delta":{"type":"text_delta","text":"The other agent finished."}},"parent_tool_use_id":null})");
	c.apply_line(R"({"type":"assistant","message":{"id":"msg_3","type":"message","role":"assistant","content":[{"type":"text","text":"The other agent finished."}]},"parent_tool_use_id":null})");
	CHECK(c.approval_index(id) < static_cast<int>(c.size()) - 1); // under it while the turn runs
	c.apply_line(R"({"type":"result","subtype":"success","is_error":false,"num_turns":1,"duration_ms":7000,"total_cost_usd":0.009,"usage":{"input_tokens":2,"output_tokens":71}})");
	CHECK(c.take_turn_finished());
	// the turn over: the prompt is at the bottom again, still waiting, its card laid out anew
	const int at = c.approval_index(id);
	CHECK(at == static_cast<int>(c.size()) - 1 && c.pending_approvals() == 1);
	CHECK(c.blocks()[static_cast<size_t>(at)].answer == Block::Answer::Pending && c.blocks()[static_cast<size_t>(at)].revision >= 0x80000000u);
	CHECK(c.blocks()[static_cast<size_t>(at) - 1].kind == Block::Kind::Result);
	// the text that was under it keeps its words (the move kept the blocks, only their order changed)
	bool text_kept = false;
	for (const Block& b : c.blocks()) text_kept = text_kept || (b.kind == Block::Kind::Text && b.text == "The other agent finished.");
	CHECK(text_kept);
	// the user's next turn: the same
	c.add_user("and now?");
	c.apply_line(R"({"type":"assistant","message":{"id":"msg_4","type":"message","role":"assistant","content":[{"type":"text","text":"Still waiting."}]},"parent_tool_use_id":null})");
	c.apply_line(R"({"type":"result","subtype":"success","is_error":false,"num_turns":1,"duration_ms":900,"total_cost_usd":0.001,"usage":{"input_tokens":2,"output_tokens":3}})");
	CHECK(c.approval_index(id) == static_cast<int>(c.size()) - 1);
	// the answer goes back by its request id, as Claude Code took it in the captured run
	const auto allow = ed::Json::parse(permission_response_line(id, true, c.blocks()[static_cast<size_t>(c.approval_index(id))].input_json, "", false));
	CHECK(allow && (*allow)["response"]["request_id"].as_string() == id && (*allow)["response"]["response"]["behavior"].as_string() == "allow");
	CHECK(allow && (*allow)["response"]["response"]["updatedInput"]["command"].as_string() == "touch /tmp/bgp/proj/made.txt");
	CHECK(control_log_line("out", *allow) == "claude control out: control_response success request=" + id + " behavior=allow");
	// nothing pending: nothing moves
	c.block(static_cast<size_t>(c.approval_index(id))).answer = Block::Answer::Allowed;
	const size_t before = c.size();
	c.apply_line(R"({"type":"assistant","message":{"id":"msg_5","type":"message","role":"assistant","content":[{"type":"text","text":"Done."}]},"parent_tool_use_id":null})");
	c.apply_line(R"({"type":"result","subtype":"success","is_error":false,"num_turns":1,"duration_ms":900,"total_cost_usd":0.001,"usage":{"input_tokens":2,"output_tokens":3}})");
	CHECK(c.approval_index(id) < static_cast<int>(before));
}

// The configuration folder of before the rename (custom_editor) copied once into odin's
void test_config_migration(const ed::fs::path& root) {
	namespace fs = ed::fs;
	using ed::files::Migration;
	const fs::path base = root / "migration";
	std::error_code ec;
	fs::remove_all(base, ec);
	const fs::path old_dir = base / "custom_editor", new_dir = base / "odin";
	auto put = [](const fs::path& p, const std::string& text) {
		std::error_code e;
		fs::create_directories(p.parent_path(), e);
		CHECK(ed::files::write(p, text));
	};
	// nothing to migrate: nothing done, no folder made
	CHECK(ed::files::migrate_config(old_dir, new_dir) == Migration::NothingToDo);
	CHECK(!fs::exists(new_dir));
	const std::string old_path = ed::files::generic(old_dir);
	put(old_dir / "editor.toml", "theme = \"System\"\n");
	put(old_dir / "keybindings.json", "[]\n");
	put(old_dir / "routines.toml", "[[routine]]\nname = \"nightly\"\n");
	put(old_dir / "inbox.json", "{\"items\":[]}\n");
	put(old_dir / "approval-rules.json", "{\"rules\":[]}\n");
	put(old_dir / "remote-hosts.json", "{\"hosts\":[\"ssh://acme\"]}\n");
	put(old_dir / "claude" / "sessions.txt", "session\tk1\n");
	put(old_dir / "board" / "index.json", "{}\n");
	put(old_dir / "claude-integration.json", "{\"installed\":true,\"version\":\"1.10.0\"}\n");
	put(old_dir / "teammates" / "revi" / "notes.json", "{\"file\":\"" + old_path + "/teammates/revi/notes.md\"}\n");
	put(old_dir / "teammates" / "revi" / "notes.md", "- likes short diffs\n");
	// left behind: logs, endpoints of a running editor, caches, old backups, the generated plugin
	put(old_dir / "logs" / "activity.log", "old log\n");
	put(old_dir / "lsp-logs" / "clangd.log", "x\n");
	put(old_dir / "ipc" / "current.json", "{\"endpoint\":\"/tmp/x.sock\"}\n");
	put(old_dir / "cache" / "big.bin", "x\n");
	put(old_dir / "backup-20261123-124147" / "a.json", "{}\n");
	put(old_dir / "claude-plugin" / ".claude-plugin" / "marketplace.json", "{}\n");
	put(old_dir / "daemon" / "daemon.log", "x\n");

	CHECK(ed::files::migrate_config(old_dir, new_dir) == Migration::Migrated);
	std::string text;
	CHECK(ed::files::read(new_dir / "editor.toml", text) && text == "theme = \"System\"\n");
	for (const char* f : { "keybindings.json", "routines.toml", "inbox.json", "approval-rules.json", "remote-hosts.json", "claude/sessions.txt",
			 "board/index.json", "claude-integration.json", "teammates/revi/notes.md" })
		CHECK(fs::is_regular_file(new_dir / f));
	for (const char* f : { "logs", "lsp-logs", "ipc", "cache", "backup-20261123-124147", "claude-plugin", "daemon/daemon.log" })
		CHECK(!fs::exists(new_dir / f));
	// the paths into the old folder now name the new one
	CHECK(ed::files::read(new_dir / "teammates" / "revi" / "notes.json", text) && text.find(ed::files::generic(new_dir) + "/teammates/revi/notes.md") != std::string::npos &&
		  text.find(old_path + "/") == std::string::npos);
	// the old folder stays as it was (a backup), with a note
	CHECK(fs::is_regular_file(old_dir / "logs" / "activity.log") && fs::is_regular_file(old_dir / "editor.toml"));
	CHECK(ed::files::read(old_dir / "README-MOVED-TO-ODIN.txt", text) && text.find(ed::files::generic(new_dir)) != std::string::npos);
	CHECK(ed::files::read(old_dir / "teammates" / "revi" / "notes.json", text) && text.find(old_path + "/teammates") != std::string::npos);
	// no staging folder left behind
	bool staging = false;
	for (const auto& e : fs::directory_iterator(base, ec)) staging = staging || e.path().filename().string().find(".migrating") != std::string::npos;
	CHECK(!staging);
	// idempotent: once the new folder exists, nothing is copied again (its changes stay)
	put(new_dir / "editor.toml", "theme = \"Light\"\n");
	put(old_dir / "editor.toml", "theme = \"Dark\"\n");
	CHECK(ed::files::migrate_config(old_dir, new_dir) == Migration::NothingToDo);
	CHECK(ed::files::read(new_dir / "editor.toml", text) && text == "theme = \"Light\"\n");
	CHECK(!fs::exists(new_dir / "README-MOVED-TO-ODIN.txt"));

#ifndef _WIN32
	// config_dir(): <XDG_CONFIG_HOME>/odin, migrated from <XDG_CONFIG_HOME>/custom_editor the first time
	const fs::path xdg = base / "xdg";
	put(xdg / "custom_editor" / "recents.txt", "/w/api\n");
	const char* saved = std::getenv("XDG_CONFIG_HOME");
	const std::string saved_value = saved ? saved : "";
	::setenv("XDG_CONFIG_HOME", xdg.string().c_str(), 1);
	const fs::path cfg = ed::files::config_dir();
	CHECK(cfg == xdg / "odin");
	CHECK(ed::files::read(cfg / "recents.txt", text) && text == "/w/api\n");
	CHECK(ed::files::config_dir() == xdg / "odin");
	if (saved) ::setenv("XDG_CONFIG_HOME", saved_value.c_str(), 1);
	else ::unsetenv("XDG_CONFIG_HOME");
#endif
}

// ODIN_* first, CUSTOM_EDITOR_* (an older install's hooks, tests) as the fallback; children get both
void test_brand_env() {
#ifndef _WIN32
	::unsetenv("ODIN_ZZ_TEST");
	::unsetenv("CUSTOM_EDITOR_ZZ_TEST");
	CHECK(ed::brand::env("ZZ_TEST") == nullptr);
	::setenv("CUSTOM_EDITOR_ZZ_TEST", "old", 1);
	CHECK(ed::brand::env("ZZ_TEST") && std::string(ed::brand::env("ZZ_TEST")) == "old");
	::setenv("ODIN_ZZ_TEST", "new", 1);
	CHECK(std::string(ed::brand::env("ZZ_TEST")) == "new");
	ed::brand::unset_env("ZZ_TEST");
	CHECK(ed::brand::env("ZZ_TEST") == nullptr);
	ed::brand::set_env("ZZ_TEST", "both");
	CHECK(std::string(std::getenv("ODIN_ZZ_TEST")) == "both" && std::string(std::getenv("CUSTOM_EDITOR_ZZ_TEST")) == "both");
	ed::brand::unset_env("ZZ_TEST");
#endif
	std::vector<std::string> env;
	ed::brand::push_env(env, "IPC", "/tmp/x.sock");
	CHECK(env.size() == 2 && env[0] == "ODIN_IPC=/tmp/x.sock" && env[1] == "CUSTOM_EDITOR_IPC=/tmp/x.sock");
	CHECK(ed::brand::is_env_entry("ODIN_IPC=/a", "IPC") && ed::brand::is_env_entry("CUSTOM_EDITOR_IPC=/a", "IPC"));
	CHECK(!ed::brand::is_env_entry("ODIN_IPCX=/a", "IPC") && !ed::brand::is_env_entry("IPC=/a", "IPC") && !ed::brand::is_env_entry("ODIN_EVENTS=/a", "IPC"));
}

// the teammate form's Model popup: the entries an engine offers, which one a saved model is, and the
// engine / model surviving a save (the teammate's file) and the workflow form's list fields
void test_model_choices() {
	using namespace ed::team;
	// Claude Code before its handshake listed them: Default (inherit) and its aliases with friendly names
	// (its profile's model_aliases: every engine alike, no engine named in the code)
	const std::vector<std::pair<std::string, std::string>> aliases = { { "fable", "Fable 5.2" }, { "opus", "Opus 5.5" }, { "sonnet", "Sonnet 5.5" }, { "haiku", "Haiku 5.5" } };
	const auto claude0 = model_entries("claude", {}, { "default", "opus", "sonnet", "haiku" }, aliases);
	CHECK(claude0.size() == 5 && claude0[0].value.empty() && claude0[0].label == "Default (inherit)");
	CHECK(claude0[1].value == "fable" && claude0[1].label == "Fable 5.2" && claude0[2].label == "Opus 5.5" && claude0[3].label == "Sonnet 5.5" && claude0[4].label == "Haiku 5.5");
	CHECK(model_entries("claude", {}).size() == 1 && model_entries("other", {}, {}, aliases).size() == 5);
	// as the CLI listed them: its "default" is the inherit entry, its labels win, duplicates dropped
	const std::vector<EngineModel> listed = { { "default", "Default (recommended)", "claude-opus-5-5" }, { "opus", "Opus 5.5", "claude-opus-5-5" },
		{ "fable", "Fable 5.2", "claude-fable-5-2" }, { "claude-opus-4-8", "Opus 4.8", "claude-opus-4-8" }, { "opus", "dup", "" } };
	const auto claude = model_entries("claude", listed, { "default", "opus" });
	CHECK(claude.size() == 4 && claude[1].value == "opus" && claude[3].value == "claude-opus-4-8" && claude[3].label == "Opus 4.8");
	// a label without its version (a logged-out CLI): the version read from the resolved id
	const auto bare = model_entries("claude", { { "opus", "Opus", "claude-opus-5-5" }, { "haiku", "Haiku", "claude-haiku-4-5-20251001" }, { "x", "Custom", "other-id" } });
	CHECK(bare.size() == 4 && bare[1].label == "Opus 5.5" && bare[2].label == "Haiku 4.5" && bare[3].label == "Custom");
	// the saved model preselected: by value, in any case, by label; unknown -> Other… (-1); "" -> Default
	CHECK(model_index(claude, "") == 0 && model_index(claude, "opus") == 1 && model_index(claude, "OPUS") == 1 && model_index(claude, "Fable 5.2") == 2);
	CHECK(model_index(claude, "default") == 0 && model_index(claude, "my-custom-model") == -1);
	CHECK(model_display(claude, "opus") == "Opus 5.5" && model_display(claude, "") == "default model" && model_display(claude, "x-1") == "x-1");
	// an ACP engine: its list read from the engine (names as it gives them), else its profile's models
	const auto codex = model_entries("codex", { { "gpt-5-codex", "GPT-5 Codex", "" }, { "o4-mini", "", "" } });
	CHECK(codex.size() == 3 && codex[1].label == "GPT-5 Codex" && codex[2].label == "o4-mini");
	CHECK(model_entries("gemini", {}).size() == 1); // nothing known: Default and Other… only
	const auto kiro = model_entries("kiro", {}, { "claude-sonnet-4" });
	CHECK(kiro.size() == 2 && kiro[1].value == "claude-sonnet-4" && kiro[1].label == "claude-sonnet-4");
	// the choice persisted: engine: / model: in the teammate's file, read back and preselected again
	Teammate t;
	t.id = "revi";
	t.name = "Revi";
	t.description = "Reviews diffs";
	t.engine = "codex";
	t.model = "gpt-5-codex";
	const auto back = parse_markdown(to_markdown(t));
	CHECK(back && back->engine == "codex" && back->model == "gpt-5-codex" && model_index(codex, back->model) == 1);
	t.engine = "claude";
	t.model = "my-custom-model"; // Other…: the id typed is kept as it is
	const auto custom = parse_markdown(to_markdown(t));
	CHECK(custom && custom->engine == "claude" && custom->model == "my-custom-model" && model_index(claude, custom->model) == -1);
	// an agent of the user's: its own file never gets the editor's keys
	CHECK(to_markdown(t, false).find("engine:") == std::string::npos);
	// the workflow form's list fields
	CHECK((split_list(" READY, APPROVED ,,\nDONE ") == std::vector<std::string>{ "READY", "APPROVED", "DONE" }));
	CHECK((split_list("never force-push, ever\n\nsign commits", false) == std::vector<std::string>{ "never force-push, ever", "sign commits" }));
	CHECK(join_list({ "a", "b" }) == "a, b" && join_list({ "x", "y" }, "\n") == "x\ny" && join_list({}).empty());
}

// a workflow stage's engine / model (the Workflow form): saved in the profile, read back, and what a
// delegation for that stage runs on
void test_stage_engine_model() {
	using namespace ed::team;
	WorkflowProfile p;
	p.summary = "plan, then review";
	WorkflowProfile::Stage plan;
	plan.name = "plan";
	plan.agents = { "planner" };
	WorkflowProfile::Stage review;
	review.name = "Review";
	review.agents = { "revi", "testa" };
	review.loop_with = "fixo";
	review.max_rounds = 3;
	review.engine = "codex";
	review.model = "astra";
	p.stages = { plan, review };
	const auto back = parse_profile(profile_json(p));
	CHECK(back && back->stages.size() == 2);
	CHECK(back->stages[0].engine.empty() && back->stages[0].model.empty());
	CHECK(back->stages[1].engine == "codex" && back->stages[1].model == "astra" && back->stages[1].max_rounds == 3);
	CHECK(profile_json(*back).find("\"engine\":\"codex\"") != std::string::npos);
	CHECK(profile_json(p).find("\"model\":\"\"") == std::string::npos); // unset: not written
	// the override of a stage: named (any case), else the one stage with an override listing the agent
	CHECK(stage_override(*back, "review", "x") && stage_override(*back, "REVIEW", "")->engine == "codex");
	CHECK(!stage_override(*back, "plan", "planner") && !stage_override(*back, "deploy", "revi"));
	CHECK(stage_override(*back, "", "revi") && stage_override(*back, "", "Testa")->model == "astra");
	CHECK(!stage_override(*back, "", "planner"));
	WorkflowProfile two = *back;
	two.stages[0].agents.push_back("revi");
	two.stages[0].engine = "gemini";
	CHECK(!stage_override(two, "", "revi") && stage_override(two, "plan", "revi")->engine == "gemini"); // several: the stage must be named
	// what the delegation runs on: given > stage > teammate > caller
	const RunOn revi{ "", "opus" }; // Claude Code (the session's) with opus
	const RunOn on_stage = delegate_run({}, stage_override(*back, "review", "revi"), revi, "claude");
	CHECK(on_stage.engine == "codex" && on_stage.model == "astra");
	const RunOn given = delegate_run({ "gemini", "" }, stage_override(*back, "review", "revi"), revi, "claude");
	CHECK(given.engine == "gemini" && given.model == "astra");
	const RunOn plain = delegate_run({}, std::nullopt, revi, "claude");
	CHECK(plain.engine == "claude" && plain.model == "opus");
	const RunOn engine_only = delegate_run({}, RunOn{ "codex", "" }, revi, "claude");
	CHECK(engine_only.engine == "codex" && engine_only.model.empty()); // opus is no Codex model
	const RunOn model_only = delegate_run({}, RunOn{ "", "sonnet" }, revi, "claude");
	CHECK(model_only.engine == "claude" && model_only.model == "sonnet");
	CHECK(delegate_run({}, std::nullopt, { "codex", "o4" }, "claude").model == "o4");
	// no caller engine: the default one; a bot's model with no engine of its own belongs to the default engine
	CHECK(delegate_run({}, std::nullopt, { "", "" }, "", "kiro").engine == "kiro");
	CHECK(delegate_run({}, std::nullopt, { "", "" }, "").engine.empty());
	CHECK(delegate_run({}, std::nullopt, { "", "haiku" }, "codex", "claude").engine == "codex" && delegate_run({}, std::nullopt, { "", "haiku" }, "codex", "claude").model.empty());
	CHECK(delegate_run({}, std::nullopt, { "", "haiku" }, "claude", "claude").model == "haiku");
	// Maestro is told about the stages that run elsewhere (none: nothing)
	const std::string note = stage_overrides_prompt(*back);
	CHECK(note.find("stage \"Review\"") != std::string::npos && note.find("codex with model astra") != std::string::npos && note.find("plan") == std::string::npos);
	CHECK(stage_overrides_prompt(p).find("delegate") != std::string::npos);
	WorkflowProfile none;
	CHECK(stage_overrides_prompt(none).empty());
}

// the one-shot "quick prompt" per engine (engine/engine_quick): the command line, the fallback to
// Claude Code, "not available", the answer cleaned
void test_quick_prompt() {
	using namespace ed::engine;
	auto has = [](std::vector<std::string> programs) {
		return [programs](const std::string& p) { return std::find(programs.begin(), programs.end(), p) != programs.end() ? "/bin/" + p : std::string(); };
	};
	auto name = [](const std::string& id) { return id == "claude" ? std::string("Claude") : id == "codex" ? std::string("Codex") : id; };
	auto contains = [](const std::vector<std::string>& v, const std::string& x) { return std::find(v.begin(), v.end(), x) != v.end(); };
	// Claude: haiku on the cheap tier, the prompt on stdin, nothing kept
	const std::vector<std::string> claude = quick_prompt_argv("claude", "hi", Tier::Cheap);
	CHECK(claude.size() > 4 && claude[0] == "claude" && claude[1] == "-p" && claude[2] == "--model" && claude[3] == "haiku");
	CHECK(contains(claude, "--no-session-persistence") && !contains(claude, "hi"));
	CHECK(!contains(quick_prompt_argv("claude", "hi", Tier::Default), "--model"));
	QuickRequest r;
	r.prompt = "the setup";
	r.system_prompt = "review it";
	r.claude_model = "sonnet";
	r.json = true;
	QuickCommand c = quick_command("claude", r, has({ "claude" }), name);
	CHECK(c.error.empty() && c.engine_id == "claude" && c.name == "Claude" && c.input == "the setup" && !c.fell_back());
	CHECK(contains(c.argv, "sonnet") && contains(c.argv, "json") && contains(c.argv, "--system-prompt") && contains(c.argv, "review it"));
	// Codex: codex exec, read-only, the answer in a file, the system prompt before the prompt on stdin
	c = quick_command("codex", r, has({ "codex", "claude" }), name);
	CHECK(c.engine_id == "codex" && c.argv[0] == "codex" && c.argv[1] == "exec" && c.output_file && contains(c.argv, kQuickOutFile));
	CHECK(contains(c.argv, "read-only") && contains(c.argv, "--ephemeral") && c.argv.back() == "-");
	CHECK(c.input.find("review it") == 0 && c.input.find("the setup") != std::string::npos);
	// the prompt as an argument (Antigravity, Kiro, OpenCode), on stdin (Gemini)
	CHECK(quick_prompt_argv("agy", "hi", Tier::Cheap).back() == "hi" && contains(quick_prompt_argv("agy", "hi", Tier::Cheap), "--print"));
	const std::vector<std::string> kiro = quick_prompt_argv("kiro", "hi", Tier::Cheap);
	CHECK(kiro[0] == "kiro-cli" && kiro[1] == "chat" && contains(kiro, "--no-interactive") && kiro.back() == "hi");
	CHECK(quick_prompt_argv("opencode", "hi", Tier::Cheap) == std::vector<std::string>({ "opencode", "run", "hi" }));
	c = quick_command("gemini", r, has({ "gemini" }), name);
	CHECK(c.argv[0] == "gemini" && contains(c.argv, "-p") && c.input.find("the setup") != std::string::npos);
	// a long prompt as an argument is cut
	CHECK(quick_prompt_argv("opencode", std::string(300 * 1024, 'x'), Tier::Cheap).back().size() < 200 * 1024);
	// no one-shot mode (an ACP agent of the user's) or not installed: Claude Code answers
	c = quick_command("my-agent", r, has({ "claude" }), name);
	CHECK(c.error.empty() && c.engine_id == "claude" && c.asked_id == "my-agent" && c.fell_back());
	CHECK(quick_command("codex", r, has({ "claude" }), name).engine_id == "claude");
	// neither: not available, said with the engine's name
	c = quick_command("codex", r, has({}), name);
	CHECK(c.argv.empty() && c.error.find("Not available on Codex") == 0);
	CHECK(quick_command("my-agent", r, has({}), name).error.find("no one-shot mode") != std::string::npos);
	CHECK(quick_command("", r, has({ "claude" }), name).engine_id == "claude");
	// the fallback: the first installed engine with a one-shot mode, not always Claude Code, named
	c = quick_command("my-agent", r, has({ "codex" }), name);
	CHECK(c.error.empty() && c.engine_id == "codex" && c.name == "Codex" && c.fell_back() && c.note.find("Codex answers") != std::string::npos);
	CHECK(quick_command("kiro", r, has({ "opencode", "agy" }), name).engine_id == "agy"); // the built-in order
	// the registry's profiles: the default engine first, a user's command respected
	EngineProfile pc;
	pc.id = "claude";
	pc.command = "/opt/wrap/claude-wrapper";
	EngineProfile px;
	px.id = "codex";
	px.command = "codex-acp";
	px.version_program = "codex";
	EngineProfile pk;
	pk.id = "kiro";
	pk.command = "/opt/kiro/bin/kiro-cli";
	EngineProfile pu;
	pu.id = "my-agent";
	pu.command = "my-agent-acp";
	QuickEnv env;
	env.which = has({ "/opt/wrap/claude-wrapper", "codex", "/opt/kiro/bin/kiro-cli", "my-agent-acp" });
	env.name_of = name;
	env.profiles = { pc, px, pk, pu };
	env.default_id = "kiro";
	c = quick_command("claude", r, env);
	CHECK(c.engine_id == "claude" && c.argv[0] == "/opt/wrap/claude-wrapper" && c.argv[1] == "-p");
	c = quick_command("codex", r, env); // Codex's command is the ACP adapter: `codex exec` runs the CLI
	CHECK(c.engine_id == "codex" && c.argv[0] == "codex" && c.argv[1] == "exec");
	c = quick_command("", r, env); // "" the default engine
	CHECK(c.engine_id == "kiro" && c.argv[0] == "/opt/kiro/bin/kiro-cli" && c.argv[1] == "chat" && !c.fell_back());
	c = quick_command("my-agent", r, env); // no one-shot mode: the default engine answers
	CHECK(c.engine_id == "kiro" && c.fell_back() && c.note.find("no one-shot mode") != std::string::npos);
	env.default_id = "my-agent";
	CHECK(quick_command("my-agent", r, env).engine_id == "claude"); // then the registry's order
	px.command = "/usr/local/bin/codex"; // a user's command that is the codex CLI itself
	CHECK(quick_program(px) == "/usr/local/bin/codex");
	px.command = "/opt/my-codex-acp";
	px.version_program.clear();
	CHECK(quick_program(px) == "codex");
	CHECK(quick_program(pu).empty());
	env.which = has({});
	c = quick_command("codex", r, env);
	CHECK(c.argv.empty() && c.error.find("Not available on Codex") == 0);
	// the answer: escape sequences and Kiro's prompt gone
	CHECK(quick_clean_output("kiro", "\x1b[32m> \x1b[0mTITLE: x\r\n\n") == "TITLE: x");
	CHECK(quick_clean_output("claude", "  answer \n") == "answer");
}

// a path with accents from a UTF-8 std::string (as every path of the editor is): Windows decoded it
// with the C locale and MinGW's libstdc++ threw length_error (opening such a Claude session crashed)
void test_utf8_paths(const ed::fs::path& dir) {
	const std::string folder = ed::files::generic(dir) + "/proje\xC3\xA7\xC3\xA3o \xE2\x9C\x93";
	ed::fs::path p;
	bool threw = false;
	try {
		p = ed::fs::path(folder);
	} catch (...) {
		threw = true;
	}
	CHECK(!threw);
	CHECK(ed::files::generic(p) == folder);
	std::error_code ec;
	ed::fs::create_directories(p, ec);
	CHECK(!ec && ed::fs::is_directory(p));
	CHECK(ed::files::write(p / "a.txt", "ok"));
	std::string text;
	CHECK(ed::files::read(ed::fs::path(folder + "/a.txt"), text) && text == "ok");
}

int main() {
	ed::files::utf8_process();
	const ed::fs::path dir = temp_dir();
	test_utf8_paths(dir);
	test_config_migration(dir);
	test_brand_env();
	test_stage_engine_model();
	test_keys();
	test_config(dir);
	test_files(dir);
	test_process(dir);
	test_json();
	test_json_skipping();
	test_session_index(dir);
	test_native_history(dir);
	test_git_model();
	test_git_conflicts();
	test_merge3();
	test_agent_protocol();
	test_skill_detection();
	test_skill_details(dir);
	test_fake_claude_skill(dir);
	test_attachments(dir);
	test_workspace(dir);
	test_claude_layout();
	test_semantic_tokens();
	test_definition_is_here();
	test_remote_lsp_uris();
	test_claude_history();
	test_syntax_tokenize();
	test_file_index(dir);
	test_review(dir);
	test_places(dir);
	test_place_rule(dir);
	test_panels(dir);
	test_session_workspace(dir);
	test_toml_edit();
	test_ai_changes();
	test_windows_worktrees(dir);
	test_activity();
	test_chat_time();
	test_activity_no_duplicate();
	test_activity_live_set();
	test_background_permissions();
	test_background_prompt_stays_in_sight();
	test_markdown_tables();
	test_activity_no_phantom();
	test_agent_summary();
	test_activity_launch_order();
	test_chat_search();
	test_engine_events();
	test_clips();
	test_teammate_reports();
	test_turns();
	test_teammates();
	test_claude_config();
	test_changes_diagnosis();
	test_workflow();
	test_model_choices();
	test_file_look();
	test_place_scope();
	test_tool_labels();
	test_tool_groups();
	test_image_previews();
	test_plan();
	test_builds();
	test_ask_user_question();
	test_run_targets();
	test_docker();
	test_ci();
	test_quick_prompt();
	std::error_code error;
	ed::fs::remove_all(dir, error);
	std::printf("%d checks, %d failures\n", g_checks, g_failures);
	return g_failures == 0 ? 0 : 1;
}
