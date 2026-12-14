// Claude Code as the editor's engine: `claude -p` speaking stream-json (see
// session/agent_protocol.hpp), its transcripts in ~/.claude/projects, the user's agents /
// skills / MCP servers, and the editor's plugin installed through `claude plugin`.
#pragma once

#include "engine/engine.hpp"

#include <atomic>

namespace ed::engine {

// One headless Claude Code process. The reader thread only splits stdout into lines; the
// UI thread receives them in one batch per frame (a fast stream of deltas costs one layout).
// Lines pass as Event::Line (the conversation model reads stream-json); the handshake's
// answer becomes Event::Ready, a can_use_tool request Event::ApprovalRequest.
class ClaudeEngineSession : public EngineSession {
public:
	// `profile`: its command, arguments and environment ([ai.engines.claude]; ODIN_CLAUDE_CMD wins)
	explicit ClaudeEngineSession(EngineProfile profile = {});
	~ClaudeEngineSession() override;

	bool start(const StartParams& params) override;
	bool running() const override;
	void stop() override;
	void send(const std::string& text, const std::vector<session::ImageAttachment>& images) override;
	void interrupt() override;
	bool can_stop_task() const override { return true; }
	void stop_task(const std::string& task_id) override;
	void set_model(const std::string& model) override;
	void set_permission_mode(const std::string& mode) override;
	bool can_rename() const override { return true; }
	void rename(const std::string& title) override;
	bool generate_title(const std::string& description, bool persist) override;
	void answer_permission(const std::string& request_id, bool allow, bool always, const std::string& input_json,
		const std::string& suggestions_json, const std::string& deny_message) override;
	void answer_elicitation(const std::string& request_id, bool accept, const std::string& schema_json) override;
	void answer_questions(const std::string& request_id, const std::string& input_json,
		const std::vector<std::pair<std::string, std::string>>& answers) override;
	// control requests of `claude -p` (see engine/slash_commands.hpp and docs/engines.md):
	// mcp_status, mcp_authenticate, mcp_reconnect, mcp_toggle, claude_authenticate +
	// claude_oauth_wait_for_completion, get_context_usage + get_session_cost
	Capabilities capabilities() const override;
	void mcp_refresh() override;
	void mcp_authenticate(const std::string& server) override;
	void mcp_reconnect(const std::string& server) override;
	void mcp_toggle(const std::string& server, bool enabled) override;
	void login() override;
	void request_status() override;

private:
	struct Inbox;
	struct Impl;
	std::unique_ptr<Impl> impl_;
};

class ClaudeHistory : public HistoryProvider {
public:
	fs::path sessions_dir(const fs::path& cwd) const override;
	fs::path transcript(const fs::path& cwd, const std::string& id) const override;
	fs::path root() const override;
	fs::path subagents_dir(const fs::path& session_transcript) const override;
};

class ClaudeConfig : public ConfigProvider {
public:
	fs::path config_dir(const fs::path& home) const override;
	team::ClaudeSetup discover(const fs::path& home, const std::vector<fs::path>& project_roots) const override;
	team::SetupText setup_text(const fs::path& home, const std::vector<fs::path>& project_roots) const override;
};

class ClaudeIntegration : public Integration {
public:
	bool install(std::string& log) override;
	bool uninstall(std::string& log) override;
	bool installed() const override;
	bool outdated() const override;
	fs::path events_log() const override;
};

class ClaudeEngine : public Engine {
public:
	std::string id() const override { return "claude"; }
	std::string name() const override { return profile_.name; }
	bool available() const override; // `claude` is on the PATH (looked up once)
	std::unique_ptr<EngineSession> new_session() override;
	const EngineProfile* profile_of() const override { return &profile_; }
	void set_profile(const EngineProfile& profile) override {
		profile_ = profile;
		available_ = -1; // its command may have changed: looked up again
	}
	const HistoryProvider& history() const override { return history_; }
	const ConfigProvider& config() const override { return config_; }
	Integration& integration() override { return integration_; }
	std::vector<Command> builtin_commands() const override;
	std::vector<std::string> login_command() const override { return { "claude", "auth", "login" }; }
	std::vector<std::string> mcp_login_command(const std::string& server) const override { return { "claude", "mcp", "login", server }; }

private:
	EngineProfile profile_ = builtin_profiles().front();
	mutable std::atomic<int> available_{ -1 }; // -1 not looked up yet
	ClaudeHistory history_;
	ClaudeConfig config_;
	ClaudeIntegration integration_;
};

} // namespace ed::engine
