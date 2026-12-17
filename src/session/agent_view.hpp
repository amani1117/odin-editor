// An AI session tab (any engine): one session's conversation (ChatView), a composer,
// and the files the session changed since it started (git diff against the
// session's base revision), each with its diff, a revert and a reviewed mark.
// The tab lives in the active editor pane; closing it ends the process (the
// conversation stays in the engine's history and can be resumed).
#pragma once

#include "session/agent_session.hpp"
#include "engine/engine.hpp"
#include "session/ai_changes.hpp"
#include "session/changes_tree.hpp"
#include "session/chat_view.hpp"
#include "session/session_model.hpp"
#include "session/image_preview.hpp"
#include "session/question_dialog.hpp"
#include "hub/hub_model.hpp"
#include "core/power.hpp"
#include "core/raven.hpp"

#include <Raven.h>

#include <deque>
#include <functional>
#include <memory>
#include <optional>
#include <map>
#include <set>
#include <string>
#include <unordered_set>
#include <vector>

namespace ed {

class MentionPicker;
class SlashPicker;

namespace session {
class SubagentViewer;
class SkillSheet;
class StatusSheet;
class ContextEditor;
class ContextEdit;
}

class EditorApp;

namespace session {

class AgentView {
public:
	// what the view needs from the sessions module, which owns the records
	struct Host {
		std::function<SessionRecord*(const std::string& key)> record;
		std::function<void(const std::string& key)> changed; // the record changed: save, repaint the list
		std::function<void(const std::string& key)> attention; // an approval waits / a turn ended
		std::function<void(const std::string& key)> closed;    // the tab was closed
		std::function<void(const std::string& key)> open_terminal;
		std::function<void(const std::string& key)> groups_changed; // the places the session works in changed
		std::function<void(const std::string& key)> show_builds;    // its composer's Builds button
		std::function<void(const std::string& key)> builds_changed; // a build started / ended
		// session clips: one kept (the chat's pin / menu), the modal opened
		std::function<void(const std::string& key, int block, const std::string& text)> save_clip;
		std::function<void(const std::string& key)> show_clips;
		// files Claude asked to review (mark_for_review): absolute path, note; and one reviewed
		std::function<std::vector<std::pair<std::string, std::string>>(const std::string& key)> review_marks;
		std::function<void(const std::string& key, const std::string& path)> review_done;
		// "Always allow…" on a prompt: the rule editor (session/approvals); unset: Claude Code's "always"
		std::function<void(const std::string& key, size_t block)> always_allow;
		// "Continue in <engine>…": a new session on that engine, this one's handoff in its composer
		std::function<void(const std::string& key, const std::string& engine)> continue_in;
	};

	// one group per repository / worktree the session touched, and "Outside git"
	// (the agent tab's Changes pane and the sidebar's WORKING ON tree)
	struct ChangeGroup {
		fs::path root; // empty: files outside any repository
		std::string name, branch, base, error;
		std::string base_label; // "origin/develop @ 1a2b3c4": what the branch is compared with
		std::string repo;      // the repository's name (a worktree: its main checkout's folder)
		std::string head;      // HEAD's short sha (a detached HEAD is named after it)
		bool own = false;      // the session's own repository
		bool worktree = false; // a linked worktree (git worktree add)
		std::vector<ReviewFile> files; // relative to root (outside git: absolute, '/' separators)
		int conflicts = 0;             // files with merge conflicts (git diff --diff-filter=U)
	};

	AgentView(EditorApp& app, Host host, const SessionRecord& record);
	~AgentView();
	AgentView(const AgentView&) = delete;
	AgentView& operator=(const AgentView&) = delete;

