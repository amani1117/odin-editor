// "Routines…": teammates that run by themselves (routines/routine_model.hpp has the files, the
// schedule, the templates, the limits).
//
// What starts them comes from what the editor already sees (core/signals): a watched pipeline
// that failed or passed (Pipelines & MRs), a container that became unhealthy or exited (the one
// `docker events` stream of Containers), a build a session ran that failed (Builds), a file
// saved. A schedule is one timer to the next due routine. Merge request comments / review
// requests are the only thing read for routines alone: only while such a routine is on, on the
// slow CLI lane, every 5 minutes (up to 20 while nothing changes).
//
// A run is a background Claude session (claude_sessions start_background: the teammate as its
// agent, in the event's repository, permission mode "default", never bypass) titled "⚙ <routine>
// · <trigger>"; it shows in AI SESSIONS with the teammate's face and its prompts wait in the inbox.
// Draft mode: it may read, never edit (session/approvals), and its last words go to the inbox to
// approve (an MR reply: Post reply). Run mode: it works; its result goes to the inbox as done.
// One run per routine at a time, two in all; the routine's limits (an hour's runs, a cooldown,
// a dedupe key) hold the rest back.
#pragma once

#include "app/module.hpp"
#include "core/raven.hpp"
#include "core/signals.hpp"
#include "routines/routine_model.hpp"

#include <Raven.h>

#include <deque>
#include <functional>
#include <filesystem>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <vector>

namespace ed {

class ModalPanel;
class RichList;

class RoutineCenter : public Module {
public:
	explicit RoutineCenter(EditorApp& app);
	~RoutineCenter() override;
	void init() override;
	void shutdown() override;

	void open();
	// routines.toml changed by someone else (a Team Workspace pull): read again
	void reload() { load(); }
	const std::vector<routines::Routine>& routines() const { return routines_; }
	// tests (EDITOR_RUN routine:<name>): runs it now, as if its trigger fired with no event
	void run_now(const std::string& name);
	// tests (EDITOR_RUN signal:<kind>:<k=v;k=v>): an event, as a source would emit it
	static void test_signal(const std::string& spec);
	// the background service (daemon/) told something: "started" (it owns the routines now),
	// "stopped" (the editor takes them back), "routines" (a state changed: the list again)
	void on_daemon_event(const std::string& what);
	// the background service runs the routines (this editor only shows them and forwards events)
	bool delegated() const { return delegated_; }
	// the runs going on in this editor (routine name, its session key), for the status bar's
	// Background drawer (board/background); told when they (or the service's) change
	std::vector<std::pair<std::string, std::string>> running_runs() const;
	void on_runs_changed(std::function<void()> fn) { runs_listeners_.push_back(std::move(fn)); }

private:
	struct Pending {
		std::string key; // routine key
		std::string trigger;
		std::string dir;
		std::map<std::string, std::string> vars;
		std::string dedupe;
	};
	struct State {
		std::string last_result; // "draft ready", "done", "failed", "skipped: cooldown"
		int64_t last_time = 0;
		std::string session;     // its last run's session
	};

	void load();
	void save_user() const;
	void save_project(const std::filesystem::path& root) const;
	void save_file(const std::string& source);
	void load_state();
	void save_state() const;
	routines::Routine* find(const std::string& key);
	void on_signal(const signals::Signal& s);
	void consider(const routines::Routine& r, const std::string& trigger, const std::string& dir, std::map<std::string, std::string> vars, bool manual);
	void start(Pending p);
	void pump();
	void finished(const std::string& routine_key, const std::string& session, const std::string& said, bool failed, const Pending& p);
	void schedule_timer();
	void on_timer();
	void catch_up();
	void update_mr_poll();
	void poll_mrs();
	std::filesystem::path run_dir(const routines::Routine& r, const std::string& event_dir) const;
	std::string agent_for(const routines::Routine& r, std::string& note) const;
	void set_result(const std::string& key, const std::string& result, const std::string& session = {});
	void set_delegated(bool delegated);
	void service_command(const std::string& what); // the commands of the background service
	// [routines] background and a routine on, no service: starts `<exe> --daemon` detached (it
	// outlives the editor) and hands it the routines once it answers
	void ensure_service();
	void write_background(bool on); // [routines] background in editor.toml
	void remember_repo(const std::string& dir);      // a repository a pipeline routine follows (daemon/repos.json)

	// the modal
	bool build_modal();
	void fill_list();
	void show_form();
	void form_to(routines::Routine& r) const;
	void save_form();
	void delete_selected();
	void update_vars();
	static void on_button(Rid button, void* user_data);
	static void on_template(Rid combo, int index, void* user_data);
	static void on_trigger(Rid combo, int index, void* user_data);

	std::vector<routines::Routine> routines_;
	std::vector<std::filesystem::path> project_roots_; // roots whose .odin/routines.toml (or older .claude/editor-routines.toml) were read
	routines::RunLog log_;
	std::map<std::string, State> state_;           // by routine key
	std::map<std::string, std::string> running_;    // routine key -> session key
	std::vector<std::function<void()>> runs_listeners_;
	void runs_changed() {
		for (const auto& fn : runs_listeners_) fn();
	}
	std::deque<Pending> queue_;
	int signal_id_ = 0;
	Timer schedule_timer_, mr_timer_;
	double mr_interval_ = 300.0;
	bool mr_polling_ = false, mr_baseline_ = false;
	bool delegated_ = false;
	bool starting_service_ = false; // ensure_service() waits for it: no schedule here meanwhile
	std::set<std::string> seen_threads_, seen_reviews_; // "<mr url>#<thread>:<notes>", "<mr url>"
	std::shared_ptr<bool> alive_ = std::make_shared<bool>(true);

	std::unique_ptr<ModalPanel> modal_;
	std::unique_ptr<RichList> list_;
	Rid root_ = R_INVALID_ID, name_ = R_INVALID_ID, enabled_ = R_INVALID_ID, trigger_ = R_INVALID_ID, when_ = R_INVALID_ID, catchup_ = R_INVALID_ID,
		filter_ = R_INVALID_ID, teammate_ = R_INVALID_ID, mode_ = R_INVALID_ID, scope_ = R_INVALID_ID, prompt_ = R_INVALID_ID, vars_ = R_INVALID_ID,
		max_ = R_INVALID_ID, cooldown_ = R_INVALID_ID, dedupe_ = R_INVALID_ID, where_ = R_INVALID_ID, problem_ = R_INVALID_ID, count_ = R_INVALID_ID,
		template_ = R_INVALID_ID;
	std::vector<std::string> teammate_ids_;
	std::vector<std::string> where_sources_; // the files a routine can be kept in (the combo's order)
	std::string selected_;                   // routine key ("" a new one)
	bool filling_ = false;
};

} // namespace ed
