// The usage log: one JSON line per finished turn and one per compaction, for every engine, in
// <config>/usage/turns.jsonl (the analytics read it: src/analytics). Pure line builders (unit tested
// in tests/unit_usage_log.cpp) and an append that rotates the file at ~20 MB (turns-<date>.jsonl).
//
// CONTRACT (v1), one object per line, keys in this order:
//   {"v":1,"kind":"turn","t":<unix s>,"session":"<key>","title":"..","engine":"<id, never empty>",
//    "model":"..","cwd":"..","bot":"<bot id or empty>","origin":"chat|flow|routine|background|assistant",
//    "in":<fresh input tokens>,"cache_read":N,"cache_write":N,"out":N,"cost":<USD, 0 unknown>,
//    "seconds":S,"ctx_used":N,"ctx_size":N,
//    "injected":{"handoff":tok,"instructions":tok,"persona":tok,"skills":tok,"other":tok},"error":bool,
//    "tools":{"calls":N,"by_tool":{"Read":n,..},"result_tokens":N,"dup_reads":N,"dup_read_tokens":N,
//      "reads_after_compact":N,"dup_searches":N,"errors":N,"retries":N,"edit_churn":N,"subagents":N,
//      "big":[{"tool":"Bash","tokens":N,"what":".."}],"dup_files":[{"path":"<rel>","reads":N,"tokens":N}]}}
//   (session/tool_patterns; tokens there are estimates, chars / 4)
//   {"v":1,"kind":"compaction","t":..,"session":"..","title":"..","engine":"..","model":"..","cwd":"..",
//    "bot":"..","origin":"..","trigger":"auto|manual","pre_tokens":N}
// "injected" are ESTIMATES (chars / 4); ctx_size may be an estimate too (engine/context_window) when
// the engine did not say it.
#pragma once

#include "session/agent_protocol.hpp"

#include <cstdint>
#include <filesystem>
#include <string>

namespace ed::session {

namespace fs = std::filesystem;

// who the line is about
struct UsageMeta {
	std::string session, title, engine, model, cwd, bot;
	std::string origin = "chat"; // chat | flow | routine | background | assistant
};

std::string usage_turn_line(const UsageMeta& meta, const TurnStats& stats, int64_t when);
std::string usage_compaction_line(const UsageMeta& meta, const Compaction& compaction, int64_t when);

// <dir>/turns.jsonl gets `line` ("\n" added); a file past `max_bytes` is renamed turns-<YYYY-MM-DD>.jsonl
// first (turns-<date>-2.jsonl... when taken). false when it cannot be written.
inline constexpr uintmax_t kUsageLogMax = 20u * 1024u * 1024u;
bool usage_append(const fs::path& dir, const std::string& line, int64_t when, uintmax_t max_bytes = kUsageLogMax);
// <config>/usage
fs::path usage_dir();

} // namespace ed::session
