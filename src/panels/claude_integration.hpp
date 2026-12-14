// The editor's Claude Code plugin: hooks (Stop, SubagentStop, Notification)
// that append one JSON line per call to <config>/claude-events.jsonl, which the
// sidebar's Live Bots panel shows (with the editor's own sessions, on every engine: append_event;
// the other engines' Odin integration is its MCP server only, no hooks). It is installed with Claude Code's own CLI, from a
// local marketplace the editor writes in <config>/claude-plugin/:
//   claude plugin marketplace add <config>/claude-plugin
//   claude plugin install odin@odin
// and removed the same way (uninstall, then marketplace remove when the editor
// added it). The user's settings are never edited by the editor itself.
// Before the rename to Odin the plugin was custom-editor-events@custom-editor: an
// install (the quiet update once per version included) uninstalls that one through
// the same CLI once the new one is in.
#pragma once

#include <filesystem>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

namespace ed::panels {

namespace fs = std::filesystem;

inline constexpr const char* kMarketplace = "odin";
inline constexpr const char* kPlugin = "odin";
// the names before the rename (removed by an install, never installed again)
inline constexpr const char* kLegacyMarketplace = "custom-editor";
inline constexpr const char* kLegacyPlugin = "custom-editor-events";
// raised whenever the plugin's files change, the MCP server's tool list included (unit_mcp pins
// the list): an installed older version is updated at startup (quietly, through the claude CLI)
inline constexpr const char* kPluginVersion = "2.3.0";
// the MCP server's tools as Claude Code names them through the plugin (mcp__plugin_odin_odin__*):
// what --disallowedTools takes to hide them when a session gets the running editor's own server
inline constexpr const char* kPluginToolsPrefix = "mcp__plugin_odin_odin";

// a marketplace / plugin named `name` in the output of `claude plugin marketplace list` (a line
// that starts with it, after its bullet; another name that merely contains it does not count)
bool cli_lists(const std::string& output, std::string_view name);

fs::path events_log();   // <config>/claude-events.jsonl
fs::path plugin_root();  // <config>/claude-plugin (the local marketplace)

// the plugin's files, written (again) under plugin_root(); the hook scripts carry
// the log's path. Returns false when they cannot be written.
bool write_plugin_files();
// the hook script's text for this platform (for the tests: ≤ 100 lines)
std::string hook_script();
// what Claude is told at the start of every session while an editor runs (SessionStart's
// additionalContext, ≤ 12 lines)
std::string session_context();
// the SessionStart hook's script: prints the context as hook JSON when an editor runs, else nothing
std::string session_start_script();
// the plugin's .mcp.json: the editor's own program as the MCP server (`<exe> --mcp`)
std::string mcp_json(const fs::path& exe);
// a session's --mcp-config: `<exe> --mcp` as the server `name`, with `env` (NAME=value: the
// editor's IPC endpoint, the session key) in the server's own environment
std::string mcp_json(const fs::path& exe, std::string_view name, const std::vector<std::string>& env);

struct IntegrationState {
	bool installed = false;
	bool offered = false;          // asked once, at a first start
	bool marketplace_added = false; // by the editor (removed again on uninstall)
	std::string version;            // the plugin version installed
	std::string exe;                // the program its MCP server runs
	std::string attempted;          // a version the quiet update already tried (no retry every start)
	std::string agents;             // the hash of the teammates the installed plugin publishes
};
// The editor's teammates its plugin publishes (agents/<id>.md), so the terminal's `claude` has them
// too (named odin:<id>). Given by the Team; empty: none.
void set_plugin_agents(std::function<std::vector<std::pair<std::string, std::string>>()> provider);
// The editor's own skills its plugin publishes (skills/<name>/<file>: path under skills/, text), so
// Claude Code has them as odin:<name>. Given by the hub; empty: none.
void set_plugin_skills(std::function<std::vector<std::pair<std::string, std::string>>()> provider);
// the hash of the teammates and skills: the plugin is updated when it changes
std::string plugin_agents_hash();
IntegrationState load_integration_state();
void save_integration_state(const IntegrationState& state);

// Blocking (run them on a worker): the `claude` CLI calls. `log` gets what ran and its output.
bool install_integration(std::string& log);
bool uninstall_integration(std::string& log);
// installed, but an older version or another program path: install again (an update)
bool integration_outdated(const IntegrationState& state);
// installed by this version, but its MCP server runs another copy of the program (moved, a new download)
bool integration_moved(const IntegrationState& state);
// the installed plugin's MCP server is this program at this version: its tools are this editor's.
// Otherwise (not installed, older, another copy) a session that wants the editor's tools gets them
// with its own --mcp-config (and the plugin's, older, hidden with kPluginToolsPrefix)
bool integration_serves(const IntegrationState& state, const fs::path& exe);

// ---- the plugin on a remote host (docs/remote.md, phase 2) ----
// Installed by the remote's own `claude` into the remote's ~/.claude (the local one is never
// touched), from a marketplace written in <remote home>/.odin-server/claude-plugin; its
// MCP server is the remote server's `--mcp`, its hooks log there. Same consent as the local one:
// offered once per host, then updated quietly once per plugin version. The state of each host is
// kept here: <config>/remote/claude-integration/<host>.json. Blocking (worker threads: the files
// and the CLI go through the remote routing).
fs::path remote_integration_file(const std::string& target_key);
IntegrationState load_integration_state(const fs::path& file);
void save_integration_state(const IntegrationState& state, const fs::path& file);
// `home`: the remote home as an editor path ("ssh://acme-dev/home/alice"); `server_exe`: the remote
// server's executable there
bool install_remote_integration(const std::string& target_key, const fs::path& home, const std::string& server_exe, std::string& log);
// the plugin of this version is on that host (its sessions then need no --mcp-config)
bool remote_integration_current(const std::string& target_key);

// ---- Odin's integration in the other engines (engine::Setup::install_integration) ----
// Offered once per engine and place (the engine in use, where its CLI is installed): the place is
// "" for this computer, a remote host's key. Claude Code keeps its own state above (offered).
// <config>/integration-offers.txt: one "<place>\t<engine>" line per offer made.
fs::path integration_offers_file();
// pure (unit tested)
bool integration_offered(std::string_view offers, std::string_view place, std::string_view engine);
std::string with_integration_offered(std::string offers, std::string_view place, std::string_view engine);

// one line in the log from the editor itself, for the sessions it runs on any engine (a turn
// ended: "Stop"; it waits for an answer: "Notification"; `engine`: its id, "" Claude Code): LIVE
// AGENTS works even when the plugin does not load, and shows the other windows' sessions
void append_event(const std::string& session, const std::string& cwd, const std::string& event, std::string message = {}, const std::string& engine = {});

// keeps the log small: when it is over `max_bytes`, its last half is kept
void trim_events_log(size_t max_bytes = 2 * 1024 * 1024);

} // namespace ed::panels
