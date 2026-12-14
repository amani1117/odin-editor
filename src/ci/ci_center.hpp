// "Pipelines & MRs…": GitLab (glab) and GitHub (gh) without leaving the editor, through the CLIs
// the user already logged in with (no token kept here). ci/ci_model.hpp has the parsing.
//
// Pipelines: the repositories / worktrees of the workspace and its sessions, each on its
// forge (from its remote; self-hosted GitLab through glab's configured hosts). The pipelines
// of the branch; the selected one as a tree (stages, jobs, bridges with their downstream
// pipelines nested, recursively), what failed or runs open, the rest folded (the user's folds
// kept by name across pipelines, <config>/ci-folds.json). A job's log (live while it runs),
// its errors file:line opened in the worktree. Run pipeline (ref, variables; GitHub: the
// workflow and its inputs), run again, retry failed / a job, play a manual job, cancel.
//
// Watching: what a session's Bash starts (git push, glab ci run / retry, gh workflow run /
// run rerun) and what is run from here: polled while it runs (5 s, slower while nothing
// changes, up to 60 s), then a toast and a desktop notification with the face of who started
// it ("✕ pipeline #123 failed in unit · 12m"), and the status bar item. Nothing polls when
// nothing runs and the modal is closed.
//
// Merge requests: the repository's open ones, mine, the ones waiting for my review, with
// badges (draft, approvals, unresolved threads, conflicts, pipeline, behind). One in detail:
// description, threads (file:line opened in the worktree), reply, mark ready, create a draft
// MR of the branch, resolve conflicts locally (asks, then git merge of the target and the
// editor's resolver). "Send to agent": an MR's threads, a thread, a failing job or conflicts
// drafted into the Claude composer for a teammate (not sent).
//
// Claude reads it through the read-only MCP tools pipeline_status, job_log, mr_list,
// mr_detail and mr_threads (app/editor_bridge.cpp); agents start pipelines with their own Bash.
#pragma once

#include "app/module.hpp"
#include "ci/ci_model.hpp"
#include "core/raven.hpp"
#include "core/rich_list.hpp"

#include <Raven.h>

#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <vector>

namespace ed {

namespace fs = std::filesystem;

namespace session {
class ChangesTree;
class ChatView;
class Conversation;
} // namespace session

class DiffPreview;
class ModalPanel;
class NewMrSheet;
class Process;

class CiCenter : public Module {
public:
	explicit CiCenter(EditorApp& app);
	~CiCenter() override;
	void init() override;
	void shutdown() override;

	// the modal: "pipelines" (default), "mrs", "mine", "review"
	void open(const std::string& view = {});

	// "New Merge Request": the sheet for the repository of `dir` (empty: the one the modal shows,
	// else the current root's); `draft` turns its Draft switch on. Creation is the user's click only.
	void new_mr(const fs::path& dir = {}, bool draft = false);
	// a push of `dir` made a new branch on the remote: a toast offers to open its MR
	void offer_new_mr(const fs::path& dir, const std::string& branch);

	// a session's Bash started a pipeline (ci::trigger_of): watched, told with its face
	void watch_command(const std::string& command, const std::string& cwd, const std::string& who, const std::string& emoji, Rid avatar, const fs::path& png);

	// a session's Bash (or a background task) that reads or waits on a pipeline (ci::link_of):
	// linked to that pipeline, which is watched (no polling of its own); its card in the chat.
	// `key`: the tool call; `parent`: the subagent call it ran under ("" the main agent)
	void link(const std::string& key, const std::string& parent, const std::string& command, const std::string& description, const std::string& cwd,
		const std::string& who, const std::string& emoji, Rid avatar, const fs::path& png);
	bool linked(const std::string& key) const { return links_.count(key) > 0; }
	// the card of a tool call / task: its own link, else the newest link of a step under it
	std::optional<ci::Card> card(const std::string& key) const;
	// a card's button: "open", "log", "send"
	void card_action(const std::string& key, const std::string& what);
	// told when a card changes (a watch's update); `changed` returns false to stop being told
	void on_cards(std::function<bool()> changed);
	// the pipelines watched now, for the status bar's Background drawer (board/background)
	struct WatchInfo {
		std::string repo, dir, ref, who, emoji, verdict;
		long long pipeline = 0;
		double since = 0.0; // epoch seconds
	};
	std::vector<WatchInfo> active_watches() const;

