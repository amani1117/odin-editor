// AI sessions of every engine (Claude Code, Codex, Antigravity, Kiro, OpenCode, Gemini CLI, through
// src/engine/); first ported from claude_sessions*.odin and review_mode*.odin (ADR 0015).
//
// A session is an agent tab (session/agent_view.hpp): the engine runs headless
// (stream-json on its stdin / stdout), the editor paints the conversation,
// answers its permission requests with approval cards and lists the files it
// changed with their diffs. One session per tab; several can run at once, each
// in its own folder (the projects of a monorepo).
//
// Sessions are saved (sessions.tsv in the editor's claude folder) next to the
// ones Claude Code keeps in ~/.claude/projects/<folder>/; any of them opens as
// a tab (its transcript rendered) and the next message resumes it. "Open in
// Terminal" still runs the interactive TUI (`claude --resume <id>`) in a
// terminal tab, its status followed by the editor's hooks.
#pragma once

#include "app/module.hpp"
#include "core/json.hpp"
#include "session/agent_view.hpp"
#include "session/approvals.hpp"
#include "session/build_center.hpp"
#include "session/session_model.hpp"
#include "session/clips.hpp"
#include "session/clips_modal.hpp"
#include "session/folder_picker.hpp"
#include "session/resume_picker.hpp"
#include "core/raven.hpp"
#include "workspace/search_scope.hpp"
#include "workspace/workspace_list.hpp"
#include "workspace/workspace_roots.hpp"

#include <Raven.h>

#include <deque>
#include <functional>
#include <optional>
#include <filesystem>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <vector>

namespace ed {

namespace fs = std::filesystem;

class Sessions : public Module {
public:
	// Zen mode: the session tabs hide their changes pane
	void set_zen(bool on);
	// after a frame: the agent tabs' Changes headers fitted to their width
	void refit();
	explicit Sessions(EditorApp& app);
	~Sessions() override;
	void init() override;
	void shutdown() override;

