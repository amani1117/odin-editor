// The AI engine behind a session, as interfaces: the editor's UI (the session tab, the chat,
// AI CHANGES, Builds, the team, the explorer's places) talks to these, not to one CLI.
//
//   Engine           what can run sessions (Claude Code today): its name, if it is installed
//   EngineSession    one live session: start / resume, send a turn, answer, interrupt; it hands
//                    the UI neutral `Event`s (on the UI thread)
//   HistoryProvider  the engine's past sessions: where their transcripts are
//   ConfigProvider   what the user configured for it (agents, skills, MCP servers, instructions):
//                    engine::Setup's (engine_setup.hpp) for every engine, the one place that knows
//                    where an engine keeps them
//   Integration      what the editor installs into it (plugin, hooks, its MCP server)
//
// A second engine is these classes plus one registry line (see docs/engines.md).
#pragma once

#include "core/json.hpp"
#include "engine/engine_catalog.hpp"

#include <filesystem>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace ed::session {
struct ImageAttachment;
struct PastSession;
} // namespace ed::session

namespace ed::team {
struct EngineSetup;
using ClaudeSetup = EngineSetup;
struct SetupText;
} // namespace ed::team

namespace ed::engine {

namespace fs = std::filesystem;

// A slash command an engine offers: the composer's "/" list and what typing it does. The engine
// says which commands it has (Claude Code: the handshake's `commands`, `commands_changed`; an ACP
// agent: `available_commands_update`); the editor knows which of them need a terminal UI the
// engine cannot show headless and does those itself (`ui`), whatever the engine.
struct Command {
	enum class Kind {
		Passthrough, // sent as typed: the engine runs it (/compact, /context, a skill, a custom command)
		UiAction,    // the editor does it with its own UI (`ui` names which)
		Unsupported, // needs the engine's own terminal UI: offered in a terminal
	};
	std::string name;        // without the "/": "compact"
	std::string description; // one line
	std::string args_hint;   // "<optional instructions>"
	Kind kind = Kind::Passthrough;
	// UiAction: "connectors" (MCP servers), "login", "permissions", "team", "plugins", "settings",
	// "model", "resume", "status", "clear" (a new session)
	std::string ui;
	std::string source; // "builtin" (the engine's own), "skill", "plugin", "custom", "editor"
	std::vector<std::string> aliases;
};

// One MCP server as a running session sees it (Claude Code: mcp_status / the init line)
struct McpServerState {
	std::string name;
	std::string status; // "connected", "failed", "needs-auth", "pending", "disabled"
	std::string error, error_code; // why it is not connected (failed, needs-auth)
	std::string transport, scope, source, version;
	std::vector<std::string> tools; // its tools' names (connected)
	int tool_count = -1;            // -1: not said (tools then has them)
};

// What a session can do beyond turns; the UI hides what an engine cannot
struct Capabilities {
	bool mcp_status = false;    // mcp_refresh(): the servers' status (McpStatus events)
	bool mcp_auth = false;      // mcp_authenticate(): a sign-in URL to open (AuthUrl), then it reconnects by itself
	bool mcp_reconnect = false; // mcp_reconnect()
	bool mcp_toggle = false;    // mcp_toggle(): on / off (Claude Code keeps it per project)
	bool login = false;         // login(): the engine's own sign-in from the session (AuthUrl, then OpResult "login")
	bool status = false;        // request_status(): context usage, cost (Status)
};

// What a session tells the UI, in neutral terms. An engine whose wire format is the one the
// editor's conversation model reads (Claude Code's stream-json) passes its lines as `Line`;
// any other engine sends the typed kinds, which the conversation maps onto the same model.
struct Event {
	enum class Kind {
		Line,            // json: one line of the conversation format (stream-json) as is
		Ready,           // the session answered the handshake: models, permission mode
		ApprovalRequest, // json: a tool to allow / a question to answer (can_use_tool shape)
		Init,            // session_id, model, cwd
		Text,            // text: an answer (complete); delta = true: a piece of one being written
		Thinking,        // text
		ToolStarted,     // id, name, input (json), parent: the task it belongs to ("" the main one)
		ToolFinished,    // id, text: its result, error
		TaskStarted,     // id: the task, tool_id: the call that started it, name: its description, agent_type, background
		TaskProgress,    // id, text: what it does now
		TaskEnded,       // id, error, text: its report
		TurnResult,      // cost_usd, duration_ms, tokens, error
		Notice,          // text, error
		Title,           // text: the session's title; name: "custom" (a name a user gave it), "ai" (the
		                 // engine's own, kept with the session), "generated" (asked for, not kept)
		Exited,          // code, text: the tail of its stderr
		Commands,        // commands: every slash command it has now (replaces the last list)
		McpStatus,       // mcp: every MCP server's state now (replaces the last list)
		AuthUrl,         // name: the MCP server ("" the engine's own login), text: the URL to open in a browser
		Status,          // json: {model, context: {totalTokens, maxTokens, percentage, categories}, cost_text}
		OpResult,        // name: the operation ("mcp_reconnect", "mcp_toggle", "mcp_authenticate", "login"),
		                 // id: its MCP server, error, text: what went wrong / what it says
	};
	Kind kind = Kind::Notice;
	Json json;
	std::string id, tool_id, parent, name, text, agent_type, session_id, model, cwd;
	bool delta = false, error = false, background = false;
	double cost_usd = 0.0;
	int64_t duration_ms = 0, tokens = 0;
	int code = 0;
	struct Model {
		std::string value, label, resolved;
	};
	std::vector<Model> models;     // Ready
	std::string permission_mode;   // Ready
	std::vector<Command> commands; // Commands
	std::vector<McpServerState> mcp; // McpStatus
};

// How a session starts: where, resuming what, as which agent of the team
struct StartParams {
	fs::path cwd;
	std::string resume_id, model, permission_mode;
	std::string agents_file, agent; // the team the session can delegate to, the agent it runs as
	// the engine's own agent the session runs as (a bot's native persona, team/persona.hpp): Claude Code's
	// --agent instead of `agent`; an ACP engine's profile says how (agy --agent, the ACP mode)
	std::string native_agent;
	std::vector<std::string> extra_env; // NAME=value (the editor's MCP endpoint, the session key)
	// added to the engine's own system prompt (Claude Code: --append-system-prompt; the Odin Assistant)
	std::string system_prompt;
	// MCP servers given to this session only ({"mcpServers": {...}}; Claude Code: --mcp-config)
	std::string mcp_config;
	// tools the session must not have (Claude Code: --disallowedTools; "mcp__server" = all of a server's)
	std::vector<std::string> disallowed_tools;
	// the workspace's other folders (absolute, '/' separators): the session runs in `cwd` and may read
	// and edit these too (Claude Code: --add-dir; ACP: additionalDirectories, else told in its first turn)
	std::vector<std::string> add_dirs;
};

class EngineSession {
public:
	virtual ~EngineSession() = default;
	// events arrive on the UI thread, in order, in batches
	std::function<void(std::vector<Event>)> on_events;