	// --- what Claude's tools use (UI thread; `done` on the UI thread). `dir`: a folder of the repository ---
	void pipeline_status(const fs::path& dir, const std::string& ref, long long pipeline, std::function<void(std::string text, bool error)> done);
	void job_log(const fs::path& dir, long long job, long long project, int tail, const std::string& grep, std::function<void(std::string text, bool error)> done);
	void mr_list(const fs::path& dir, const std::string& scope, std::function<void(std::string text, bool error)> done);
	// iid 0: the MR of the current branch
	void mr_detail(const fs::path& dir, long long iid, bool threads, bool unresolved_only, std::function<void(std::string text, bool error)> done);

	// --- routines and the inbox (`done` on the UI thread) ---
	// the open merge requests of `scope` ("mine", "review", "repo") with their threads (the first `detail` ones)
	void mr_snapshot(const fs::path& dir, const std::string& scope, size_t detail, std::function<void(std::vector<ci::MergeRequest> mrs, std::string error)> done);
	// a reply posted on a thread of merge request `iid` (`project_path` "" the repository's)
	void post_mr_reply(const fs::path& dir, const std::string& project_path, long long iid, const std::string& thread, const std::string& body,
		std::function<void(bool ok, std::string error)> done);

	// tests: select a row of the tree / of the MR list, run an action ("retry", "send"...)
	void test_select(int row);
	void test_action(const std::string& action);

	struct Repo {
		fs::path dir;
		std::string branch, name;
		ci::Remote remote;
		bool worktree = false;
		int pin = 3; // the picker's order: 0 a session's worktree, 1 a session's folder, 2 recent, 3 the rest
	};
	// an MR just created: the modal on it (MRs, that repository), its branch's pipeline watched
	void show_created_mr(const Repo& repo, long long iid, const std::string& branch);

private:
	struct Watch {
		Repo repo;
		std::string ref, workflow;
		long long pipeline = 0;   // 0: the newest of the ref created since `since`
		double since = 0.0;       // epoch seconds
		std::string who, emoji;   // "Fixo", "🦊" (the user: "You")
		Rid avatar = R_INVALID_ID;
		fs::path png;
		double interval = 5.0, next = 0.0, found_by = 0.0;
		std::string last; // the tree's text last time (unchanged: slower)
		std::shared_ptr<const ci::Node> tree; // shared with the cards that wait on it (not copied per card)
		bool has_tree = false, fetching = false, done = false, seen_active = false;
	};
	struct LinkRec {
		std::string key, parent, cwd, ref;
		long long pipeline = 0;
		bool loose = false, resolved = false, failed = false, errors_asked = false;
		bool trigger = false; // it starts the pipeline (git push, glab ci run): the watch watch_command adds is its own
		Repo repo; // once resolved
		double at = 0.0;
		ci::Card card;
		bool has_card = false;
		std::shared_ptr<const ci::Node> tree; // the newest one seen (for "Send to agent"): the watch's, shared
		bool has_tree = false;
		bool dismissed = false; // its ✕: the card is not shown again
	};
	// repositories muted from the cards' ⋯ (their generic dirs; <config>/ci-muted.json): no card,
	// no notification, no watch started for them until unmuted
	std::set<std::string> muted_;
	void load_muted();
	void save_muted() const;
public:
	bool muted(const std::string& repo_dir) const;
	const std::set<std::string>& muted_repos() const { return muted_; }
	// the "n muted" pill of the modal: a menu with Unmute per repository
	void open_muted_menu();
	void update_muted_pill();
	void set_muted(const std::string& repo_dir, bool on);
private:
	struct Row {
		const ci::Node* node = nullptr;
		int depth = 0;
		bool open = false, has_children = false;
	};
	enum class View { Pipelines, Mrs, Mine, Review };
	enum class MrTab { Overview, Threads, Pipelines, Changes };
	// a pipeline of a list (the project's, an MR's): the repository the CLI runs in (a clone of
	// that host), its project (0: that repository's), its id
	struct PipeRef {
		Repo via;
		long long project = 0;
		long long id = 0;
	};
	using TreeThen = std::function<void(std::shared_ptr<const ci::Node> tree, const std::string& error)>;
	struct TreeEntry {
		std::shared_ptr<const ci::Node> tree;
		double at = 0.0;
		bool loading = false;
		std::vector<TreeThen> waiters;
	};

