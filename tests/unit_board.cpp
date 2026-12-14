// The Agents Board's pure side (src/board): tasks read from transcripts (main agent, subagents,
// background agents and commands), commits / pushes / builds / tests / MRs found in Bash steps,
// outcomes (done, failed, stopped, usage limit, running), the exports, and the index kept on disk
// (persisted, and updated incrementally: a grown transcript is read from where it was left).
#include "board/board_index.hpp"
#include "board/board_model.hpp"
#include "board/background_model.hpp"
#include "core/files.hpp"
#include "session/activity.hpp"
#include "core/json.hpp"

#include <cstdio>
#include <filesystem>
#include <format>
#include <fstream>
#include <string>
#include <vector>

namespace {

int g_failures = 0;
int g_checks = 0;

#define CHECK(condition)                                                    \
	do {                                                                    \
		++g_checks;                                                         \
		if (!(condition)) {                                                 \
			++g_failures;                                                   \
			std::printf("FAILED %s:%d: %s\n", __FILE__, __LINE__, #condition); \
		}                                                                   \
	} while (0)

#define CHECK_EQ(a, b)                                                                                                     \
	do {                                                                                                                   \
		++g_checks;                                                                                                        \
		const auto va = (a);                                                                                               \
		const auto vb = (b);                                                                                               \
		if (!(va == vb)) {                                                                                                 \
			++g_failures;                                                                                                  \
			std::printf("FAILED %s:%d: %s == %s (%lld vs %lld)\n", __FILE__, __LINE__, #a, #b, static_cast<long long>(va), \
				static_cast<long long>(vb));                                                                               \
		}                                                                                                                  \
	} while (0)

using namespace ed;
using namespace ed::board;
namespace fs = std::filesystem;

// ---- a transcript, line by line (the shapes Claude Code 2.x writes) ----
struct Script {
	std::string session = "sess-1";
	std::string cwd = "/work/sample-app";
	int second = 0;
	std::vector<std::string> lines;

	std::string ts() {
		++second;
		return std::format("2026-11-30T10:{:02}:{:02}.000Z", second / 60, second % 60);
	}
	Json base(const char* type) {
		Json j = Json::object({ { "type", type }, { "sessionId", session }, { "cwd", cwd }, { "gitBranch", "main" }, { "timestamp", ts() } });
		return j;
	}
	void user(const std::string& text) {
		Json j = base("user");
		j.set("message", Json::object({ { "role", "user" }, { "content", text } }));
		lines.push_back(j.dump());
	}
	void say(const std::string& id, const std::string& text, int in = 100, int out = 50) {
		Json j = base("assistant");
		j.set("message", Json::object({ { "id", id }, { "role", "assistant" }, { "model", "claude-x" },
								 { "content", Json::array({ Json::object({ { "type", "text" }, { "text", text } }) }) },
								 { "usage", Json::object({ { "input_tokens", in }, { "output_tokens", out } }) } }));
		lines.push_back(j.dump());
	}
	void tool(const std::string& msg, const std::string& id, const std::string& name, Json input) {
		Json j = base("assistant");
		j.set("message", Json::object({ { "id", msg }, { "role", "assistant" }, { "model", "claude-x" },
								 { "content", Json::array({ Json::object({ { "type", "tool_use" }, { "id", id }, { "name", name }, { "input", std::move(input) } }) }) },
								 { "usage", Json::object({ { "input_tokens", 10 }, { "output_tokens", 5 } }) } }));
		lines.push_back(j.dump());
	}
	void result(const std::string& id, const std::string& text, bool error = false, Json extra = Json()) {
		Json j = base("user");
		j.set("message", Json::object({ { "role", "user" },
								 { "content", Json::array({ Json::object({ { "type", "tool_result" }, { "tool_use_id", id }, { "content", text }, { "is_error", error } }) }) } }));
		if (!extra.is_null()) j.set("toolUseResult", std::move(extra));
		lines.push_back(j.dump());
	}
	void limit() {
		Json j = base("assistant");
		j.set("error", "rate_limit");
		j.set("isApiErrorMessage", true);
		j.set("message", Json::object({ { "id", "synthetic-1" }, { "role", "assistant" }, { "model", "<synthetic>" },
								 { "content", Json::array({ Json::object({ { "type", "text" }, { "text", "You've hit your 5-hour limit \xC2\xB7 resets 8:40pm" } }) }) } }));
		lines.push_back(j.dump());
	}
	std::string text() const {
		std::string out;
		for (const std::string& l : lines) out += l + "\n";
		return out;
	}
};

Json edit_result(const std::string& path, int plus, int minus) {
	Json lines = Json::array();
	for (int i = 0; i < minus; ++i) lines.push(Json("-old"));
	for (int i = 0; i < plus; ++i) lines.push(Json("+new"));
	return Json::object({ { "filePath", path }, { "structuredPatch", Json::array({ Json::object({ { "oldStart", 1 }, { "lines", std::move(lines) } }) }) } });
}

const Task* find(const std::vector<Task>& tasks, const std::string& title) {
	for (const Task& t : tasks) {
		if (t.title == title) return &t;
	}
	return nullptr;
}

// the main session of the tests: five prompts, a subagent, a background agent, a background command
Script main_script() {
	Script s;
	// 1: edits, a commit, a push, a failed build then a passing test run, its final words
	s.user("Fix the parser\nand commit it");
	s.tool("m1", "t1", "Edit", Json::object({ { "file_path", "/work/sample-app/src/parser.cpp" }, { "old_string", "a" }, { "new_string", "b" } }));
	s.result("t1", "The file has been updated.", false, edit_result("/work/sample-app/src/parser.cpp", 3, 1));
	s.tool("m2", "t2", "Bash", Json::object({ { "command", "cmake --build build -j4" } }));
	s.result("t2", "Exit code 2\nsrc/parser.cpp:10:5: error: expected ';'", true);
	s.tool("m3", "t3", "Bash", Json::object({ { "command", "ctest --output-on-failure" } }));
	s.result("t3", "100% tests passed, 0 tests failed out of 12");
	s.tool("m4", "t4", "Bash", Json::object({ { "command", "git add -A && git commit -m \"Fix the parser\"" } }));
	s.result("t4", "[main 1a2b3c4] Fix the parser\n 1 file changed, 3 insertions(+), 1 deletion(-)");
	s.tool("m5", "t5", "Bash", Json::object({ { "command", "git push origin main" } }));
	s.result("t5", "To example.org:team/sample-app.git\n   0a0a0a0..1a2b3c4  main -> main");
	s.say("m6", "Fixed the parser and pushed 1a2b3c4.", 1000, 200);
	s.say("m6", "Fixed the parser and pushed 1a2b3c4.", 1000, 300); // the same message again: counted once (its last usage)
	// 2: a subagent (foreground) and a background agent that fails, a background command that ends well
	s.user("Review the change");
	s.tool("m7", "a1", "Agent", Json::object({ { "description", "Review parser fix" }, { "prompt", "Review the parser fix in src/parser.cpp" }, { "subagent_type", "revi" } }));
	s.result("a1", "Looks good: one nit.\nagentId: sub1", false,
		Json::object({ { "status", "completed" }, { "agentId", "sub1" }, { "totalTokens", 1500 }, { "totalToolUseCount", 4 }, { "totalDurationMs", 30000 } }));
	s.tool("m8", "a2", "Agent", Json::object({ { "description", "Benchmark the parser" }, { "prompt", "Benchmark it" }, { "subagent_type", "general-purpose" }, { "run_in_background", true } }));
	s.result("a2", "Async agent launched successfully.\nagentId: bg1 (use SendMessage to talk to it)");
	s.tool("m9", "b1", "Bash", Json::object({ { "command", "npm run build" }, { "description", "Build the web part" }, { "run_in_background", true } }));
	s.result("b1", "Command running in background with ID: shell77. Output is being written to: /tmp/out.txt");
	s.say("m10", "Review done; the benchmark and the build run in the background.");
	s.user("<task-notification>\n<task-id>bg1</task-id>\n<tool-use-id>a2</tool-use-id>\n<status>failed</status>\n<summary>Agent \"Benchmark the parser\" failed</summary>\n</task-notification>\n"
		   "<task-notification>\n<task-id>shell77</task-id>\n<tool-use-id>b1</tool-use-id>\n<status>completed</status>\n<summary>Build the web part completed</summary>\n</task-notification>");
	s.say("m11", "The benchmark failed; the build passed.");
	// 3: a usage limit
	s.user("Run the full suite");
	s.limit();
	// 4: stopped by the user in the middle of a step
	s.user("Rewrite the lexer");
	s.tool("m12", "t6", "Bash", Json::object({ { "command", "sleep 100" } }));
	s.result("t6", "[Request interrupted by user for tool use]", true);
	s.user("[Request interrupted by user for tool use]");
	// 5: a merge request
	s.user("Open the MR");
	s.tool("m13", "t7", "Bash", Json::object({ { "command", "glab mr create --fill" } }));
	s.result("t7", "Creating merge request for fix into main\nhttps://gitlab.example.org/team/sample-app/-/merge_requests/42\n");
	s.say("m14", "Opened !42.");
	return s;
}

Script sub_script() {
	Script s;
	s.user("Review the parser fix in src/parser.cpp");
	s.tool("s1", "u1", "Write", Json::object({ { "file_path", "/work/sample-app/REVIEW.md" }, { "content", "x\ny\n" } }));
	s.result("u1", "File created", false, Json::object({ { "type", "create" }, { "filePath", "/work/sample-app/REVIEW.md" }, { "content", "x\ny\n" }, { "structuredPatch", Json::array() } }));
	s.tool("s2", "u2", "Bash", Json::object({ { "command", "git -C /work/sample-app commit -am 'Review notes'" } }));
	s.result("u2", "[main (root-commit) 9f8e7d6] Review notes");
	s.say("s3", "Looks good: one nit.", 500, 80);
	return s;
}

void test_helpers() {
	Commit c;
	CHECK(parse_commit_line("[main 1a2b3c4] Fix the parser\n 1 file changed", c));
	CHECK(c.hash == "1a2b3c4" && c.branch == "main" && c.subject == "Fix the parser");
	CHECK(parse_commit_line("noise\n[feat/x (root-commit) abcdef0] Init", c));
	CHECK(c.hash == "abcdef0" && c.branch == "feat/x");
	CHECK(!parse_commit_line("nothing to commit, working tree clean", c));
	const auto urls = mr_urls("see https://github.com/o/r/pull/12 and https://gitlab.com/g/p/-/merge_requests/5.");
	CHECK_EQ(urls.size(), size_t{ 2 });
	CHECK(urls.size() == 2 && urls[0] == "https://github.com/o/r/pull/12" && urls[1] == "https://gitlab.com/g/p/-/merge_requests/5");
	CHECK(pipeline_url("https://gitlab.com/g/p/-/pipelines/991 created") == "https://gitlab.com/g/p/-/pipelines/991");
	CHECK(creates_mr("cd x && gh pr create --fill"));
	CHECK(!creates_mr("gh pr view 12"));
	CHECK(is_test_label("go test ./...") && is_test_label("ctest") && !is_test_label("cmake --build build"));
	CHECK(duration_label(45) == "45s" && duration_label(125) == "2m" && duration_label(3725) == "1h 02m");
	CHECK(tokens_label(950) == "950" && tokens_label(12345) == "12.3k");
}

void test_extract() {
	Script m = main_script(), s = sub_script();
	Extractor x("sess-1", "/p/sess-1.jsonl");
	for (const std::string& l : m.lines) x.main_line(l);
	for (const std::string& l : s.lines) x.sub_line("sub1", l);
	const int64_t later = 1796100000; // long after: nothing runs
	const std::vector<Task> tasks = x.tasks(later);
	// 5 prompts (the notification is no prompt), a subagent, a background agent, a background command
	size_t mains = 0;
	for (const Task& t : tasks) mains += t.kind == Kind::Main ? 1 : 0;
	CHECK_EQ(mains, size_t{ 5 });
	CHECK_EQ(tasks.size(), size_t{ 8 });

	const Task* fix = find(tasks, "Fix the parser");
	CHECK(fix != nullptr);
	if (fix) {
		CHECK(fix->outcome == Outcome::Done);
		CHECK(fix->prompt == "Fix the parser\nand commit it");
		CHECK(fix->cwd == "/work/sample-app" && fix->branch == "main");
		CHECK_EQ(fix->files.size(), size_t{ 1 });
		CHECK_EQ(fix->added(), 3);
		CHECK_EQ(fix->removed(), 1);
		CHECK_EQ(fix->commits.size(), size_t{ 1 });
		CHECK(!fix->commits.empty() && fix->commits[0].hash == "1a2b3c4" && fix->commits[0].pushed);
		CHECK_EQ(fix->checks.size(), size_t{ 2 });
		if (fix->checks.size() == 2) {
			CHECK(fix->checks[0].state == Check::State::Failed && !fix->checks[0].test);
			CHECK(fix->checks[1].state == Check::State::Passed && fix->checks[1].test);
		}
		CHECK_EQ(fix->pipelines.size(), size_t{ 1 }); // the push starts one
		CHECK(fix->summary == "Fixed the parser and pushed 1a2b3c4.");
		// 5 tool messages x (10 in, 5 out) + m6 once (1000 in, 300 out)
		CHECK_EQ(fix->tokens_in, int64_t{ 1050 });
		CHECK_EQ(fix->tokens_out, int64_t{ 325 });
		CHECK_EQ(fix->tool_uses, 5);
	}
	const Task* review = find(tasks, "Review parser fix");
	CHECK(review != nullptr);
	if (review) {
		CHECK(review->kind == Kind::Subagent && review->agent == "revi" && review->outcome == Outcome::Done);
		CHECK(review->agent_id == "sub1");
		CHECK(review->summary == "Looks good: one nit.");
		CHECK(!review->parent.empty() && review->parent == find(tasks, "Review the change")->id);
		// its own transcript: the file it wrote and the commit it made are its own
		CHECK_EQ(review->files.size(), size_t{ 1 });
		CHECK(!review->files.empty() && review->files[0].created && review->files[0].added == 2);
		CHECK_EQ(review->commits.size(), size_t{ 1 });
		CHECK(!review->commits.empty() && review->commits[0].hash == "9f8e7d6");
		CHECK_EQ(review->tokens_in, int64_t{ 520 }); // its own messages: 10 + 10 + 500
	}
	const Task* parent = find(tasks, "Review the change");
	CHECK(parent && parent->files.empty() && parent->commits.empty() && parent->outcome == Outcome::Done);
	const Task* bench = find(tasks, "Benchmark the parser");
	CHECK(bench && bench->kind == Kind::Subagent && bench->background && bench->outcome == Outcome::Failed && bench->agent_id == "bg1");
	const Task* shell = find(tasks, "Build the web part");
	CHECK(shell && shell->kind == Kind::Background && shell->outcome == Outcome::Done && shell->agent_id == "shell77");
	const Task* suite = find(tasks, "Run the full suite");
	CHECK(suite && suite->outcome == Outcome::Limit);
	const Task* lexer = find(tasks, "Rewrite the lexer");
	CHECK(lexer && lexer->outcome == Outcome::Stopped);
	const Task* mr = find(tasks, "Open the MR");
	CHECK(mr && mr->outcome == Outcome::Done && mr->mrs.size() == 1);

	// the last task while the session's process runs: running
	const std::vector<Task> live = x.tasks(later, true);
	const Task* open = find(live, "Open the MR");
	CHECK(open && open->outcome == Outcome::Running);

	// steps, on demand
	Extractor withs("sess-1", "/p/sess-1.jsonl", true);
	for (const std::string& l : m.lines) withs.main_line(l);
	const std::vector<Task> st = withs.tasks(later);
	const Task* f2 = find(st, "Fix the parser");
	CHECK(f2 && f2->steps.size() == 5);
	CHECK(f2 && f2->steps.size() == 5 && f2->steps[1].failed && !f2->steps[2].failed);

	// exports
	if (fix) {
		const std::string md = task_markdown(*fix, "Maestro");
		CHECK(md.find("Fix the parser") != std::string::npos && md.find("`1a2b3c4` Fix the parser (pushed)") != std::string::npos);
		CHECK(md.find("**Agent:** Maestro") != std::string::npos);
		// persisted and read back the same
		Task back;
		CHECK(task_from_json(*Json::parse(task_json(*fix).dump()), back));
		CHECK(back.id == fix->id && back.files.size() == 1 && back.commits.size() == 1 && back.commits[0].pushed && back.checks.size() == 2 &&
			back.checks[0].state == Check::State::Failed && back.tokens_in == fix->tokens_in && back.outcome == Outcome::Done && back.cost < 0.0);
	}
	std::vector<const Task*> all;
	for (const Task& t : tasks) all.push_back(&t);
	const std::string csv = history_csv(all);
	CHECK(csv.starts_with("start,end,duration_s,outcome"));
	size_t rows = 0;
	for (char c : csv) rows += c == '\n' ? 1 : 0;
	CHECK_EQ(rows, size_t{ 9 });
	Task quoted;
	quoted.title = "say \"hi\", then go";
	const std::string q = history_csv({ &quoted });
	CHECK(q.find("\"say \"\"hi\"\", then go\"") != std::string::npos);

	// filters and stats
	Filter f;
	f.text = "1a2b3c4";
	CHECK(fix && matches(*fix, f));
	CHECK(mr && !matches(*mr, f));
	Filter fails;
	fails.outcome = 10;
	CHECK(suite && matches(*suite, fails) && lexer && matches(*lexer, fails) && fix && !matches(*fix, fails));
	Filter project;
	project.project = "sample-app";
	CHECK(fix && matches(*fix, project));
	// the engine filter: a task's engine is a record's ("" is Claude Code's, never the engine in use)
	Filter by_claude;
	by_claude.engine = "claude";
	Filter by_codex;
	by_codex.engine = "codex";
	CHECK(fix && matches(*fix, by_claude) && matches(*fix, by_claude, "") && matches(*fix, by_claude, "claude"));
	CHECK(fix && !matches(*fix, by_codex) && !matches(*fix, by_codex, "") && matches(*fix, by_codex, "codex"));
	CHECK(fix && !matches(*fix, by_claude, "codex") && matches(*fix, Filter{}, "codex"));
	const Stats stats = stats_of(all, 0, 0);
	CHECK_EQ(stats.done, size_t{ 5 });
	CHECK_EQ(stats.failed, size_t{ 3 });
	CHECK_EQ(stats.commits, size_t{ 2 });
	CHECK_EQ(stats.success_percent(), 63);
}

void write_file(const fs::path& p, const std::string& text, bool append = false) {
	fs::create_directories(p.parent_path());
	std::ofstream out(p, std::ios::binary | (append ? std::ios::app : std::ios::trunc));
	out << text;
}

void test_index() {
	const fs::path root = fs::temp_directory_path() / "board_unit";
	std::error_code error;
	fs::remove_all(root, error);
	const fs::path projects = root / "claude" / "projects";
	const fs::path folder = projects / "-work-sample-app";
	const fs::path transcript = folder / "sess-1.jsonl";
	Script m = main_script();
	// the first three prompts now, the rest later
	std::vector<std::string> first(m.lines.begin(), m.lines.begin() + 25), rest(m.lines.begin() + 25, m.lines.end());
	std::string head;
	for (const std::string& l : first) head += l + "\n";
	write_file(transcript, head);
	write_file(folder / "sess-1" / "subagents" / "agent-sub1.jsonl", sub_script().text());
	write_file(folder / "other.jsonl", Script{ "other", "/work/other-tool" }.text()); // empty session: no task
	const int64_t later = 1796100000;
	const auto folders = BoardIndex::project_folders(root / "claude");
	CHECK_EQ(folders.size(), size_t{ 1 });
	// any engine's history root lists the same way (an ACP engine's: <config>/acp-sessions/<id>)
	CHECK(BoardIndex::history_folders(projects) == folders);
	write_file(root / "acp" / "codex" / "-work-x" / "s.jsonl", "");
	CHECK_EQ(BoardIndex::history_folders(root / "acp" / "codex").size(), size_t{ 1 });
	CHECK(BoardIndex::history_folders(root / "missing").empty() && BoardIndex::history_folders({}).empty());
	{
		BoardIndex index(root / "config" / "board");
		CHECK_EQ(index.update(folders, later), size_t{ 2 });
		const auto tasks = index.tasks();
		CHECK(find(tasks, "Fix the parser") != nullptr);
		CHECK(find(tasks, "Run the full suite") != nullptr);
		CHECK(find(tasks, "Open the MR") == nullptr);
		const Task* review = find(tasks, "Review parser fix");
		CHECK(review && review->commits.size() == 1);
		// nothing changed: nothing read
		const uintmax_t parsed = index.bytes_parsed();
		CHECK_EQ(index.update(folders, later), size_t{ 0 });
		CHECK_EQ(index.bytes_parsed(), parsed);
		// the session goes on: only what was appended is read
		std::string tail;
		for (const std::string& l : rest) tail += l + "\n";
		write_file(transcript, tail, true);
		CHECK_EQ(index.update(folders, later), size_t{ 1 });
		CHECK_EQ(index.bytes_parsed() - parsed, static_cast<uintmax_t>(tail.size()));
		const auto after = index.tasks();
		CHECK(find(after, "Open the MR") != nullptr);
		CHECK(find(after, "Rewrite the lexer") && find(after, "Rewrite the lexer")->outcome == Outcome::Stopped);
		CHECK(find(after, "Fix the parser") && find(after, "Fix the parser")->commits.size() == 1);
		// newest first
		CHECK(!after.empty() && after.front().title == "Open the MR");
		// a cost seen live lands on the task whose time it falls in
		index.add_cost("sess-1", find(after, "Open the MR")->end + 5, 0.25);
	}
	{
		// another run of the editor: the index from disk, nothing read again
		BoardIndex index(root / "config" / "board");
		index.load();
		const auto tasks = index.tasks();
		CHECK_EQ(tasks.size(), size_t{ 8 });
		const Task* mr = find(tasks, "Open the MR");
		CHECK(mr && mr->cost > 0.24 && mr->cost < 0.26);
		CHECK(find(tasks, "Fix the parser") && find(tasks, "Fix the parser")->cost < 0.0);
		CHECK_EQ(index.update(folders, later), size_t{ 0 });
		CHECK_EQ(index.bytes_parsed(), uintmax_t{ 0 });
		// a transcript gone: its tasks go
		fs::remove(transcript, error);
		index.update(folders, later);
		CHECK(index.tasks().empty());
	}
	fs::remove_all(root, error);
}

void test_background() {
	// the last line of an output: ANSI codes, progress redraws and blank lines left out
	CHECK(last_line("building\n[1/3] a.o\n\x1b[32m[3/3] done\x1b[0m\n\n") == "[3/3] done");
	CHECK(last_line("progress 10%\rprogress 55%\rprogress 90%") == "progress 90%");
	CHECK(last_line("") == "" && last_line("\n \n") == "");
	CHECK(last_line(std::string(300, 'x'), 20).size() == 23); // 20 bytes and "…"

	const fs::path dir = fs::temp_directory_path() / "board_bg_unit";
	std::error_code error;
	fs::remove_all(dir, error);
	fs::create_directories(dir);
	{
		std::ofstream out(dir / "out.txt", std::ios::binary);
		for (int i = 0; i < 1000; ++i) out << "line " << i << "\n";
	}
	const std::string tail = file_tail(dir / "out.txt", 64);
	CHECK(tail.starts_with("line ") && tail.ends_with("line 999\n"));
	CHECK(file_tail(dir / "missing.txt", 64).empty());
	fs::remove_all(dir, error);

	// grouped by session (in order), the editor's own groups after; what needs the user first
	std::vector<BgItem> items(5);
	items[0].group = "ci";
	items[0].id = "p";
	items[1].group = "s1";
	items[1].id = "a";
	items[1].since = 20;
	items[2].group = "s2";
	items[2].id = "b";
	items[3].group = "s1";
	items[3].id = "c";
	items[3].since = 10;
	items[4].group = "s1";
	items[4].id = "d";
	items[4].state = BgItem::State::Permission;
	sort_items(items);
	std::string order;
	for (const BgItem& i : items) order += i.id;
	CHECK(order == "dcabp");
	CHECK(status_label(arrange({})).empty());

	// endings: only what was seen running, done or failed (stopped by the user: no news)
	EndWatch w;
	using S = EndWatch::Seen::State;
	auto seen = [](const char* id, S state) {
		EndWatch::Seen s;
		s.id = id;
		s.name = id;
		s.state = state;
		return s;
	};
	CHECK(w.update({ seen("old", S::Done), seen("x", S::Running), seen("y", S::Running), seen("z", S::Running) }).empty());
	const auto ends = w.update({ seen("old", S::Done), seen("x", S::Done), seen("y", S::Failed), seen("z", S::Stopped), seen("n", S::Done) });
	CHECK_EQ(ends.size(), size_t{ 2 });
	CHECK(ends.size() == 2 && ends[0].task.id == "x" && !ends[0].failed && ends[1].task.id == "y" && ends[1].failed);
	CHECK(w.update({ seen("x", S::Done), seen("y", S::Failed) }).empty()); // told once

	// exits, ended rows not counted as running
	CHECK_EQ(exit_code_in("Background command \"Lint\" failed with exit code 1"), 1);
	CHECK_EQ(exit_code_in("exited with code 137"), 137);
	CHECK_EQ(exit_code_in("completed"), -1);
	std::vector<BgItem> mixed(2);
	mixed[1].state = BgItem::State::Failed;
	CHECK(!active(mixed[1]) && active(mixed[0]));
	mixed[0].kind = mixed[1].kind = BgItem::Kind::Build;
	CHECK(status_label(arrange(mixed)) == "\xE2\x9A\x99 1 job"); // no agent: only the jobs

	// the activity: a background shell's output file, a cloud session the CLI reports
	ed::session::Activity act;
	act.apply(*Json::parse(R"({"type":"assistant","message":{"id":"m","content":[{"type":"tool_use","id":"tu1","name":"Bash","input":{"command":"npm run dev","run_in_background":true}}]}})"));
	act.apply(*Json::parse(R"({"type":"user","message":{"content":[{"type":"tool_result","tool_use_id":"tu1","content":"Command running in background with ID: b9. Output is being written to: /tmp/x/b9.output"}]}})"));
	CHECK(act.tasks().size() == 1 && act.tasks()[0].output_file == "/tmp/x/b9.output" && act.tasks()[0].task_id == "b9");
	act.apply(*Json::parse(R"({"type":"system","subtype":"cloud_session_status","session":{"id":"cs1","title":"Refactor the parser","status":"running"}})"));
	act.apply(*Json::parse(R"({"type":"system","subtype":"cloud_session_delta","cloud_session_id":"cs1","status":"completed","summary":"PR opened"})"));
	CHECK(act.cloud().size() == 1 && act.cloud()[0].title == "Refactor the parser" && act.cloud()[0].status == "completed" && act.cloud()[0].detail == "PR opened");
}


// ---- the Background panel, agent first: a fake Claude Code stream (the shapes 2.1.x sends) ----
double g_now = 1000.0;
double fake_clock() { return g_now; }

void feed(ed::session::Activity& act, const char* line) {
	const auto json = Json::parse(line);
	CHECK(json.has_value());
	if (json) act.apply(*json);
}

const AgentCard* card(const Layout& l, const std::string& suffix) {
	for (const AgentCard& c : l.agents) {
		if (c.agent.id.ends_with(suffix)) return &c;
	}
	return nullptr;
}

void test_agents() {
	using ed::session::Activity;
	Activity::set_clock(&fake_clock);
	g_now = 1000.0;
	Activity act;
	// Revi, in the background: edits a file, starts a background shell of its own, says something
	feed(act, R"({"type":"assistant","message":{"id":"m1","content":[{"type":"tool_use","id":"toolu_a","name":"Agent","input":{"description":"Audit the error messages","prompt":"...","subagent_type":"revi","run_in_background":true}}]}})");
	feed(act, R"({"type":"user","message":{"content":[{"type":"tool_result","tool_use_id":"toolu_a","content":"Async agent launched successfully.\nagentId: agA"}]}})");
	feed(act, R"({"type":"system","subtype":"task_started","task_id":"agA","tool_use_id":"toolu_a","description":"Audit the error messages","task_type":"local_agent"})");
	g_now += 5;
	feed(act, R"({"type":"assistant","parent_tool_use_id":"toolu_a","message":{"id":"s1","content":[{"type":"tool_use","id":"toolu_e","name":"Edit","input":{"file_path":"/work/sample-app/src/x.go","old_string":"a","new_string":"b"}}]}})");
	feed(act, R"({"type":"assistant","parent_tool_use_id":"toolu_a","message":{"id":"s2","content":[{"type":"tool_use","id":"toolu_sh","name":"Bash","input":{"command":"go test ./...","run_in_background":true}}]}})");
	feed(act, R"({"type":"user","parent_tool_use_id":"toolu_a","message":{"content":[{"type":"tool_result","tool_use_id":"toolu_sh","content":"Command running in background with ID: shA. Output is being written to: /nonexistent/bgx/shA.output"}]}})");
	feed(act, R"({"type":"assistant","parent_tool_use_id":"toolu_a","message":{"id":"s3","content":[{"type":"text","text":"Found 3 issues so far."}]}})");
	feed(act, R"({"type":"system","subtype":"task_progress","task_id":"agA","tool_use_id":"toolu_a","description":"Audit the error messages","usage":{"total_tokens":8200,"tool_uses":5}})");
	// Fixo, in the background: asks for a permission
	feed(act, R"({"type":"assistant","message":{"id":"m2","content":[{"type":"tool_use","id":"toolu_b","name":"Agent","input":{"description":"Fix the flaky upload test","prompt":"...","subagent_type":"fixo","run_in_background":true}}]}})");
	feed(act, R"({"type":"user","message":{"content":[{"type":"tool_result","tool_use_id":"toolu_b","content":"Async agent launched successfully.\nagentId: agB"}]}})");
	feed(act, R"({"type":"control_request","request_id":"p1","request":{"subtype":"can_use_tool","tool_name":"Bash","input":{"command":"git push origin main","description":"Push the fix"},"agent_id":"agB"}})");
	// a general-purpose agent that runs, then finishes with a report
	feed(act, R"({"type":"assistant","message":{"id":"m3","content":[{"type":"tool_use","id":"toolu_c","name":"Agent","input":{"description":"Summarize the API","prompt":"...","subagent_type":"general-purpose","run_in_background":true}}]}})");
	feed(act, R"({"type":"user","message":{"content":[{"type":"tool_result","tool_use_id":"toolu_c","content":"Async agent launched successfully.\nagentId: agC"}]}})");
	// the main agent's own background shell, and its current step
	feed(act, R"({"type":"assistant","message":{"id":"m4","content":[{"type":"tool_use","id":"toolu_m","name":"Bash","input":{"command":"npm run dev","run_in_background":true}}]}})");
	feed(act, R"({"type":"user","message":{"content":[{"type":"tool_result","tool_use_id":"toolu_m","content":"Command running in background with ID: shM. Output is being written to: /nonexistent/bgx/shM.output"}]}})");
	feed(act, R"({"type":"assistant","message":{"id":"m5","content":[{"type":"tool_use","id":"toolu_r","name":"Read","input":{"file_path":"/work/sample-app/README.md"}}]}})");

	// the trail: steps, files changed, latest message; the nested shell knows its agent
	const ed::session::SideTask* a = nullptr;
	const ed::session::SideTask* sh = nullptr;
	for (const auto& t : act.tasks()) {
		if (t.tool_use_id == "toolu_a") a = &t;
		if (t.tool_use_id == "toolu_sh") sh = &t;
	}
	CHECK(a && a->steps.size() >= 2 && a->steps[0].label.starts_with("Editing") && a->steps[0].edit);
	CHECK(a && a->files.size() == 1 && a->files[0] == "/work/sample-app/src/x.go");
	CHECK(a && a->last_text == "Found 3 issues so far.");
	CHECK(sh && sh->parent == "toolu_a" && sh->task_id == "shA" && sh->output_file == "/nonexistent/bgx/shA.output");

	auto face = [](const std::string& type) {
		Face f;
		if (type == "revi") f = { "Revi", "R", "revi", "#f59e0b" };
		if (type == "fixo") f = { "Fixo", "F", "fixo", "#22c55e" };
		return f;
	};
	SessionInfo ses;
	ses.key = "s1";
	ses.title = "Upload retries";
	ses.focused = true;
	ses.asking = { "agB" };
	std::vector<EndWatchSeen> seen;
	std::vector<BgItem> items;
	session_items(act, ses, face, g_now, items, &seen);
	EndWatch ends;
	CHECK(ends.update(seen).empty()); // the first look tells nothing
	Layout l = arrange(items);
	CHECK_EQ(l.agents.size(), size_t{ 3 });
	CHECK_EQ(l.working, size_t{ 3 });
	CHECK_EQ(l.waiting, size_t{ 1 });
	// needing the user first; the shells under the agent that started them, the main agent's a job (its session in front)
	CHECK(!l.agents.empty() && l.agents[0].agent.who == "Fixo" && l.agents[0].agent.state == BgItem::State::Permission);
	CHECK(current_line(l.agents[0].agent).starts_with("Waiting for your permission"));
	const AgentCard* revi = card(l, ":toolu_a");
	CHECK(revi && revi->agent.who == "Revi" && revi->agent.color == "#f59e0b" && revi->shells.size() == 1 && revi->shells[0].task_id == "shA");
	CHECK(revi && revi->agent.message == "Found 3 issues so far." && revi->agent.tokens == 8200 && revi->agent.tool_uses == 5);
	CHECK(revi && revi->agent.name == "Audit the error messages");
	const AgentCard* gp = card(l, ":toolu_c");
	CHECK(gp && gp->agent.who == "general-purpose" && gp->shells.empty());
	CHECK(l.jobs.size() == 1 && l.jobs[0].task_id == "shM");
	CHECK(status_label(l) == "\xE2\x9A\x99 3 bots working \xC2\xB7 1 job");
	CHECK(status_tooltip(l).find("Fixo \xC2\xB7 Fix the flaky upload test (waiting for you)") != std::string::npos);

	// another session in front: its main agent is a card too, its shell nested under it
	ses.focused = false;
	items.clear();
	session_items(act, ses, face, g_now, items);
	l = arrange(items);
	const AgentCard* main = card(l, ":main");
	CHECK(l.agents.size() == 4 && main && main->agent.kind == BgItem::Kind::Session && main->shells.size() == 1 && l.jobs.empty());
	CHECK(main && main->agent.last_line.find("README") != std::string::npos);
	CHECK(status_label(l) == "\xE2\x9A\x99 4 bots working");

	// the general-purpose one ends: done ✓ with its report's first lines, told once
	g_now += 30;
	feed(act, R"J({"type":"system","subtype":"task_notification","task_id":"agC","tool_use_id":"toolu_c","status":"completed","summary":"Agent \"Summarize the API\" completed","result":"The API has 12 endpoints.\n\n3 are deprecated.\nagentId: agC (use SendMessage to continue)"})J");
	ses.focused = true;
	items.clear();
	seen.clear();
	session_items(act, ses, face, g_now, items, &seen);
	const auto told = ends.update(seen);
	CHECK(told.size() == 1 && told[0].task.who == "general-purpose" && !told[0].failed);
	l = arrange(items);
	gp = card(l, ":toolu_c");
	CHECK(gp && gp->agent.state == BgItem::State::Done && gp->agent.report == "The API has 12 endpoints.\n3 are deprecated.");
	CHECK(gp && current_line(gp->agent) == "The API has 12 endpoints.");
	CHECK(!l.agents.empty() && l.agents.back().agent.id.ends_with(":toolu_c")); // the finished last
	CHECK(l.working == 2 && l.finished == 1);
	CHECK(status_label(l) == "\xE2\x9A\x99 2 bots working \xC2\xB7 1 job");

	// a permission answered: Fixo works again (what it asked is no longer its line)
	ses.asking.clear();
	items.clear();
	session_items(act, ses, face, g_now, items);
	l = arrange(items);
	const AgentCard* fixo = card(l, ":toolu_b");
	CHECK(fixo && fixo->agent.state == BgItem::State::Running && !current_line(fixo->agent).starts_with("Waiting"));

	// finished ones stay 10 minutes, then the Agents Board has them
	CHECK(retained(0.0, 1e9) && retained(100.0, 100.0 + kKeepEnded) && !retained(100.0, 100.5 + kKeepEnded));
	g_now += kKeepEnded + 1.0;
	items.clear();
	session_items(act, ses, face, g_now, items);
	l = arrange(items);
	CHECK(l.agents.size() == 2 && !card(l, ":toolu_c"));

	// the state a card says
	using TS = ed::session::SideTask::State;
	CHECK(task_state(TS::Running, false, false) == BgItem::State::Running);
	CHECK(task_state(TS::Running, true, true) == BgItem::State::Permission);
	CHECK(task_state(TS::Running, false, true) == BgItem::State::Stalled);
	CHECK(task_state(TS::Failed, true, false) == BgItem::State::Failed);
	CHECK(task_state(TS::Unknown, false, false) == BgItem::State::Stopped);
	// a paused session is an agent card ("paused until"), counted apart
	SessionInfo paused;
	paused.key = "s2";
	paused.title = "Nightly refactor";
	paused.focused = true;
	paused.paused = true;
	paused.resume_at = 1900000000;
	paused.resume_label = "resumes by itself at 14:05";
	Activity idle;
	items.clear();
	session_items(idle, paused, face, g_now, items);
	l = arrange(items);
	CHECK(l.agents.size() == 1 && l.agents[0].agent.state == BgItem::State::Paused && l.paused == 1 && l.working == 0);
	CHECK(status_label(l) == "\xE2\x8F\xB8 1 paused");
	Activity::set_clock(nullptr);
}

} // namespace

int main() {
	test_helpers();
	test_extract();
	test_index();
	test_background();
	test_agents();
	std::printf("%d checks, %d failures\n", g_checks, g_failures);
	return g_failures == 0 ? 0 : 1;
}