	// "@path" mentions of files / folders put in a session's composer (relative
	// to where it runs): straight in with one open session, a menu to pick with several
	void send_paths(std::vector<fs::path> paths);
	// `text` written in the composer of the session at hand (the context's, else the one open in
	// the workspace), shown and focused, not sent: false when no session is open
	bool draft(const std::string& text);
	bool can_draft() { return draft_target() != nullptr; }
	// a new agent session running in a folder; it becomes the editor's context
	// agent: the teammate it runs as ("maestro" by default; "" plain Claude, Maestro's face kept)
	// `engine`: the engine it runs on ("" the default one, [ai] engine)
	// (a teammate with an `engine:` of its own runs on it when none is chosen); its key ("" none)
	std::string new_session(const fs::path& cwd, const std::string& agent = "maestro", const std::string& engine = {});
	// "Continue in <engine>…" (the engine pill's menu): every session runs on the engine in use, so it
	// switches it (engine_switch::set_default) and this session, like every open one, goes on there
	void continue_in(const std::string& key, const std::string& engine);
	// the session in front (its key, "" none)
	std::string front_session() const;
	// the sessions open in tabs (the engine switch moves them along)
	size_t open_session_count() const;
	// A session as the editor's context: its places (the repository / worktree it runs in and the
	// ones it touched) become the workspace, saved per session (session/session_workspace.hpp); its
	// editor tabs come back and its agent tab is in front. Other sessions keep running.
	void switch_to_session(const std::string& key, bool start = false);
	// "AI: New Session": in the workspace's folders when it has them (no question); a window without a
	// folder asks where (recent repositories / worktrees, Browse...). The default engine.
	void choose_new_session();
	// where a new session can run, most relevant first: the current folder, the recent sessions'
	// folders (the editor's records, then every engine's history), the workspace's roots
	std::vector<fs::path> new_session_candidates();
	// the engine in use changed (engine_switch::set_default): every open session goes on there in place
	// (AgentView::follow_engine: same tab, the whole conversation carried); the status bar, the list
	void engine_changed();
	// Settings › AI's global bypass switch changed: updates open non-background sessions
	void apply_bypass();
	// "New Workspace" and the start screen (the editor opened without arguments): one sheet, a new
	// session on the default engine in a folder above the past sessions of every engine
	void show_start_screen();
	// ---- WORKSPACES (workspace/workspaces_panel): a window's workspaces each have their sessions ----
	// the session belongs to the workspace shown now (its own, else its folder's, else the active one);
	// `listing`: for the lists, where a session no folder of any workspace holds only shows when open
	bool belongs(const session::SessionRecord& record, bool listing = false) const;
	// the session tabs of the shown workspace, in order, and the one in front ("" an editor tab is)
	std::vector<std::string> shown_sessions(std::string& front) const;
	// a workspace switched to: its session tabs shown again (reopened from their transcripts when
	// they are not open), `front` last
	void show_sessions(const std::vector<std::string>& keys, const std::string& front);
	// its open sessions: how many, at work, needing the user
	wslist::Activity activity_of(const std::string& workspace) const;
	// a workspace closed: its sessions stop
	void close_sessions_of(const std::string& workspace);
	// the session that is the context ("" in project mode)
	const std::string& context_session() const { return context_key_; }
	// a session or folder belongs to the open workspace: under one of its roots, or
	// the repository one of them is in (a project of a monorepo)
	bool in_workspace(const std::string& repo, const std::string& cwd) const;
	void workspace_changed(bool switched);
	// the agent tab running in `cwd` (a live one is reused, else a new session there)
	// with `text` in its prompt, not sent: an external panel's action asked for a conversation
	void prompt_in(const fs::path& cwd, const std::string& text);
	// `text` in the composer of the session in front (not sent), else of a session in `cwd`
	void draft_prompt(const std::string& text, const fs::path& cwd);
	// shows the tab of Claude Code session `claude_id` (resuming it when no tab has it)
	void focus_session(const std::string& claude_id, const fs::path& cwd);
	// the Changes of every agent tab show only the groups of these folders (empty: all)
	void set_changes_scope(const std::vector<fs::path>& scope);

	// What the sessions of this workspace work in outside its roots, for the
	// explorer's "Claude" group: worktrees (of the workspace's repositories or
	// others), other repositories, and the files they edited outside any git.
	struct WorkingProject {
		fs::path root;                    // empty: "Outside git"
		std::string name, branch;
		std::string repo, head, base_label; // its label: branch, then "<repo> · worktree · vs <base>"
		int reviewed = 0, listed = 0;     // "x/y reviewed" (tests hidden when Changes hides them)
		bool worktree = false;
		int added = 0, removed = 0, changed = 0;
		session::Status status = session::Status::Stopped; // the busiest session in it
		std::string session;              // a session working in it (for Diff all)
		size_t group = 0;                 // that session's changes group
		std::vector<fs::path> outside;    // "Outside git": the files
		// TOUCHED: its files, Claude's review requests first
		struct File {
			std::string path;    // relative to root (outside git: absolute)
			char status = 'M';   // git's letter ('?' untracked: created)
			int added = -1, removed = -1;
			bool reviewed = false, by_claude = false, review_requested = false;
			std::string note;    // Claude's review note
		};
		std::vector<File> files;
	};
	const std::vector<WorkingProject>& working_projects() const { return working_; }

