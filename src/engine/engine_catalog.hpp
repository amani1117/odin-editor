// The engines the editor knows, as data (no process, no widgets: unit tested in
// tests/unit_engines.cpp). A profile says how an engine runs (its command, arguments,
// environment, a fallback command when that one is not installed), how it is installed and
// logged into, its default model and how the editor's permission modes map onto its own.
//
//   built in     Claude Code (its own protocol), Codex (through the ACP adapter), Antigravity
//                (Google's `agy acp`), OpenCode, Kiro and the legacy Gemini CLI (the Agent Client Protocol)
//   configured   [ai.engines.<id>] in editor.toml: changes a built-in one (command, args, env,
//                model, client_fs) or adds an ACP agent of the user's
//
// What is found on the machine (installed, its version, logged in) is `Detection`: worked out
// by `detect` from lookups the caller gives (engine_detect runs them once, in the background).
#pragma once

#include <filesystem>
#include <functional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace ed::engine {

namespace fs = std::filesystem;

enum class EngineKind { Claude, Acp };

struct EngineProfile {
	std::string id;         // "codex"
	std::string name;       // "Codex": the menus, the header's pill
	std::string short_name; // "Codex": "<short> idle", "Message <short>…" ("" the name)
	EngineKind kind = EngineKind::Acp;
	std::string command;    // "codex-acp"
	std::vector<std::string> args = { "acp" };
	std::vector<std::string> env; // NAME=value
	// the command line when `command` is not on the PATH (Codex: the adapter through npx); its
	// first word must be on the PATH
	std::vector<std::string> fallback;
	// the program whose `--version` is shown ("" `command`); Codex: the codex CLI
	std::string version_program;
	bool client_fs = false; // offer the editor's file reads / writes to the agent (ACP)
	bool kiro = false;      // Kiro's agents, MCP servers, steering and specs are read for it
	std::string model;                // the model new sessions start with ("" the engine's default)
	std::vector<std::string> models;  // offered when the agent lists none
	// the editor's permission modes (manual, acceptEdits, plan, auto, bypassPermissions) -> the
	// agent's own mode ids, "a|b" the first the agent offers; empty: the agent's modes are not touched
	std::vector<std::pair<std::string, std::string>> modes;
	// the editor's permission mode new sessions on it start in ([ai.engines.<id>] permission_mode;
	// "" the engine's own default): the Engines window sets it
	std::string permission_mode;
	std::string install;    // how to install it: a command to copy
	std::string login;      // how to log in ("codex login"); "" nothing to do
	// logged in when one of these files (under the home folder) or variables exists; both empty: not checked
	std::vector<std::string> credential_files;
	std::vector<std::string> credential_env;
	std::string docs;       // where its integration is described
	// an engine kept for those who still have it ("legacy — use Antigravity"): listed only when installed
	// (or configured), its note shown next to it; "" a current one
	std::string legacy;
	// run after a throwaway session (the model pickers' probe) to delete the conversation the agent kept
	// for it ("{session}" its id); {} nothing to delete
	std::vector<std::string> forget_session;
	// the engine's own CLI resuming one of its sessions in a terminal ("{id}" the session's id: Codex's
	// {"codex", "resume", "{id}"}); {} it cannot (the editor hides "Continue in Terminal" for it)
	std::vector<std::string> resume_args;
	// how a session runs as one of the engine's own agents (a bot's native persona, team/persona.hpp):
	// arguments added to its command line ("{agent}" its name: Antigravity's {"--agent", "{agent}"}), or
	// the agent as the session's ACP mode (OpenCode's and Kiro's agents are their modes)
	std::vector<std::string> agent_args;
	bool agent_as_mode = false;
	// the instructions files the engine reads itself in a project (and up to the repository's top):
	// Claude Code CLAUDE.md, Codex AGENTS.md, Antigravity GEMINI.md and AGENTS.md; Kiro its
	// .kiro/steering/*.md ("dir/*" a folder's Markdown files). The flows carry the others' rules to it
	std::vector<std::string> instructions_files;
	// it hands work to its own agents with a tool of its own (Claude Code's Agent tool, OpenCode's,
	// Antigravity's and Kiro's subagents): Maestro on it delegates to them natively
	bool native_subagents = false;
	// it tells the model its installed skills itself: a bot is told only the ones it relies on
	bool lists_skills = false;
	// the Node.js it needs at least ("22.15"; "" none or not a Node program): engine/node_runtime
	// finds one that new when the PATH's is older
	std::string min_node;
	// models that work whether or not a session listed them, with their names ({"opus", "Opus 5.5"}):
	// Claude Code's aliases
	std::vector<std::pair<std::string, std::string>> model_aliases;
	bool builtin = false;   // one of the editor's own profiles
	bool configured = false; // [ai.engines.<id>] changes / adds it
};