	bool build_modal();
	void discover(std::function<void()> then = {});
	void select_repo(size_t index);
	const Repo* repo() const;
	// the project's pipelines (GitLab's list): `more` the next page appended
	void load_pipelines(bool more = false);
	void show_pipeline_rows();
	RichList::Row pipeline_row(const ci::Node& p, double now) const;
	bool pipeline_matches(const ci::Node& p) const;
	void pick_pipeline(long long id);
	void pipeline_action(int row, const std::string& what);
	// a click on a row's stage / downstream icon, ▶ or ⋮ (the project's list and an MR's): true when taken
	bool row_action(RichList& list, const PipeRef& ref, const ci::Node& row, int index, const std::string& what, bool from_mr);
	// a pipeline's own commands (retry failed, cancel, run again, open, copy), any project
	void pipe_command(const PipeRef& ref, const ci::Node& head, const std::string& what);
	// a job's: "play", "retry", "cancel" (asks first)
	void job_command(const PipeRef& ref, const ci::Node& job, const std::string& ref_name, const std::string& what);
	void watch_pipeline(const Repo& repo, long long id, const std::string& ref);
	// the pipelines read in full (stages, jobs, downstream), kept a while: a popover, the tree, ▶
	std::string tree_key(const PipeRef& ref) const;
	void with_tree(const PipeRef& ref, bool fresh, TreeThen then);
	void remember_tree(const PipeRef& ref, const ci::Node& tree);
	void apply_tree(long long id, const ci::Node& tree);
	// the popover of a stage (its jobs) / a downstream pipeline (its stages and jobs) under its icon
	bool build_popover();
	void open_popover(const PipeRef& ref, std::shared_ptr<const ci::Node> tree, const std::string& path, float x, float y, float h, bool from_mr);
	void fill_popover();
	void popover_action(int row, const std::string& what);
	void close_popover();
	static void on_popover_closed(Rid content, int result, void* user_data);
	// a job of the shown pipeline selected in the tree, its log shown (its stage opened)
	void reveal_job(const std::string& path);
	void open_menu(std::vector<std::pair<std::string, std::function<void()>>> items, float x, float y);
	static void on_menu_item(Rid item, void* user_data);
	void set_scope(const std::string& scope);
	void toggle_mine();
	static int on_pipe_filter_event(Rid input, const REvent* event, void* user_data);
	static void on_pipe_filter_changed(Rid input, const char* text, void* user_data);
	void load_tree(bool quiet);
	void refresh_tree_rows();
	void show_selected_node(bool force);
	void load_log(const ci::Node& job, bool quiet);
	void show_log();
	void load_mrs();
	void enrich(size_t index, uint64_t generation);
	void show_mr_list();
	void show_mr(bool force);
	void load_mr_detail(size_t index);
	void show_thread();
	// the MR pane: blocks of Markdown, drawn as the chat draws it
	void show_markdown(const std::vector<std::string>& blocks);
	RichList::Row mr_row(const ci::MergeRequest& mr, double now) const;
	void set_mr_tab(MrTab tab);
	void show_mr_overview(const ci::MergeRequest& mr);
	void load_mr_pipelines(size_t index);
	void load_mr_changes(size_t index);
	void show_mr_pipelines();
	void show_mr_changes();
	void open_change(int row);
	PipeRef mr_ref(const ci::MergeRequest& mr, long long pipeline) const;
	void preview_change(int index);
	// the MR's header card: title, state and badges, author, branches, reviewers
	void show_mr_card(const ci::MergeRequest* mr);
	// the threads as conversation cards (avatar, name, time, Markdown, resolved, a reply field)
	void fill_thread_cards(const ci::MergeRequest& mr, const std::vector<size_t>& bots);
	void thread_card_action(int row, const std::string& what);
	void fill_threads(const ci::MergeRequest& mr);
	void update_buttons();
	void update_status();
	void set_view(View v);
	void schedule_poll();
	void poll();
	void finished(Watch& w);
	void add_watch(Watch w);
	const Watch* watch_of(const LinkRec& r) const;
	void update_links(const Watch& w);
	void fetch_errors(LinkRec& r);
	void cards_changed();
	void load_cards();
	void save_cards() const;
	void run_pipeline_form();
	void run_pipeline();
	void action(const std::string& what);
	void send_to_agent(const std::string& text, const fs::path& dir);
	void open_location(size_t index);
	void open_shown(const std::string& path, int line, int column);
	// the log's levels colored (errors, warnings, commands, sections) and its file:line as links
	void color_log(const std::string& shown);
	static int on_log_event(Rid editor, const REvent* event, void* user_data);
	void open_thread_file();
	void save_folds() const;
	void load_folds();
	bool is_open(const ci::Node& n) const;
	std::string node_text(const Row& r) const;
	std::string mr_row_text(const ci::MergeRequest& mr) const;
	const ci::Node* selected_node() const;
	const ci::Node* selected_pipeline_head() const;
	ci::MergeRequest* selected_mr();
	const ci::Thread* selected_thread();
	const Repo* repo_of_mr(const ci::MergeRequest& mr) const;
	void busy(const std::string& text);
	void run_cli(const Repo& repo, std::vector<std::string> args, const std::string& what, std::function<void(bool ok, const std::string& out)> then = {});
	static const char* item_text(Rid list, int index, void* user_data);
	static void on_button(Rid button, void* user_data);
	static void on_tree_selected(Rid list, int index, void* user_data);
	static void on_tree_activated(Rid list, int index, void* user_data);
	static void on_error_activated(Rid list, int index, void* user_data);
	static void on_mr_selected(Rid list, int index, void* user_data);
	static void on_thread_selected(Rid list, int index, void* user_data);
	static void on_thread_activated(Rid list, int index, void* user_data);
	// the repository picker: a filter field, the matching ones in a list under it
	void fill_repo_list();
	void show_repo_pick(bool show);
	void move_repo(int delta);
	void accept_repo();
	void show_repo_name();
	void remember_repo(const Repo& r);
	std::string workspace_key() const;
	std::vector<std::string> recent_repos() const; // the last ones picked in this workspace, newest first
	static int on_repo_filter_event(Rid input, const REvent* event, void* user_data);
	static void on_repo_filter_changed(Rid input, const char* text, void* user_data);
	static void on_repo_activated(Rid list, int index, void* user_data);
	static void on_filter(Rid input, const char* text, void* user_data);

