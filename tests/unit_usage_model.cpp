// "AI: Token Usage…"'s pure side (src/analytics/usage_model): the turn log read tolerantly, the
// aggregation (totals, cache hit rate, context occupancy, breakdowns, the chart's buckets, the scope and
// engine filters), the workflow-health insights with their numbers, the history estimated from Claude
// Code transcripts, the "Get Feedback" prompt (numbers only) and its cached answer.
#include "analytics/usage_model.hpp"

#include <cmath>
#include <cstdio>
#include <ctime>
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

using namespace ed::analytics;
namespace fs = std::filesystem;

constexpr int64_t kNow = 1765900000; // 2025-12-16 15:46:40 UTC
constexpr int64_t kDay = 86400;

bool has(const std::string& text, const std::string& part) { return text.find(part) != std::string::npos; }

Turn turn(int64_t t, std::string session, std::string engine, int64_t in, int64_t cr, int64_t cw, int64_t out) {
	Turn x;
	x.t = t;
	x.session = std::move(session);
	x.engine = std::move(engine);
	x.model = x.engine == "codex" ? "gpt-5" : "claude-sonnet-4-5";
	x.cwd = "/work/app";
	x.origin = "chat";
	x.in = in;
	x.cache_read = cr;
	x.cache_write = cw;
	x.out = out;
	return x;
}

Turn compaction(int64_t t, std::string session, std::string trigger, int64_t pre) {
	Turn x;
	x.compaction = true;
	x.t = t;
	x.session = std::move(session);
	x.engine = "claude";
	x.trigger = std::move(trigger);
	x.pre_tokens = pre;
	x.cwd = "/work/app";
	return x;
}

const Insight* find(const Report& r, Insight::Kind kind, const std::string& session = {}) {
	for (const Insight& i : r.insights)
		if (i.kind == kind && (session.empty() || i.session == session)) return &i;
	return nullptr;
}

void test_parse() {
	// a full line
	const auto t = parse_line(R"({"v":1,"kind":"turn","t":1765890000,"session":"k1","title":"Fix the build","engine":"codex","model":"gpt-5","cwd":"/w/a",)"
							  R"("bot":"revi","origin":"flow","in":100,"cache_read":900,"cache_write":50,"out":40,"cost":0.12,"seconds":3.5,"ctx_used":1000,)"
							  R"("ctx_size":4000,"injected":{"handoff":10,"instructions":5,"persona":3,"skills":2,"other":1},"error":true,"future":{"x":1}})");
	CHECK(t.has_value());
	CHECK(!t->compaction);
	CHECK_EQ(t->t, 1765890000);
	CHECK(t->engine == "codex" && t->bot == "revi" && t->origin == "flow" && t->title == "Fix the build");
	CHECK_EQ(t->input(), 1050);
	CHECK_EQ(t->tokens(), 1090);
	CHECK(t->cost > 0.119 && t->cost < 0.121);
	CHECK_EQ(t->injected.total(), 21);
	CHECK(t->error);
	CHECK_EQ(t->ctx_size, 4000);
	// tolerance: missing fields are 0 / empty, the engine "" is Claude Code, no kind is a turn
	const auto bare = parse_line(R"({"t":1765890000})");
	CHECK(bare.has_value());
	CHECK(bare->engine == "claude");
	CHECK_EQ(bare->tokens(), 0);
	// wrong types read as nothing
	const auto odd = parse_line(R"({"t":1765890000,"in":"lots","cost":-3,"injected":7,"error":"yes"})");
	CHECK(odd.has_value());
	CHECK_EQ(odd->in, 0);
	CHECK(odd->cost == 0.0);
	CHECK(!odd->error);
	// not lines of the log
	CHECK(!parse_line("").has_value());
	CHECK(!parse_line("garbage").has_value());
	CHECK(!parse_line(R"({"kind":"turn"})").has_value()); // no time
	CHECK(!parse_line(R"({"kind":"heartbeat","t":5})").has_value());
	CHECK(!parse_line(R"({"t":17659)").has_value()); // cut
	// a compaction
	const auto c = parse_line(R"({"v":1,"kind":"compaction","t":1765890000,"session":"k1","engine":"claude","trigger":"manual","pre_tokens":150000})");
	CHECK(c && c->compaction && c->trigger == "manual" && c->pre_tokens == 150000);
	// round trip
	Turn x = turn(kNow, "s", "gemini", 1, 2, 3, 4);
	x.injected.persona = 9;
	x.error = true;
	const auto back = parse_line(to_line(x));
	CHECK(back && back->engine == "gemini" && back->tokens() == 10 && back->injected.persona == 9 && back->error);
	// ISO times
	CHECK_EQ(parse_iso_time("1970-01-01T00:00:00Z"), 0);
	CHECK_EQ(parse_iso_time("2025-12-16T15:46:40.123Z"), kNow);
	CHECK_EQ(parse_iso_time("2025-12-16T17:46:40+02:00"), kNow);
	CHECK_EQ(parse_iso_time("yesterday"), 0);
}

