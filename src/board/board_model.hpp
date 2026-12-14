// The Agents Board, the pure part (no widgets, no process): what a "task" is and how it is read
// from Claude Code's transcripts, how tasks are filtered, counted and exported.
//
// A task is one piece of work an agent did:
//   - Main        a prompt of the user and everything the session's main agent did for it, until
//                 the next prompt (its tools, its files, its commits, its builds, its final words)
//   - Subagent    an Agent / Task tool call: a subagent (a teammate) given a job; its own steps are
//                 read from <session>/subagents/agent-<id>.jsonl
//   - Background  a Bash command run in the background (run_in_background), until its notification
//
// From the transcript lines (Claude Code 2.x):
//   user (text, not a tool result, not meta)          a prompt: a new Main task
//   user "[Request interrupted by user..."            the task in progress was stopped
//   assistant (usage, text, tool_use)                 tokens (per message id), the last words, steps
//   assistant error "rate_limit" / limit text         the task ended on a usage limit
//   assistant isApiErrorMessage                       the task failed
//   user tool_result + toolUseResult                  Edit / Write hunks (+/-), Bash output (commits,
//                                                     pushes, builds, tests, pipelines, MRs), an agent's end
//   user <task-notification>                          a background agent / command ended
#pragma once

#include "core/json.hpp"

#include <cstdint>
#include <map>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace ed::board {

enum class Kind : uint8_t { Main, Subagent, Background };
enum class Outcome : uint8_t { Running, Done, Failed, Stopped, Limit };

const char* kind_key(Kind kind);
Kind kind_from(std::string_view key);
const char* outcome_key(Outcome outcome);
Outcome outcome_from(std::string_view key);
// "✓ done", "✕ failed", "■ stopped", "⏸ limit", "● running"
std::string outcome_label(Outcome outcome);

struct FileChange {
	std::string path; // absolute, '/' separators
	int added = 0, removed = 0;
	bool created = false;
};

struct Commit {
	std::string hash;    // short or full, as git printed it
	std::string subject; // the first line of its message
	std::string branch;
	bool pushed = false; // a git push that succeeded came after it in the same task
};

// a build or a test run (session/builds' patterns)
struct Check {
	enum class State : uint8_t { Running, Passed, Failed, Stopped };
	std::string label; // "go test ./..."
	bool test = false;
	State state = State::Running;
	int exit_code = -1;
};

// a pipeline started (git push / glab ci run / gh workflow run) or one read / waited on
struct Pipeline {
	std::string command; // shortened
	std::string url;     // a pipeline URL the output gave ("" none)
	bool starts = true;
	bool failed = false; // the command failed
};

struct MergeRequest {
	std::string url;
};

// one step, condensed (the detail panel; never persisted)
struct Step {
	std::string tool;  // "Edit", "Bash"
	std::string label; // "Edit main.cpp", "cmake --build build"
	bool failed = false;
	int64_t when = 0;
};

struct Task {
	std::string id;      // "<session>#<n>", "<session>@<tool_use_id>"
	Kind kind = Kind::Main;
	Outcome outcome = Outcome::Running;
	std::string title;   // the prompt's first line / the agent's description / the command
	std::string prompt;  // the whole prompt (shortened) / the agent's prompt / the command
	std::string agent;   // a subagent's type ("general-purpose", "revi"); "" the session's main agent
	std::string session; // Claude Code's session id
	std::string transcript; // the main transcript ('/' separators)
	std::string cwd, branch;
	std::string parent;  // a subagent / background task: the Main task that started it
	std::string tool_use_id, agent_id;
	std::string summary; // the final words (the last text of the task, the agent's report)
	bool background = false; // a subagent launched in the background
	int64_t start = 0, end = 0; // Unix seconds (end: the last line of the task)
	int64_t tokens_in = 0, tokens_out = 0;
	double cost = -1.0;   // USD when the editor saw it (a live session's results), else -1
	int tool_uses = 0;
	std::vector<FileChange> files;
	std::vector<Commit> commits;
	std::vector<Check> checks;
	std::vector<Pipeline> pipelines;
	std::vector<MergeRequest> mrs;
	std::vector<Step> steps; // only when read with steps (the detail panel)

	int added() const;
	int removed() const;
	int64_t tokens() const { return tokens_in + tokens_out; }
	int64_t duration() const { return end > start ? end - start : 0; }
};

// ---- reading a transcript ----

// a commit printed by `git commit` ("[main 1a2b3c4] Fix the parser", "[feat/x (root-commit) 1a2b3c4] Init")
bool parse_commit_line(std::string_view output, Commit& out);
// merge request / pull request URLs in a command's output (gh pr create, glab mr create)
std::vector<std::string> mr_urls(std::string_view output);
// a pipeline URL in a command's output ("/-/pipelines/<id>", "/actions/runs/<id>"), "" none
std::string pipeline_url(std::string_view output);
// the command creates a merge request (gh pr create, glab mr create)
bool creates_mr(std::string_view command);
// a build pattern's label is a test run ("go test", "ctest", "pytest", "npm test", "mvn test"...)
bool is_test_label(std::string_view label);