	// repositories
	std::vector<Repo> repos_;
	size_t repo_index_ = 0;
	bool discovering_ = false;
	std::vector<std::function<void()>> after_discover_;
	std::string preferred_repo_; // the one to select when the list comes
	std::vector<size_t> repo_rows_; // indexes of repos_ the filter shows
	std::vector<std::string> repo_texts_;
	bool repo_picking_ = false, filling_repo_ = false;

	// the pipelines of the selected repository (pages of 20), the selected one as a tree
	std::vector<ci::Node> pipelines_;
	std::vector<size_t> pipe_rows_; // indexes of pipelines_ the filter shows
	std::unique_ptr<RichList> pipe_view_;
	std::string pipe_scope_, pipe_filter_, pipe_ref_; // pipe_ref_: a branch asked of the server (Enter in the filter)
	std::string pipe_cursor_;                          // GraphQL's next page
	int pipe_page_ = 1;                                // REST / gh: the pages read
	bool pipe_more_ = false, pipe_loading_ = false, pipe_mine_ = false;
	std::string pipe_error_;
	std::string me_;                                   // my login on the forge ("Mine")
	std::set<std::string> no_graphql_;                 // hosts whose GraphQL failed: REST there
	long long shown_pipeline_ = 0;
	ci::Node tree_;
	bool has_tree_ = false, tree_loading_ = false;
	std::vector<Row> rows_;
	std::vector<std::string> texts_;
	std::unique_ptr<RichList> tree_view_; // rows_ painted (ci.tree, hidden, keeps the selection)
	bool follow_ = true;                    // the log's end kept in view while it runs
	std::map<std::string, bool> folds_; // node path -> open (what the user changed)
	std::string selected_path_;
	uint64_t tree_generation_ = 0, tree_request_ = 0;