void test_read_files(const fs::path& tmp) {
	const fs::path dir = tmp / "usage";
	fs::create_directories(dir);
	{
		std::ofstream f(dir / "turns.jsonl");
		f << to_line(turn(kNow - 100, "a", "claude", 10, 0, 0, 1)) << "\n";
		f << "not json\n\n{\"t\":\n";
		f << to_line(turn(kNow - 40 * kDay, "old", "claude", 10, 0, 0, 1)) << "\n"; // before the period
		f << to_line(turn(kNow - 50, "b", "codex", 10, 0, 0, 1)) << "\r\n";
	}
	{
		std::ofstream f(dir / "turns-2025-12-10.jsonl");
		f << to_line(turn(kNow - 6 * kDay, "c", "kiro", 10, 0, 0, 1)) << "\n";
	}
	{
		std::ofstream f(dir / "other.jsonl"); // not a log
		f << to_line(turn(kNow - 10, "x", "claude", 10, 0, 0, 1)) << "\n";
	}
	const std::vector<Turn> got = read_log_dir(dir, kNow - 30 * kDay);
	CHECK_EQ(got.size(), size_t(3));
	if (got.size() == 3) {
		CHECK(got[0].session == "c"); // oldest first, across files
		CHECK(got[2].session == "b");
	}
	CHECK(read_log_dir(tmp / "missing", 0).empty());
}

void test_aggregate() {
	const int64_t off = 0;
	Query q = make_query(Range::Week, kNow, off);
	CHECK(q.start < kNow && q.end > kNow);
	CHECK_EQ(q.start - q.prev_start, 7 * kDay);
	CHECK_EQ((q.start + off) % kDay, 0); // from midnight
	q.roots = { "/work/app", "/work/lib" };
	std::vector<Turn> turns;
	Turn a = turn(kNow - 3600, "s1", "claude", 1000, 8000, 1000, 500);
	a.cost = 0.10;
	a.ctx_used = 50000;
	a.ctx_size = 200000;
	a.injected.handoff = 300;
	a.bot = "revi";
	turns.push_back(a);
	Turn b = turn(kNow - 2 * kDay, "s2", "codex", 4000, 1000, 0, 1000);
	b.ctx_used = 150000;
	b.ctx_size = 200000;
	b.origin = "flow";
	b.cwd = "/work/lib/sub";
	turns.push_back(b);
	Turn other = turn(kNow - 3 * kDay, "s3", "claude", 500, 0, 0, 100);
	other.cwd = "/elsewhere/tool";
	other.error = true;
	turns.push_back(other);
	turns.push_back(compaction(kNow - 1000, "s1", "auto", 180000));
	turns.push_back(compaction(kNow - 900, "s1", "manual", 90000));
	turns.push_back(turn(kNow - 10 * kDay, "p1", "claude", 2000, 0, 0, 0)); // the period before
	turns.push_back(turn(kNow - 20 * kDay, "ancient", "claude", 9999, 0, 0, 0)); // older still: nowhere

	const Report r = aggregate(turns, q, { { "claude", "Claude" }, { "codex", "Codex" } });
	CHECK_EQ(r.total.turns, 3);
	CHECK_EQ(r.total.sessions, 3);
	CHECK_EQ(r.total.in, 5500);
	CHECK_EQ(r.total.cache_read, 9000);
	CHECK_EQ(r.total.cache_write, 1000);
	CHECK_EQ(r.total.out, 1600);
	CHECK_EQ(r.total.tokens(), 17100);
	// cache hit = read / (fresh + read + write)
	CHECK(std::abs(r.total.cache_hit() - 9000.0 / 15500.0) < 1e-9);
	// occupancy over the turns that know their window: (25% + 75%) / 2
	CHECK(std::abs(r.total.avg_occupancy() - 0.5) < 1e-9);
	CHECK_EQ(r.total.compact_auto, 1);
	CHECK_EQ(r.total.compact_manual, 1);
	CHECK_EQ(r.total.errors, 1);
	// cost only where known
	CHECK(r.total.cost_known());
	CHECK_EQ(r.total.cost_turns, 1);
	CHECK(std::abs(r.total.cost_per_turn() - 0.10) < 1e-9);
	CHECK_EQ(r.engines_no_cost.size(), size_t(1));
	CHECK(r.engines_no_cost.size() == 1 && r.engines_no_cost[0] == "codex");
	CHECK(std::abs(r.total.injected_share() - 300.0 / 15500.0) < 1e-9);
	// the previous period
	CHECK_EQ(r.previous.turns, 1);
	CHECK_EQ(r.previous.tokens(), 2000);
	// breakdowns, largest first
	CHECK_EQ(r.by_engine.size(), size_t(2));
	CHECK(r.by_engine[0].key == "claude" && r.by_engine[0].label == "Claude");
	CHECK_EQ(r.by_engine[0].totals.sessions, 2);
	CHECK_EQ(r.by_engine[0].totals.compact_auto, 1);
	CHECK(r.by_bot.size() == 2);
	CHECK_EQ(r.by_origin.size(), size_t(2));
	// projects by the root that holds the cwd, else the folder's name
	bool lib = false, tool = false;
	for (const Row& row : r.by_project) {
		lib = lib || row.key == "lib";
		tool = tool || row.key == "tool";
	}
	CHECK(lib && tool);
	CHECK_EQ(r.top_sessions.size(), size_t(3));
	CHECK(r.top_sessions[0].key == "s1");
	CHECK(r.top_sessions[0].engine == "claude" && r.top_sessions[0].cwd == "/work/app");
	// the chart: one bar a day, every day of the period, the tokens in theirs
	CHECK_EQ(r.days.size(), size_t(7));
	CHECK_EQ(r.bucket_seconds, kDay);
	int64_t sum = 0;
	for (const Day& d : r.days) sum += d.tokens();
	CHECK_EQ(sum, r.total.tokens());
	CHECK_EQ(r.days.back().tokens(), a.tokens());
	// the engines seen (for the chips), whatever the engine filter
	CHECK_EQ(r.engines.size(), size_t(2));

	// one engine
	Query qe = q;
	qe.engine = "codex";
	const Report re = aggregate(turns, qe);
	CHECK_EQ(re.total.turns, 1);
	CHECK_EQ(re.engines.size(), size_t(2));
	CHECK_EQ(re.previous.turns, 0);
	// this project: only cwds under the roots
	Query qp = q;
	qp.only_project = true;
	const Report rp = aggregate(turns, qp);
	CHECK_EQ(rp.total.turns, 2);
	// Today: hourly bars from midnight
	const Query qt = make_query(Range::Today, kNow, 0);
	const Report rt = aggregate(turns, qt);
	CHECK_EQ(rt.bucket_seconds, 3600);
	CHECK_EQ(rt.days.size(), size_t(16)); // 00:00 .. 15:46
	CHECK_EQ(rt.total.turns, 1);
	// a time zone: midnight is local
	const Query qz = make_query(Range::Today, kNow, -5 * 3600);
	CHECK_EQ((qz.start + qz.utc_offset) % kDay, 0);
	CHECK(kNow - qz.start < kDay);
	// nothing
	const Report empty = aggregate({}, q);
	CHECK_EQ(empty.total.turns, 0);
	CHECK(empty.total.cache_hit() < 0);
	CHECK(empty.insights.empty());
	CHECK(percent_label(empty.total.avg_occupancy()) == "n/a");
}