	const std::string& key() const { return key_; }
	// the session's transcript (~/.claude/projects/<folder>/<id>.jsonl), empty before it has an id
	fs::path transcript_path() const;
	const engine::HistoryProvider& history() const;
	// Changes shows this place only (unless "all" is on): a repository / worktree root, or
	// "Outside git" when `outside`; an empty root goes back to the session's own place
	void select_place(const fs::path& root, bool outside = false);
	// reviewed and listed files of a changes group (tests hidden when "Hide tests" is on)
	std::pair<int, int> reviewed_of(size_t group) const;
	AgentSession& session() { return *session_; }
	bool valid() const;
	// shows the tab (adding it to the active pane when it is not in one)
	void show();
	// takes the tab out of the panes; the session keeps running (another workspace is open)
	void detach();
	// its tab is in one of the panes (a session opened here, wherever it runs)
	bool in_panes() const;
	void focus_composer();
	// starts Claude now (a new session: its models and permission mode show at once)
	void start_now();
	// a saved session: its transcript rendered from the .jsonl, the next turn resumes it
	void load_transcript(const fs::path& jsonl);
	// "@path " typed into the composer
	void insert_mention(const std::string& text);
	// at the message box's caret (a clip inserted)
	void insert_into_composer(const std::string& text);
	// a context block for the next message, as a chip above the composer (src/browser: an element
	// picked in the page with its picture, the page's console errors): `markdown` goes after the text
	void attach_context(const std::string& label, const std::string& markdown, const std::string& png);
	// the tab's widgets (src/browser fills the header's browser chip and the composer's strip)
	Rid root() const { return root_; }
	// the chat scrolled to a block whose text still starts with `start`
	bool jump_to_block(int block, const std::string& start);
	// the text of a block, the chat's selection
	std::string block_text(int block) const;
	std::string chat_selection() const;
	// the 📌 button's count
	void set_clip_count(size_t n);
	// files dropped on the composer or the chat (and EDITOR_RUN drop:): images attached, others mentioned
	void accept_files(const std::vector<fs::path>& paths);
	// replaces what the composer holds (not sent), and gives it the keyboard
	void set_composer_text(const std::string& text);
	// sends what the composer has, as the Send button does (an engine switch that takes over)
	void send_composer() { send(); }
	// Another engine takes this session over in place: the same tab, key and name, the conversation
	// stays on screen; `handoff` (the conversation as text) goes before the next message to the new
	// engine, unseen. false when it already runs there or the engine is unknown.
	bool switch_engine(const std::string& engine, std::string handoff);
	// Every session runs on the engine in use (Registry::default_id; a bot with an engine of its own:
	// that one). Called when it changes (the engine switch, Mod+Alt+E), before a message is sent and
	// once a saved conversation is loaded: a session elsewhere switches in place with its whole
	// conversation; a busy one (a turn at work, a transcript loading) once that is done.
	void follow_engine();
	std::string wanted_engine() const;
	// updates this session's permission mode when Settings › AI's global bypass switch changes
	void apply_bypass(bool on);
	// the engine pill's menu: what it runs on, "Continue in <engine>…" for the others
	void choose_engine();
	// the context meter's menu: its numbers, compact / continue fresh, Token Usage
	void choose_context();
	// Continue fresh / Edit Context: the record drops the old engine session id (its name stays)
	void forget_engine_session();
	// "Edit Context…" (the context menu, the palette's claude.edit_context): the modal that curates what the
	// model carries (session/context_editor); tests: EDITOR_RUN ctx-edit:<what>
	void edit_context();
	void test_context_edit(const std::string& what);
	// the context editor's Apply: the same engine restarted fresh in this tab with only what `edit` keeps,
	// the pinned notes (saved with the session) and the summary; false (and why, on the status bar)
	// while a turn runs
	bool apply_context_edit(const ContextEdit& edit, const std::string& notes, const std::string& summary);
	// only the change groups of these folders (an external panel's selected item); empty: all
	void set_scope_filter(std::vector<fs::path> scope);
	void refresh_changes();
	// Claude's AskUserQuestion: its dialog (the block, or the newest one waiting when npos)
	void ask(size_t block = static_cast<size_t>(-1));
	// AI CHANGES: what the session's own tools changed, from its transcript (session/ai_changes)
	struct AiRow {
		std::string path;   // absolute, '/' separators
		std::string shown;  // relative to the session's folder / a workspace root / "~/"
		char state = 'M';   // M modified, A created, D deleted, R back as it was, ? baseline unknown
		int added = 0, removed = 0, edits = 0;
	};
	void refresh_ai();
	const std::vector<AiRow>& ai_rows() const { return ai_rows_; }
	void show_ai_diff(const std::string& path);
	void show_ai_diff_text(const std::string& key, const std::string& title, const std::string& text, const fs::path& dir, const std::string& path);
	void show_ai_all(const std::string& only_root = {});
	// AI CHANGES: a repository's header (its files under it)
	void add_ai_group_header(const std::string& root, int added, int removed, int files_count);
	std::set<std::string> ai_collapsed_; // AI CHANGES groups folded (their root)
	// after a frame: the Changes headers fitted again when the pane's width changed
	void refit();
	// one diff tab of everything the session changed
	void show_all_diffs();
	const std::vector<ChangeGroup>& groups() const { return groups_; }
	void show_diff(size_t group, const std::string& path);
	void diff_group(size_t group);
	void mark_file_reviewed(const fs::path& root, const fs::path& file);
	// a file of a group is marked reviewed (in the session record)
	bool file_reviewed(size_t group, const ReviewFile& file) const;
	// what Claude reports through the editor's MCP tools (set_status), under the title
	void set_agent_status(std::string text, std::string state);
	// a repository / worktree the session works in becomes a folder of the workspace
	void keep_group(size_t group);
	// the sessions list: "working · 2 agents", "needs you", "2 agents running", "paused until 20:40", ""
	std::string activity_summary() const;
	// the main agent works or waits, or an agent / command it started runs
	bool busy() const { return session_->conversation().activity().active(); }
	// "Claude: Diagnose Changes": GIT CHANGES' inputs and decisions in <config>/logs/changes-diagnose.txt
	void diagnose_changes();
	// Zen mode: the conversation alone (the changes pane hidden)
	void set_zen(bool on);
	// the first agent this session started, in its viewer (EDITOR_RUN subagent, tests)
	void open_first_agent();
	// the sheet of a skill card (its block); tests: the first skill the session used
	void open_skill(size_t block);
	void open_first_skill();
	// tests: the chat's first match of `text` selected, as Mod+F does it
	void test_find(const std::string& text);
	// AI CHANGES again (Claude asked for a review, one was reviewed)
	void update_ai();
	// its title changed (claude_sessions: renamed, the engine named it): its tab and header follow
	void titles_changed();
	// its name edited in place in its header (Enter keeps it, Esc cancels)
	void begin_rename();

