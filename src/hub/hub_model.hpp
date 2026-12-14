// The pure side of the "Claude hub" (src/hub/hub.cpp): what the user's Claude Code has
// (MCP servers with where each comes from, skills with their files), what the live sessions
// say about those servers, a skill drafted from a turn, team packs (teammates and skills in
// one file to share) and the built-in templates, and the deliverable previews (CSV / TSV
// tables, HTML as Markdown). Files in, values out: no Raven, no window (unit tested).
//
// Nothing here writes into ~/.claude: the user's Claude Code configuration is only read.
#pragma once

#include "core/json.hpp"
#include "engine/engine.hpp"
#include "team/teammate.hpp"

#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace ed::hub {

namespace fs = std::filesystem;

// ---------------------------------------------------------------- MCP servers

struct McpServer {
	std::string name;      // as Claude Code names it ("sentry", "plugin:sentry:sentry" for a plugin's)
	std::string scope;     // "user", "local" (~/.claude.json, one project), "project" (.mcp.json), "plugin"
	std::string transport; // "stdio", "http", "sse"
	std::string target;    // "npx -y @x/server", "https://mcp.example.com/mcp"
	std::string plugin;    // the plugin it comes with (scope "plugin")
	fs::path source;       // the file it is declared in
	fs::path project;      // scope local / project: the project's folder
	bool disabled = false;       // turned off (disabledMcpjsonServers, a disabled plugin)
	bool needs_approval = false; // a project's .mcp.json server not approved yet
	std::vector<std::string> env_keys; // the names of its environment variables (never their values)
};

// every MCP server of the user's Claude Code: ~/.claude.json (user, and local per project of
// `project_roots`), each project's .mcp.json, the enabled plugins' .mcp.json (the editor's
// own too). Sorted: user, local, project, plugin; then by name.
std::vector<McpServer> mcp_servers(const fs::path& claude_dir, const fs::path& claude_json, const std::vector<fs::path>& project_roots);

// What a running session's init line says: each server's status ("connected", "failed",
// "needs-auth", "pending") and how many tools it gave (tools named "mcp__<server>__<tool>").
struct McpLive {
	std::string status;
	int tools = 0;
	int64_t when = 0; // Unix seconds of the line
	std::string error, transport, scope; // from mcp_status (a session's engine asked)
	std::vector<std::string> tool_names;
};
// a "system" / "init" line of stream-json -> name -> what it says (empty when the line has no mcp_servers)
std::map<std::string, McpLive> mcp_live_of(const Json& init_line, int64_t now);
// the server's name as tool names write it ("plugin:sentry:sentry" -> "plugin_sentry_sentry")
std::string mcp_tool_prefix(std::string_view server);

// The process-wide record of what the sessions said of their MCP servers, per engine (one per
// server: the newest wins). The conversations note what they see (session/agent_protocol, a
// session's McpStatus), the MCP Servers view reads it.
// a Claude Code init line (stream-json): noted as engine "claude"'s
void note_mcp_init(const Json& init_line);
// what a session of `engine` reported (engine::McpServerState: mcp_status, the init line); "" is "claude"
void note_mcp_states(const std::string& engine, const std::vector<engine::McpServerState>& states);
// the same without the engine: the engine in use (set_mcp_default_engine; "claude" when none is set)
void note_mcp_states(const std::vector<engine::McpServerState>& states);
void set_mcp_default_engine(std::function<std::string()> source);
// what `engine`'s sessions said ("" is "claude")
std::map<std::string, McpLive> mcp_live(const std::string& engine = "claude");
// tests: forget what was noted
void clear_mcp_live();

// the teammates that name a server's tools in their `tools` (an agent with no list has them all)
std::vector<std::string> teammates_using(const McpServer& server, const std::vector<team::Teammate>& team);

// the `claude mcp` commands the user runs for a server (the editor never changes their setup)
std::string mcp_remove_command(const McpServer& server);
std::string mcp_get_command(const McpServer& server);

// ---------------------------------------------------------------- skills

struct SkillFile {
	std::string name, description;
	std::string source; // "user", "project", "editor" (the editor's personal ones), a plugin's name
	fs::path dir;       // the skill's folder (its SKILL.md inside)
};
// every skill: ~/.claude/skills, each project's .claude/skills, the enabled plugins' skills,
// the editor's own (`editor_dir`, published through its plugin)
std::vector<SkillFile> all_skills(const fs::path& claude_dir, const std::vector<fs::path>& project_roots, const fs::path& editor_dir);

// "Deploy the API!" -> "deploy-the-api" (a skill folder: lower case, digits, dashes, at most 48)
std::string skill_slug(std::string_view name);