void test_insights() {
	const Query q = make_query(Range::Week, kNow, 0);
	std::vector<Turn> turns;
	// codex caches (some turn reads the cache) but this session misses: 12 turns at ~9%
	for (int i = 0; i < 12; ++i) {
		Turn t = turn(kNow - 5000 + i, "miss", "codex", 9000, 1000, 0, 500);
		t.cost = 0.05;
		t.title = "Refactor the parser";
		turns.push_back(t);
	}
	// an engine that never reports caching: no cache finding however low
	for (int i = 0; i < 12; ++i) turns.push_back(turn(kNow - 4000 + i, "agy1", "agy", 9000, 0, 0, 500));
	// a session compacted automatically twice, near the limit
	for (int i = 0; i < 5; ++i) {
		Turn t = turn(kNow - 3000 + i, "full", "claude", 1000, 170000, 1000, 800);
		t.ctx_used = 180000;
		t.ctx_size = 200000;
		turns.push_back(t);
	}
	turns.push_back(compaction(kNow - 2990, "full", "auto", 190000));
	turns.push_back(compaction(kNow - 2980, "full", "auto", 185000));
	// a session high on context without compactions
	for (int i = 0; i < 4; ++i) {
		Turn t = turn(kNow - 2000 + i, "high", "claude", 500, 160000, 500, 300);
		t.ctx_used = 170000;
		t.ctx_size = 200000;
		turns.push_back(t);
	}
	// bots: three alike, one heavy, one light that errors
	auto bot_turns = [&](const std::string& bot, int64_t in, int n, int errors) {
		for (int i = 0; i < n; ++i) {
			Turn t = turn(kNow - 1000 + i, "bot-" + bot, "claude", in, 0, 0, 0);
			t.bot = bot;
			t.error = i < errors;
			turns.push_back(t);
		}
	};
	bot_turns("a", 10000, 3, 0);
	bot_turns("b", 11000, 3, 0);
	bot_turns("c", 12000, 3, 0);
	bot_turns("heavy", 60000, 4, 0);
	bot_turns("light", 2000, 4, 2);
	// injected context: a lot of handoff
	Turn inj = turn(kNow - 500, "inj", "claude", 4000000, 0, 0, 10);
	inj.injected.handoff = 3000000;
	inj.injected.persona = 20000;
	turns.push_back(inj);

	const Report r = aggregate(turns, q, { { "codex", "Codex" }, { "claude", "Claude" }, { "bot:heavy", "Heavy Bot" } });
	const Insight* miss = find(r, Insight::Kind::LowCache, "miss");
	CHECK(miss != nullptr);
	if (miss) {
		CHECK(miss->savable_tokens > 0);
		CHECK(miss->savable_cost > 0); // the session reports a cost
		CHECK(has(miss->detail, "10%"));
		CHECK(has(miss->title, "Refactor the parser"));
		CHECK(miss->engine == "codex");
	}
	CHECK(find(r, Insight::Kind::LowCache, "agy1") == nullptr);
	const Insight* compact = find(r, Insight::Kind::Compactions, "full");
	CHECK(compact != nullptr);
	if (compact) {
		CHECK(has(compact->title, "2 times"));
		CHECK(compact->savable_tokens == 5 * (180000 - 100000));
		CHECK(compact->savable_cost < 0); // no cost reported: tokens only
	}
	CHECK(find(r, Insight::Kind::HighContext, "full") == nullptr); // said once, as compactions
	const Insight* high = find(r, Insight::Kind::HighContext, "high");
	CHECK(high != nullptr);
	if (high) CHECK(has(high->detail, "85%"));
	const Insight* heavy = find(r, Insight::Kind::HeavySpender);
	CHECK(heavy != nullptr);
	if (heavy) {
		CHECK(has(heavy->title, "Heavy Bot"));
		CHECK(heavy->savable_tokens > 0);
	}
	const Insight* light = find(r, Insight::Kind::UnderSpecified);
	CHECK(light != nullptr);
	if (light) CHECK(has(light->detail, "2 of its 4 turns"));
	const Insight* injected = find(r, Insight::Kind::Injected);
	CHECK(injected != nullptr);
	if (injected) CHECK(injected->subject == "handoffs" && has(injected->detail, "Hand off a summary"));
	// ranked by what they could save
	for (size_t i = 1; i < r.insights.size(); ++i)
		if (r.insights[i].kind != Insight::Kind::Trend) CHECK(r.insights[i - 1].savable_tokens >= r.insights[i].savable_tokens);

	// the trend: double the period before
	std::vector<Turn> trend;
	for (int i = 0; i < 4; ++i) trend.push_back(turn(kNow - 100 - i, "now", "claude", 1000, 0, 0, 0));
	for (int i = 0; i < 2; ++i) trend.push_back(turn(q.start - 100 - i, "before", "claude", 1000, 0, 0, 0));
	const Report rt = aggregate(trend, q);
	const Insight* up = find(rt, Insight::Kind::Trend);
	CHECK(up != nullptr);
	if (up) {
		CHECK(has(up->title, "up 100%"));
		CHECK(up->warning);
	}
	CHECK(!rt.insights.empty() && rt.insights.back().kind == Insight::Kind::Trend);
	// a small change is no finding
	trend.push_back(turn(q.start - 300, "before", "claude", 1500, 0, 0, 0));
	const Report flat = aggregate(trend, q);
	CHECK(find(flat, Insight::Kind::Trend) == nullptr);
}

