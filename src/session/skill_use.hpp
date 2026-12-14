// A skill a session used (a Block of Kind::Skill, session/agent_protocol), resolved for the chat's
// card and its sheet: where it comes from (the user's, a project's, a plugin's, the editor's own,
// Claude Code's built-in ones), what its SKILL.md says (description, allowed-tools, the text), the
// files beside it. Files in, values out: no Raven (unit tested).
//
// The stream says the folder ("Base directory for this skill: <dir>") and the body; the folder is
// read when it is on this machine, else (a remote session, a skill gone since) what the stream
// gave is shown. Nothing here writes anything.
#pragma once

#include "session/agent_protocol.hpp"
#include "hub/hub_model.hpp"

#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

namespace ed::session {

namespace fs = std::filesystem;

struct SkillScope {
	// "user" (~/.claude/skills), "project" (<project>/.claude/skills), "plugin", "editor" (the
	// editor's own, published with its plugin), "built-in" (Claude Code's bundled ones), "" unknown
	std::string kind;
	std::string plugin; // kind "plugin": the plugin's name
	// the badge: "user", "project", "plugin caveman", "editor", "built-in" ("" unknown)
	std::string label() const;
};

// where a skill comes from, by its name ("plugin:name") and the folder Claude Code named
// (`claude_dir`: ~/.claude or $CLAUDE_CONFIG_DIR; `editor_dir`: the editor's skills folder)
SkillScope skill_scope(std::string_view name, std::string_view dir, const fs::path& claude_dir, const fs::path& editor_dir);
// the same from the hub's index entry (its source: "user", "project", "editor", a plugin's name)
SkillScope scope_of(const hub::SkillFile& skill);

// a SKILL.md: its frontmatter's name, description, allowed-tools (a YAML list or a comma / space
// separated line) and the text after the frontmatter
struct SkillDoc {
	std::string name, description, body;
	std::vector<std::string> allowed_tools;
	bool has_frontmatter = false;
};
SkillDoc parse_skill_md(std::string_view text);

// the files of a skill's folder other than SKILL.md, relative ("scripts/run.sh"), sorted; at most
// `max`, hidden ones and deep trees left out
std::vector<std::string> skill_files(const fs::path& dir, size_t max = 200);

// the index entry of a skill named `name` (its frontmatter name, its folder's name, a plugin's
// "plugin:name"), else the one whose folder is `dir`; nullptr when none
const hub::SkillFile* find_skill(const std::vector<hub::SkillFile>& index, std::string_view name, std::string_view dir);

// Everything the sheet shows about a skill a block used.
struct SkillDetails {
	std::string name, args, description;
	SkillScope scope;
	fs::path dir;      // its folder ("" unknown); `local`: it is on this machine
	fs::path skill_md; // dir / SKILL.md when local
	bool local = false;
	std::string markdown; // the SKILL.md's text (without frontmatter): the file's, else the stream's
	bool from_stream = false; // the text is what the stream gave (the file is not here)
	std::vector<std::string> allowed_tools;
	std::vector<std::string> files; // relative to dir
	std::string state;              // "loading", "loaded", "failed"
	std::string error;              // failed: why (the tool's result)
	std::string agent, agent_task;  // a subagent's: its subagent_type, its task
	bool slash = false;             // the user typed /name
};
SkillDetails skill_details(const Block& block, const std::vector<hub::SkillFile>& index, const fs::path& claude_dir, const fs::path& editor_dir);

} // namespace ed::session