	// ---- slash commands, MCP servers, the engine's sign-in (session/agent_view_engine.cpp) ----
	// what the composer's "/name args" does: the editor's UI for an interactive command (true), else
	// it is sent as typed (false)
	bool run_slash(const std::string& text);
	// an MCP server's sign-in: the engine's flow (a browser page; the server reconnects once it is
	// done), else its CLI in a terminal (then reconnected until it connects)
	void mcp_authenticate(const std::string& server);
	void mcp_login_in_terminal(const std::string& server);
	void mcp_reconnect(const std::string& server);
	void mcp_toggle(const std::string& server, bool enabled);
	// the engine's own sign-in: in the session when it can, else its login command in a terminal
	void engine_login();
	// the status sheet (/status, /cost, /context): model, context, cost, MCP servers
	void show_status();
	// tests: the composer's slash list, the status sheet's text
	std::string test_engine_dump() const;
	// tests / the status bar: the context meter's text ("64% · 128k/200k", "" none) and its tooltip
	std::string context_text() const;
	std::string context_tip() const { return context_tooltip(); }

private:
	void build();
	void send();
	void update_header();
	// the header's context meter (how full the window is) and its Compact / Continue fresh button
	void update_context();
	// the meter's button: /compact on an engine that has it, else the same engine afresh with a handoff
	bool can_compact() const;
	void compact_context();
	std::string context_tooltip() const;
	Rid ctx_box_ = R_INVALID_ID, ctx_bar_ = R_INVALID_ID, ctx_label_ = R_INVALID_ID, ctx_button_ = R_INVALID_ID;
	std::string ctx_shown_; // what the meter shows now (label|level|button): repainted only when it changes
	std::string agent_status_, agent_state_;
	void update_files();
	void update_sections();
	void revert_ai(const std::string& path);
	void open_ai_menu(const std::string& path, float x, float y);
	static void on_ai_menu_item(Rid item, void* user_data);
	static int on_ai_row_event(Rid widget, const REvent* event, void* user_data);
	std::string shown_path(const fs::path& path) const;
	void revert(size_t group, const std::string& path);
	void review_group(size_t group);
	void revert_group(size_t group);
	// the key a file's "reviewed" mark is kept under in the session record
	std::string review_key(const ChangeGroup& group, const ReviewFile& file) const;
	bool in_workspace(const fs::path& root) const;
	void update_link_roots();
	void choose_model();
	void choose_mode();
	void open_menu(Rid anchor); // menu_ under a header button
	void sync_record();
	void apply_persona(const std::string& agent);
	std::string engine_handoff(const std::string& engine) const; // the hidden handoff (session/handoff)
	bool follow_pending_ = false; // follow_engine waits for the turn / the transcript
	std::string base() const;
	std::vector<fs::path> workspace_root_paths() const;
	std::vector<fs::path> scope_filter_;
	fs::path repo() const;

