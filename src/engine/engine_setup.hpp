// Each engine's own setup, behind one interface (the Engines window, the Odin Assistant's
// engine_setup_* tools): what is installed, its models, its MCP servers, its own agents and
// skills, what Odin installs into it and the permission mode its new sessions start in.
//
//   engine::setup_of(id)     the engine's Setup: Claude, Codex, Antigravity, Kiro, OpenCode, Gemini
//                            (legacy); any other (a user's ACP agent) the generic one: status, models,
//                            permissions only
//
// What a tool keeps is changed ONLY through its own CLI (`claude mcp add`, `codex mcp remove`,
// `agy mcp add`, `kiro-cli mcp add`); the editor never edits another tool's files. A tool with no
// CLI for a change (OpenCode's `mcp add` is interactive, the legacy Gemini CLI) is read from its
// files and the change is reported unsupported (the UI hides the buttons). Listing reads the
// tool's files where that is cheap and exact (no process, no health check of every server);
// Codex is listed by `codex mcp list --json`. The permission mode is the editor's own setting
// ([ai.engines.<id>] permission_mode in editor.toml), never the tool's.
//
// Blocking calls (files, CLIs) run on a worker thread: read_setup, add_mcp, remove_mcp,
// install_integration. The CLI runs through SetupContext::run (tests give a fake). No widgets.
#pragma once

#include "core/json.hpp"
#include "core/process.hpp"
#include "engine/engine_catalog.hpp"
#include "team/claude_config.hpp"
#include "team/persona.hpp"
#include "team/teammate.hpp"
#include "team/workflow.hpp"

#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace ed::engine {

namespace fs = std::filesystem;

// where a Setup looks and how it runs a CLI
struct SetupContext {
	fs::path home;                // the user's home folder
	std::vector<fs::path> roots;  // the projects open (their own MCP servers, agents, skills)
	fs::path exe;                 // the editor's program (its MCP server is `<exe> --mcp`)
	fs::path editor_skills;       // the editor's own skills (<config>/skills: published to Claude Code)
	// runs a CLI to completion (blocking: a worker thread); argv[0] is the tool's command
	std::function<ProcessResult(const std::vector<std::string>& argv, const fs::path& cwd)> run;
	fs::path project() const { return roots.empty() ? fs::path() : roots.front(); }
};
// the context of the running editor: Process::run, files::home(), files::executable_path()
SetupContext default_context(std::vector<fs::path> roots, fs::path editor_skills);

struct SetupStatus {
	bool installed = false;
	std::string state;     // "ready", "needs-login", "missing", "checking", "unknown"
	std::string path, version;
	std::string line;      // Detection's one line ("✓ /usr/local/bin/codex · 0.58.0")
	std::string install, login; // the commands to copy (the profile's)
};

struct SetupModel {
	std::string value, label;
};

struct McpEntry {
	std::string name;
	std::string transport;  // "stdio", "http", "sse"
	std::string target;     // "npx -y @x/server", "https://mcp.example.com/mcp"
	std::string scope;      // the tool's own word: "user", "local", "project", "plugin", "global", "workspace"
	fs::path source;        // the file it is declared in ("" listed by the CLI)
	fs::path project;       // a project's server: that project's folder
	bool enabled = true;
	bool removable = true;  // through the CLI (a plugin's server is not)
	bool odin = false;      // the editor's own MCP server (`<exe> --mcp`, or named "odin")
	std::string status;     // what a running session reported ("connected", "needs-auth"...), "" not known
	std::vector<std::string> env_keys; // names only, never the values
};

// an MCP server to add
struct McpSpec {
	std::string name;
	std::string transport = "stdio";       // "stdio", "http" (a URL in `command` makes it http)
	std::string command;                   // the program, or the URL
	std::vector<std::string> args;
	std::vector<std::string> env;          // KEY=value (stdio)
	std::string scope;                     // one of caps().mcp_scopes ("" the first)
};

struct SetupItem { // an agent or a skill
	std::string name, description;
	std::string scope; // "project", "global", "user", a plugin's name, "editor"
	fs::path file;     // the agent's file, the skill's folder
};

struct SetupIntegration {
	bool supported = false;   // there is something Odin installs into the tool
	bool can_change = false;  // install / remove through the tool's CLI
	std::string what;         // "Odin plugin (hooks, Odin's MCP server, bots, skills)", "Odin's MCP server"
	bool installed = false, outdated = false;
	std::string detail;       // the version, the command registered
};

