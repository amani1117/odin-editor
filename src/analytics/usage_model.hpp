// "AI: Token Usage…" — the pure side: what the sessions spent, read from the turn log every engine's
// session writes (<config>/usage/turns.jsonl, one JSON line per finished turn or compaction, rotated
// as turns-<date>.jsonl), aggregated for a range / project / engine, and the "workflow health"
// insights computed from it (each with the numbers behind it and, when it can be estimated, what it
// could save). Cross-engine: nothing here knows one engine from another but by its id.
//
// History from before the log existed: Claude Code's transcripts (<claude home>/projects/*/*.jsonl)
// carry each API call's usage; read_claude_transcripts turns them into turns marked `estimated`
// (no cost, the context size guessed from the model), only for the time before the log's first line.
//
// No UI, no editor: unit-tested (tests/unit_usage_model.cpp). The window is usage_window.cpp.
#pragma once

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace ed::analytics {

namespace fs = std::filesystem;

// what Odin put into the prompt on top of the user's words (handoffs, a bot's persona, …), in tokens
struct Injected {
	int64_t handoff = 0, instructions = 0, persona = 0, skills = 0, other = 0;
	int64_t total() const { return handoff + instructions + persona + skills + other; }
	Injected& operator+=(const Injected& o);
};

// what the turn's tool calls did (the line's "tools" object; absent: present = false)
struct ToolUse {
	struct Big {
		std::string tool, what; // "Bash", its command / path (shown in the window, never sent anywhere)
		int64_t tokens = 0;
	};
	struct File {
		std::string path; // relative to the session's folder
		int64_t reads = 0, tokens = 0;
	};
	bool present = false;
	int64_t calls = 0, result_tokens = 0, dup_reads = 0, dup_read_tokens = 0, reads_after_compact = 0, dup_searches = 0;
	int64_t errors = 0, retries = 0, edit_churn = 0, subagents = 0;
	std::vector<std::pair<std::string, int64_t>> by_tool; // "Read" -> calls
	std::vector<Big> big;        // the heavy results
	std::vector<File> dup_files; // files read more than once
};

// one line of the log: a finished turn, or a compaction (kind "compaction")
struct Turn {
	bool compaction = false;
	int64_t t = 0; // unix seconds
	std::string session, title, engine, model, cwd, bot, origin;
	int64_t in = 0, cache_read = 0, cache_write = 0, out = 0; // in: fresh input
	double cost = 0.0;    // USD, 0 = unknown
	double seconds = 0.0; // how long the turn ran
	int64_t ctx_used = 0, ctx_size = 0; // the context at the turn's end
	Injected injected;
	bool error = false;
	ToolUse tools;
	// compaction lines
	std::string trigger; // "auto" / "manual"
	int64_t pre_tokens = 0;
	// read from a transcript (history from before the log): no cost, the context size guessed
	bool estimated = false;

	int64_t input() const { return in + cache_read + cache_write; }
	int64_t tokens() const { return input() + out; }
};

// a line of turns.jsonl; nullopt when it is not one (not JSON, no "t", an unknown kind). Missing
// fields are 0 / empty, unknown ones ignored.
std::optional<Turn> parse_line(std::string_view line);
// a Turn as a line (the fixtures, tests)
std::string to_line(const Turn& turn);

// the turns of one log file with t >= since (streamed line by line; bad lines skipped)
size_t read_log(const fs::path& file, int64_t since, std::vector<Turn>& out);
// every log of the folder (turns.jsonl and the rotated turns-<date>.jsonl; a rotated one whose date is
// before `since` is not opened), oldest first
std::vector<Turn> read_log_dir(const fs::path& dir, int64_t since);
// Claude Code's transcripts under `projects` (<claude home>/projects): one estimated turn per prompt
// (its API calls summed, each message counted once), compactions from compact_boundary lines; only
// what happened in [since, until). Files not modified since `since` are not opened.
std::vector<Turn> read_claude_transcripts(const fs::path& projects, int64_t since, int64_t until);
// "2026-11-30T10:00:01.000Z" -> unix seconds (0 when it is not one)
int64_t parse_iso_time(std::string_view text);

// ---- the selection ----

enum class Range { Today, Week, Month };

struct Query {
	int64_t start = 0, end = 0; // [start, end): the period shown
	int64_t prev_start = 0;     // [prev_start, start): the one before (the trend)
	std::vector<std::string> roots; // the workspace's roots (the projects' names)
	bool only_project = false;      // "this project": only cwds under one of the roots
	std::string engine;             // one engine ("" all)
	int64_t utc_offset = 0;         // seconds east of UTC (the days of the chart are local days)
	std::string range_label = "7 days";
};

// the period of `range` ending at `now`: Today from local midnight, 7 / 30 days back
Query make_query(Range range, int64_t now, int64_t utc_offset);
// the local time zone's offset from UTC now (seconds east)
int64_t local_utc_offset(int64_t now);
// the label of a range: "Today", "7 days", "30 days"
const char* range_label(Range range);

// ---- the numbers ----

struct Totals {
	int64_t in = 0, cache_read = 0, cache_write = 0, out = 0;
	double cost = 0.0;
	int turns = 0, cost_turns = 0, errors = 0, estimated_turns = 0;
	double seconds = 0.0;
	double occupancy_sum = 0.0; // Σ ctx_used / ctx_size over the turns that know both
	int occupancy_n = 0;
	Injected injected;
	int compact_auto = 0, compact_manual = 0;
	int sessions = 0;
	// tool calls (over the turns whose line says them: tool_turns)
	int tool_turns = 0;
	int64_t calls = 0, result_tokens = 0, dup_reads = 0, dup_read_tokens = 0, reads_after_compact = 0, dup_searches = 0;
	int64_t tool_errors = 0, retries = 0, edit_churn = 0, subagents = 0;
	int64_t tool_input = 0; // the input of the turns with tool data (the shares' base)

	void add(const Turn& t);
	int64_t input() const { return in + cache_read + cache_write; }
	int64_t tokens() const { return input() + out; }
	// cache_read / (in + cache_read + cache_write); -1 when there was no input
	double cache_hit() const;
	// average context occupancy at the end of a turn (0..1); -1 unknown
	double avg_occupancy() const;
	// Odin-injected tokens / input; -1 when there was no input
	double injected_share() const;
	bool cost_known() const { return cost_turns > 0; }
	// USD per turn, over the turns that report a cost; -1 unknown
	double cost_per_turn() const;
	int64_t tokens_per_turn() const { return turns > 0 ? tokens() / turns : 0; }
	// tool calls per turn, result tokens per call, the input's share from tool results / from re-reads,
	// failed + retried calls per call: -1 when no turn said its tools
	double calls_per_turn() const;
	double tokens_per_call() const;
	double tool_share() const;
	double waste_share() const;
	double fail_rate() const;
};

// how well a session / bot / flow / engine works, 0-100, never a black box: 100 minus four penalties,
// each shown with the number it comes from
struct Score {
	bool known = false; // no tool data and no cache data: nothing to score
	int value = 0;
	double waste = -1, fail_rate = -1, calls_ratio = -1, cache_hit = -1; // the inputs (-1 not known)
	int p_waste = 0, p_fail = 0, p_calls = 0, p_cache = 0;               // the points each one cost
	std::string explain() const; // "re-reads 12% of input −18 · failures 5% −5 · calls 1.4× median −4 · cache hit 71% −5"
};
// `calls_median`: the median calls per turn of its peers (<= 0 unknown); `caches`: its engine caches
Score score_of(const Totals& t, double calls_median, bool caches);

// a row of a breakdown table
struct Row {
	std::string key;   // engine id, model, origin, bot id, project name, session key
	std::string label; // what to show ("" = key)
	Totals totals;
	// session rows: what opens it
	std::string engine, cwd, title;
	int64_t last = 0; // its newest turn
	bool estimated = false; // every turn of it is from a transcript
	Score score;
};

// a bar of the chart: a local day (an hour for Today)
struct Day {
	int64_t start = 0; // its first second (UTC seconds)
	int64_t in = 0, cache_read = 0, cache_write = 0, out = 0;
	double cost = 0.0;
	int turns = 0;
	int64_t tokens() const { return in + cache_read + cache_write + out; }
};

struct Insight {
	enum class Kind { LowCache, Compactions, HighContext, Injected, HeavySpender, UnderSpecified, Trend, Reread, HeavyOutput, ManyCalls, ToolFailures, DupSearches, ReadsAfterCompact };
	Kind kind = Kind::LowCache;
	bool warning = true;   // amber; false: an observation (info)
	std::string title;     // "Low cache hit rate on Codex"
	std::string detail;    // the numbers behind it and what to do
	std::string subject;   // what it is about (engine / session title / bot)
	std::string session;   // a session it points at (a click opens it): its key
	std::string engine, cwd; // that session's
	int64_t savable_tokens = 0; // an estimate; 0 = not computable
	double savable_cost = -1.0; // USD, -1 = not computable
};

// a file read again and again (across the turns of a session)
struct Reread {
	std::string path, session, session_label, engine, cwd;
	int64_t reads = 0, tokens = 0;
};
// a heavy tool result
struct HeavyResult {
	std::string tool, what, session, session_label, engine, cwd;
	int64_t tokens = 0;
};

struct Report {
	Totals total, previous;
	std::vector<Row> by_engine, by_model, by_origin, by_bot, by_project, top_sessions;
	std::vector<Row> by_actor; // bots, flows, routines, background tasks (the efficiency table)
	std::vector<std::pair<std::string, int64_t>> by_tool; // calls per tool, most first
	std::vector<Reread> rereads;    // the files re-read most (tokens), at most 10
	std::vector<HeavyResult> heavy; // the heaviest tool results, at most 10
	std::vector<Day> days;
	int64_t bucket_seconds = 86400; // a bar's span: a day, an hour for Today
	std::vector<Insight> insights;
	std::vector<std::string> engines;          // every engine seen in the range (any scope), for the chips
	std::vector<std::string> engines_no_cost;  // engines with turns but no cost reported
	int64_t first = 0, last = 0;               // the first / last turn shown
	bool has_estimated = false;
};

// the project a cwd belongs to: the name of the root that holds it, else the cwd's folder name
std::string project_name(const std::string& cwd, const std::vector<std::string>& roots);
bool under_roots(const std::string& cwd, const std::vector<std::string>& roots);

// everything the window shows for `query`. `names`: engine id -> its short name (insight texts;
// missing ones use the id)
Report aggregate(const std::vector<Turn>& turns, const Query& query,
	const std::vector<std::pair<std::string, std::string>>& names = {});
// the insights alone (aggregate calls it): ranked by savable tokens, then warnings, then the trend
std::vector<Insight> compute_insights(const std::vector<Turn>& shown, const Totals& total, const Totals& previous,
	const std::vector<std::pair<std::string, std::string>>& names, const std::vector<std::string>& caching_engines);
// the actor of a turn (bot / flow / routine / background task): its key ("bot:revi", "flow:<title>") and
// label; "" for the user's own chats
std::pair<std::string, std::string> actor_of(const Turn& t, const std::vector<std::pair<std::string, std::string>>& names);

// ---- "Get Feedback": what the engine is asked ----

// the system prompt and the prompt: the aggregated numbers and the insights (no conversation, no
// paths: projects by name, sessions not named), asking for 3-6 prioritized recommendations
struct FeedbackPrompt {
	std::string system, prompt;
};
FeedbackPrompt feedback_prompt(const Report& report, const Query& query,
	const std::vector<std::pair<std::string, std::string>>& names = {});

// the cached answer (<config>/usage/feedback.md): a first line "<!-- odin-usage-feedback by=<name> t=<unix> range=<label> -->"
struct Feedback {
	std::string by, range, markdown;
	int64_t t = 0;
};
std::string feedback_file_text(const Feedback& feedback);
std::optional<Feedback> parse_feedback_file(std::string_view text);

// ---- fixtures ----
// a deterministic month of made-up turns ending at `now`: several engines (with and without cost and
// caching), bots, flows, routines, compactions, errors (tests, screenshots, `editor_usage_tests --fixture`)
std::vector<Turn> demo_turns(int64_t now, const std::string& cwd = "/work/odin-demo");

// ---- labels ----
std::string tokens_label(int64_t tokens);   // 950, 12.4k, 3.2M
std::string cost_label(double usd);         // $0.42, $12.30, <$0.01
std::string percent_label(double fraction); // 42%

} // namespace ed::analytics