	static void on_clicked(Rid button, void* user_data);
	static int on_composer_event(Rid editor, const REvent* event, void* user_data);
	static int on_drop(Rid target, const RDropEvent* event, void* user_data);
	static void on_attachment_removed(Rid button, void* user_data);
	static void on_attachment_clicked(Rid button, void* user_data);
	void add_attachment(ImageAttachment image);
	void open_image(const BlockImageRef& image);
	// images go with the next message (chips above the composer); other files become "@path "
	void show_attachments();
	bool paste_image();
	static void on_root_destroyed(Rid widget, void* user_data);
	static void on_menu_item(Rid item, void* user_data);

	EditorApp& app_;
	Host host_;
	std::string key_;
	std::unique_ptr<AgentSession> session_;
	std::unique_ptr<ChatView> chat_;
	std::unique_ptr<MentionPicker> mentions_;
	std::unique_ptr<SlashPicker> slash_;
	std::unique_ptr<StatusSheet> status_sheet_;
	std::unique_ptr<ContextEditor> ctx_editor_;
	bool status_wanted_ = false;            // the sheet waits for the engine's status answers
	std::set<std::string> mcp_dismissed_;   // "needs sign-in" notices put off ("Later")
	void wire_engine();                     // the session's engine callbacks, the slash list (once built)
	void add_mcp_notice();                  // the chat's "🔑 <server> needs sign-in" on the main bubble
	bool mcp_notice_action(const std::string& id); // its buttons ("mcp:auth:<server>"...); false: not one
	std::string status_markdown() const;
	std::unique_ptr<QuestionDialog> questions_;
	std::vector<ImageAttachment> attachments_;
	std::vector<Rid> attachment_buttons_; // their × buttons, in the same order
	std::vector<BlockImageRef> attachment_refs_; // their pictures (thumbnails), in the same order
	std::vector<Rid> attachment_thumbs_;         // the thumbnail buttons, in the same order
	std::unique_ptr<ImagePreview> preview_;
	std::unique_ptr<SkillSheet> skill_sheet_;
	// the skills of this machine (session/skill_use, hub/hub_model), read again after a while
	const std::vector<hub::SkillFile>& skill_index();
	std::vector<hub::SkillFile> skill_index_;
	double skill_index_at_ = -1.0;
	Rid attachments_box_ = R_INVALID_ID;
	Rid root_ = R_INVALID_ID, composer_ = R_INVALID_ID;
	Rid title_ = R_INVALID_ID, cwd_label_ = R_INVALID_ID, state_ = R_INVALID_ID, state_box_ = R_INVALID_ID;
	Rid model_button_ = R_INVALID_ID, mode_button_ = R_INVALID_ID, send_button_ = R_INVALID_ID, stop_button_ = R_INVALID_ID;
	Rid files_ = R_INVALID_ID, files_count_ = R_INVALID_ID, files_stats_ = R_INVALID_ID;
	float fitted_width_ = 0.0f;
	Rid menu_ = R_INVALID_ID;
	std::vector<std::string> menu_values_;
	bool menu_is_model_ = false;
	bool menu_is_ctx_ = false;    // the context meter's menu
	bool menu_is_engine_ = false; // the engine pill's menu: "Continue in <engine>…"
	Rid engine_button_ = R_INVALID_ID;