	// ---- what Claude reports through the editor's MCP tools (src/app/editor_bridge) ----
	struct ReviewMark {
		std::string path; // absolute, '/' separators
		std::string note;
		int64_t time = 0;
	};
	struct AgentStatus {
		std::string text, state; // state: working, waiting, done, error
		int64_t time = 0;
	};
	// the session a tool call comes from: its editor key (ODIN_SESSION), else the session
	// whose folder holds `cwd`, else the context's session; "" when there is none
	std::string resolve_session(const std::string& key, const fs::path& cwd) const;
	std::string session_title(const std::string& key) const;
	fs::path session_folder(const std::string& key) const;
	// a repository / worktree folder (it must be a place: its own .git) joins the session
	bool add_session_place(const std::string& key, const fs::path& dir, std::string& message);
	void set_session_status(const std::string& key, AgentStatus status);
	const AgentStatus* session_status(const std::string& key) const;
	// files Claude asks the user to review: top of the session's AI CHANGES, flagged, with the note (kept per session)
	void mark_for_review(const std::string& key, std::vector<ReviewMark> marks, const std::string& summary);
	const std::vector<ReviewMark>& review_marks(const std::string& key) const;
	// the user reviewed it: the flag goes
	void review_done(const std::string& key, const std::string& path);
	// the review diff: of a file, of a place, or of everything the session changed
	bool show_session_diff(const std::string& key, const fs::path& file, const fs::path& place, std::string& message);
	// a TOUCHED row: the file's diff in its session's tab (the file itself when git sees no change)
	void open_touched(const WorkingProject& project, const std::string& path);
	// PLACES: the Changes of the agent tabs show this place (its session's tab comes forward)
	void select_place(const WorkingProject& project);
	// PLACES' first row: the session's folder (the workspace's in a folder's workspace), everything
	void select_all_places();
	std::string all_places_label();
	const fs::path& selected_place() const { return selected_place_; }
	bool selected_outside() const { return selected_outside_; }

	// AI SESSIONS in the explorer: this workspace's sessions (open ones first, then the latest)
	struct SessionRow {
		std::string key, title, folder;
		std::string host; // a session on a remote: its target ("SSH: acme-dev"), shown as a badge
		session::Status status = session::Status::Stopped;
		bool open = false;
		std::string activity; // "working · 2 agents", "needs you", "2 agents running" (session/activity)
		bool busy = false;    // something of it runs: its dot pulses
	};
	std::vector<SessionRow> explorer_sessions(size_t max = 15) const;
	// its tab (opened, resumed when needed)
	void open_session(const std::string& key);

	// ---- session names (docs/features.md, "Session names") ----
	// the user names a session ("" back to the automatic title): kept in its record (sessions.tsv);
	// a Claude Code session that runs is renamed there too (its rename_session control request)
	void rename_session(const std::string& key, const std::string& title);
	// "Generate Title": the user's name dropped, a new automatic title (Claude Code's
	// generate_session_title when it runs, else one from the first prompt)
	void regenerate_title(const std::string& key);
	// the engine named a session (session::AgentSession::on_title)
	void engine_titled(const std::string& key, const std::string& title, const std::string& source);
	// a session's line under its title in the lists: "project · branch · <time>"
	std::string session_line(const std::string& key, const std::string& time) const;
	// the session's name edited in place of a row's title (`label` finds it: on the next frame, as the
	// rows may have been rebuilt by then)
	void rename_inline(const std::string& key, std::function<Rid()> label);
	// "Session: Rename": the session in front (its header's title)
	void rename_focused();
	// a session's menu (a row's or its tab's right click): Open, Rename…, Generate Title;
	// `rename`: its inline rename there
	void session_menu(const std::string& key, float x, float y, std::function<void()> rename);
	// a right click on a document tab: true when it is a session's (its menu opened)
	bool tab_menu(Rid page, float x, float y);
	// a session's title changed: its tab and header, the lists, the inbox and the board
	void titles_changed(const std::string& key);
	void diff_project(const WorkingProject& project);
	void keep_project(const WorkingProject& project);
	void remove_worktree(const WorkingProject& project);

private:
	bool zen_ = false;
	// a session continued in a terminal (the TUI)
	struct Live {
		std::string key;
		Rid terminal = R_INVALID_ID;
		fs::path status_file;
		fs::file_time_type mtime{};
		std::uintmax_t size = 0;
		bool exited = false;
	};
	struct Binding {
		Sessions* self;
		std::string key;
	};