void test_transcripts(const fs::path& tmp) {
	const fs::path projects = tmp / "claude" / "projects";
	fs::create_directories(projects / "-work-app");
	{
		std::ofstream f(projects / "-work-app" / "abc-123.jsonl");
		f << R"({"type":"user","cwd":"/work/app","sessionId":"abc-123","timestamp":"2025-12-16T10:00:00.000Z","message":{"role":"user","content":"Add a login page"}})" "\n";
		// a message written twice (one line per content block): counted once
		f << R"({"type":"assistant","cwd":"/work/app","timestamp":"2025-12-16T10:00:05.000Z","message":{"id":"m1","model":"claude-sonnet-4-5","usage":{"input_tokens":10,"cache_read_input_tokens":1000,"cache_creation_input_tokens":200,"output_tokens":5},"content":[{"type":"text","text":"hi"}]}})" "\n";
		f << R"({"type":"assistant","cwd":"/work/app","timestamp":"2025-12-16T10:00:06.000Z","message":{"id":"m1","model":"claude-sonnet-4-5","usage":{"input_tokens":10,"cache_read_input_tokens":1000,"cache_creation_input_tokens":200,"output_tokens":50},"content":[{"type":"tool_use","name":"Read"}]}})" "\n";
		f << R"({"type":"user","cwd":"/work/app","timestamp":"2025-12-16T10:00:07.000Z","message":{"role":"user","content":[{"type":"tool_result","content":"file"}]}})" "\n";
		f << R"({"type":"assistant","cwd":"/work/app","timestamp":"2025-12-16T10:00:09.000Z","message":{"id":"m2","model":"claude-sonnet-4-5","usage":{"input_tokens":20,"cache_read_input_tokens":1300,"cache_creation_input_tokens":0,"output_tokens":30},"content":[{"type":"text","text":"done"}]}})" "\n";
		f << R"({"type":"system","subtype":"compact_boundary","cwd":"/work/app","timestamp":"2025-12-16T10:05:00.000Z","compactMetadata":{"trigger":"auto","preTokens":170000}})" "\n";
		f << R"({"type":"user","cwd":"/work/app","timestamp":"2025-12-16T11:00:00.000Z","message":{"role":"user","content":[{"type":"text","text":"Now the tests"}]}})" "\n";
		f << R"({"type":"assistant","cwd":"/work/app","timestamp":"2025-12-16T11:00:04.000Z","message":{"id":"m3","model":"claude-sonnet-4-5","usage":{"input_tokens":5,"cache_read_input_tokens":2000,"cache_creation_input_tokens":0,"output_tokens":7},"content":[]}})" "\n";
		// a second file with tools: a Read twice, a failing Bash retried, a big result
		f << "broken {\n";
	}
	{
		std::ofstream f(projects / "-work-app" / "tools-1.jsonl");
		auto use = [&](const char* id, const char* name, const char* input, const char* time) {
			f << R"({"type":"assistant","cwd":"/work/app","timestamp":")" << time << R"(","message":{"id":"m-)" << id
			  << R"(","model":"claude-sonnet-4-5","usage":{"input_tokens":10,"output_tokens":5},"content":[{"type":"tool_use","id":")" << id << R"(","name":")" << name
			  << R"(","input":)" << input << "}]}}\n";
		};
		auto result = [&](const char* id, size_t chars, bool error) {
			f << R"({"type":"user","cwd":"/work/app","timestamp":"2025-12-16T12:00:30.000Z","message":{"role":"user","content":[{"type":"tool_result","tool_use_id":")" << id
			  << R"(","is_error":)" << (error ? "true" : "false") << R"(,"content":")" << std::string(chars, 'x') << "\"}]}}\n";
		};
		f << R"({"type":"user","cwd":"/work/app","timestamp":"2025-12-16T12:00:00.000Z","message":{"role":"user","content":"Fix it"}})" "\n";
		use("t1", "Read", R"({"file_path":"/work/app/src/a.cpp"})", "2025-12-16T12:00:01.000Z");
		result("t1", 4000, false);
		use("t2", "Read", R"({"file_path":"/work/app/src/a.cpp"})", "2025-12-16T12:00:02.000Z");
		result("t2", 4000, false);
		use("t3", "Bash", R"({"command":"make"})", "2025-12-16T12:00:03.000Z");
		result("t3", 100, true);
		use("t4", "Bash", R"({"command":"make"})", "2025-12-16T12:00:04.000Z");
		result("t4", 40000, false);
		use("t5", "Grep", R"({"pattern":"foo"})", "2025-12-16T12:00:05.000Z");
		result("t5", 40, false);
		use("t6", "Grep", R"({"pattern":"foo"})", "2025-12-16T12:00:06.000Z");
		result("t6", 40, false);
	}
	{
		const std::vector<Turn> got = read_claude_transcripts(projects, 0, kNow + 400 * kDay);
		const Turn* tools = nullptr;
		for (const Turn& t : got)
			if (t.session == "tools-1") tools = &t;
		CHECK(tools != nullptr);
		if (tools) {
			const ToolUse& u = tools->tools;
			CHECK(u.present);
			CHECK_EQ(u.calls, 6);
			CHECK_EQ(u.dup_reads, 1);
			CHECK_EQ(u.dup_read_tokens, 1000);
			CHECK(u.dup_files.size() == 1 && u.dup_files[0].path == "src/a.cpp");
			CHECK_EQ(u.errors, 1);
			CHECK_EQ(u.retries, 1);
			CHECK_EQ(u.dup_searches, 1);
			CHECK(u.big.size() == 1 && u.big[0].tool == "Bash" && u.big[0].tokens == 10000 && u.big[0].what == "make");
			CHECK_EQ(u.result_tokens, (4000 + 4000 + 100 + 40000 + 40 + 40) / 4);
		}
	}
	{
	}
	const int64_t since = parse_iso_time("2025-12-16T00:00:00Z");
	std::vector<Turn> got = read_claude_transcripts(projects, since - 1000 * kDay, since + kDay);
	std::erase_if(got, [](const Turn& t) { return t.session != "abc-123"; });
	// the file is fresh (its mtime is now): read whatever the window
	CHECK_EQ(got.size(), size_t(3));
	if (got.size() == 3) {
		const Turn& first = got[0];
		CHECK(first.estimated && first.engine == "claude" && first.session == "abc-123");
		CHECK_EQ(first.in, 30);
		CHECK_EQ(first.cache_read, 2300);
		CHECK_EQ(first.cache_write, 200);
		CHECK_EQ(first.out, 80);
		CHECK(first.title == "Add a login page");
		CHECK(first.model == "claude-sonnet-4-5");
		CHECK_EQ(first.ctx_size, 200000);
		CHECK_EQ(first.ctx_used, 20 + 1300 + 30);
		CHECK_EQ(first.t, parse_iso_time("2025-12-16T10:00:09.000Z"));
		CHECK(got[1].compaction && got[1].pre_tokens == 170000 && got[1].trigger == "auto");
		CHECK_EQ(got[2].tokens(), 2012);
		CHECK(got[2].title == "Add a login page"); // the session's first prompt
		CHECK(got[2].cost == 0.0);
	}
	// only what falls in [since, until)
	got = read_claude_transcripts(projects, since, parse_iso_time("2025-12-16T10:30:00Z"));
	std::erase_if(got, [](const Turn& t) { return t.session != "abc-123"; });
	CHECK_EQ(got.size(), size_t(2));
	CHECK(read_claude_transcripts(tmp / "nothing", 0, kNow).empty());
}