	virtual bool start(const StartParams& params) = 0;
	virtual bool running() const = 0;
	virtual void stop() = 0;
	virtual void send(const std::string& text, const std::vector<session::ImageAttachment>& images) = 0;
	virtual void interrupt() = 0;
	// stops one background task (a command, a subagent) by its task id; false when the engine
	// cannot (the caller asks the model instead)
	virtual bool can_stop_task() const { return false; }
	virtual void stop_task(const std::string& task_id) { (void)task_id; }
	virtual void set_model(const std::string& model) = 0;
	virtual void set_permission_mode(const std::string& mode) = 0;
	// the session's name, kept by the engine with the session (Claude Code: rename_session); false
	// when the engine keeps no names (the editor keeps it alone)
	virtual bool can_rename() const { return false; }
	virtual void rename(const std::string& title) { (void)title; }
	// a title for the session from `description` (its first prompt): the answer comes as a Title
	// event, "ai" when `persist` (kept with the session; the one it has already, if any) or
	// "generated"; false when the engine cannot make one (the editor derives its own)
	virtual bool generate_title(const std::string& description, bool persist) {
		(void)description, (void)persist;
		return false;
	}
	// the answer to an ApprovalRequest (its request id, the tool input it came with)
	virtual void answer_permission(const std::string& request_id, bool allow, bool always, const std::string& input_json,
		const std::string& suggestions_json, const std::string& deny_message) = 0;
	// the answer to an MCP elicitation (an ApprovalRequest of subtype "elicitation"): accept (with
	// the content its schema's defaults give) or decline
	virtual void answer_elicitation(const std::string& request_id, bool accept, const std::string& schema_json) {
		(void)request_id, (void)accept, (void)schema_json;
	}
	// the answers to a question ({question, answer})
	virtual void answer_questions(const std::string& request_id, const std::string& input_json,
		const std::vector<std::pair<std::string, std::string>>& answers) = 0;

