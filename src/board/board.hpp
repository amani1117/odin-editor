// The Agents Board (Mod+Alt+B, the toolbar's ▦, TEAM & AGENTS in the sidebar): every agent at work
// and a reviewable history of every task done, in one large sheet.
//   - live: every open session of every workspace and engine (its main agent, its subagents and
//     background commands, routine runs, remote sessions with their host), what it does now, for
//     how long, its state (working / waiting for you / paused until HH:MM / stalled) and one-click
//     actions (open, stop, allow / deny a prompt, resume)
//   - history: the tasks read from every engine's transcripts (Claude Code's, the ACP engines' the editor
//     keeps: session::history_roots; board/board_index: an index kept under
//     <config>/board, updated on a worker, only new or changed transcripts read)
//   - Board view (Running · Waiting for you · Done · Failed / Stopped) or Timeline view (grouped by day)
//   - the selected task: its summary, files with their review boxes and diffs, its steps; Open
//     session at it, Continue / Re-run (drafted, never sent), Copy as Markdown; Export CSV
// Nothing polls: the live part follows the sessions' activity signal (coalesced), the elapsed
// times tick only while the sheet is open and something runs.
#pragma once

#include "app/module.hpp"
#include "board/board_model.hpp"
#include "core/raven.hpp"
#include "core/rich_list.hpp"

#include <Raven.h>

#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <vector>

namespace ed {

class ModalPanel;
namespace session {
class AgentView;
class ChatView;
class Conversation;
} // namespace session
namespace board {
class BoardIndex;
}

class Board : public Module {
public:
	explicit Board(EditorApp& app);
	~Board() override;
	void init() override;
	void shutdown() override;

	void open();
	bool is_open() const;
	void close();
	// the Flow tab (a session's execution graph: flow/flow_center)
	void show_flow();
	// the Queue tab (every teammate's queue: agentmsg/agentmsg_center)
	void show_queue();
	// tests / screenshots: "view:timeline", "range:all", "select:<n>", "tab:files", "csv:<path>", "dump"
	void test(const std::string& what);

	// what runs now, as the board shows it (public for tests of the UI)
	struct Live {
		enum class State : uint8_t { Working, Waiting, Paused, Stalled };
		std::string id;         // "live:<key>", "live:<key>:<tool_use_id>", "prompt:<key>:<block>"
		std::string key;        // the editor's session key
		std::string session;    // Claude Code's session id
		std::string title, step, project, host, engine, cwd;
		std::string who, emoji, mascot, color;
		std::string task_tool;  // a side task's tool_use_id (Stop)
		board::Kind kind = board::Kind::Main;
		State state = State::Working;
		bool routine = false;
		size_t block = static_cast<size_t>(-1); // a prompt: its block
		bool prompt_question = false;
		double since = 0.0;     // Activity clock
		int64_t paused_until = 0;
		int64_t tokens = -1;
	};

private:
	enum class View : uint8_t { Board, Timeline, Flow, Queue };
	enum class Tab : uint8_t { Summary, Files, Steps };
	bool build();
	void schedule_live();
	void collect_live();
	void note_costs();
	void reindex(bool full);
	void refilter();
	void fill();
	void fill_stats(const std::vector<const board::Task*>& shown, const std::vector<const board::Task*>& undated);
	void show_selected();
	void show_tab(Tab tab);
	void fill_files();
	void fill_steps();
	void load_steps(const board::Task& task);
	void select(const std::string& id, int list);
	void set_view(View view);
	void act_live(const std::string& id, const std::string& action);
	void show_transcript_diff(const std::string& path, const std::string& shown, const std::string& text);
	void open_task(const board::Task& task, const std::string& draft);
	void file_action(const std::string& path, const std::string& action);
	void open_filter_menu(int which);
	void open_menu(Rid anchor, std::vector<std::pair<std::string, std::function<void()>>> items);
	void export_csv(const std::string& path);
	void update_tick();
	std::string who_of(const board::Task& task) const;
	std::string engine_of(const board::Task& task) const;
	const board::Task* task(const std::string& id) const;
	const Live* live(const std::string& id) const;
	session::AgentView* view_of_session(const std::string& claude_id) const;
	RichList::Row live_row(const Live& item, double now) const;
	RichList::Row task_row(const board::Task& task, int64_t now, bool timeline) const;
	static void on_button(Rid button, void* user_data);
	static void on_menu_item(Rid item, void* user_data);
	static void on_search(Rid input, const char* text, void* user_data);

	std::shared_ptr<board::BoardIndex> index_;
	std::shared_ptr<bool> alive_ = std::make_shared<bool>(true);
	bool indexing_ = false, index_again_ = false;
	uint64_t index_revision_ = 0;
	double last_live_index_ = 0.0;
	std::vector<board::Task> history_;
	// every engine's history root (engine id, its folder): the folders indexed, a task's engine without a record
	std::vector<std::pair<std::string, std::filesystem::path>> history_roots_;
	std::vector<Live> live_;
	std::vector<const board::Task*> shown_; // the filtered history, newest first
	std::map<std::string, std::pair<double, double>> turn_seen_; // session key -> (turn seconds, cost) last noted
	std::map<std::string, std::vector<board::Step>> steps_; // task id -> its steps (read on demand)
	std::string steps_loading_;

	board::Filter filter_;
	std::string agent_filter_; // a who_of name ("" any)
	int range_ = 0;            // 0 today, 1 7 days, 2 30 days, 3 all
	View view_ = View::Board;
	Tab tab_ = Tab::Summary;
	std::string selected_;

	std::unique_ptr<ModalPanel> modal_;
	std::unique_ptr<RichList> columns_[4];
	std::unique_ptr<RichList> timeline_, files_, steps_list_;
	std::unique_ptr<session::Conversation> conv_;
	std::unique_ptr<session::ChatView> summary_;
	uint32_t revision_ = 0;
	Timer live_timer_, tick_timer_, search_timer_, open_timer_;
	int open_tries_ = 0;
	Rid root_ = R_INVALID_ID, search_ = R_INVALID_ID, menu_ = R_INVALID_ID;
	std::vector<std::function<void()>> menu_actions_;
	std::map<std::string, Rid> w_; // widgets by name
	Rid w(const char* name);
};

} // namespace ed