void test_feedback() {
	const Query q = make_query(Range::Week, kNow, 0);
	std::vector<Turn> turns;
	for (int i = 0; i < 12; ++i) {
		Turn t = turn(kNow - 5000 + i, "secret-session-id", "codex", 9000, 1000, 0, 500);
		t.title = "Private conversation title";
		t.cwd = "/Users/someone/private/app";
		t.cost = 0.05;
		turns.push_back(t);
	}
	const Report r = aggregate(turns, q, { { "codex", "Codex" } });
	const FeedbackPrompt p = feedback_prompt(r, q, { { "codex", "Codex" } });
	CHECK(has(p.system, "3 to 6"));
	CHECK(has(p.prompt, "7 days"));
	CHECK(has(p.prompt, "Codex"));
	CHECK(has(p.prompt, "$0.60"));
	CHECK(has(p.prompt, "cache hit"));
	CHECK(has(p.prompt, "low cache hit rate"));
	CHECK(has(p.prompt, "app")); // the project by name
	// no conversation, no paths, no session ids
	CHECK(!has(p.prompt, "Private conversation"));
	CHECK(!has(p.prompt, "/Users/someone"));
	CHECK(!has(p.prompt, "secret-session-id"));
	// the cached answer
	Feedback f;
	f.by = "Claude Code";
	f.t = kNow;
	f.range = "30 days";
	f.markdown = "**Compact earlier**\n\n- a\n";
	const auto back = parse_feedback_file(feedback_file_text(f));
	CHECK(back.has_value());
	if (back) {
		CHECK(back->by == "Claude Code");
		CHECK_EQ(back->t, kNow);
		CHECK(back->range == "30 days");
		CHECK(back->markdown == f.markdown);
	}
	CHECK(!parse_feedback_file("# just markdown").has_value());
}