	// What it can do beyond turns (see Capabilities); the answers come as events. An operation the
	// engine cannot do does nothing (the UI asked capabilities() first).
	virtual Capabilities capabilities() const { return {}; }
	virtual void mcp_refresh() {}
	virtual void mcp_authenticate(const std::string& server) { (void)server; }
	virtual void mcp_reconnect(const std::string& server) { (void)server; }
	virtual void mcp_toggle(const std::string& server, bool enabled) { (void)server, (void)enabled; }
	virtual void login() {}
	virtual void request_status() {}
};

// An engine's own history (not the editor's transcripts): where it is and how its files are read
// (session/session_index reads each format); an empty root: none the editor can read
struct NativeHistory {
	fs::path root;
	std::string format; // "codex-rollout": ~/.codex/sessions/<y>/<m>/<d>/rollout-<time>-<id>.jsonl
};

class HistoryProvider {
public:
	virtual ~HistoryProvider() = default;
	// the folder of the transcripts of the sessions run in `cwd`
	virtual fs::path sessions_dir(const fs::path& cwd) const = 0;
	// the transcript of session `id` run in `cwd`
	virtual fs::path transcript(const fs::path& cwd, const std::string& id) const = 0;
	// the root holding every project's sessions (the "any project" picker scans it)
	virtual fs::path root() const = 0;
	// the folder of a session's subagents' own transcripts
	virtual fs::path subagents_dir(const fs::path& session_transcript) const = 0;
	// the sessions the engine's own CLI keeps outside the editor (Codex's ~/.codex/sessions), read
	// only: listed with the editor's own, opened as a copy in the editor's transcript shape
	virtual NativeHistory native() const { return {}; }
};

class ConfigProvider {
public:
	virtual ~ConfigProvider() = default;
	// where the engine keeps the user's configuration
	virtual fs::path config_dir(const fs::path& home) const = 0;
	// the user's agents, skills and MCP servers (the team Maestro orchestrates)
	virtual team::EngineSetup discover(const fs::path& home, const std::vector<fs::path>& project_roots) const = 0;
	// the user's setup as text, for the workflow review (instructions, agents, hooks, scripts)
	virtual team::SetupText setup_text(const fs::path& home, const std::vector<fs::path>& project_roots) const = 0;
};

class Integration {
public:
	virtual ~Integration() = default;
	virtual bool install(std::string& log) = 0;
	virtual bool uninstall(std::string& log) = 0;
	virtual bool installed() const = 0;
	virtual bool outdated() const = 0;
	// the file the engine's hooks append events to (the "Claude" panel reads it)
	virtual fs::path events_log() const = 0;
};

class Engine {
public:
	virtual ~Engine() = default;
	virtual std::string id() const = 0;          // "claude"
	virtual std::string name() const = 0;        // "Claude Code"
	virtual bool available() const = 0;          // its CLI is installed
	virtual std::unique_ptr<EngineSession> new_session() = 0;
	virtual const HistoryProvider& history() const = 0;
	virtual const ConfigProvider& config() const = 0;
	virtual Integration& integration() = 0;
	// its profile (engine/engine_catalog.hpp): install / login hints, default model, modes
	virtual const EngineProfile* profile_of() const { return nullptr; }
	// Settings › AI changed its profile: sessions started from now on use it
	virtual void set_profile(const EngineProfile& profile) { (void)profile; }
	// the commands the editor knows for it before a session lists its own, and how the editor
	// does the ones that need the engine's terminal UI (engine/slash_commands.hpp merges them)
	virtual std::vector<Command> builtin_commands() const { return {}; }
	// the fallbacks in a terminal when a session cannot do it: the engine's sign-in, an MCP
	// server's ({} none)
	virtual std::vector<std::string> login_command() const { return {}; }
	virtual std::vector<std::string> mcp_login_command(const std::string& server) const { (void)server; return {}; }
	// the engine's own CLI resuming session `session_id` (run in `cwd`) in a terminal: the profile's
	// resume_args; {} it cannot (the terminal action is hidden for its sessions)
	virtual std::vector<std::string> resume_command(const fs::path& cwd, const std::string& session_id) const {
		(void)cwd;
		const EngineProfile* p = profile_of();
		return p ? resume_argv(*p, session_id) : std::vector<std::string>{};
	}
};

// The engines the editor knows; "claude" is registered at start. `engine(id)` falls back to
// the default one for an unknown id (a session recorded by an engine no longer there).
class Registry {
public:
	static Registry& get();
	void add(std::unique_ptr<Engine> engine);
	Engine& engine(const std::string& id = {});
	const std::vector<std::unique_ptr<Engine>>& all() const { return engines_; }
	void set_default(std::string id) { default_ = std::move(id); }
	const std::string& default_id() const { return default_; }
	// the profiles of every engine, in the registry's order (the picker's, Settings')
	std::vector<EngineProfile> profiles() const;
	// "Claude", "Codex": what the UI calls an engine in a sentence ("Codex idle", "Message Codex…")
	std::string short_name(const std::string& id = {});

private:
	std::vector<std::unique_ptr<Engine>> engines_;
	std::string default_ = "claude";
};

// The two meanings of an empty engine id, kept apart (use these, never `id.empty() ? "claude" : id`):
// - a saved RECORD's engine (sessions.tsv, a run, a board card): "" was written by Claude Code
//   sessions before engines existed, so it means "claude";
// - a CHOICE (a bot's engine, a routine's, a flow node's): "" means "the engine in use", so it
//   follows Registry::default_id() when that changes.
// What is written to a record: "" for "claude" (sessions.tsv stays readable by older editors).
inline std::string record_engine(const std::string& id) { return id.empty() ? std::string("claude") : id; }
inline std::string choice_engine(const std::string& id) { return id.empty() ? Registry::get().default_id() : id; }
inline std::string stored_engine(const std::string& id) { return id == "claude" ? std::string() : id; }

// registers the built-in engines once (Claude Code)
void register_builtin();
// registers every engine of `profiles` (engine_catalog's resolve_profiles): Claude Code, then the
// ACP ones (Codex, Gemini CLI, OpenCode, Kiro, the user's); an engine already there gets the profile
void register_engines(const std::vector<EngineProfile>& profiles);

// Where sessions hand their events over (EngineSession::on_events runs there): the UI thread
// (post_ui) unless set. A process with no window (the background service, daemon/) sets its own
// loop, once, before it starts a session. engine/engine_dispatch.cpp.
void set_event_dispatcher(std::function<void(std::function<void()>)> dispatch);
void post_events(std::function<void()> task);

} // namespace ed::engine