class Extractor {
public:
	// `session`: Claude Code's id; `transcript`: the main .jsonl
	Extractor(std::string session, std::string transcript, bool with_steps = false);

	// one line of the main transcript
	void main_line(std::string_view line);
	// one line of a subagent's transcript (subagents/agent-<id>.jsonl)
	void sub_line(const std::string& agent_id, std::string_view line);
	// the tasks as they stand; `now` (Unix seconds) and `live` (the session's process still runs)
	// decide whether an open task is running or ended without a word
	std::vector<Task> tasks(int64_t now, bool live = false) const;

	static constexpr size_t kMaxSteps = 400;
	static constexpr size_t kMaxSummary = 4000;
	static constexpr size_t kMaxPrompt = 2000;

private:
	struct Pending {
		std::string name, command, cwd, description;
		size_t task = 0; // where it belongs (tasks_)
		bool background = false;
	};
	struct Agent {
		std::unordered_map<std::string, Pending> tools; // its own pending tools
		std::unordered_map<std::string, std::pair<int64_t, int64_t>> usage;
		size_t task = static_cast<size_t>(-1);
		std::string first_prompt;
	};
	void apply(const Json& line, std::string_view raw, Agent* sub, const std::string& agent_key);
	void begin_main(const Json& line, std::string text, int64_t when);
	void close_main(size_t index, int64_t when);
	void apply_note(const std::string& text, int64_t when);
	void tool_result(const Json& line, const Json& item, Agent* sub, int64_t when);
	void add_step(size_t task, std::string tool, std::string label, int64_t when);
	FileChange& file_of(size_t task, const std::string& path);
	Task* by_tool(const std::string& tool_use_id);
	size_t link_sub(const std::string& agent_id, Agent& a);

	std::string session_, transcript_;
	bool with_steps_ = false;
	std::vector<Task> tasks_;
	std::vector<bool> interrupted_, limited_, errored_, has_text_;
	std::vector<std::string> open_tools_; // per task: a tool_use without its result yet ("" none)
	size_t current_ = static_cast<size_t>(-1); // the Main task in progress
	int main_count_ = 0;
	std::unordered_map<std::string, Pending> pending_; // the main agent's tools by id
	std::unordered_map<std::string, std::pair<int64_t, int64_t>> usage_; // message id -> (in, out) counted
	std::map<std::string, Agent> subs_; // by agent id
	std::string cwd_, branch_;
	int64_t last_ = 0;
};

// The whole session: the main transcript and its subagents' (read in full)
std::vector<Task> extract_session(const std::string& path, int64_t now, bool with_steps = false, bool live = false);

// ---- what the board shows ----

struct Filter {
	int64_t from = 0, to = 0; // Unix seconds, 0: open
	std::string project;      // a cwd's folder name ("" any)
	std::string agent;        // a teammate / subagent type ("" any; "main": the main agents)
	std::string engine;       // "" any
	int outcome = -1;         // an Outcome, -1 any; 10: failed, stopped or limit
	std::string text;         // in the title, summary, files, commits (case-insensitive)
};
// `engine`: the task's engine, a record's (engine::record_engine: "" is Claude Code's, a transcript
// read without one); never "the engine in use"
bool matches(const Task& task, const Filter& filter, std::string_view engine = {});
// the project a task's folder stands for (its last folder name)
std::string project_of(const Task& task);

struct Stats {
	size_t today = 0, week = 0;          // tasks started
	size_t done = 0, failed = 0;         // of the shown ones (failed: failed, stopped, limit)
	int64_t tokens = 0;
	double cost = 0.0;
	size_t with_cost = 0;                // tasks whose cost is known
	int added = 0, removed = 0;
	size_t commits = 0;
	std::vector<std::pair<std::string, size_t>> per_agent; // most tasks first
	int success_percent() const { return done + failed == 0 ? -1 : static_cast<int>((done * 100 + (done + failed) / 2) / (done + failed)); }
};
// `start_of_today` / `start_of_week`: local midnights (Unix seconds)
Stats stats_of(const std::vector<const Task*>& tasks, int64_t start_of_today, int64_t start_of_week);

// the local midnight of the day `t` is in, and of the Monday of its week
int64_t local_midnight(int64_t t);
int64_t local_week_start(int64_t t);
// "Today", "Yesterday", "Mon 30 Nov", "30 Nov 2025"
std::string day_label(int64_t day_start, int64_t today_start);
// "14:05"
std::string clock_of(int64_t t);
// "45s", "12m", "1h 12m"
std::string duration_label(int64_t seconds);
// "12.3k", "1.2M"
std::string tokens_label(int64_t tokens);

// a task as Markdown (Copy as Markdown)
std::string task_markdown(const Task& task, std::string_view agent_name = {});
// tasks as CSV (RFC 4180: quoted when needed), a header first
std::string history_csv(const std::vector<const Task*>& tasks);

// ---- persistence (the index) ----
Json task_json(const Task& task);
bool task_from_json(const Json& json, Task& out);

} // namespace ed::board
