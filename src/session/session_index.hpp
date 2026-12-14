// The sessions list's first stage: what a transcript is (its first prompt, its folder, when it
// was last written to) without reading it whole. A transcript is read at its head (the first
// prompt, the folder) and its tail (the last line's time), never in between; what was read is
// kept in a sidecar index (<config>/session-index/<projects folder>.json) keyed by path, size
// and modification time, so a list of hundreds of sessions fills from the index at once and is
// revalidated on a worker (only new or changed transcripts are read again).
//
// Pure code (files only, no widgets): thread-safe, the UI thread asks for the cached entries
// and workers revalidate.
#pragma once

#include <cstdint>
#include <filesystem>
#include <map>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

namespace ed::session {

namespace fs = std::filesystem;

struct TranscriptMeta {
	std::string path;    // the .jsonl ('/' separators)
	std::string id;      // Claude Code's session id (the file's name)
	std::string title;   // the first prompt, shortened ("" none yet)
	std::string custom_title, ai_title; // Claude Code's own: its "custom-title" / "ai-title" lines (head or tail)
	std::string cwd;     // the folder it ran in, from its first lines ("" unknown)
	uintmax_t size = 0;
	int64_t mtime = 0;   // the file's last write, Unix seconds
	int64_t stamp = 0;   // the same in the file clock's own ticks (the index's key: exact, no rounding)
	int64_t last = 0;    // the time of its last line (Unix seconds, 0 unknown)
};

// how much of a transcript is read: its head (more when no prompt is in it), its tail
inline constexpr size_t kMetaHead = 64 * 1024, kMetaHeadMax = 512 * 1024, kMetaTail = 16 * 1024;

// the meta of one transcript (seeks: at most kMetaHeadMax + kMetaTail bytes are read)
TranscriptMeta read_transcript_meta(const fs::path& jsonl, uintmax_t size, fs::file_time_type mtime);
// the time of the last complete line of a transcript's tail that has a "timestamp"
int64_t last_line_time(std::string_view tail);
// at most `limit` bytes from `offset` of a file
std::string read_range(const fs::path& path, uintmax_t offset, size_t limit);
// a file time as Unix seconds
int64_t unix_seconds(fs::file_time_type time);

// The second stage (opening a session): a long transcript's newest part is shown first. Where
// a part of a transcript (its tail, cut anywhere) may start: the first line in it that is a
// prompt of the user (a turn whole, not the results of tools nor a subagent's line), else
// after its first line break; npos when it holds no whole line.
size_t tail_turn_start(std::string_view tail);
// a transcript is shown in two steps (its tail first) from this size on, the tail this long
inline constexpr uintmax_t kTailFirstFrom = 4u << 20;
inline constexpr size_t kTailFirstBytes = 1u << 20;

// ---- an engine's own history (engine::NativeHistory), read only ----
// Codex's rollouts (~/.codex/sessions/<y>/<m>/<d>/rollout-<time>-<id>.jsonl): their session id (the
// session_meta line, else the file's name), folder and first prompt from the head. false: not a rollout.
bool codex_rollout_meta(std::string_view head, std::string_view file_stem, TranscriptMeta& m);
// a rollout as the editor's transcript (Claude's .jsonl shape: the init line, the prompts, the
// answers, the shell commands and their output), so the chat shows it and the session resumes on it
std::vector<std::string> codex_rollout_transcript(std::string_view text, const std::string& session_id, const std::string& cwd);
// a native history's file of that format ("codex-rollout": rollout-*.jsonl)
bool native_transcript_file(std::string_view format, std::string_view file_name);

class TranscriptIndex {
public:
	// the index files go in `dir` (created when one is saved)
	explicit TranscriptIndex(fs::path dir) : dir_(std::move(dir)) {}

	// what the index holds for a projects folder (<claude home>/projects/<name>), as last
	// saved: no transcript is read nor listed (the index file is read once)
	std::vector<TranscriptMeta> cached(const fs::path& folder);
	// the folder listed: unchanged transcripts from the index, new / changed ones read (head and
	// tail), gone ones dropped; the index saved when it changed. `read`: how many were read.
	std::vector<TranscriptMeta> scan(const fs::path& folder, size_t* read = nullptr);
	// an engine's own history (engine::NativeHistory: `root`, `format`): its files found under the
	// root (a few folders deep), read as that format, kept in the index as the others are. Files
	// that are not sessions of that format are left out.
	std::vector<TranscriptMeta> scan_native(const fs::path& root, const std::string& format, size_t* read = nullptr);

	// the editor's index (<config>/session-index)
	static TranscriptIndex& shared();

private:
	struct Folder {
		bool loaded = false;
		std::map<std::string, TranscriptMeta> entries; // by path
	};
	Folder& folder_of(const fs::path& folder); // the mutex held
	Folder& folder_at(const std::string& key, const fs::path& file); // the mutex held
	fs::path file_of(const fs::path& folder) const;
	fs::path native_file(const std::string& format) const;
	void save(const fs::path& folder, const Folder& f) const;
	void save_to(const fs::path& file, const std::string& label, const Folder& f) const;

	fs::path dir_;
	std::mutex mutex_;
	std::map<std::string, Folder> folders_;
};

} // namespace ed::session
