// One AI session as the UI sees it: its conversation, its state, its model and permission
// mode. The engine behind it (engine::EngineSession: Claude Code today) runs the process and
// hands it neutral events (engine/engine.hpp).
#pragma once

#include "session/agent_protocol.hpp"
#include "session/usage_limit.hpp"
#include "session/usage_log.hpp"
#include "core/process.hpp"
#include "engine/engine.hpp"

#include <algorithm>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace ed {
class Timer;
}

namespace ed::session {

struct ModelChoice {
	std::string value, label, resolved; // "opus", "Opus 5.5", "claude-opus-5-5"
};

class AgentSession {
public:
	enum class State { Idle, Starting, Working, Waiting, Exited };

	// `engine`: the engine id ("" the default one)
	AgentSession(std::string key, fs::path cwd, std::string engine = {});
	~AgentSession();
	AgentSession(const AgentSession&) = delete;
	AgentSession& operator=(const AgentSession&) = delete;

	const std::string& key() const { return key_; }
	const fs::path& cwd() const { return cwd_; }
	Conversation& conversation() { return conversation_; }
	const Conversation& conversation() const { return conversation_; }
	State state() const { return state_; }
	bool running() const { return backend_ && backend_->running(); }
	const std::string& engine_id() const { return engine_id_; }
	// Claude Code's session id (from init), or the one given to resume
	std::string session_id() const;
	void set_resume_id(std::string id) { resume_id_ = std::move(id); }
	// NAME=value entries added to Claude's environment (the editor's MCP endpoint, this session's key)
	void set_extra_env(std::vector<std::string> env) { extra_env_ = std::move(env); }
	// added to the engine's system prompt (an engine without one: before the first message)
	void set_system_prompt(std::string prompt) { system_prompt_ = std::move(prompt); }
	// MCP servers of this session only ({"mcpServers": {...}})
	void set_mcp_config(std::string config) { mcp_config_ = std::move(config); }
	// tools this session must not have ("mcp__server": all of a server's)
	void set_disallowed_tools(std::vector<std::string> tools) { disallowed_tools_ = std::move(tools); }
	// the workspace's other folders it may work in too (engine::StartParams::add_dirs)
	void set_add_dirs(std::vector<std::string> dirs) { add_dirs_ = std::move(dirs); }
	const std::vector<std::string>& add_dirs() const { return add_dirs_; }

	const std::string& model() const { return model_; }
	const std::string& permission_mode() const { return mode_; }
	const std::vector<ModelChoice>& models() const { return models_; }
	void set_model(std::string model);
	void set_permission_mode(std::string mode);
	// the team it can delegate to (a --agents file) and the teammate it runs as ("": plain Claude)
	void set_team(std::string agents_file, std::string agent) {
		agents_file_ = std::move(agents_file);
		agent_ = std::move(agent);
	}
	const std::string& agent() const { return agent_; }
	// its bot's persona on this engine (team/persona.hpp): one of the engine's own agents it runs as, or
	// the bot's definition carried before its first prompt (a new session only); label: "persona: agy/revisor"
	// skills_chars: how much of `carried` is the bot's skills (the usage log counts them apart)
	void set_persona(std::string native_agent, std::string carried, std::string label, size_t skills_chars = 0) {
		native_agent_ = std::move(native_agent);
		carried_ = std::move(carried);
		persona_label_ = std::move(label);
		carried_skills_ = std::min(skills_chars, carried_.size());
	}
	const std::string& persona_label() const { return persona_label_; }

	// Another engine takes this session over (the engine switch): the old process stops, the
	// conversation stays as it is, and the next message starts `engine` fresh with `handoff` (the whole
	// conversation so far, as text) before it, never shown. The model and mode were the old engine's:
	// cleared. The persona is set again by the caller (set_persona), it depends on the engine.
	void switch_engine(const std::string& engine, std::string handoff);
	// The same engine starts over with a fresh context (the context meter's "Continue fresh", for an
	// engine that cannot compact): a new session of it, `handoff` before the next message. The
	// model, mode and persona stay.
	void restart_fresh(std::string handoff);