	// sessions
	fs::path repo() const;
	session::SessionRecord* record(const std::string& key);
	session::SessionRecord* selected();
	void save() const;
	void scan_history();
	// what the history scan found of a transcript (session/session_index)
	struct HistoryEntry {
		std::string id, title, transcript, cwd, repo;
		std::string engine; // "" Claude Code
		std::string claude_title; // the engine's own (Claude Code's custom-title, else its ai-title)
		int64_t mtime = 0;
	};
	void apply_history(const std::vector<HistoryEntry>& found);
	int history_generation_ = 0;
	session::AgentView* view_of(const std::string& key);
public:
	// session clips (src/session/clips.*): the list of a session, one saved (who said it found from
	// the block when not given), the selection of the chat / the file in front, the modal
	session::ClipList* clips_of(const std::string& key);
	void clips_changed(const std::string& key);
	void save_clip(const std::string& key, int block, const std::string& text, std::string source = {}, std::string emoji = {});
	void save_selection_clip();
	void show_clips(const std::string& key);

private:
public:
	// ---- what waits for the user in the open sessions (inbox/: "Waiting for you") ----
	struct Waiting {
		std::string key, title, agent, folder; // the session, its title, the teammate it runs as
		struct Prompt {
			size_t block = 0;
			std::string tool, arg, why;
			std::string agent;        // who asks: "" the session's agent; a subagent's subagent_type
			bool question = false;
			bool elicitation = false; // an MCP server asks for input (accept / decline)
			int64_t when = 0;
		};
		std::vector<Prompt> prompts;   // permissions / questions not answered yet
		std::string stall;             // "no activity for 12m · may be stalled"
		std::string paused;            // a usage limit: "paused until 20:40"
		std::string paused_detail;     // what it hit, when it goes on
		int64_t paused_since = 0;
		std::string status;            // its set_status(waiting) text
		int64_t status_time = 0;
		std::vector<ReviewMark> reviews;
		std::vector<std::pair<std::string, int>> conflicts; // a place with merge conflicts, how many files
	};
	std::vector<Waiting> waiting_items();
	// a prompt answered from the inbox; a stalled session resumed / stopped
	void answer_prompt(const std::string& key, size_t block, bool allow);
	void stalled_action(const std::string& key, bool stop);
	// a session paused by a usage limit: "resume" now, "cancel" its automatic resume
	void paused_action(const std::string& key, const std::string& action);
	// it went on by itself after a usage limit: a toast with its teammate's mascot, a desktop
	// notification when the editor is not in front
	void notify_resumed(const std::string& key);

	// ---- routines (routines/): a session started in the background ----
	struct Background {
		std::string title;        // "⚙ Pipeline doctor · pipeline_failed"
		std::string agent;        // the teammate ("maestro")
		std::string mode = "default"; // its permission mode (never bypass)
		bool draft = false;       // it proposes, never edits (session/approvals)
		std::string engine;       // its engine ("" the teammate's own, else the default one): a delegation's (flow/)
		std::string model;        // its model ("" the engine's default)
		std::string origin = "background"; // who started it, for the usage log: "flow", "routine"
	};
	// started in `cwd` with `prompt`, not in front (its tab opens from AI SESSIONS / the inbox);
	// `done` when its turn ends: its last words and whether it failed. "" when it could not start.
	std::string start_background(const fs::path& cwd, const std::string& prompt, const Background& how,
		std::function<void(const std::string& key, const std::string& said, bool failed)> done);
	bool session_busy(const std::string& key);
	bool is_background(const std::string& key) const { return quiet_.count(key) > 0; }

