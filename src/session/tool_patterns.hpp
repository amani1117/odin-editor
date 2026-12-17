// How efficiently a session uses its tools, every engine (an ACP agent's tool calls are mapped onto
// the same Tool blocks as Claude Code's: Read / Edit / Write / Bash / Grep / Glob / mcp__server__tool):
// the calls by tool, the tokens their results put into the context (an ESTIMATE: chars / 4), files read
// again with nothing written to them since (after a compaction counted apart: expected), searches
// repeated with no edit in between, failed calls and their retries, a file edited over and over in one
// turn, delegations. A session's memory (Conversation keeps one); each turn gets the deltas since the
// last one (TurnStats::tools, the usage log's "tools"). Pure: tests/unit_usage_log.cpp.
#pragma once

#include <cstdint>
#include <map>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace ed {
class Json;
}

namespace ed::session {

struct Block;

// one finished tool call
struct ToolCall {
	std::string name;       // "Read", "mcp__odin__delegate"
	std::string input_json; // its input
	size_t result_chars = 0;
	bool failed = false;
};

struct BigResult {
	std::string tool;  // "Bash"
	int64_t tokens = 0;
	std::string what;  // "cmake --build", "main.cpp" (no secrets: env assignments and token-like words out)
};
struct DupFile {
	std::string path; // relative to the session's folder when below it
	int reads = 0;    // reads that read again what was read already
	int64_t tokens = 0;
};

// the deltas of a turn (or a session's totals)
struct ToolStats {
	int calls = 0;
	std::map<std::string, int> by_tool; // "Read", "Edit", "Bash", "Agent", "MCP:odin"...
	int64_t result_tokens = 0;
	int dup_reads = 0;
	int64_t dup_read_tokens = 0;
	int reads_after_compact = 0;
	int dup_searches = 0;
	int errors = 0, retries = 0;
	int edit_churn = 0;   // files edited 4 times or more in the turn
	int subagents = 0;    // Agent / Task delegations
	int64_t subagent_tokens = 0; // their reports' size (estimate)
	std::vector<BigResult> big;  // results over 8k tokens, the 3 biggest
	std::vector<DupFile> dup_files; // the 5 files read again the most
	int files_reread = 0;           // the session's totals: the files read again at least once
	bool empty() const { return calls == 0; }
};

// the "tools" object of the usage log's turn line
Json tool_stats_json(const ToolStats& stats);

// "Bash" / "Agent" / "MCP:<server>": how a tool is counted
std::string tool_bucket(std::string_view name);
// a search's key (Grep / Glob: their input; a shell search: grep / rg / find / ag / fd / git grep / ls,
// whitespace and a leading `cd dir &&` out); "" not a search
std::string search_key(std::string_view name, const Json& input);
// what a big result was, safe to keep: a command's program and main words (env assignments, secrets
// out), a file's name, a search's pattern (shortened)
std::string safe_what(std::string_view name, const Json& input);

class ToolPatterns {
public:
	explicit ToolPatterns(std::string cwd = {}) : cwd_(std::move(cwd)) {}
	void set_cwd(std::string cwd) { cwd_ = std::move(cwd); }
	// a finished call, in the order they were made
	void add(const ToolCall& call);
	// the finished Tool blocks not seen yet (by tool_id), in order
	void observe(const std::vector<Block>& blocks);
	// the context was compacted: what was read before is not in it any more
	void compaction();
	// the turn's deltas (and a new turn starts)
	ToolStats take_turn();
	// the session's totals
	const ToolStats& session() const { return total_; }

private:
	struct Range {
		int64_t from = 0, to = INT64_MAX; // lines [from, to); the whole file [0, max)
	};
	struct FileReads {
		std::vector<Range> now;    // read since its last write, in the context
		std::vector<Range> before; // read before the last compaction (and not written since)
	};
	void count(ToolStats& s, const ToolCall& call, const std::string& bucket, int64_t tokens);
	std::string rel(const std::string& path) const;
	std::string cwd_;
	std::map<std::string, FileReads> reads_;
	std::set<std::string> searches_; // since the last edit / compaction
	std::map<std::string, int> turn_edits_;
	std::map<std::string, DupFile> turn_dups_, total_dups_;
	std::string last_failed_; // tool + input of the last call when it failed ("" it did not)
	std::set<std::string> seen_ids_;
	ToolStats turn_, total_;
};

} // namespace ed::session
