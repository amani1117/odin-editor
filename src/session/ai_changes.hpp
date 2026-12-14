// AI CHANGES: what a Claude Code session itself changed, read from its transcript
// (Claude Code's .jsonl, and its subagents' next to it), independent of git: a commit,
// a push, a branch switch or a folder outside any repository never hide it.
//
// Every successful Edit / MultiEdit / Write / NotebookEdit result in a transcript carries
// the file's path and the hunks of that step (`structuredPatch`); many also carry the
// whole file as it was before the step (`originalFile`; a created file: type "create").
// A file's baseline is its content before the session's first step on it: the earliest
// step that has the content before it, with the steps before that one undone; else the
// file on disk now with every step undone (hunk by hunk, found at their line or nearby).
//
// Pure code (no widgets, no process): the agent view reads transcripts on a worker.
#pragma once

#include "core/json.hpp"

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace ed::session {

namespace fs = std::filesystem;

struct AiHunk {
	int old_start = 0, old_lines = 0, new_start = 0, new_lines = 0;
	std::vector<std::string> lines; // " context", "-removed", "+added"
};

struct AiStep {
	std::string time; // the transcript line's timestamp (ISO 8601: sorts as text)
	std::string tool; // "Edit"
	std::vector<AiHunk> hunks;
	bool created = false; // a Write that made the file
	bool anchor = false;  // the step whose content-before is the file's `before`
};

struct AiFile {
	std::string path; // absolute, '/' separators
	std::vector<AiStep> steps;
	// the content before the earliest step that recorded it (see AiStep::anchor)
	std::string before;
	std::string before_time;
	bool has_before = false;
	bool before_absent = false; // that step created the file
	int added = 0, removed = 0; // the hunks' lines, summed (a fallback when no baseline is known)
};

class AiChangeLog {
public:
	// one line of a transcript (or of the live stream: "tool_use_result")
	void apply_line(std::string_view line);
	// what was appended to a transcript since the last call; false when nothing was
	bool read_file(const fs::path& jsonl);
	// the transcript and its subagents' (<id>/subagents/*.jsonl)
	bool read_session(const fs::path& jsonl);

	// files in the order the session first changed them
	const std::vector<AiFile>& files() const { return files_; }
	// the session ran shell commands (they may have changed files no tool result names)
	bool ran_commands() const { return ran_commands_; }
	// the folders the session's and its agents' shell commands worked in (cd x, git -C x ...), as written
	const std::vector<std::string>& command_dirs() const { return command_dirs_; }
	// absolute paths the commands printed (worktree candidates: the caller keeps real worktrees)
	const std::vector<std::string>& printed_paths() const { return printed_paths_; }

private:
	void apply_result(const Json& line, const Json& result, const std::string& tool_id);
	AiFile& file(const std::string& host_path);

	struct Pending {
		std::string name, path;
	};
	std::unordered_map<std::string, Pending> tools_; // tool_use id -> its tool
	std::vector<AiFile> files_;
	std::unordered_map<std::string, size_t> index_; // path -> files_
	std::unordered_map<std::string, uintmax_t> offsets_; // transcript -> bytes read
	std::unordered_map<std::string, std::string> partial_; // transcript -> an unfinished last line
	bool ran_commands_ = false;
	std::vector<std::string> command_dirs_;
	std::vector<std::string> printed_paths_;
	uint64_t sequence_ = 0; // lines without a timestamp (the live stream) keep their order
	std::string uri_base_;  // a remote transcript's "ssh://host": its paths become URIs
};

struct AiBaseline {
	bool known = false;  // false: a step could not be undone (the file changed since)
	bool absent = false; // the file did not exist (the session created it)
	std::string text;
};
// the file before the session's first step on it; `current` is the file on disk now
// (nullopt: it does not exist), used only when no step recorded the content before it
AiBaseline ai_baseline(const AiFile& file, const std::optional<std::string>& current);
// undoes one step on a text: false when a hunk is not found
bool ai_undo_step(const AiStep& step, std::string& text);
// a unified diff of the hunks of every step (when no baseline is known), paths as given
std::string ai_steps_diff(const AiFile& file, const std::string& shown_path);

} // namespace ed::session