	// the editor's approval rules (Settings lists them; "Always allow…" adds one)
	session::Approvals& approvals() { return *approvals_; }
	// "Always allow…" on the prompt `block` of session `key`: the rule editor
	void always_allow(const std::string& key, size_t block);
	// the session the editor shows (the context's, else the one selected): what the team does now
	session::AgentView* focus_view();
	// a session's view ("" or not open: nullptr) — the Builds modal stops one of its commands
	session::AgentView* session_view(const std::string& key) { return view_of(key); }
	// told when a session's activity changed (its step, its agents)
	void on_activity(std::function<void()> fn) { activity_listeners_.push_back(std::move(fn)); }
	void activity_changed() {
		for (const auto& fn : activity_listeners_) fn();
	}
	// tests (EDITOR_RUN drop:path): files dropped on the agent tab in front
	void drop_files(const std::vector<fs::path>& paths);
	// ---- the Agents Board (board/) ----
	// every session tab that is open (shown or in the background)
	std::vector<session::AgentView*> open_views();
	// a session's record by the editor's key, else by Claude Code's session id (nullptr: none)
	const session::SessionRecord* find_record(const std::string& key_or_claude_id) const;
	// a file a session changed, reviewed (or not) from outside its tab: the record's review state
	// (what GIT CHANGES' boxes show), and its review request cleared
	void set_reviewed(const std::string& key, const std::string& path, bool reviewed);
	// a Claude session run by the background service (daemon/): an agent tab on it, resumed
	void resume_claude_session(const std::string& claude_id, const std::string& cwd, const std::string& title);
	// "AI: Resume Session by ID…": an id or an engine's resume line (asked when empty); found in every
	// engine's history (its folder and engine), else resumed by that engine in the current folder
	void resume_by_id(std::string text = {});
	// any engine's session by its id (a background run's: the inbox's "Open session"); engine as a
	// record writes it ("" Claude Code)
	void resume_session(const std::string& id, const std::string& engine, const std::string& cwd, const std::string& title);

	// ---- the search scope as a session's reach (workspace/scope_reach, session/session_scope.cpp) ----
	// The search scope of the workspace a session belongs to, when its folder is in that workspace (not a
	// remote one, not a worktree elsewhere): its roots, rules and top folders (the active workspace's
	// index has them; another workspace's are read on a worker, empty until then)
	struct ScopeOf {
		WorkspaceRoots roots;
		scope::SearchScope scope;
		std::vector<std::string> top_folders; // index paths
		std::string workspace_key;            // its scope file's key
		bool active = false;                  // the workspace shown now
	};
	std::optional<ScopeOf> scope_of(const std::string& key) const;
	// The reason Odin's approver denies a tool call of session `key` that reaches outside the scope
	// ([ai] enforce_scope), nullopt: let it through
	std::optional<std::string> scope_denial(const std::string& key, const std::string& tool, const Json& input, const fs::path& cwd) const;
	// The files of the index of a session's workspace that are in scope (the MCP tools search / find_files):
	// absolute, with their index paths; `done` on the UI thread (a workspace not shown: scanned on a worker)
	struct IndexedFile {
		std::string index_path;
		fs::path absolute;
	};
	void scope_files(const std::string& key, const fs::path& cwd, std::function<void(std::vector<IndexedFile>, WorkspaceRoots)> done);
	// the workspace map of a session's first-turn instructions ("" no scope)
	std::string workspace_map_of(const std::string& key);
	// a session's extra folders and workspace map again (resumed, engine switched, restarted fresh, the
	// scope changed): its folder stays
	void apply_scope(const std::string& key);

private:
	// a session's folder (`can_move`: one not started yet) and extra folders from the scope; no scope: unchanged
	void apply_reach(session::SessionRecord& record, bool can_move);
	std::optional<ScopeOf> scope_of_record(const session::SessionRecord& record) const;
	// the map's lines about folders (README, package...) and the top folders of workspaces not shown,
	// read on a worker: "" none known
	std::map<std::string, std::string> folder_about_;
	std::map<std::string, std::vector<std::string>> other_tops_; // workspace key -> its top folders
	std::set<std::string> about_pending_;
	void read_scope_details(const ScopeOf& of, std::vector<std::string> folders);
	// the shown workspace's scope: its folders' lines read ahead (a session started at once has them)
	void warm_scope_details();