	// ---- the context window and the usage log (session/usage_log) ----
	// how full the context is: the engine's numbers; size_estimated when the size is the
	// engine/context_window table's (the engine did not say it)
	struct ContextView {
		int64_t used = 0, size = 0;
		bool size_estimated = false;
		int compactions = 0;
	};
	ContextView context() const;
	// what Odin added to the prompts of the turn at work / the last one (characters)
	const Injected& injected() const { return turn_injected_; }
	// the usage log's title and origin of a session (the app sets it: Sessions knows them)
	using UsageDescriber = std::function<void(const AgentSession& session, std::string& title, std::string& origin)>;
	static void set_usage_describer(UsageDescriber describer);
	// starts the process (resuming the session when it has an id); true when it runs
	bool start();
	// starts the process when needed (resuming the session), then sends the turn
	bool send(const std::string& text);
	// with images (dropped or pasted in the composer): sent as image blocks
	bool send(const std::string& text, const std::vector<ImageAttachment>& images);
	void interrupt();
	// one background task (its Claude Code task id): the stop_task control request
	bool can_stop_task() const;
	void stop_task(const std::string& task_id);
	void stop();
	// its name, kept by the engine too (Claude Code: rename_session) when it runs and keeps names
	bool rename(const std::string& title);
	// a title asked of the engine (the answer: on_title); false when it cannot (not running, no such thing)
	bool generate_title(const std::string& description, bool persist);
	// approvals waiting for the user: the main agent's, a subagent's, a background agent's
	size_t pending_approvals() const { return conversation_.pending_approvals(); }
	// the answer to an approval block (can_use_tool, elicitation)
	void answer(size_t block, Block::Answer answer);
	// the answers to Claude's AskUserQuestion block ({question, answer}); skipping it is
	// answer(block, Denied), which tells Claude the user skipped the question
	void answer_questions(size_t block, const std::vector<std::pair<std::string, std::string>>& answers);
	// the wall-clock time (core/power::wall_now) of the last word from the process, or of the last
	// message sent: how long a working session has been silent (stall detection)
	double last_event() const { return last_event_; }
	// the stderr of the process (its last few KB), for errors
	const std::string& errors() const { return errors_; }
	// the user stopped it (interrupt / stop) since the last message sent: never resumed by itself
	bool stopped_by_user() const { return stopped_by_user_; }
	// what was in progress, for a resume: the background tasks still running (their words), the
	// user's last message
	std::vector<std::string> running_tasks() const;
	std::string last_request() const;

	// The editor's approval rules (session/approvals): asked when a prompt arrives, before it is
	// shown; an answer answers it at once (`why` written on its card). Set once by the app.
	struct AutoAnswer {
		Block::Answer answer = Block::Answer::Allowed;
		std::string why; // "rule Bash(go test:*)"
	};
	using Approver = std::function<std::optional<AutoAnswer>(const AgentSession& session, const Block& block)>;
	static void set_approver(Approver approver);
	// every session's models when its engine lists them (the model pickers' cache: flow/flow_center)
	using ModelsObserver = std::function<void(const std::string& engine, const std::vector<ModelChoice>& models)>;
	static void set_models_observer(ModelsObserver observer);
	// Another session's prompt shown here (Block::forward_key: a delegated teammate's, in its
	// caller's chat): its answer goes to that session (flow/flow_center finds it and answers there)
	struct Forwarder {
		std::function<void(const std::string& key, const std::string& request_id, Block::Answer answer)> answer;
		std::function<void(const std::string& key, const std::string& request_id, const std::vector<std::pair<std::string, std::string>>& answers)> questions;
	};
	static void set_forwarder(Forwarder forwarder);

	// UI thread: blocks changed (repaint), the state changed, a turn ended,
	// a tool wrote files, an approval is waiting
	std::function<void()> on_changed;
	std::function<void()> on_state;
	std::function<void()> on_turn_finished;
	std::function<void()> on_files_touched;
	std::function<void()> on_approval;
	// a turn ended because a usage / rate limit was hit (session/usage_limit), after on_turn_finished
	std::function<void(const UsageLimit& limit)> on_usage_limit;
	// the engine named the session: `source` "custom" (a user's name), "ai" (its own, kept), "generated"
	std::function<void(const std::string& title, const std::string& source)> on_title;

