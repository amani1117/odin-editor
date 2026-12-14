// What a Claude Code session is doing right now, the pure part (no widgets):
// the main agent's step (thinking, writing, a tool, waiting for a permission)
// and the work it started on the side (subagents of the Agent / Task tool,
// background shell commands), from the same lines the Conversation reads.
//
// Sources, as Claude Code (2.1.x) writes them in stream-json:
//   stream_event content_block_start (thinking / text / tool_use)  the main step
//   assistant tool_use, user tool_result                            tools start and end
//   control_request can_use_tool                                    a permission is asked
//   result                                                          the turn is over
//   system task_started / task_progress / task_updated / task_notification
//                                                                   side work, by task id
//   lines with a parent_tool_use_id                                 a subagent's own messages
// and, in a saved transcript, the <task-notification> a user turn carries.
#pragma once

#include "core/json.hpp"

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace ed::session {

// one step an agent took (a tool call, condensed like the live bubble's line)
struct TaskStep {
	std::string label; // "Editing src/x.go", "Running go test ./..."
	std::string file;  // the file it read / edited / wrote ("" none)
	bool edit = false; // it changed that file
	double at = 0.0;   // clock seconds
};

struct SideTask {
	enum class Kind : uint8_t { Agent, Bash, Other };
	enum class State : uint8_t { Running, Done, Failed, Stopped, Unknown };
	Kind kind = Kind::Agent;
	State state = State::Running;
	std::string tool_use_id; // the Agent / Bash tool call that started it
	std::string task_id;     // Claude Code's task id ("b5h2r6pv5", the agent id)
	std::string agent_id;    // a subagent: its transcript is subagents/agent-<id>.jsonl
	std::string description; // "Outline, goto def, languages"
	std::string agent_type;  // "fork", "general-purpose"
	std::string command;     // a background command
	bool background = false;
	std::string doing;       // its current step: "Bash: npm test", "Thinking"
	std::string summary;     // what it reported when it ended
	std::string output_file;
	// the agent that started it (its Agent call's tool_use_id or task id); "" the session's main agent
	std::string parent;
	// an agent's own trail: its steps (the newest last, at most kMaxSteps), the files it changed (once
	// each, in order), its latest message and its final report (the result it returned)
	std::vector<TaskStep> steps;
	std::vector<std::string> files;
	std::string last_text, report;
	static constexpr size_t kMaxSteps = 40;
	int64_t tokens = -1, tool_uses = -1, duration_ms = -1;
	double started = 0.0, ended = 0.0, doing_since = 0.0; // clock seconds, 0 unknown
};

// a cloud / remote background session the CLI reports (system cloud_session_status / cloud_session_delta):
// shown read-only (the editor does not drive it)
struct CloudSession {
	std::string id, title, status, detail;
	double since = 0.0, updated = 0.0; // clock seconds
};

// one step of the plan Claude keeps with its task list tools: TodoWrite (the whole list each
// time) or TaskCreate / TaskUpdate (one task at a time, ids "1", "2"...)
struct PlanItem {
	enum class Status : uint8_t { Pending, InProgress, Completed };
	std::string id;          // TaskCreate's id ("4"), TodoWrite: its index; "" until a TaskCreate returns
	std::string pending_use; // the TaskCreate call waiting for its id
	std::string subject;     // "M4: code review"
	std::string active_form; // "Reviewing M4" (shown while in progress)
	Status status = Status::Pending;
	double since = 0.0;      // when it got its status (clock seconds)
};

class Activity {
public:
	enum class Phase : uint8_t { Idle, Working, Thinking, Writing, Tool, Permission };

	// seconds on a steady clock; tests set their own
	using Clock = double (*)();
	static void set_clock(Clock clock);
	static double now();

	// one line of the stream or of a transcript; true when what it shows changed
	bool apply(const Json& line);
	// the user sent a turn: the session works
	void begin_turn();
	// the host answered a permission request
	void permission_answered();
	// nothing runs any more (a saved transcript, the process ended): no step, side work unknown
	void settle();

	Phase phase() const { return phase_; }
	const std::string& tool() const { return tool_; }
	const std::string& tool_arg() const { return tool_arg_; }
	double phase_since() const { return since_; }
	double turn_since() const { return turn_since_; }
	const std::vector<SideTask>& tasks() const { return tasks_; }
	const std::vector<CloudSession>& cloud() const { return cloud_; }
	// bumped when the side tasks change (the list is rebuilt), not for elapsed times
	uint32_t tasks_revision() const { return tasks_revision_; }
	size_t running() const;
	size_t running_agents() const;
	// the main agent works or waits, or side work runs: the view animates
	bool active() const { return phase_ != Phase::Idle || running() > 0; }
	// the main step: "Thinking… 12s", "Running Bash: npm test · 41s", "Waiting for your permission"
	std::string label(double now) const;
	// the sessions list: "working · 2 agents", "needs you", "2 agents running", "" (nothing)
	std::string summary() const;
	// the same, without the plan
	std::string state_summary() const;
	// the last turn's cost and tokens ("" before the first result)
	const std::string& last_turn() const { return last_turn_; }

	// the plan (main agent only; subagents keep their own lists)
	const std::vector<PlanItem>& plan() const { return plan_; }
	uint32_t plan_revision() const { return plan_revision_; }
	size_t plan_done() const;
	// the item in progress (else the first pending one), nullptr when none
	const PlanItem* plan_current() const;
	// "3/7 · Reviewing M4" ("" without a plan; "7/7 done" when complete)
	std::string plan_line() const;

	// "12s", "1m 05s", "1h 02m"
	static std::string elapsed(double seconds);
	// a side task's state for its row: "running · Bash: npm test", "done · 2m 05s · 21.4k tokens"
	static std::string describe(const SideTask& task, double now);

private:
	void set_phase(Phase phase, std::string tool = {}, std::string arg = {});
	SideTask* find(std::string_view tool_use_id, std::string_view task_id);
	SideTask* merge_into(SideTask& keep, std::string_view id); // keep's address after it
	SideTask& find_or_add(std::string_view tool_use_id, std::string_view task_id);
	void apply_sub(const std::string& parent, const Json& line);
	static void add_step(SideTask& task, std::string label, std::string file, bool edit);
	static void apply_bash_result(SideTask& task, const std::string& text, bool failed);
	bool apply_system(const Json& line);
	bool apply_live_set(const Json& live);
	void apply_note(std::string_view text);
	void changed_tasks() { ++tasks_revision_; }
	bool apply_plan_call(std::string_view name, const Json& input, std::string_view tool_use_id);
	bool apply_plan_result(std::string_view tool_use_id, std::string_view text);
	PlanItem* plan_item(std::string_view id);
	void set_status(PlanItem& item, PlanItem::Status status);

	Phase phase_ = Phase::Idle;
	std::string tool_, tool_arg_, tool_id_;
	double since_ = 0.0, turn_since_ = 0.0;
	std::vector<SideTask> tasks_;
	std::vector<CloudSession> cloud_;
	bool apply_cloud(const Json& line);
	uint32_t tasks_revision_ = 0;
	std::string last_turn_;
	std::vector<PlanItem> plan_;
	uint32_t plan_revision_ = 0;
};

// a step line made short: a shell line as its program and main argument, absolute paths as …/parent/name
std::string compact_step(std::string_view text);

} // namespace ed::session
