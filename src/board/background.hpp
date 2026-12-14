// "Background": the agents working out of sight, always in sight. The status bar's "⚙ N agents
// working" (plus "· M jobs" when other jobs run; amber when an agent waits for the user; its
// tooltip names them) counts, across every session and workspace: the subagents / teammates an
// Agent call started (in the background or while their parent turn goes on), the main agent of a
// session working while another one is in front, routine sessions, sessions paused by a usage limit
// and cloud sessions. A click (Mod+Alt+G) opens a drawer of agent cards: mascot and color, name, the
// task it was given, its session, elapsed, tokens / tool calls, state (working / waiting for your
// permission / stalled / paused until HH:MM / done ✓ / failed ✕) and its current step, live. A card
// expands into its trail (its steps, the files it changed, its latest message or final report),
// the background shells IT started (command, last output line, exit code) and Open (the subagent
// viewer, else the session at that call) / Stop agent (stop_task; asks first) / Copy id. (Steering a
// running subagent: Claude Code 2.1 rejects send_task_message from a stream-json host, so no Reply.)
// What is no agent (a shell of a session in front, builds, pipelines watched, Run targets, the
// service's routines) is in "Other jobs" at the bottom, folded by default (remembered). A finished
// agent stays 10 minutes with ✓ / ✕ and its report, then the Agents Board has it; a background agent
// that ends while its session is not in front says so (a toast with its face; a desktop
// notification when the editor is not in front, unless ODIN_NO_NOTIFY). Its permission prompts are
// told by the sessions (Sessions::attention).
//
// Event-driven: the sessions' activity, CI's cards, Run's states and the routines' runs say when
// to look again (coalesced); the elapsed times and the followed output move once a second only
// while the drawer is open and something runs.
#pragma once

#include "app/module.hpp"
#include "board/background_model.hpp"
#include "core/raven.hpp"
#include "core/rich_list.hpp"

#include <Raven.h>

#include <functional>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <vector>

namespace ed {

class ModalPanel;

class Background : public Module {
public:
	explicit Background(EditorApp& app);
	~Background() override;
	void init() override;
	void shutdown() override;

	void open();
	bool is_open() const;
	const std::vector<board::BgItem>& items() const { return items_; }
	// tests / screenshots: "open", "expand:<n>" (the n-th agent card), "jobs" (fold / unfold), "dump"
	void test(const std::string& what);

private:
	void schedule();
	void collect();
	void update_status();
	void fill();
	void show_output(bool force);
	void toggle(const std::string& id);
	void set_jobs_open(bool open);
	void add_card(std::vector<RichList::Row>& rows, const board::AgentCard& card, double now) const;
	void act(const std::string& id, const std::string& action);
	void tick();
	void query_service();
	bool build();
	const board::BgItem* item(const std::string& id) const;
	static void on_button(Rid button, void* user_data);

	std::vector<board::BgItem> items_;
	board::Layout layout_;
	std::set<std::string> expanded_; // the agent cards open on their trail
	bool jobs_open_ = false;         // "Other jobs" unfolded (remembered)
	std::string log_;                // the shell / job whose output is shown below ("" none: hidden)
	board::EndWatch ends_;
	std::vector<std::pair<std::string, std::string>> service_runs_; // the background service's running routines (name, key)
	bool asking_service_ = false;
	std::string selected_;
	std::string shown_out_; // the output last put in the viewer
	Timer timer_, tick_;
	std::shared_ptr<bool> alive_ = std::make_shared<bool>(true);

	std::unique_ptr<ModalPanel> modal_;
	std::unique_ptr<RichList> list_;
	Rid root_ = R_INVALID_ID, out_ = R_INVALID_ID, follow_ = R_INVALID_ID, out_title_ = R_INVALID_ID, count_ = R_INVALID_ID;
	Rid queue_button_ = R_INVALID_ID; // the teammates' queues (src/agentmsg), with their count
	void update_queue_button();
	Rid board_button_ = R_INVALID_ID, full_button_ = R_INVALID_ID, status_ = R_INVALID_ID, out_box_ = R_INVALID_ID, close_out_ = R_INVALID_ID;
};

} // namespace ed