	// the selected job's log
	long long log_job_ = 0;
	std::string log_text_;
	bool log_loading_ = false;
	struct Shown {
		std::string path;
		int line = 0, column = 0;
		std::string text;
	};
	std::vector<Shown> errors_;
	Timer log_timer_;

	// merge requests
	View view_ = View::Pipelines;
	std::vector<ci::MergeRequest> mrs_;
	std::vector<size_t> mr_rows_; // indexes of mrs_ after the filter
	std::vector<std::string> mr_texts_;
	std::string mr_filter_;
	uint64_t mr_generation_ = 0;
	bool mrs_loading_ = false;
	std::string mr_error_;
	std::string selected_mr_key_;
	std::vector<size_t> thread_rows_; // kBots: the row of the bots' threads (folded)
	static constexpr size_t kBots = static_cast<size_t>(-1);
	bool bots_open_ = false;
	size_t shown_threads_ = 0;
	uint32_t mr_revision_ = 0;
	std::unique_ptr<session::Conversation> mr_conv_;
	std::unique_ptr<session::ChatView> mr_view_;
	ci::MergeRequest current_mr_; // the MR of the selected repository's branch
	bool has_current_mr_ = false;

	// pipelines read in full, by tree_key (a few dozen kept)
	std::map<std::string, TreeEntry> trees_;
	std::string pending_reveal_; // a job to show once its pipeline's tree comes
	// the popover
	Rid pop_root_ = R_INVALID_ID, pop_title_ = R_INVALID_ID, pop_box_ = R_INVALID_ID;
	std::unique_ptr<RichList> pop_list_;
	PipeRef pop_ref_;
	std::shared_ptr<const ci::Node> pop_tree_;
	std::vector<std::string> pop_stack_;   // the node paths opened (stage, downstream...), the last shown
	std::vector<std::string> pop_default_; // each row's Enter
	bool pop_open_ = false, pop_from_mr_ = false;
	Rid menu_ = R_INVALID_ID;
	std::vector<std::function<void()>> menu_actions_;
	// the MR's tabs
	MrTab mr_tab_ = MrTab::Overview;
	std::unique_ptr<RichList> mr_rich_, mr_pipes_view_;
	Rid mr_tab_overview_ = R_INVALID_ID, mr_tab_threads_ = R_INVALID_ID, mr_tab_pipes_ = R_INVALID_ID, mr_tab_changes_ = R_INVALID_ID;
	Rid mr_threads_pane_ = R_INVALID_ID, mr_pipes_box_ = R_INVALID_ID, mr_changes_pane_ = R_INVALID_ID, mr_text_box_ = R_INVALID_ID;
	std::unique_ptr<session::ChangesTree> changes_tree_;
	std::unique_ptr<DiffPreview> changes_preview_;
	std::string changes_for_; // the MR whose changes the tree shows
	// the thread cards: a note's text drawn by a ChatView of its own (fit to its text)
	Rid thread_cards_ = R_INVALID_ID;
	std::vector<std::unique_ptr<session::Conversation>> note_convs_;
	std::vector<std::unique_ptr<session::ChatView>> note_views_;
	struct CardCtx {
		CiCenter* self = nullptr;
		int row = -1; // in thread_rows_
		Rid input = R_INVALID_ID;
	};
	std::vector<std::unique_ptr<CardCtx>> card_ctx_;
	std::string cards_for_;   // the MR + its threads' signature the cards show
	std::string reply_text_;  // an inline reply on its way (thread.reply takes it instead of asking)