struct PermissionChoice {
	std::string value, label; // the editor's mode ("" the engine's own default)
};
struct SetupPermissions {
	bool supported = false;   // Claude Code; an ACP engine whose profile maps the editor's modes
	std::string current;      // [ai.engines.<id>] permission_mode ("" the engine's default)
	std::vector<PermissionChoice> choices;
};

struct SetupCaps {
	bool mcp = false, mcp_write = false; // listed; added / removed through the CLI
	std::vector<std::string> mcp_scopes; // where an added one can go ("user", "project", "local"...)
	bool agents = false, skills = false;
	bool integration = false;
	bool permissions = false;
	bool publish = false; // Odin's bots can be published as its own agents (publish_agents)
};

// a bot to publish as one of an engine's own agents: its prompt (instructions, tone, notes; Maestro's roster)
struct PublishedBot {
	team::Teammate bot;
	std::string prompt;
};

struct OpResult {
	bool ok = false;
	std::string error;  // why not (the CLI's own words)
	std::string command; // what ran ("codex mcp add fs -- npx -y x")
};

// everything a tab of the Engines window shows; status and models are the UI thread's (Detector,
// the models cache), the rest read_setup's (a worker)
struct SetupSnapshot {
	std::string engine, name;
	SetupCaps caps;
	SetupStatus status;
	std::vector<SetupModel> models;
	std::string default_model;
	std::vector<McpEntry> mcp;
	std::string mcp_error;
	std::vector<SetupItem> agents, skills;
	SetupIntegration integration;
	SetupPermissions permissions;
	bool loaded = false; // read_setup ran
};

class Setup {
public:
	explicit Setup(EngineProfile profile) : profile_(std::move(profile)) {}
	virtual ~Setup() = default;
	const EngineProfile& profile() const { return profile_; }
	const std::string& id() const { return profile_.id; }
	// the tool's own command line ("claude", "codex", "kiro-cli"): cli(), for a presence check (`<it> --version`)
	std::string tool_command() const { return cli(); }
	virtual SetupCaps caps() const;

	// ---- cheap (UI thread) ----
	SetupStatus status(const Detection& found) const;
	// the editor's permission modes this engine takes, and the default set for it
	SetupPermissions permissions() const;
	// what the models cache knows, else the profile's own few
	std::vector<SetupModel> models() const;

	// ---- blocking (a worker thread) ----
	virtual std::vector<McpEntry> mcp_servers(const SetupContext& ctx, std::string& error) const;
	OpResult add_mcp(const SetupContext& ctx, const McpSpec& spec) const;
	// `project`: the folder of a project's server ("" the context's first project)
	OpResult remove_mcp(const SetupContext& ctx, const std::string& name, const std::string& scope, const fs::path& project = {}) const;
	virtual std::vector<SetupItem> agents(const SetupContext& ctx) const;
	virtual std::vector<SetupItem> skills(const SetupContext& ctx) const;
	// `servers`: mcp_servers' answer (Odin's MCP server among them, or not)
	virtual SetupIntegration integration(const SetupContext& ctx, const std::vector<McpEntry>& servers) const;
	virtual OpResult install_integration(const SetupContext& ctx) const;
	virtual OpResult uninstall_integration(const SetupContext& ctx) const;

	// ---- what the team reads of it: the user's agents and skills (files only, no CLI: cheap) ----
	// the folders its own agents are kept in (a project's first, then the user's); {} it has none
	virtual std::vector<team::AgentDir> agent_dirs(const SetupContext& ctx) const;
	// its own agents found there, sorted by name (a bot's native persona; agents() lists them)
	std::vector<team::NativeAgent> native_agents(const SetupContext& ctx) const;
	// where it keeps the user's configuration ("" nowhere the editor knows)
	virtual fs::path config_dir(const fs::path& home) const;
	// where a bot made in Odin for a project is kept: <root>/.claude/agents (Claude Code), <root>/.kiro/agents
	// (Kiro); else Odin's own <root>/.odin/agents (the team reads it whatever the engine)
	virtual fs::path project_bots_dir(const fs::path& root) const;
	// the user's and a project's agents folders as the UI names them ("~/.claude/agents", ".claude/agents");
	// "" none of its own
	virtual std::string user_agents_label() const;
	virtual std::string project_agents_label() const;
	// its agents as bots (Teammate::origin its id), its skills, its MCP servers' names: Maestro's roster
	virtual team::EngineSetup discover(const SetupContext& ctx) const;
	// its instructions files, agents, skills (Claude Code's hooks and scripts too) as one text: the workflow review's
	virtual team::SetupText setup_text(const SetupContext& ctx) const;
	// the files and folders whose times say its setup changed (read again at a session's start when they moved)
	virtual std::vector<fs::path> watched(const SetupContext& ctx) const;
	// the instructions files of the user's (global) and of each project, as setup_text reads them
	virtual std::vector<std::pair<std::string, fs::path>> instructions(const SetupContext& ctx) const;

