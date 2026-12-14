// The background service's logic without processes or sockets (tests use it as it is):
// how a permission prompt of a routine is answered when nobody is at the editor, the daily cap,
// when a polled pipeline is news, the notification command with a click that opens the editor.
#pragma once

#include "ci/ci_model.hpp"
#include "session/approval_rules.hpp"
#include "core/json.hpp"
#include "engine/engine_quick.hpp"

#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <vector>

namespace ed::daemon {

namespace fs = std::filesystem;

// <config>/daemon/: the service's files
fs::path dir();
fs::path info_file();     // daemon.json: {pid, endpoint, started, exe} while it runs
fs::path settings_file(); // settings.json: {daily_cap, paused}
fs::path lock_file();     // daemon.lock: one service per user
fs::path projects_file(); // projects.json: the editor's project roots (their .odin/routines.toml)
fs::path repos_file();    // repos.json: repositories whose pipelines a routine follows
fs::path log_file();      // <config>/logs/daemon.log

struct Settings {
	int daily_cap = 30;   // routine runs in 24 hours, all routines together (0: no cap)
	bool paused = false;  // nothing starts (the triggers are still read)
};
Settings load_settings();
bool save_settings(const Settings& s);

// ---- a permission prompt when nobody is at the editor ----
struct HeadlessAsk {
	std::string tool;
	Json input;
	fs::path cwd;
	std::string teammate;
	bool draft = false; // the routine only proposes: no edits
};
enum class Verdict : uint8_t { Allow, Deny, Ask };
// a draft never edits; a question has nobody to answer it; the approval rules decide what they
// match (a dangerous command is never allowed by one); the rest waits in the inbox (Ask).
// `why`: the message for a Deny.
Verdict decide(const std::vector<session::ApprovalRule>& rules, const HeadlessAsk& ask, std::string& why);

// ---- the engine a routine runs on ----
// its bot's own engine (the teammate's `engine:`), else the default one (config [ai] engine), else
// Claude Code
std::string routine_engine(std::string_view bot_engine, std::string_view default_engine);
// How a routine runs in odin-server's service (a remote host: no engine sessions there). On Claude
// Code: a full headless session (tools, MCP, permission cards in the inbox, resumed after a usage
// limit). On another engine: its one-shot mode (engine/engine_quick: the bot's instructions before
// the prompt, one answer, no session kept). An engine without one, or not installed, falls back as
// engine_quick's quick_command does (on Claude Code: its full session; `note` says so); else `error`.
struct RoutineCommand {
	std::string engine_id;      // the engine that runs it
	bool claude = false;        // Claude Code's session (session::agent_argv)
	engine::QuickCommand quick; // !claude: the one-shot command
	std::string note;           // "Codex is not installed: Claude ran it"
	std::string error;          // it cannot run
};
// `which`: a program's full path ("" not found); `name_of`: an engine's short name ("Codex")
// (odin-server's service on a remote host: it has no engine sessions, see routine_session_engine)
RoutineCommand routine_command(const std::string& engine_id, const std::string& prompt, const std::string& instructions,
	const std::function<std::string(const std::string&)>& which, const std::function<std::string(const std::string&)>& name_of);

// The editor's service hosts any engine's own session (engine/: tools, MCP, permission cards in the
// inbox, resumed after a usage limit on the engine it ran on). Which engine runs it: `wanted` (the
// routine's choice resolved: its bot's engine, else the engine in use), else, not installed, the
// engine in use, else Claude Code (`note` says so); `fallback` false (a resumed run: its session is
// that engine's) never falls back. `installed`: the engine is registered and its CLI is there.
struct RoutineEngine {
	std::string engine_id; // the engine that runs it
	std::string note;      // "Codex is not installed: Claude ran it"
	std::string error;     // it cannot run
};
RoutineEngine routine_session_engine(const std::string& wanted, const std::string& in_use, bool fallback,
	const std::function<bool(const std::string&)>& installed, const std::function<std::string(const std::string&)>& name_of);

// What a run's session said, read from its conversation lines (Claude Code's stream-json, or an ACP
// engine's mapped onto it): its session id, its answer, the end of its turn
struct RunReader {
	std::string session_id;
	std::string answer; // the main agent's text since its last tool call
	bool finished = false, failed = false;
	std::string said;   // finished: the result's text, else `answer`
	void line(const Json& j);
};

// A run's inbox data: the session to open (`session_id` and its `engine`; "" for Claude Code, as
// records are written). Older runs wrote `claude_id`: read too.
std::string run_session_id(const Json& data);
std::string run_engine(const Json& data); // the record's engine: "" = "claude"

// ---- the daily cap: runs started in the last 24 hours ----
class DailyCap {
public:
	explicit DailyCap(int cap = 30) : cap_(cap) {}
	void set_cap(int cap) { cap_ = cap; }
	int cap() const { return cap_; }
	bool allows(int64_t now) const;
	void add(int64_t now);
	size_t used(int64_t now) const;
	Json to_json() const;
	void load(const Json& j);

private:
	int cap_;
	std::vector<int64_t> runs_;
};

// ---- a polled pipeline: is it news? ----
struct Seen {
	long long id = 0;
	ci::Status status = ci::Status::Unknown;
};
// the kind of signal to emit ("pipeline_failed", "pipeline_passed") or "": the first look is no
// news (baseline); a pipeline already seen ended is no news; one seen running (or a new one)
// that ended is.
std::string pipeline_news(const std::optional<Seen>& before, const ci::Node& now);
// the variables a routine's prompt can use, as the editor's Pipelines & MRs gives them
std::map<std::string, std::string> pipeline_vars(const ci::Node& pipeline, const std::string& dir, const std::string& repo_name, const std::string& branch);

// ---- docker events ----
// one line of `docker events --format '{{json .}}'` -> a signal ("container_unhealthy",
// "container_exited" with an error code) and its variables; "" when it is neither
std::string container_signal(const Json& event, std::map<std::string, std::string>& vars);

// ---- notifications ----
// the command that shows a desktop notification whose click runs `open_argv` (the editor on the
// item): macOS terminal-notifier when it is installed (else osascript: no click), Windows a
// toast that opens the odin:// link, Linux notify-send with an "Open" action (it waits:
// run it on a thread and start open_argv when it prints "open").
struct Notification {
	std::vector<std::string> argv;
	bool waits_for_action = false; // Linux: the output says which action was clicked
};
Notification notification(const std::string& title, const std::string& body, const fs::path& image, const std::vector<std::string>& open_argv,
	const std::string& url, bool terminal_notifier);

// "odin://inbox/<id>" (or the old "customeditor://inbox/<id>") -> "<id>" ("" when it is not one)
std::string inbox_id_of_url(std::string_view url);

} // namespace ed::daemon