	// ---- what the engine offers beyond turns (engine/engine.hpp: Command, Capabilities) ----
	// its slash commands: the engine's own list once it gave one, else what the editor knows of it
	const std::vector<engine::Command>& commands() const;
	// what it can do now ({} while its process does not run: start() first)
	engine::Capabilities capabilities() const;
	// the MCP servers as it reported them last (mcp_status, the init line)
	const std::vector<engine::McpServerState>& mcp_servers() const { return mcp_; }
	bool mcp_reported() const { return mcp_reported_; }
	// these start the process when it does not run (the handshake goes first); the answers come
	// through the callbacks below
	void mcp_refresh();
	void mcp_authenticate(const std::string& server);
	void mcp_reconnect(const std::string& server);
	void mcp_toggle(const std::string& server, bool enabled);
	void login();
	void request_status();
	// the status answers merged: {model, context: {...}, cost_text}
	const Json& status() const { return status_; }
	// a sign-in finishing elsewhere (the browser, a terminal): the server's status asked again
	// every few seconds for some minutes, until it is connected; `reconnect`: reconnected each time
	// too (a token another process stored is read on a reconnect)
	void watch_auth(const std::string& server, bool reconnect);
	// UI thread: the servers' status changed; a sign-in URL to open (server "" the engine's own
	// login); an operation's answer (Event::OpResult); the status arrived; the commands changed
	std::function<void()> on_mcp;
	std::function<void(const std::string& server, const std::string& url)> on_auth_url;
	std::function<void(const engine::Event& result)> on_op_result;
	std::function<void()> on_status;
	std::function<void()> on_commands;

private:
	static ModelsObserver& models_observer();
	void on_events(std::vector<engine::Event> events);
	void handle(const engine::Event& event);
	void set_state(State state);
	engine::StartParams params() const;
	bool takes_system_prompt() const; // the engine reads StartParams::system_prompt itself

	std::string key_, engine_id_;
	std::vector<std::string> extra_env_;
	fs::path cwd_;
	std::string resume_id_, model_, mode_, agents_file_, agent_;
	std::string native_agent_, carried_, persona_label_;
	bool carried_sent_ = false;
	size_t carried_skills_ = 0;
	bool system_counted_ = false;  // Claude Code's system prompt counted once per process
	Injected turn_injected_;        // this turn's (reset by the first send after a turn ended)
	bool injected_open_ = false;    // turn_injected_ belongs to a turn still at work
	int compactions_logged_ = 0;
	void log_turn();
	void log_compactions();
	UsageMeta usage_meta() const;
	std::string handoff_; // switch_engine: before the next first message
	std::string system_prompt_, mcp_config_;
	bool starts_fresh_ = false; // the process began a new session: its first send is a fresh one
	std::vector<std::string> disallowed_tools_;
	std::vector<std::string> add_dirs_;
	bool prompt_sent_ = false; // an engine without a system prompt got it with the first message
	std::vector<ModelChoice> models_;
	std::unique_ptr<engine::EngineSession> backend_;
	std::shared_ptr<bool> alive_ = std::make_shared<bool>(true);
	Conversation conversation_;
	State state_ = State::Idle;
	std::string errors_;
	double last_event_ = 0.0;
	bool in_turn_ = false; // a message was sent and its result has not come
	bool stopped_by_user_ = false;
	std::vector<engine::Command> commands_;
	std::vector<engine::McpServerState> mcp_;
	bool mcp_reported_ = false;
	Json status_ = Json::object();
	struct AuthWatch {
		std::string server;
		bool reconnect = false;
		double until = 0.0;
	};
	std::vector<AuthWatch> auth_watches_;
	std::unique_ptr<Timer> auth_timer_;
	void poll_auth();
	engine::EngineSession* ensure_backend(); // started when needed
	LimitWatch limits_;
	std::optional<UsageLimit> limit_hit_; // seen in this batch of events
};

} // namespace ed::session