	// ---- Odin's bots as its own agents (Kiro, Antigravity, OpenCode: odin-<id> in the user's agents folder) ----
	// the file bot `id` is published as ("" the engine takes none: caps().publish false)
	virtual fs::path published_agent(const SetupContext& ctx, const std::string& id) const;
	// the file's text (its format: Kiro's JSON, a Markdown agent with frontmatter)
	virtual std::string published_text(const PublishedBot& b) const;
	// writes each bot's file (the user asked) and removes the ones Odin published for bots not among them
	OpResult publish_agents(const SetupContext& ctx, const std::vector<PublishedBot>& bots) const;
	// removes every file Odin published into it
	OpResult unpublish_agents(const SetupContext& ctx) const;

	// the CLI calls (pure: unit tested); {} with `error` when the engine cannot
	virtual std::vector<std::string> mcp_add_argv(const McpSpec& spec, std::string& error) const;
	virtual std::vector<std::string> mcp_remove_argv(const std::string& name, const std::string& scope, std::string& error) const;
	// where the call runs: a project's scope in the project, else the home folder
	virtual fs::path mcp_cwd(const SetupContext& ctx, const std::string& scope) const;

protected:
	// the user's own instructions file the engine reads in every project ("" none)
	virtual fs::path global_instructions(const fs::path& home) const;
	// its MCP servers' names for the roster (the files mcp_servers reads; no CLI)
	virtual std::vector<std::string> mcp_names(const SetupContext& ctx) const;
	OpResult run(const SetupContext& ctx, const std::vector<std::string>& argv, const fs::path& cwd) const;
	// the tool's command (the profile's version program, its command, else the id): "codex", "kiro-cli"
	std::string cli() const;
	EngineProfile profile_;
};

// the setup of an engine (the registry's profile when there is one, else the built-in one);
// never null: an unknown id gets the generic setup
std::shared_ptr<const Setup> setup_of(const std::string& id);
// tests: the setup of a profile, as setup_of would make it
std::shared_ptr<const Setup> make_setup(const EngineProfile& profile);

// the models a Setup lists (the app gives the models cache: FlowCenter::models_of); UI thread
void set_models_source(std::function<std::vector<SetupModel>(const std::string& engine)> source);

// everything but status and models (a worker thread)
SetupSnapshot read_setup(const Setup& setup, const SetupContext& ctx);
Json snapshot_json(const SetupSnapshot& s);
// an engine's skills as the team takes them (its roster, the bots' checks and handoffs); nullopt when the
// engine has no skills of its own to read (a worker thread)
std::optional<team::EngineSkills> engine_skills(const Setup& setup, const SetupContext& ctx);
// the same from skills already read (the Engines window's snapshot)
team::EngineSkills engine_skills(const Setup& setup, const std::vector<SetupItem>& skills);

// ---- the parsers (pure: unit tested) ----
// `codex mcp list --json`
std::vector<McpEntry> parse_codex_mcp(std::string_view json, std::string& error);
// Antigravity's ~/.gemini/config/mcp_config.json, the Gemini CLI's settings.json: {"mcpServers": {...}}
std::vector<McpEntry> parse_mcp_servers_json(std::string_view json, const std::string& scope, const fs::path& source, std::string& error);
// OpenCode's opencode.json: {"mcp": {name: {type: local|remote, command: [...], url, enabled, environment}}}
std::vector<McpEntry> parse_opencode_mcp(std::string_view json, const std::string& scope, const fs::path& source, std::string& error);
// the MCP servers' names of Codex's config.toml ([mcp_servers.<name>] tables)
std::vector<std::string> codex_mcp_names(std::string_view toml);
// a SKILL.md folder per skill under `dir`
std::vector<SetupItem> skills_in(const fs::path& dir, const std::string& scope);
// a server that is the editor's own MCP server
bool is_odin_server(const McpEntry& e);
// editor.toml with [ai.engines.<id>] permission_mode set ("": the engine's own default)
std::string with_permission_mode(std::string toml_text, const std::string& engine, const std::string& mode);

} // namespace ed::engine