// the "tools" object of a line, the efficiency numbers and the score with its parts
void test_tools() {
	const auto t = parse_line(R"({"t":1765890000,"in":1000,"cache_read":8000,"tools":{"calls":10,"by_tool":{"Read":6,"Bash":4},"result_tokens":4000,)"
							  R"("dup_reads":2,"dup_read_tokens":900,"reads_after_compact":1,"dup_searches":1,"errors":1,"retries":1,"edit_churn":2,"subagents":1,)"
							  R"("big":[{"tool":"Bash","tokens":12000,"what":"make test"},{"tool":"x"}],"dup_files":[{"path":"src/a.cpp","reads":2,"tokens":900},{"reads":3}]}})");
	CHECK(t && t->tools.present);
	if (t) {
		CHECK_EQ(t->tools.calls, 10);
		CHECK_EQ(t->tools.by_tool.size(), size_t(2));
		CHECK_EQ(t->tools.big.size(), size_t(1)); // the one without tokens dropped
		CHECK_EQ(t->tools.dup_files.size(), size_t(1)); // the one without a path dropped
		CHECK_EQ(t->tools.edit_churn, 2);
		const auto back = parse_line(to_line(*t));
		CHECK(back && back->tools.present && back->tools.dup_read_tokens == 900 && back->tools.big.size() == 1 && back->tools.by_tool.size() == 2);
	}
	CHECK(!parse_line(R"({"t":1765890000})")->tools.present);
	CHECK(!parse_line(R"({"t":1765890000,"tools":"many"})")->tools.present);

	Totals x;
	x.add(*t);
	Turn plain = turn(kNow, "s", "claude", 1000, 0, 0, 0); // no tool data: not in the tool shares
	x.add(plain);
	CHECK_EQ(x.tool_turns, 1);
	CHECK(std::abs(x.calls_per_turn() - 10.0) < 1e-9);
	CHECK(std::abs(x.tokens_per_call() - 400.0) < 1e-9);
	CHECK(std::abs(x.tool_share() - 4000.0 / 9000.0) < 1e-9);
	CHECK(std::abs(x.waste_share() - 900.0 / 9000.0) < 1e-9);
	CHECK(std::abs(x.fail_rate() - 0.2) < 1e-9);
	CHECK(Totals().calls_per_turn() < 0);

	// the score: 100 minus its parts, each from a number shown
	const Score s = score_of(x, 5.0, true);
	CHECK(s.known);
	CHECK_EQ(s.p_waste, 15); // 10% re-read -> 15
	CHECK_EQ(s.p_fail, 20);  // 20% failed / retried -> 20
	CHECK_EQ(s.p_calls, 10); // 2x the median -> 10
	CHECK(s.cache_hit >= 0.79 && s.p_cache == 0);
	CHECK_EQ(s.value, 100 - 15 - 20 - 10);
	CHECK(has(s.explain(), "re-reads 10%"));
	CHECK(has(s.explain(), "2.0"));
	// capped parts, never below 0
	Totals bad;
	Turn awful = turn(kNow, "s", "codex", 100000, 0, 0, 0);
	awful.tools.present = true;
	awful.tools.calls = 100;
	awful.tools.errors = 90;
	awful.tools.dup_read_tokens = 90000;
	bad.add(awful);
	const Score sb = score_of(bad, 1.0, true);
	CHECK_EQ(sb.p_waste, 30);
	CHECK_EQ(sb.p_fail, 25);
	CHECK_EQ(sb.p_calls, 20);
	CHECK_EQ(sb.p_cache, 25);
	CHECK_EQ(sb.value, 0);
	// an engine without caching is not judged on it; nothing known: no score
	CHECK_EQ(score_of(bad, -1, false).p_cache, 0);
	CHECK(!score_of(Totals(), -1, false).known);
}