	session::AgentView* open_view(session::SessionRecord& record, bool start, bool shown = true);
	void close_view(const std::string& key);
	void toggle();
	void stop_selected();
	// a session from any engine's history of any project: an agent tab in its folder on its engine
	// (or, a Claude Code one, the TUI in a terminal)
	void resume_past(const session::PastSession& session, bool terminal);
	std::unique_ptr<session::ResumePicker> picker_;
	void ensure_picker();
	std::unique_ptr<session::FolderPicker> folder_picker_;
	// "Builds...": the builds and tests of the open sessions (session/build_center)
	std::unique_ptr<session::BuildCenter> builds_;
	std::map<std::string, std::unique_ptr<session::ClipList>> clips_; // per session, loaded on first use
	std::unique_ptr<session::ClipsModal> clips_modal_;
	std::unique_ptr<session::Approvals> approvals_;
	std::set<std::string> quiet_; // background sessions (routines): no toast of their own
	std::map<std::string, std::string> origins_; // a background session's origin (the usage log): "flow", "routine"
	// the context's session: the places it touches join the workspace as it works
	void auto_add_places();
	std::string context_key_;
	std::vector<std::function<void()>> activity_listeners_;
	bool adding_places_ = false;
	int switch_generation_ = 0;
	void attention(const std::string& key);
	// recomputes working_ from the open sessions' change groups; the explorer and the index follow
	void update_working();
	std::vector<WorkingProject> working_;
	fs::path selected_place_;
	bool selected_outside_ = false;
	std::string scope_restored_for_; // the workspace / session whose saved PLACES choice was applied
	std::string scope_owner() const; // what the PLACES choice is saved for: the session, else the workspace
	void apply_place(const fs::path& root, bool outside, bool save);
	void restore_place();
	std::shared_ptr<bool> alive_ = std::make_shared<bool>(true);
	std::map<std::string, AgentStatus> statuses_;
	mutable std::map<std::string, std::vector<ReviewMark>> reviews_; // loaded on first use, saved per session
	std::vector<ReviewMark>& reviews_of(const std::string& key) const;
	session::AgentView* draft_target();

	// terminal sessions
	Live* live_of(const std::string& key);
	void open_in_terminal(const std::string& key);
	// its engine resumes it in a terminal (Engine::resume_command)
	bool can_resume_in_terminal(const session::SessionRecord& r) const;
	void poll();
	void apply(session::SessionRecord& record, const session::HookPayload& payload);
	void notify(const std::string& title, const std::string& body, const fs::path& image = {});

	// panel
	void build_panel();
	void refresh_list();
	void update_status_bar();
	static void on_row_clicked(Rid button, void* user_data);

	// send_paths with several sessions: the menu and what it sends
	void send_to(const std::string& key, const std::vector<fs::path>& paths);
	static void on_send_clicked(Rid item, void* user_data);

	fs::path dir_; // ~/.config/odin/claude
	std::vector<session::SessionRecord> records_;
	std::vector<std::unique_ptr<session::AgentView>> views_;
	std::vector<fs::path> changes_scope_; // an external panel item's folders
	std::vector<Live> live_;
	std::string selected_key_;
	int counter_ = 0;
	Timer poll_timer_;
	Timer save_timer_;

	Rid send_menu_ = R_INVALID_ID;
	// the engine a session runs on: the one chosen, else its teammate's, else "" (the default)
	std::string engine_for(const std::string& agent, const std::string& chosen) const;
	std::map<std::string, std::string> pending_drafts_; // key -> a handoff for a view not open yet
	std::vector<fs::path> send_pending_;
	std::vector<std::string> send_keys_;

	Rid panel_ = R_INVALID_ID, list_ = R_INVALID_ID, summary_ = R_INVALID_ID;
	std::deque<Binding> row_bindings_;
	static int on_row_event(Rid row, const REvent* event, void* user_data);
	std::map<std::string, Rid> row_of_; // the list's rows by session
	// session names: the menu of a session, the branches of the lists' second lines (read from .git, kept a moment)
	Rid session_menu_ = R_INVALID_ID;
	std::string menu_key_;
	std::function<void()> menu_rename_;
	static void on_session_menu(Rid item, void* user_data);
	mutable std::map<std::string, std::pair<int64_t, std::string>> branches_;
};

} // namespace ed