// What a turn did, distilled: the user's ask, the steps (tool + what it acted on), the files it
// wrote, the commands it ran, its last answer.
struct TurnDigest {
	std::string prompt;
	std::vector<std::pair<std::string, std::string>> steps; // tool, argument
	std::vector<std::string> files, commands;
	std::string answer;
};
// a SKILL.md drafted without a model: frontmatter (name, description), when to use it, the steps
// as they ran, the commands, the files it touched (as patterns: extensions and folders)
std::string skill_template(const TurnDigest& turn, std::string_view name = {});
// the request for a cheap model: "write a SKILL.md for this" (its answer goes through skill_from_reply)
std::string skill_prompt(const TurnDigest& turn);
// a model's answer -> the SKILL.md it holds (a ```markdown fence or the text from the frontmatter on);
// empty when there is none
std::string skill_from_reply(std::string_view reply);
// the frontmatter's name / description of a SKILL.md text
std::pair<std::string, std::string> skill_header(std::string_view skill_md);
// what is wrong with a SKILL.md before it is saved ("" when it is fine)
std::string skill_problem(std::string_view skill_md);

// ---------------------------------------------------------------- team packs

// A pack: teammates (agent files, with their look) and skills, in one JSON file (.cedpack) to
// share. Text only: nothing in it is ever run when it is imported.
struct PackAgent {
	std::string id;   // "revi"
	std::string text; // the agent's Markdown (frontmatter with the editor's keys: mascot, color...)
};
struct PackSkill {
	std::string name;
	std::vector<std::pair<std::string, std::string>> files; // path in the skill's folder, text ("SKILL.md" first)
};
struct Pack {
	std::string name, description, author;
	std::vector<PackAgent> agents;
	std::vector<PackSkill> skills;
};
constexpr std::string_view kPackFormat = "custom-editor-pack";
std::string pack_to_json(const Pack& pack);
// a pack file's text -> the pack; `error` says why not. Paths are checked (no "..", no absolute
// path), sizes bounded (a file 512 KB, a pack 8 MB), only text.
std::optional<Pack> pack_from_json(std::string_view text, std::string& error);
// a folder of agent files (a repository's .claude/agents) and skills (.claude/skills) -> a pack
Pack pack_from_folder(const fs::path& agents_dir, const fs::path& skills_dir, std::string name);
// Where a project keeps an engine's bots and skills (what that engine reads from a repository, shared
// through git): the export "Into the project" writes there, the git import reads every one of them.
struct ProjectLayout {
	std::string engine;      // "claude", "codex", "opencode"
	fs::path agents, skills; // relative to the project ("" the engine reads none there)
	std::string hint;        // ".claude/agents, .claude/skills"
};
// Claude Code (.claude/agents, .claude/skills), Codex (.agents/skills), OpenCode (.opencode/skill)
const std::vector<ProjectLayout>& project_layouts();
const ProjectLayout* project_layout(std::string_view engine);
// a repository's bots and skills in any engine's project format (.claude, .agents, .opencode, .kiro), merged
// (the first folder wins a name); none there: its plain agents/ and skills/ folders
Pack pack_from_repo(const fs::path& root, std::string name);
// a skill folder -> its text files (SKILL.md first; at most 64 files, 512 KB each)
PackSkill read_skill_folder(const fs::path& dir, std::string name);

// What importing a pack would do, item by item (shown before anything is written).
struct ImportItem {
	enum class Kind : uint8_t { Agent, Skill } kind = Kind::Agent;
	enum class Action : uint8_t { New, Replace, Same } action = Action::New;
	std::string name;
	std::string note;  // "has scripts (never run)", "replaces your revi"
	size_t index = 0;  // into the pack's agents / skills
};
// existing: the agent ids and skill names already there (where the pack goes), with their text
std::vector<ImportItem> plan_import(const Pack& pack, const std::map<std::string, std::string>& existing_agents,
	const std::map<std::string, std::string>& existing_skills);
// files a skill brings that could be run by someone (scripts): named in the preview
bool has_scripts(const PackSkill& skill);
// a line-by-line summary of two texts for the preview ("+12 −3 lines")
std::string diff_summary(std::string_view before, std::string_view after);

// The templates of the gallery: teammates for a developer's day, off until the user adds one.
struct Template {
	team::Teammate teammate;
	std::string why; // one line: what it is good for
};
const std::vector<Template>& templates();

// ---------------------------------------------------------------- previews

// RFC 4180 CSV (quotes, doubled quotes, line breaks in quotes); `delimiter` ',' ';' or '\t'.
// Bounded: at most `max_rows` rows.
std::vector<std::vector<std::string>> parse_csv(std::string_view text, char delimiter, size_t max_rows = 200000);
// ',' ';' or '\t' from the first lines (a .tsv is '\t')
char sniff_delimiter(std::string_view text, std::string_view extension);
// a column's values numbers (sorted as numbers)
bool numeric_column(const std::vector<std::vector<std::string>>& rows, size_t column, size_t from_row = 1);

// HTML -> Markdown, sanitized: scripts, styles, forms and comments dropped; headings, paragraphs,
// lists, links, emphasis, code, quotes and tables kept; entities decoded. For reading a report
// Claude wrote, not for rendering a site.
std::string html_to_markdown(std::string_view html);

enum class PreviewKind : uint8_t { None, Html, Table, Pdf, Office };
// what a deliverable's extension previews as (.html .htm / .csv .tsv / .pdf / .xlsx .pptx .docx)
PreviewKind preview_kind(const fs::path& path);

} // namespace ed::hub