void test_efficiency_insights() {
	const Query q = make_query(Range::Week, kNow, 0);
	std::vector<Turn> turns;
	auto with_tools = [](Turn t, int64_t calls, int64_t per_call) {
		t.tools.present = true;
		t.tools.calls = calls;
		t.tools.result_tokens = calls * per_call;
		t.tools.by_tool = { { "Read", calls / 2 }, { "Bash", calls - calls / 2 } };
		return t;
	};
	// a file read again in 5 turns of one session
	for (int i = 0; i < 5; ++i) {
		Turn t = with_tools(turn(kNow - 9000 + i, "rr", "claude", 20000, 0, 0, 100), 6, 1000);
		t.title = "Chase the race";
		t.tools.dup_reads = 1;
		t.tools.dup_read_tokens = 8000;
		t.tools.dup_files.push_back({ "src/x.cpp", 2, 8000 });
		turns.push_back(t);
	}
	// heavy Bash output, 4 times
	for (int i = 0; i < 4; ++i) {
		Turn t = with_tools(turn(kNow - 8000 + i, "logs", "codex", 30000, 0, 0, 100), 4, 1000);
		t.tools.big.push_back({ "Bash", "make test", 12000 });
		turns.push_back(t);
	}
	// bots: three alike in calls, one making many more
	auto bot = [&](const std::string& id, int64_t calls) {
		for (int i = 0; i < 3; ++i) {
			Turn t = with_tools(turn(kNow - 7000 + i, "b-" + id, "claude", 10000, 0, 0, 100), calls, 500);
			t.bot = id;
			turns.push_back(t);
		}
	};
	bot("a", 4);
	bot("b", 5);
	bot("c", 6);
	bot("busy", 20);
	// failures and retries: 10 + 4 of 60 calls in these turns, more over all
	for (int i = 0; i < 6; ++i) {
		Turn t = with_tools(turn(kNow - 6000 + i, "fail", "gemini", 5000, 0, 0, 100), 10, 300);
		t.tools.errors = 4;
		t.tools.retries = 3;
		t.tools.dup_searches = 4;
		turns.push_back(t);
	}
	const Report r = aggregate(turns, q, { { "bot:busy", "Busy" } });
	const Insight* reread = find(r, Insight::Kind::Reread);
	CHECK(reread != nullptr);
	if (reread) {
		CHECK(has(reread->title, "src/x.cpp re-read 10"));
		CHECK(has(reread->title, "Chase the race"));
		CHECK_EQ(reread->savable_tokens, 40000);
		CHECK(reread->session == "rr");
	}
	const Insight* heavy = find(r, Insight::Kind::HeavyOutput);
	CHECK(heavy != nullptr);
	if (heavy) {
		CHECK(has(heavy->title, "Bash outputs average 12.0k"));
		CHECK(has(heavy->detail, "head"));
		CHECK_EQ(heavy->savable_tokens, 4 * 10000);
	}
	const Insight* many = find(r, Insight::Kind::ManyCalls);
	CHECK(many != nullptr);
	if (many) CHECK(has(many->title, "Busy makes"));
	const Insight* failing = find(r, Insight::Kind::ToolFailures);
	CHECK(failing != nullptr);
	if (failing) CHECK(has(failing->detail, "24 failed and 18 retried"));
	CHECK(find(r, Insight::Kind::DupSearches) != nullptr);
	// the tables of the section
	CHECK(!r.rereads.empty() && r.rereads[0].path == "src/x.cpp" && r.rereads[0].reads == 10);
	CHECK(!r.heavy.empty() && r.heavy[0].tool == "Bash" && r.heavy[0].tokens == 12000);
	CHECK(!r.by_tool.empty() && r.by_tool[0].first == "Bash");
	CHECK(r.by_actor.size() == 4);
	bool scored = false;
	for (const Row& row : r.by_actor)
		if (row.key == "bot:busy") {
			scored = true;
			CHECK(row.score.known);
			CHECK(row.score.p_calls > 0);
			CHECK(row.score.calls_ratio > 3.0);
		}
	CHECK(scored);
	// the feedback has the tool numbers but not the file names
	const FeedbackPrompt p = feedback_prompt(r, q);
	CHECK(has(p.prompt, "## Tool calls"));
	CHECK(has(p.prompt, "a .cpp file"));
	CHECK(!has(p.prompt, "src/x.cpp"));
	CHECK(!has(p.prompt, "make test"));
	CHECK(has(p.prompt, "efficiency score"));
	// ranked by tokens savable
	for (size_t i = 1; i < r.insights.size(); ++i)
		if (r.insights[i].kind != Insight::Kind::Trend) CHECK(r.insights[i - 1].savable_tokens >= r.insights[i].savable_tokens);
}

