// What runs in the background, the pure part (no widgets), agent first: every agent that works
// without being in front (a subagent / teammate an Agent call started, a session's main agent
// working while another one is in front, a routine's session, a session paused by a usage limit,
// a cloud session) is a card with its state, its current step, its trail and the background shells
// IT started nested under it; what is no agent (a shell of a session nobody looks at, a build, a
// watched pipeline, a Run target, the service's routines) is an "other job". Their order, the last
// line of an output, the finished ones kept a while, and which ended since the last look.
#pragma once

#include "session/activity.hpp"

#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <set>
#include <string>
#include <string_view>
#include <vector>

namespace ed::board {

namespace fs = std::filesystem;

struct BgItem {
	// Agent: a subagent / teammate; Session: a session's main agent working out of sight; Routine: a
	// routine's session (or the service's routine); Pause: a session waiting for a usage limit
	enum class Kind : uint8_t { Shell, Agent, Task, Build, Pipeline, Run, Routine, Pause, Cloud, Session, Job };
	// Done / Failed / Stopped: ended a little while ago (kept in view a few minutes, with its exit)
	enum class State : uint8_t { Running, Permission, Stalled, Paused, Done, Failed, Stopped };
	std::string id;          // stable across looks ("<session>:<tool_use_id>", "ci:<dir>:<ref>", "run:<target>")
	std::string group;       // a session's key, else "cloud", "builds", "ci", "run", "routines"
	std::string group_title; // the session's title, "Pipelines", "Run", "Routines"
	std::string project;     // its folder's name
	std::string badge;       // a host ("SSH: box"), an engine other than the one in use
	Kind kind = Kind::Shell;
	State state = State::Running;
	std::string name;        // the description / command / target / routine
	std::string who, emoji, mascot, color;
	std::string last_line;   // the newest output line / step
	double since = 0.0;      // Activity clock (0 unknown)
	double ended = 0.0;      // Activity clock, when it ended (0: it runs)
	int exit_code = -1;      // a shell's, when it said
	int64_t tokens = -1, tool_uses = -1; // an agent's so far
	int64_t paused_until = 0;
	std::string session_key, tool_use_id, task_id, output_file, target, agent_id;
	std::string agent_type;  // an agent's subagent_type ("revi", "general-purpose")
	std::string parent;      // a shell: the agent that started it (its tool_use_id / task id); "" the main agent
	// an agent's trail: its steps, the files it changed, its latest message, its final report
	std::vector<session::TaskStep> steps;
	std::vector<std::string> files;
	std::string message, report;
};

// how long a finished one stays in view (with its report / exit), then the Agents Board has it
constexpr double kKeepEnded = 600.0;
// still in view at `now` (ended at `ended`; 0: it runs)
bool retained(double ended, double now);

// an agent (a card), else an "other job"
bool is_agent(const BgItem& item);
// a side task's state as the card says it: a pending permission of that agent, a stalled session
BgItem::State task_state(session::SideTask::State state, bool asking, bool stalled);
// the card's current-activity line: its step ("Editing src/x.go"), what it waits for, how it ended
std::string current_line(const BgItem& item);

// the agents (each with the background shells it started), the other jobs, and the counts
struct AgentCard {
	BgItem agent;
	std::vector<BgItem> shells;
};
struct Layout {
	std::vector<AgentCard> agents;
	std::vector<BgItem> jobs;
	size_t working = 0;  // agents working or waiting (not paused, not finished)
	size_t waiting = 0;  // agents that wait for the user (a permission, a stalled session)
	size_t paused = 0;
	size_t finished = 0;
	size_t jobs_running = 0;
};
// shells under the agent that started them (same session; a main agent's shells under its card when
// it has one), every other non-agent a job; agents needing the user first, then working (oldest
// first), paused, finished (newest first)
Layout arrange(std::vector<BgItem> items);
// "⚙ 3 agents working · 2 jobs" ("· M jobs" only when jobs run); "" when nothing runs
std::string status_label(const Layout& layout);
// the agents' names, one a line ("Revi · Audit the error messages (waiting for you)")
std::string status_tooltip(const Layout& layout);

// an agent seen running / ended (EndWatch tells which ended since the last look)
struct EndWatchSeen {
	std::string id, name, who, emoji, mascot, color, group_title, session_key;
	enum class State : uint8_t { Running, Done, Failed, Stopped } state = State::Running;
};

// one open session, as the drawer reads it (pure: the caller fills it from the session's view)
struct SessionInfo {
	std::string key, title, project, badge;
	std::string who, emoji, mascot, color; // the session's teammate (its main agent's face)
	bool focused = false;    // the session in front: its main agent is not "in the background"
	bool routine = false;    // a routine's session (nobody looks at it)
	bool stalled = false;
	bool paused = false;     // waiting for a usage limit
	int64_t resume_at = 0, paused_for = 0; // epoch seconds; seconds paused so far
	std::string resume_label; // "resumes by itself at 14:05"
	std::set<std::string> asking; // agent ids with a permission pending
	// a delegated teammate's session: its caller lists it as one of its tasks (with its prompts), so
	// its main agent is not listed (nor counted) a second time
	bool mirrored = false;
};
struct Face {
	std::string who, emoji, mascot, color;
};
// a session's rows: its agents (the side tasks of kind Agent, the main agent when it works out of
// sight or for a routine, the pause), its background shells and other side tasks, its cloud sessions;
// `face_of` names an agent from its subagent_type. `seen`: its background agents, for EndWatch.
void session_items(const session::Activity& activity, const SessionInfo& session, const std::function<Face(const std::string&)>& face_of,
	double now, std::vector<BgItem>& out, std::vector<EndWatchSeen>* seen = nullptr);

// "⌨" a shell, "✦" an agent... (the row's icon)
const char* kind_icon(BgItem::Kind kind);
const char* kind_word(BgItem::Kind kind);
// the last non-empty line of an output (ANSI codes and carriage-return redraws left out), shortened
std::string last_line(std::string_view output, size_t max = 200);
// the last `max` bytes of a file, from its first whole line ("" when it cannot be read)
std::string file_tail(const fs::path& path, size_t max);
// sessions first (in the order they came), each group's rows by kind then age; needing the user first
void sort_items(std::vector<BgItem>& items);
// it still runs (or waits): not one of the recently ended
bool active(const BgItem& item);
// "exit code 1" / "exited with code 2" in a task's summary: the code, else -1
int exit_code_in(std::string_view text);

// Which background tasks ended since the last look: a task seen running, now done / failed
// (stopped by the user: not told). The first look tells nothing (what ended before is old news).
class EndWatch {
public:
	using Seen = EndWatchSeen;
	struct Ending {
		Seen task;
		bool failed = false;
	};
	std::vector<Ending> update(const std::vector<Seen>& now);

private:
	std::map<std::string, Seen> running_;
	bool primed_ = false;
};

} // namespace ed::board