// [ai.engines.<id>] as read from editor.toml (core/config)
struct EngineOverride {
	std::string id, name, command, model, permission_mode;
	std::vector<std::string> args, env;
	bool has_args = false, has_env = false, has_client_fs = false, client_fs = false;
};

// Claude Code, Codex, Antigravity, OpenCode, Kiro, Gemini CLI (legacy)
std::vector<EngineProfile> builtin_profiles();
// the built-in profiles with the configured changes, then the user's own agents (an override
// without a command and of no built-in id is left out: nothing to run)
std::vector<EngineProfile> resolve_profiles(const std::vector<EngineOverride>& configured);
const EngineProfile* find_profile(const std::vector<EngineProfile>& profiles, std::string_view id);
inline std::string short_name(const EngineProfile& p) { return p.short_name.empty() ? p.name : p.short_name; }
// a session of it can run as one of its own agents (a bot's native persona): Claude Code (--agent),
// an engine with agent arguments (Antigravity) or whose agents are its modes (OpenCode, Kiro)
inline bool runs_native_agents(const EngineProfile& p) { return p.kind == EngineKind::Claude || !p.agent_args.empty() || p.agent_as_mode; }

// the agent's mode for one of the editor's permission modes: the first candidate `offered`
// has ("" none maps, or the agent offers none of them)
std::string agent_mode(const EngineProfile& p, std::string_view editor_mode, const std::vector<std::string>& offered);
// the editor's permission mode for one of the agent's modes ("" none maps)
std::string editor_mode(const EngineProfile& p, std::string_view agent_mode);

// the command line a session runs: command + args, else the fallback, else {} (nothing found).
// `which`: a program's full path on the PATH ("" not found)
std::vector<std::string> launch_argv(const EngineProfile& p, const std::function<std::string(const std::string&)>& which);

// a session as the engine's own agent `agent`: its arguments added to `argv` (after the command's
// own), or `mode` set to it; false: the engine cannot run one of its agents
bool apply_native_agent(const EngineProfile& p, const std::string& agent, std::vector<std::string>& argv, std::string& mode);

// an engine's own command line (`argv`: its default program first, then its arguments) as the profile
// says it: argv[0] its command (when set), its args right after (Claude Code's [ai.engines.claude])
void apply_profile_command(const EngineProfile& p, std::vector<std::string>& argv);

// the command line resuming session `session_id` in a terminal: resume_args with "{id}" replaced;
// {} the engine cannot, or no id
std::vector<std::string> resume_argv(const EngineProfile& p, const std::string& session_id);

// ---- what is found on this machine ----
struct Detection {
	enum class State { Unknown, Checking, Ready, Missing, NeedsLogin };
	State state = State::Unknown;
	std::string path;      // the program found (the fallback's first word through it)
	std::string version;   // "0.58.0" ("" not said)
	bool via_fallback = false; // runs through the fallback (npx downloads the adapter at first use)
};

struct DetectEnv {
	std::function<std::string(const std::string&)> which;                     // "" not found
	std::function<std::string(const std::vector<std::string>&)> version_text; // `<program> --version`'s output
	std::function<bool(const std::string&)> has_env;                          // a variable is set (not empty)
	fs::path home;
};

// "codex-cli 0.58.0" -> "0.58.0"; the first word that looks like a version, else the first line
std::string parse_version(std::string_view output);
Detection detect(const EngineProfile& p, const DetectEnv& env);
// one line for Settings and the new-session sheet: "✓ /usr/local/bin/codex · 0.58.0",
// "Not installed (codex-acp is not on the PATH)", "… · needs login", "Checking…" (the command to
// install / log in is the profile's install / login)
std::string status_line(const EngineProfile& p, const Detection& d);

} // namespace ed::engine
