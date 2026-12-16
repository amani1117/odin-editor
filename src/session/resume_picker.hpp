// The session sheet, in two modes:
//
//   Workspace  "New Workspace" (and the start screen, the editor opened without arguments): a new
//              session on the default engine in a folder (the recent repositories / worktrees,
//              Browse…, Clone…, as "AI: New Session…" lists them: session/folder_picker's FolderList)
//              above "Resume a session": the past sessions of every engine
//   Switch     "AI: Switch Session (any project)…" (Mod+Shift+R): only the sessions
//
// The sessions are every engine's history (each engine's HistoryProvider root: Claude Code's
// <claude home>/projects, the ACP engines' <config>/acp-sessions/<engine>) plus the editor's
// own records of sessions on remote hosts, plus the engines' own histories the editor can read
// (Codex's ~/.codex/sessions, read only: engine::NativeHistory): newest first, each with its
// engine's name, filtered fuzzily by prompt, project, engine or id as you type. Enter resumes the
// session as an agent tab in its own folder on its own engine (wherever it is, not only this
// workspace; a native one opens from a copy of its transcript), Mod+Enter in a terminal with the
// engine's own CLI (Engine::resume_command: `claude --resume`, `codex resume`, ...) when it has one.
//
// The history is read on a worker: only each transcript's size and date, and its head and tail
// for the title, the folder and the last time; what did not change since the last scan comes
// from the sidecar index (session/session_index), so thousands of sessions stay fast, across
// restarts too. Nothing on the worker touches a widget; an error there (a folder that cannot be
// listed, a name that does not convert) skips that folder, never ends the program.
#pragma once

#include "engine/engine_catalog.hpp"
#include "session/session_model.hpp"
#include "session/folder_picker.hpp"

#include <Raven.h>

#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string_view>
#include <string>
#include <vector>

namespace ed {

class EditorApp;
class ModalPanel;

namespace session {

struct PastSession {
	std::string id;         // the engine's session id (the transcript's name)
	std::string engine;     // the engine it ran on ("" Claude Code, as sessions.tsv writes it)
	std::string title;      // its name: the engine's custom / AI title, else one from its first prompt
	std::string prompt;     // the first prompt
	std::string cwd;        // where it ran ('/' separators)
	std::string transcript; // the .jsonl
	int64_t updated = 0;    // the transcript's last write, seconds since the epoch
	uintmax_t size = 0;
	// a session of the engine's own history (engine::NativeHistory: "codex-rollout"), `transcript`
	// its file there (read only); "" one of the editor's / Claude Code's transcripts
	std::string native_format;
};

// One engine's history to scan: its id ("" Claude Code), its name in the rows, its root; `native`:
// the engine's own history in that format (engine::NativeHistory), not the editor's transcripts
struct HistoryRoot {
	std::string engine, name;
	fs::path root;
	std::string native;
};
// every engine's history root, each once (UI thread: reads the registry)
std::vector<HistoryRoot> history_roots();
// the sessions of these roots (worker threads: files only, never throws), newest first; a native
// session the editor also has a transcript of (it ran it) is listed once, as the editor's
std::vector<PastSession> scan_histories(const std::vector<HistoryRoot>& roots);
// a native session made ready to open: its copy in the editor's transcript shape written (once) to
// `editor_transcript`, the session pointing at it. false: its file cannot be read
bool adopt_native(PastSession& session, const fs::path& editor_transcript);

class ResumePicker {
public:
	enum class Mode { Workspace, Switch };
	struct Host {
		// the editor's own records (titles of sessions started here, live ones)
		std::function<std::vector<SessionRecord>()> records;
		// the status of a session live in this editor (Stopped when it is not)
		std::function<Status(const std::string& claude_id)> live_status;
		// resume it: as an agent tab, or in a terminal (the engine's CLI: Engine::resume_command)
		std::function<void(const PastSession& session, bool terminal)> resume;
		// Workspace mode: where a new session can run (most relevant first), and starting one there
		std::function<std::vector<fs::path>()> folders;
		std::function<void(const fs::path& folder, const std::string& engine)> start_new;
		// the buttons under the lists: a project without a session, the last project
		std::function<void()> open_folder, back_to_project;
		// Settings › AI (the default engine)
		std::function<void()> engine_settings;
	};
	ResumePicker(EditorApp& app, Host host);
	~ResumePicker();
	ResumePicker(const ResumePicker&) = delete;
	ResumePicker& operator=(const ResumePicker&) = delete;

	void open(Mode mode = Mode::Switch);
	Mode mode() const { return mode_; }
	// reads the history in the background (no modal), for recent_folders()
	void prefetch() { scan(); }
	// where the sessions read so far ran, newest first, each once
	std::vector<fs::path> recent_folders() const;
	// the sessions read so far (tests, screenshots)
	const std::vector<PastSession>& sessions() const { return sessions_; }

private:
	enum class Focus { Folders, Sessions };
	bool build();
	void scan();
	void fill();          // both lists from the filter
	void fill_sessions(const std::string& query);
	void fill_folders(const std::string& query);
	void show_engine();
	void focus(Focus which);
	void move(int delta);
	void accept(bool terminal);
	void start_in(const fs::path& folder);
	static void on_button(Rid button, void* user_data);
	void show_selected_path();
	static const char* on_item_text(Rid list, int index, void* user_data);
	static int on_filter_event(Rid input, const REvent* event, void* user_data);
	static void on_filter_changed(Rid input, const char* text, void* user_data);
	static void on_activated(Rid list, int index, void* user_data);
	static void on_selection(Rid list, int index, void* user_data);

	EditorApp& app_;
	Host host_;
	Mode mode_ = Mode::Switch;
	Focus focus_ = Focus::Sessions;
	bool syncing_ = false; // a selection set (or cleared) by the sheet itself, not the user
	bool folders_touched_ = false; // the user moved in the folders: a scan does not refill them
	std::unique_ptr<ModalPanel> panel_;
	Rid filter_ = R_INVALID_ID, list_ = R_INVALID_ID, path_ = R_INVALID_ID, count_ = R_INVALID_ID;
	Rid new_box_ = R_INVALID_ID, folder_list_ = R_INVALID_ID, engine_title_ = R_INVALID_ID, engine_status_ = R_INVALID_ID;
	Rid resume_title_ = R_INVALID_ID, hint_ = R_INVALID_ID;
	Rid browse_ = R_INVALID_ID, clone_ = R_INVALID_ID, settings_ = R_INVALID_ID;
	Rid open_folder_ = R_INVALID_ID, project_ = R_INVALID_ID;
	FolderList folders_;
	EngineLine engine_;
	std::vector<PastSession> sessions_; // newest first
	std::vector<size_t> shown_;         // indexes into sessions_, in display order
	std::vector<std::string> texts_;    // the rows' text (the list reads them by index)
	std::map<std::string, std::string> engine_names_; // engine id -> its short name ("Codex")
	bool scanning_ = false;
	std::shared_ptr<bool> alive_ = std::make_shared<bool>(true);
};

} // namespace session
} // namespace ed
