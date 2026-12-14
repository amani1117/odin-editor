// Builds and tests Claude runs, the pure part (no widgets): which shell commands
// are builds (go build / test, mvn, gradle, javac, make...), their state from the
// stream-json / transcript lines, and the errors in their output as file:line:col.
//
// Sources (Claude Code 2.1.x, stream-json):
//   assistant tool_use "Bash" {command, run_in_background}     a command starts
//   user tool_result {is_error, content "Exit code N\n..."}    it ended (foreground: its output)
//                    "Output is being written to: <file>"      run in the background: its output file
//   lines with a parent_tool_use_id                            a subagent's own commands
// Background commands end with a task notification: their state comes from the
// session's Activity (BuildLog::sync); their output is read from the file.
// Claude Code streams no partial output of a foreground command (tool_progress
// carries only the elapsed time), so its output comes when it ends.
#pragma once

#include "core/json.hpp"

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace ed::session {

class Activity;

struct BuildError {
	std::string path;    // as written (relative to the build's folder, or absolute); "" for a failed test name
	int line = 0, column = 0;
	std::string message; // "undefined: foo", "TestParse failed"
	bool warning = false;
};

struct Build {
	enum class State : uint8_t { Running, Passed, Failed, Stopped };
	std::string tool_use_id;
	std::string parent;      // the Agent tool call of the subagent that ran it ("" the main agent)
	std::string command;     // the whole command
	std::string label;       // the build part of it ("go test ./...")
	std::string cwd;         // where it ran (a "cd x &&" before it is followed)
	std::string description; // Claude's description of the call
	bool background = false;
	std::string output_file; // a background command's output
	std::string output;      // its output, ANSI stripped, the end of it when big
	State state = State::Running;
	int exit_code = -1;
	double started = 0.0, ended = 0.0; // clock seconds (Activity::now), 0 unknown
};

// a Bash command that starts containers (docker compose up, docker run, docker start)
struct ContainerLaunch {
	std::string tool_use_id;
	std::string parent; // the subagent's Agent tool call ("" the main agent)
	std::string command;
	std::string cwd;
	double started = 0.0;
};

// a Bash command that starts a CI pipeline (git push, glab ci run / retry, gh workflow run, gh run
// rerun), or reads / waits on one (glab ci status, gh run watch: ci::link_of)
struct PipelineTrigger {
	std::string tool_use_id;
	std::string parent; // the subagent's Agent tool call ("" the main agent)
	std::string command;
	std::string cwd;
	double started = 0.0;
	std::string description; // the Bash call's
	bool starts = true;      // it starts one; else it reads or waits on one
};

// "go build|test" style patterns: words separated by spaces, alternatives by '|', "*" any word.
// The first word is a program, matched by its name without folder and extension (./mvnw,
// mvnw.cmd, gradlew.bat). The command's segments (&& || ; | newlines) are matched one by one,
// leading VAR=value, time, env, nice, sudo, exec, timeout N left out.
std::vector<std::string> default_build_patterns();
// the matching segment ("" when the command is no build); `cwd` follows a "cd dir" before it
std::string match_build(std::string_view command, const std::vector<std::string>& patterns, std::string& cwd);

std::string strip_ansi(std::string_view text);
// the state from the output when nothing else tells it: build tools' own verdicts
Build::State judge(std::string_view output, bool is_error, int exit_code);
// "Exit code 2" at the start of a failed command's result, else -1
int exit_code_of(std::string_view result);
// file:line:col diagnostics of Go, javac, Maven, Gradle / Kotlin, go test and JUnit summaries
std::vector<BuildError> parse_build_errors(std::string_view output, size_t max = 500);
// a diagnostic's path resolved against the build's folder (Windows drives, file:// URLs)
std::string resolve_build_path(const std::string& path, const std::string& cwd);
// "go test ./..." from a long command, "…" in the middle
std::string short_command(std::string_view command, size_t max);

class BuildLog {
public:
	// the builds of every session (set from editor.toml [builds] patterns)
	static void set_patterns(std::vector<std::string> patterns);
	static const std::vector<std::string>& patterns();

	// one line of the stream or of a transcript; true when the builds changed
	bool apply(const Json& line, const std::string& session_cwd);
	// the lines of a subagent's own transcript (subagents/agent-<id>.jsonl): its commands
	bool apply_sub(const Json& line, const std::string& parent, const std::string& session_cwd);
	// background builds follow their tasks (ended, failed, their output file)
	bool sync(const Activity& activity);
	// nothing runs any more (a saved transcript): what still runs is stopped
	void settle();
	// the main agent's turn ended: its foreground commands ended with it (no result came: stopped)
	void turn_ended();
	// a background build's output, read from its file (the end of it)
	bool set_output(const std::string& tool_use_id, std::string output, bool final);

	const std::vector<Build>& builds() const { return builds_; }
	const std::vector<ContainerLaunch>& launches() const { return launches_; }
	const std::vector<PipelineTrigger>& pipeline_triggers() const { return triggers_; }
	uint32_t revision() const { return revision_; }
	size_t running() const;
	void clear() { builds_.clear(); ++revision_; }

	static constexpr size_t kMaxOutput = 2u << 20; // the end of an output kept
	static constexpr size_t kMaxBuilds = 200;

private:
	bool apply_line(const Json& line, const std::string& parent, const std::string& session_cwd);
	Build* find(std::string_view tool_use_id);
	std::vector<Build> builds_;
	std::vector<ContainerLaunch> launches_;
	std::vector<PipelineTrigger> triggers_;
	uint32_t revision_ = 0;
};

} // namespace ed::session
