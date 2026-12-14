// An engine for any agent that speaks the Agent Client Protocol (engine/acp_protocol.hpp):
// Codex (the codex-acp adapter), Gemini CLI (`gemini --acp`), OpenCode (`opencode acp`) and Kiro
// (`kiro-cli acp`) built in (engine/engine_catalog.cpp), and the ones the user adds in editor.toml:
//
//   [ai.engines.qwen]
//   name = "Qwen Code"
//   command = "qwen"
//   args = ["--acp"]
//   env = ["NAME=value"]
//   model = ""                     # the model new sessions start with
//   client_fs = false              # offer the editor's file reads / writes to the agent
//
// A session runs the command, speaks ACP on its stdin / stdout, and hands the UI the same
// stream-json lines a Claude session does (so the chat, AI CHANGES, the plan, permissions,
// stalls and notifications work unchanged). The editor's MCP server goes into every session
// (`odin-editor --mcp`, with the session's IPC endpoint). The transcript is the editor's own
// (<config>/acp-sessions/<engine>/<folder>/<id>.jsonl, Claude's line shape): the history,
// AI CHANGES and the chat when the session is opened again; resuming uses session/resume or
// session/load when the agent offers them.
#pragma once

#include "engine/engine.hpp"
#include "engine/engine_catalog.hpp"

#include <mutex>
#include <optional>

namespace ed::engine {

// an ACP engine's profile (engine/engine_catalog.hpp): its command, arguments, environment, the
// fallback when the command is not installed, how the editor's permission modes map onto its modes
using AcpProfile = EngineProfile;

class AcpEngineSession : public EngineSession {
public:
	explicit AcpEngineSession(AcpProfile profile);
	~AcpEngineSession() override;

	bool start(const StartParams& params) override;
	bool running() const override;
	void stop() override;
	void send(const std::string& text, const std::vector<session::ImageAttachment>& images) override;
	void interrupt() override;
	void set_model(const std::string& model) override;
	void set_permission_mode(const std::string& mode) override;
	void answer_permission(const std::string& request_id, bool allow, bool always, const std::string& input_json,
		const std::string& suggestions_json, const std::string& deny_message) override;
	void answer_questions(const std::string& request_id, const std::string& input_json,
		const std::vector<std::pair<std::string, std::string>>& answers) override;
	// ACP has no MCP status or context usage to ask: only the sign-in (`authenticate`) when the agent
	// offers authMethods
	Capabilities capabilities() const override;
	void login() override;

private:
	struct Inbox;
	struct Impl;
	std::unique_ptr<Impl> impl_;
};

class AcpHistory : public HistoryProvider {
public:
	explicit AcpHistory(std::string engine_id) : id_(std::move(engine_id)) {}
	fs::path sessions_dir(const fs::path& cwd) const override;
	fs::path transcript(const fs::path& cwd, const std::string& id) const override;
	fs::path root() const override;
	fs::path subagents_dir(const fs::path& session_transcript) const override;
	// Codex: its rollouts ($CODEX_HOME or ~/.codex, sessions/); the others keep theirs in a form not
	// read here (Kiro, Antigravity: databases)
	NativeHistory native() const override;

private:
	std::string id_;
};

// what the user configured for the engine: engine::setup_of(id)'s (engine_setup.hpp)
class AcpConfig : public ConfigProvider {
public:
	explicit AcpConfig(std::string engine_id) : id_(std::move(engine_id)) {}
	fs::path config_dir(const fs::path& home) const override;
	team::EngineSetup discover(const fs::path& home, const std::vector<fs::path>& project_roots) const override;
	team::SetupText setup_text(const fs::path& home, const std::vector<fs::path>& project_roots) const override;

private:
	std::string id_;
};

// Nothing is installed into an ACP agent: the editor's MCP server goes with every session.
class AcpIntegration : public Integration {
public:
	bool install(std::string&) override { return true; }
	bool uninstall(std::string&) override { return true; }
	bool installed() const override { return true; }
	bool outdated() const override { return false; }
	fs::path events_log() const override { return {}; }
};

class AcpEngine : public Engine {
public:
	explicit AcpEngine(AcpProfile profile);
	std::string id() const override { return profile_.id; }
	std::string name() const override { return profile_.name; }
	bool available() const override; // its command (or its fallback) is on the PATH (looked up once)
	std::unique_ptr<EngineSession> new_session() override;
	const EngineProfile* profile_of() const override { return &profile_; }
	void set_profile(const EngineProfile& profile) override; // Settings › AI changed it (new sessions use it)
	const HistoryProvider& history() const override { return history_; }
	const ConfigProvider& config() const override { return config_; }
	Integration& integration() override { return integration_; }
	// the editor's own commands (a new session, the model, the switcher; the sign-in in a terminal:
	// the profile's login command); the agent's come with available_commands_update
	std::vector<Command> builtin_commands() const override;
	std::vector<std::string> login_command() const override;

private:
	AcpProfile profile_;
	AcpHistory history_;
	AcpConfig config_;
	AcpIntegration integration_;
	mutable std::mutex mutex_;
	mutable std::optional<bool> available_;
};

// Kiro's profile: `kiro-cli acp` (the command and its arguments can be changed in
// [ai.engines.kiro])
AcpProfile kiro_profile();

} // namespace ed::engine
