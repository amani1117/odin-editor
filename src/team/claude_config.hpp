// What the user's Claude Code already has, read without changing anything: their agents
// (~/.claude/agents, each project's .claude/agents, the agents of the plugins they installed
// and enabled), their skills and their MCP servers. The editor shows those agents as
// teammates and writes Maestro's roster from all of it, so the user's own setup is what
// Maestro orchestrates. Pure code: files in, values out (unit tested).
#pragma once

#include "team/teammate.hpp"

#include <filesystem>
#include <string>
#include <vector>

namespace ed::team {

namespace fs = std::filesystem;

// What an engine's own configuration gives the team (engine::Setup::discover: any engine's; `discover`
// below: Claude Code's): its agents as bots, its skills, its MCP servers' names.
struct EngineSetup {
	std::vector<Teammate> agents; // Scope::User, Scope::Project, Scope::Plugin (ids "<plugin>:<name>")
	std::vector<Skill> skills;
	std::vector<std::string> mcp_servers; // names only ("railway", "sentry (plugin)")
};
using ClaudeSetup = EngineSetup; // its name before every engine had one

// $CLAUDE_CONFIG_DIR, else ~/.claude
fs::path claude_dir(const fs::path& home);
// ~/.claude.json (or $CLAUDE_CONFIG_DIR/.claude.json)
fs::path claude_json(const fs::path& home);

// `own_plugin`: the editor's plugin, "<plugin>@<marketplace>" (its agents are the editor's teammates
// already; so are those of its plugin of before the rename, custom-editor-events)
EngineSetup discover(const fs::path& claude_dir, const fs::path& claude_json, const std::vector<fs::path>& project_roots,
	std::string_view own_plugin = "odin@odin");

// A face for an agent the editor did not make: its mascot and color picked from its name,
// distinct from the faces already taken when there is a free one.
struct Look {
	std::string mascot, color;
};
Look assign_look(std::string_view id, const std::vector<Look>& taken);

// Whom Maestro's roster is written for: the engine its session runs on (how it delegates, the skills
// that are its own, where a bot with no engine runs) and the engine whose configuration the team reads
// (Team::config_engine_id / config_engine_name / config_folder: where the user's and the project's agents are).
// Team fills it from the engine in use and the session's engine profile (the defaults: Claude Code's, for tests).
struct RosterFor {
	std::string session_engine = "claude";
	std::string session_name = "Claude Code";
	std::string config_engine = "claude";
	std::string config_name = "Claude Code";
	std::string config_folder = ".claude"; // ~/<folder>/agents, <project>/<folder>/agents
	// where the user's and the project's agents are, as the titles name them ("~/.gemini/config/agents",
	// ".agents/agents"); "" from config_folder
	std::string user_agents, project_agents;
	// the session's engine hands work to its own agents with a tool of its own (EngineProfile::native_subagents);
	// Claude Code always does (the Agent tool)
	bool native_subagents = false;
	// the instructions files the session's engine reads itself ("CLAUDE.md", "AGENTS.md"): already in effect
	std::string instructions = "CLAUDE.md";
};

// Maestro's roster, appended to its prompt: every enabled agent but Maestro with what it is
// for (and the skills it declares, flagged when its engine lacks one), grouped by where it comes from;
// the skills by engine (`skills`: the config engine's; `engines`: the other engines' as Team keeps them, the
// session's own first, then each engine an enabled bot runs on); the MCP servers. `prefix` names the editor's
// own agents ("" in the editor's sessions; "odin:" in its plugin). A bot with no engine runs on the session's.
// On Claude Code it delegates with the Agent tool; on an engine with subagents of its own (on.native_subagents) to the
// engine's own agents with its subagent tool, to the others with the editor's `delegate` tool; elsewhere with `delegate`.
// Bounded: long descriptions are cut, very long lists end with "and N more".
std::string maestro_section(const std::vector<Teammate>& roster, const std::vector<Skill>& skills,
	const std::vector<std::string>& mcp_servers, std::string_view prefix = {}, const std::vector<EngineSkills>& engines = {},
	const RosterFor& on = {});
// how Maestro delegates across engines (the `delegate` / `run_flow` tools of the editor), with the
// teammates that run on another engine than the session's; part of maestro_section
std::string delegation_section(const std::vector<Teammate>& roster, std::string_view prefix = {}, const RosterFor& on = {});

} // namespace ed::team
