// AI sessions: the pure part (no widgets; the hook / transcript parts below are Claude Code's), ported from
// claude_sessions_model.odin and review_mode_model.odin (ADR 0015).
//
// A session runs `claude --settings <dir>/claude-hooks.json` in the repository
// root. That settings file holds ONLY the editor's status hooks (Claude Code
// merges --settings with the user's settings, so the user's own hooks keep
// working and ~/.claude is never touched). Every hook runs the generated
// status-hook script, which copies the hook's JSON payload (stdin) into the
// file named by $ODIN_CLAUDE_STATUS, set only in the environment of
// terminals this editor starts:
//
//   UserPromptSubmit / PreToolUse / PostToolUse / SubagentStart -> Working
//   Notification (permission / idle / input)                    -> Waiting
//   Stop / SessionEnd / SessionStart, the process exiting       -> Stopped
#pragma once
#include <optional>

#include "engine/engine_catalog.hpp"

#include <cstdint>
#include <filesystem>
#include <functional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

namespace ed::session {

namespace fs = std::filesystem;

inline constexpr const char* kStatusEnv = "CLAUDE_STATUS"; // ODIN_CLAUDE_STATUS (and CUSTOM_EDITOR_CLAUDE_STATUS)
inline constexpr const char* kCommandEnv = "CLAUDE_CMD"; // ODIN_CLAUDE_CMD (or CUSTOM_EDITOR_CLAUDE_CMD): overrides `claude` (a wrapper, a fake for tests)
// the override split on spaces ("python3 fake.py"); "claude" alone otherwise
std::vector<std::string> command_words(const std::string& command);

enum class Status { Stopped, Working, Waiting };
const char* status_label(Status status);

struct HookPayload {
	std::string session_id, cwd, event, notification_type, message, tool_name, transcript_path;
};
bool parse_hook_payload(std::string_view text, HookPayload& out);
// the status an event leads to; false when it does not change the status
bool event_status(const HookPayload& payload, Status& status);

// A session the editor knows: started here (live while its terminal runs),
// or found in Claude Code's history of the repository (~/.claude/projects).
struct SessionRecord {
	std::string key;        // ours: "<time>-<n>"; history entries: "h-<claude id>"
	std::string repo;       // repository root ('/' separators)
	std::string claude_id;  // Claude Code's session_id (from the hooks or the transcript file name)
	std::string base_rev;   // HEAD when the session started; "" = unknown (the empty tree)
	std::string title;      // what the session is called everywhere (session_title(): set by refresh_title)
	std::string prompt;     // its first prompt (the start of it, as typed)
	std::string custom_title; // the name the user gave it ("" none: automatic)
	std::string auto_title;   // the engine's own title (Claude Code's ai-title / custom-title, an ACP
	                          // session's title) or the one a routine gave it ("" none)
	std::string claude_seen;  // the last title read from Claude Code's transcript (a newer one replaces auto_title)
	std::string message;    // the last notification
	std::string transcript; // the .jsonl path, when known
	Status status = Status::Stopped;
	int64_t started = 0, updated = 0; // seconds since the epoch
	bool history = false;   // found on disk, not started by this editor
	std::set<std::string> reviewed;
	// the engine session ids it had before (an engine switch, Continue fresh, Edit Context): their
	// transcripts are its past, never rows of their own ("past" lines in sessions.tsv)
	std::set<std::string> past_ids;
	// the agent view: where Claude runs (a project of a monorepo), its model and permission mode
	std::string cwd, model, mode;
	std::string agent; // the teammate the session runs as ("maestro"); "" plain Claude
	std::string engine; // the engine that runs it ("" Claude Code: sessions.tsv leaves "claude" out)
	// the workspace's other folders it was started with (a workspace of several folders): it runs in
	// cwd and works in these too (Claude Code --add-dir, ACP additionalDirectories); "dir" lines
	std::vector<std::string> add_dirs;
	// the window's workspace it belongs to (WORKSPACES, workspace/workspace_list): "ws" line; "" an
	// older record (it belongs to the workspace whose folders hold it, else the active one)
	std::string workspace;
};

// ---- session names ----
// A short title from a first prompt: mentions (@path), attachments ([image: x]), code blocks,
// markup (tags, Markdown, links, URLs) and a polite opening ("please", "por favor") go; the
// first sentence is kept, at most `max_words` words (an ellipsis when cut), its first letter
// upper case (accents too: "é" -> "É"). "" when nothing is left.
// the record that is (or was) the engine session `id`: its claude_id, a past id, or the "h-<id>" key
// it was made with; nullptr when none
SessionRecord* record_of_engine_id(std::vector<SessionRecord>& records, const std::string& id);
// keeps the current engine session id as a past one and clears it (a new engine session follows)
void retire_engine_id(SessionRecord& record);

std::string derive_title(std::string_view prompt, size_t max_words = 8);
// a title the user typed: one line, trimmed, control characters out, at most 200 characters
std::string clean_title(std::string_view text);
// the title of a session: the user's, else the engine's (or a routine's), else one derived from
// its first prompt; "" when none of them gives one
std::string resolve_title(const SessionRecord& record);
// record.title = resolve_title(record)
void refresh_title(SessionRecord& record);
// the title shown for a record: its title, else "New session"
std::string shown_title(const SessionRecord& record);
// a list's second line: "project · branch · time" (the empty parts left out)
std::string session_subtitle(std::string_view project, std::string_view branch, std::string_view time);
// Claude Code's own title lines in a part of a transcript: the last "custom-title" (customTitle)
// and the last "ai-title" (aiTitle); a "summary" line counts as an AI title when no ai-title is there
struct TranscriptTitles {
	std::string custom, ai;
};
TranscriptTitles transcript_titles(std::string_view jsonl);
// the branch checked out in `dir` (its .git folder, or the gitdir a worktree's .git file names):
// "" when detached or not a repository. Reads one or two small files.
std::string head_branch(const fs::path& dir);

// sessions.tsv in the editor's claude folder (one record per line, reviewed files after it)
std::vector<SessionRecord> load_records(const fs::path& file);
void save_records(const fs::path& file, const std::vector<SessionRecord>& records);

// ---- generated files ----
// writes claude-hooks.json and the status-hook script into dir (every run, so they match the build)
bool prepare_hook_files(const fs::path& dir);
fs::path settings_path(const fs::path& dir);
// argv that starts Claude Code with the editor's settings (and --resume <id> when given);
// on Unix through the user's login shell, so `claude` is found on the PATH their profile sets
std::vector<std::string> launch_argv(const fs::path& settings, std::string_view resume_id);
// desktop notification command of the platform (osascript, notify-send, PowerShell toast)
// image: a PNG shown with it where the system takes one (Linux, Windows; macOS's osascript has none)
std::vector<std::string> notify_argv(std::string_view title, std::string_view body, const fs::path& image = {});

// ---- Claude Code's own files ----
// Claude Code's folder: $ODIN_CLAUDE_HOME (tests) or ~/.claude (%USERPROFILE%\.claude)
inline constexpr const char* kHomeEnv = "CLAUDE_HOME"; // ODIN_CLAUDE_HOME (or CUSTOM_EDITOR_CLAUDE_HOME)
fs::path claude_home();
// <claude home>/projects/<cwd with every non-alphanumeric character as '-'>
fs::path projects_dir(const fs::path& repo);
// The folder a projects/<name> stands for. The name is lossy ('/', '.', '_', ' ',
// ':' all became '-'), so the path is rebuilt against the disk: at each level the
// longest run of parts that names an existing folder, joined by '-', '.', '_' or
// ' ' (tried in that order). "-Users-me-dev-a-b" -> "/Users/me/dev/a-b";
// "C--Users-me-dev" -> "C:/Users/me/dev". What cannot be matched is appended
// with '/' between the parts. is_dir answers for the disk (a fake in tests).
std::string decode_project_folder(std::string_view name, const std::function<bool(const std::string& path)>& is_dir);
// the working folder recorded in a transcript's first lines ("cwd"), "" when none
std::string transcript_cwd(std::string_view head);
// "just now", "5 min ago", "2 h ago", "3 d ago", "4 mo ago", "2 y ago"
std::string relative_time(int64_t now, int64_t then);
// fuzzy match of a query in a text, case-insensitive: -1 when the characters are not
// all there in order; higher for runs, starts of words and earlier matches
int fuzzy_rank(std::string_view query, std::string_view text);
struct TranscriptInfo {
	std::string title;                     // first user prompt
	std::vector<std::string> edited_files; // file_path of Edit / Write / MultiEdit / NotebookEdit, in order
};
// reads a .jsonl transcript: Markdown for a read-only viewer, plus what it touched
std::string render_transcript(std::string_view jsonl, TranscriptInfo* info, const fs::path& repo = {});
TranscriptInfo scan_transcript(std::string_view jsonl, size_t max_lines);

// ---- review ----
inline constexpr const char* kEmptyTree = "4b825dc642cb6eb9a060e54bf8d69288fbee4904";
struct ReviewFile {
	std::string path; // relative to the repository
	char status = 'M'; // 'M', 'A', 'D', 'T', '?' (untracked)
	int claude_edits = 0; // times the transcript edited it
	int added = -1, removed = -1; // lines (-1: binary or unknown)
};
// `git diff --name-status --no-renames -z` + `git ls-files --others --exclude-standard -z`, sorted
std::vector<ReviewFile> parse_changes(std::string_view name_status, std::string_view untracked);
// adds the line counts of `git diff --numstat -z` to the files (untracked ones are counted by the caller)
void apply_numstat(std::vector<ReviewFile>& files, std::string_view numstat);
// both from one `git diff --raw --numstat --no-renames -z` (+ `ls-files --others -z`)
// the name of a session's folder for its tab when it is not a root of the workspace
// (a worktree, a subproject): "" for a workspace root, whose sessions keep their prompt
std::string folder_title(const fs::path& cwd, const std::vector<fs::path>& workspace_roots);
// a test file (test/, tests/, __tests__/, src/test/, *Test.java, *.spec.ts, *_test.go...)
bool is_test_path(std::string_view path);
// untracked entries that are no files of the repository's own: nested repositories /
// worktrees ("dir/"), dependency and build folders
bool skip_untracked(std::string_view path);

// "release/1.10.2" > "release/1.9.9": the numbers compare as numbers
bool version_less(std::string_view a, std::string_view b);
// the base a branch is reviewed against: of the candidates that exist (a "*" pattern means its
// highest version), the one whose merge-base with HEAD is the closest. Runs git: a worker thread.
struct ReviewBase {
	std::string commit; // "" when no candidate exists
	std::string label;  // "origin/develop @ 1a2b3c4"
};
ReviewBase choose_review_base(const fs::path& root, const std::vector<std::string>& candidates);

std::vector<ReviewFile> parse_raw_numstat(std::string_view raw_numstat, std::string_view untracked);

// a path from a tool call made absolute: "~/x" in the home folder, relative ones in
// cwd, Windows separators accepted ("C:\\Users\\me\\x"); lexically normal
fs::path normalize_tool_path(std::string_view path, const fs::path& cwd, const fs::path& home);
// the folders a shell command moves to or runs git in: `cd X`, `pushd X`, `git -C X`
// (quotes removed, in order, duplicates kept out)
std::vector<std::string> bash_dirs(std::string_view command);
// Absolute paths a command printed (git-wt's "created worktree at <path>", git worktree add's
// "Preparing worktree ... '<path>'", a listing): C:/x, C:\\x, /c/x, /home/x, /Users/x, ~/x, quotes
// and trailing punctuation stripped. Candidates only: the caller keeps the ones that are worktrees.
std::vector<std::string> printed_paths(std::string_view output);

// Places a session touched, grouped by the repository they are in (a worktree
// is a repository of its own here): root empty = outside any repository.
// toplevel_of(dir): `git -C dir rev-parse --show-toplevel`, empty when none; it is
// asked once per folder. Groups keep the order of first appearance, outside last.
struct TouchedPath {
	fs::path path;
	bool is_dir = false; // a folder a command ran in (no file of its own)
};
struct TouchedGroup {
	fs::path root;
	std::vector<fs::path> files; // the files touched there (absolute)
};
// dir_counts(root, dir): a folder a command ran in makes `root` a place only when the folder is
// a part of it (tracked there); a folder that only lies under it (a "worktrees" folder in a
// dotfiles repository of the home folder) does not. Unset: every folder counts.
std::vector<TouchedGroup> group_by_root(const std::vector<TouchedPath>& touched, const std::function<fs::path(const fs::path& dir)>& toplevel_of,
	const std::function<bool(const fs::path& root, const fs::path& dir)>& dir_counts = {});

// ---- places: the repository checkouts and worktrees a session works in ----
// a folder that is never a place even when git says it is a repository's top: the home
// folder (a dotfiles repository) and the root of a drive / of the file system
bool never_a_place(const fs::path& dir, const fs::path& home);
// the folder has a .git of its own at its top (a folder: a checkout; a file: a worktree / submodule)
bool has_own_git(const fs::path& dir);
// files of `root` that lie in a nested repository or worktree (a folder under root with a .git
// of its own) are not root's: drops them. Paths relative to root, '/' or '\\' separators.
void drop_nested_repos(const fs::path& root, std::vector<ReviewFile>& files);
// What decides whether a folder is a PLACE (a checkout or worktree to review): it has a .git of
// its own (folder or gitdir file), git says it is the top of a work tree, it is not the home folder
// nor a drive's root, and it is no mere container (a repository without a single commit holding
// other repositories / worktrees, e.g. a "worktrees" folder someone ran `git init` in).
struct PlaceFacts {
	bool has_git_entry = false; // <dir>/.git exists
	std::string toplevel;       // `git rev-parse --show-toplevel` run in dir ("" when it failed)
	bool work_tree = false;     // `--is-inside-work-tree` said true (a bare repository is no place)
	bool has_commits = false;   // HEAD resolves to a commit
	bool has_nested = false;    // a child or grandchild folder has a .git of its own
};
bool place_rule(const std::string& dir, const std::string& home, const PlaceFacts& facts);
// the same folder written two ways ("C:\Users\x\" / "c:/Users/x"): '\' and '/' alike, no
// trailing separator, case-insensitive on Windows-style paths and on Windows / macOS
bool same_folder(std::string_view a, std::string_view b);
// the place a folder belongs to: its git top-level when that passes place_rule, else empty
// (runs git; call it off the UI thread)
fs::path place_of_dir(const fs::path& dir, const fs::path& home);

// "fix/ISSUE-123-…-integration" cut in the middle (UTF-8 safe), never at the end
std::string middle_ellipsis(std::string_view text, size_t max_chars);
// how a place reads: its branch first ("fix/ISSUE-123"; detached HEAD: the short sha),
// then "<repo> · worktree · vs origin/develop" (or "main checkout")
struct PlaceLabel {
	std::string title, detail;
	bool main_checkout = false; // gets the "principal" badge
};
PlaceLabel place_label(const std::string& branch, const std::string& head, const std::string& repo, bool worktree, const std::string& base_label,
	size_t max_title = 34);

// The second line of a place's label fitted to `max_width` (measure: the width of a text):
// "<repo> · worktree · vs origin/develop". The base is never cut; when space is short the
// repository's name shrinks first ("…-backend", then shorter), then "worktree" becomes "⎇"
// ("main checkout": "main"), then the name goes. Without a base: "<repo> · worktree".
std::string fit_place_detail(const std::string& repo, bool worktree, const std::string& base_label, float max_width,
	const std::function<float(std::string_view)>& measure);

// repository root above dir (a .git folder or file), dir itself when none
fs::path find_repo_root(const fs::path& dir);
std::string sh_quote(std::string_view s);


// What GIT CHANGES saw and decided, for "Claude: Diagnose Changes".
struct ChangesDiagnosis {
	struct Touched {
		std::string raw, normalized;
		bool is_dir = false;
		std::string why;
		std::string toplevel, toplevel_err, place;
		int toplevel_exit = 0;
	};
	struct Group {
		std::string root, base, base_label, branch, error, status_err;
		bool own = false;
		size_t files = 0;
		int status_lines = 0, status_exit = 0;
	};
	std::string session, cwd, home, base_rev, transcript, selected_place, filter_text;
	int64_t started = 0;
	std::vector<std::string> subagent_transcripts;
	std::vector<Touched> touched;
	std::vector<Group> groups;
	bool show_all = false, places_all = false, selected_outside = false, hide_tests = false;
	size_t scope_filter = 0;
};
std::string diagnosis_report(const ChangesDiagnosis& d);

// "AI: Resume Session by ID…": what the user pasted, `claude --resume <id>`, `codex resume <id>`,
// `agy --conversation <id>`, `kiro-cli chat --resume-id <id>`, `opencode --session <id>` (each
// profile's resume_args, or its command / program name first), or the id alone (engine "": any).
// nullopt: no id in it.
struct ResumeRef {
	std::string engine, id;
};
std::optional<ResumeRef> parse_resume_ref(std::string_view text, const std::vector<engine::EngineProfile>& profiles);

} // namespace ed::session