	struct Binding {
		AgentView* self;
		int what;         // which button
		std::string path; // a file row's path
		size_t group = 0; // the changes group of the row / header
	};
	std::deque<Binding> bindings_, file_bindings_;
	std::vector<ChangeGroup> groups_;
	std::set<std::string> collapsed_groups_; // roots ('/' paths; "" outside git)
	// folder -> its `git rev-parse --show-toplevel` ("" none), shared with the workers
	struct ToplevelCache;
	std::shared_ptr<ToplevelCache> toplevels_;
	int files_generation_ = 0;
	bool refreshing_ = false, refresh_again_ = false;
	bool transcript_pending_ = false; // load_transcript in progress: the first Changes refresh waits for it
	bool transcript_part_ = false;    // the chat shows a long transcript's newest part, the whole is on its way
	std::shared_ptr<bool> alive_ = std::make_shared<bool>(true);
	Rid tests_button_ = R_INVALID_ID, all_button_ = R_INVALID_ID;
	// AI CHANGES
	struct AiState;
	std::shared_ptr<AiState> ai_; // the transcript's log, read on workers (one refresh at a time)
	std::vector<AiRow> ai_rows_;
	bool ai_commands_ = false, ai_refreshing_ = false, ai_again_ = false;
	// what the session's agents touched (their edits, their commands' folders): the places GIT CHANGES looks at too
	std::vector<std::string> ai_touched_files_, ai_touched_dirs_;
	int ai_generation_ = 0;
	Rid ai_files_ = R_INVALID_ID, ai_count_ = R_INVALID_ID, ai_stats_ = R_INVALID_ID, ai_note_ = R_INVALID_ID;
	Rid ai_body_ = R_INVALID_ID, git_body_ = R_INVALID_ID, ai_toggle_label_ = R_INVALID_ID, git_toggle_label_ = R_INVALID_ID;
	std::deque<Binding> ai_bindings_;
	Rid ai_menu_ = R_INVALID_ID;
	std::string ai_menu_path_;
	// the place Changes shows (PLACES in the explorer, else the session's own); "" = its own
	fs::path selected_place_;
	bool selected_outside_ = false; // "Outside git" picked
	bool places_all_ = true;        // PLACES' "all" row picked: every group shown
	std::string tab_title() const;
	// "✦ " idle, "◆ " asking, "● " working (and "⧉2 " agents running): the tab says what the session does
	std::string tab_mark() const;
	size_t picked_group() const;
	void update_tab_title();
	void ask_title();  // Claude Code's own title, once, after the first turn
	void push_name();  // a name given while it was not running, sent once it runs
	bool title_asked_ = false;
	std::string name_pushed_;
	// the activity bar over the composer: the step now, the agents and commands started (session/activity)
	void update_activity();
	void rebuild_tasks();
	// the plan card: its steps (rebuilt when the plan changes; the time of the step in progress moves)
	void rebuild_plan();
	Rid plan_button_ = R_INVALID_ID, plan_label_ = R_INVALID_ID, plan_box_ = R_INVALID_ID, plan_list_ = R_INVALID_ID;
	Rid plan_time_ = R_INVALID_ID; // the elapsed time of the step in progress
	uint32_t plan_revision_ = UINT32_MAX;
	Rid activity_box_ = R_INVALID_ID, activity_spin_ = R_INVALID_ID, activity_text_ = R_INVALID_ID, activity_meta_ = R_INVALID_ID;
	// the team's presence rows (team/presence): rebuilt when who / what state changes, animated by the activity timer
	struct PresenceRow {
		std::string key; // who|state|task
		Rid row = R_INVALID_ID, avatar = R_INVALID_ID, text = R_INVALID_ID;
		int state = 0;
		double until = 0.0; // a finished / failed one: shown until then (its hop / shake)
	};
	Rid presence_box_ = R_INVALID_ID;
	std::vector<PresenceRow> presence_rows_;
	std::vector<std::string> running_before_;
	std::unordered_set<std::string> link_asked_; // tasks whose pipeline was looked for (ci::link_of)
	struct Ending {
		std::string mascot, color, name, text;
		std::string task, what; // the side task that ended, its description
		bool failed = false;
		double until = 0.0;
	};
	std::vector<Ending> endings_;
	std::vector<ChatView::LiveRow> live_rows_; // the chat's live bubbles
	void update_presence(double now);
	bool presence_animating(double now) const;
	Rid tasks_button_ = R_INVALID_ID, tasks_label_ = R_INVALID_ID, tasks_box_ = R_INVALID_ID, tasks_list_ = R_INVALID_ID;
	Rid builds_button_ = R_INVALID_ID;
	uint32_t builds_revision_ = UINT32_MAX;
	Timer activity_timer_; // only while something runs: the spinner and the elapsed times
	Timer find_timer_;     // the find widget's matches follow new messages (once they settle)
	// keeping the computer awake while it works, a sleep seen across its work, a stall (core/power)
	bool busy_reported_ = false;
	power::SleepDetector sleep_;
	double woke_at_ = 0.0;      // wall clock: when a sleep across its work ended
	bool background_ = false;
	bool nudge_pending_ = false; // Resume: "continue" sent once the stalled turn is stopped
	Timer nudge_timer_;
	std::string stall_notice() const;
	void report_busy(bool busy);
	// the pause after a usage limit: what was in progress, when it goes on (one timer, on the wall
	// clock; re-armed on wake)
	struct LimitPause {
		UsageLimit limit;
		int64_t since = 0, resume_at = 0; // resume_at 0: not by itself
		bool auto_resume = true;
		int attempt = 0;                      // the resumes in a row that hit the limit again
		std::vector<std::string> interrupted; // background work running when it was hit
		std::string last_request, custom;     // custom: the message as the user edited it
	};
	std::optional<LimitPause> pause_;
	Timer limit_timer_, limit_tick_;
	int wake_listener_ = 0;
	int limit_attempt_ = 0;
	bool reconnecting_for_resume_ = false; // a remote session's host being connected again to resume
	size_t resume_block_ = static_cast<size_t>(-1); // the user block of the last automatic / manual resume
	std::string last_request_; // carried across resumes (the resume message is no request)
	void on_usage_limit(const UsageLimit& limit);
	void arm_limit_timer();

public:
	// a routine's session: an approval it waits for does not bring its tab forward (the inbox has it)
	void set_background(bool on) { background_ = on; }
	// the header's "⇶ flow" button: the session delegated or ran a flow (src/flow)
	void set_flow_button(bool on);
	bool background() const { return background_; }
	// "" or "no activity for 12m · may be stalled" (the inbox)
	std::string stalled() const { return stall_notice(); }
	// the stall notice's buttons: interrupt and tell it to go on / stop it
	void resume_stalled();
	void stop_stalled();
	// one background task stops (its ✕, its menu; the inbox, tests): key = its tool_use_id or task id
	void stop_task(const std::string& key);
	// one task's own view: an agent in the subagent viewer, a command's output file (the Background panel's Open)
	void open_task(const std::string& tool_use_id);
	// ---- a usage limit stopped it (session/usage_limit) ----
	bool paused() const { return pause_.has_value(); }
	// "paused until 20:40" ("paused · usage limit" when it does not go on by itself); "" not paused
	std::string paused_label() const;
	// when it goes on by itself (Unix seconds), 0 never
	int64_t resume_at() const { return pause_ ? pause_->resume_at : 0; }
	int64_t paused_since() const { return pause_ ? pause_->since : 0; }
	// the pause card's buttons (the inbox's, EDITOR_RUN limit:*): go on now; no automatic resume
	// (the card goes); the message it will be told
	void resume_after_limit(bool automatic);
	void cancel_auto_resume(bool quiet = false);
	void edit_resume_message();
	// what it will be told when it goes on
	std::string resume_text() const;
	// the changes drawer (badges, Mod+Alt+K): open / close it; a click on the chat closes it
	void toggle_changes();
	void expand_changes() {
		if (ai_tree_) ai_tree_->expand_all();
		if (git_tree_) git_tree_->expand_all();
	}
	void close_changes();

private:
	int spin_ = 0;
	// tasks asked to stop (their tool_use_id, else task id): "stopping…" until their end comes
	// (with the time asked: after 30 s without an end the ✕ comes back, the stop did not take)
	std::map<std::string, double> stopping_;
	Rid card_menu_ = R_INVALID_ID; // a pipeline card's ⋯ menu
	Rid task_menu_ = R_INVALID_ID; // a background task's line: Open / Stop / Copy id
	std::string task_menu_key_, task_menu_id_;
	std::string card_menu_key_;
	// the changes: badges in the header, the panel docked or in a drawer
	Rid badge_ai_ = R_INVALID_ID, badge_git_ = R_INVALID_ID, badge_dot_ = R_INVALID_ID;
	Rid side_ = R_INVALID_ID, split_ = R_INVALID_ID, drawer_ = R_INVALID_ID, side_pin_ = R_INVALID_ID;
	bool drawer_open_ = false;
	size_t ai_badge_n_ = static_cast<size_t>(-1), git_badge_n_ = static_cast<size_t>(-1);
	Timer badge_flash_, inspector_flash_;
public:
	// the toolbar's inspector badge: this session's counts (when it is the one in front)
	void update_inspector(bool grew);
private:
	void remember_split();
	// the files as folder trees (session/changes_tree): AI CHANGES, GIT CHANGES; their menus' actions
	std::unique_ptr<ChangesTree> ai_tree_, git_tree_;
	std::vector<std::function<void()>> menu_actions_;
	void add_menu_item(Rid menu, const char* text, std::function<void()> action, bool enabled = true);
	void setup_trees();
	std::pair<std::string, std::string> ai_group_label(const std::string& root) const;
	// the inset groups the rows go into (one per place), R_INVALID_ID: straight in the list
	Rid ai_group_rows_ = R_INVALID_ID, git_group_rows_ = R_INVALID_ID, backdrop_ = R_INVALID_ID;
	Rid new_group(Rid parent);
	void add_group_row(Rid group, Rid fallback, Rid row);
	void apply_dock();
	void set_badge(Rid badge, const char* prefix, size_t n, size_t& last);
	bool tasks_open_ = false;
	Rid clips_button_ = R_INVALID_ID;
	Rid plan_chat_ = R_INVALID_ID;
	void update_plan_bubble(double now);
	Rid changes_filter_ = R_INVALID_ID;
	Rid conflicts_banner_ = R_INVALID_ID;
	fs::path conflicts_root_;
	std::string filter_text_; // lower case
	bool matches_filter(std::string_view path) const;
	bool tasks_toggled_ = false; // the user opened / closed the list: no longer opened by itself
	bool tasks_auto_ = false;    // shown by itself while something runs: the running ones only
	uint32_t tasks_revision_ = UINT32_MAX;
	std::string summary_; // the last activity summary given to the sessions list
	struct TaskRow {
		std::string tool_use_id;
		Rid state = R_INVALID_ID;
	};
	std::vector<TaskRow> task_rows_;
	std::deque<Binding> task_bindings_;
	std::unique_ptr<SubagentViewer> viewer_;
};

} // namespace session
} // namespace ed