	// the run form (GitHub: its workflows)
	std::vector<std::string> workflows_;

	// watches
	std::vector<Watch> watches_;
	Timer poll_timer_;
	std::set<std::string> told_; // tool_use ids handed over already

	// tool calls linked to a pipeline (their cards; the ended ones kept in <config>/ci-cards.json)
	std::map<std::string, LinkRec> links_;
	std::set<std::string> parents_; // the subagent calls some link ran under (card() looks under them)
	std::vector<std::function<bool()>> card_listeners_;

	std::string status_text_;
	bool status_failed_ = false;

	// the modal
	std::unique_ptr<ModalPanel> modal_;
	Rid root_ = R_INVALID_ID, status_ = R_INVALID_ID;
	Rid repo_filter_ = R_INVALID_ID, repo_pick_ = R_INVALID_ID, repo_list_ = R_INVALID_ID, branch_ = R_INVALID_ID, tab_pipes_ = R_INVALID_ID, tab_mrs_ = R_INVALID_ID, tab_mine_ = R_INVALID_ID, tab_review_ = R_INVALID_ID;
	Rid refresh_ = R_INVALID_ID, pipes_box_ = R_INVALID_ID, mrs_box_ = R_INVALID_ID;
	Rid pipe_title_ = R_INVALID_ID, scope_all_ = R_INVALID_ID, scope_finished_ = R_INVALID_ID, scope_branches_ = R_INVALID_ID, mine_toggle_ = R_INVALID_ID, pipe_filter_input_ = R_INVALID_ID;
	Rid pipelines_list_ = R_INVALID_ID, tree_list_ = R_INVALID_ID, title_ = R_INVALID_ID, hint_ = R_INVALID_ID;
	Rid run_ = R_INVALID_ID, again_ = R_INVALID_ID, retry_failed_ = R_INVALID_ID, cancel_ = R_INVALID_ID, open_ = R_INVALID_ID, copy_ = R_INVALID_ID;
	Rid job_retry_ = R_INVALID_ID, job_play_ = R_INVALID_ID, job_send_ = R_INVALID_ID, job_open_ = R_INVALID_ID;
	Rid form_ = R_INVALID_ID, form_ref_ = R_INVALID_ID, form_workflow_ = R_INVALID_ID, form_vars_ = R_INVALID_ID, form_go_ = R_INVALID_ID, form_cancel_ = R_INVALID_ID;
	Rid form_workflow_label_ = R_INVALID_ID, form_vars_label_ = R_INVALID_ID;
	Rid log_ = R_INVALID_ID, errors_list_ = R_INVALID_ID, empty_ = R_INVALID_ID, empty_title_ = R_INVALID_ID, empty_text_ = R_INVALID_ID;
	Rid mr_list_ = R_INVALID_ID, mr_filter_input_ = R_INVALID_ID, mr_title_ = R_INVALID_ID, mr_hint_ = R_INVALID_ID, mr_threads_ = R_INVALID_ID, mr_text_ = R_INVALID_ID;
	Rid mr_open_ = R_INVALID_ID, mr_copy_ = R_INVALID_ID, mr_ready_ = R_INVALID_ID, mr_create_ = R_INVALID_ID, mr_resolve_ = R_INVALID_ID, mr_send_ = R_INVALID_ID;
	Rid mr_pipeline_ = R_INVALID_ID, thread_open_ = R_INVALID_ID, thread_reply_ = R_INVALID_ID, thread_send_ = R_INVALID_ID;
	Rid agent_combo_ = R_INVALID_ID, count_ = R_INVALID_ID;
	std::vector<std::string> agent_ids_;
	Rid mr_new_ = R_INVALID_ID;
	std::unique_ptr<NewMrSheet> sheet_;
	std::shared_ptr<bool> alive_ = std::make_shared<bool>(true);
};

} // namespace ed