// the fixture: every kind of finding shows up, and it reads back from its lines
void test_demo() {
	const std::vector<Turn> demo = demo_turns(kNow);
	CHECK(demo.size() > 200);
	const Report r = aggregate(demo, make_query(Range::Month, kNow, 0), { { "codex", "Codex" } });
	CHECK(r.by_engine.size() >= 6);
	CHECK(r.total.compact_auto > 0);
	CHECK(!r.engines_no_cost.empty());
	CHECK(find(r, Insight::Kind::LowCache) != nullptr);
	CHECK(find(r, Insight::Kind::HeavySpender) != nullptr);
	CHECK(find(r, Insight::Kind::Reread) != nullptr);
	CHECK(find(r, Insight::Kind::HeavyOutput) != nullptr);
	CHECK(find(r, Insight::Kind::ManyCalls) != nullptr);
	size_t same = 0;
	for (const Turn& t : demo)
		if (const auto back = parse_line(to_line(t)); back && back->tokens() == t.tokens() && back->compaction == t.compaction) ++same;
	CHECK_EQ(same, demo.size());
}

void test_labels() {
	CHECK(tokens_label(950) == "950");
	CHECK(tokens_label(12400) == "12.4k");
	CHECK(tokens_label(412300) == "412k");
	CHECK(tokens_label(3200000) == "3.2M");
	CHECK(cost_label(0.004) == "<$0.01");
	CHECK(cost_label(12.3) == "$12.30");
	CHECK(cost_label(0) == "$0");
	CHECK(percent_label(0.425) == "42%" || percent_label(0.425) == "43%");
	CHECK(project_name("/a/b/c", {}) == "c");
	CHECK(project_name("/a/b/c", { "/a/b" }) == "b");
	CHECK(project_name("/a/bc", { "/a/b" }) == "bc"); // not under /a/b
	CHECK(project_name("C:\\w\\app\\src", { "C:/w/app" }) == "app");
	CHECK(project_name("", {}) == "(no folder)");
}

} // namespace

int main(int argc, char** argv) {
	// editor_usage_tests --fixture <file> [cwd]: the demo month as a turns.jsonl (screenshots)
	if (argc >= 3 && std::string(argv[1]) == "--fixture") {
		std::ofstream f(argv[2], std::ios::binary);
		for (const Turn& t : demo_turns(static_cast<int64_t>(std::time(nullptr)), argc >= 4 ? argv[3] : "/work/odin-demo")) f << to_line(t) << "\n";
		return f ? 0 : 1;
	}
	const fs::path tmp = fs::temp_directory_path() / std::format("odin-usage-tests-{}", static_cast<long long>(std::time(nullptr)));
	fs::remove_all(tmp);
	fs::create_directories(tmp);
	test_parse();
	test_read_files(tmp);
	test_aggregate();
	test_insights();
	test_transcripts(tmp);
	test_feedback();
	test_tools();
	test_efficiency_insights();
	test_demo();
	test_labels();
	fs::remove_all(tmp);
	std::printf("%d checks, %d failures\n", g_checks, g_failures);
	return g_failures == 0 ? 0 : 1;
}
