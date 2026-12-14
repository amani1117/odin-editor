// Where a new skill (a SKILL.md the user writes: "Save last turn as skill") can go, per engine. Only
// the engines whose Setup reads a skills folder of their own:
//
//   Claude Code   <project>/.claude/skills (shared through git), ~/.claude/skills (yours)
//   Codex         $CODEX_HOME/skills (~/.codex/skills)
//   Antigravity   ~/.gemini/config/skills
//   Odin          <config>/skills: the editor's own, published to Claude Code with its plugin
//
// Saving one writes a NEW folder with its SKILL.md there (the user's action); nothing else of the
// tool's is touched. Pure (unit tested in tests/unit_engine_setup.cpp).
//
// Odin's own skills (<config>/skills) reach Claude Code inside its plugin; every other engine that
// reads a skills folder (Codex, Antigravity) gets a copy when its integration is installed
// (publish_odin_skills): each copied folder carries a `.odin-skill` mark, so a later publish
// rewrites only what changed, drops what Odin no longer has and never touches a skill of the user's.
#pragma once

#include <filesystem>
#include <string>
#include <utility>
#include <vector>

namespace ed::engine {

namespace fs = std::filesystem;

struct SkillTarget {
	std::string id;      // "claude-project", "claude-user", "editor", "codex", "agy"
	std::string engine;  // the engine that reads it ("claude" for the editor's own)
	std::string label;   // "Claude Code · this project"
	std::string hint;    // ".claude/skills, shared through git"
	fs::path dir;        // the skills folder (a skill is <dir>/<name>/SKILL.md)
};

struct SkillTargetEnv {
	fs::path home;
	fs::path project;        // "" no project open: no project target
	fs::path editor_skills;  // the editor's own skills folder ("" none)
	std::string codex_home;  // $CODEX_HOME ("" ~/.codex)
	// the engines to offer (installed or configured): id and short name, in the registry's order
	std::vector<std::pair<std::string, std::string>> engines;
};

// the skills folder of an engine ("" it has none); `project` for Claude Code's project folder
fs::path skills_dir(const std::string& engine, const SkillTargetEnv& env, bool project = false);
// every place a new skill can go, the engines' order (Claude Code's project folder, yours, the
// editor's, then Codex, Antigravity)
std::vector<SkillTarget> skill_targets(const SkillTargetEnv& env);
// the targets ticked at first: the default engine's (Claude Code: the project's when one is open,
// else the editor's own); none of its own: the first target
std::vector<std::string> default_skill_targets(const std::vector<SkillTarget>& targets, const std::string& default_engine);

// ---- Odin's skills in the other engines' folders ----
// the file that marks a skill folder as Odin's copy
inline constexpr const char* kOdinSkillMark = ".odin-skill";
struct PublishResult {
	bool ok = false;          // the engine has a skills folder to publish into (and it was written)
	fs::path dir;             // that folder
	std::vector<std::string> written, kept, removed; // skills copied (new or changed), already the same, dropped
	std::vector<std::string> skipped; // a skill of the user's has that name: left alone
	std::string error;        // why not
};
// Odin's skills (env.editor_skills/<name>/SKILL.md and their text files) copied into `engine`'s skills
// folder (skills_dir): idempotent. Claude Code is not published to (its plugin carries them): ok false.
PublishResult publish_odin_skills(const std::string& engine, const SkillTargetEnv& env);
// Odin's marked copies removed from `engine`'s skills folder (its integration removed)
PublishResult unpublish_odin_skills(const std::string& engine, const SkillTargetEnv& env);
// the same for the running editor (its home, <config>/skills, $CODEX_HOME); nothing for an engine whose
// Setup keeps no skills folder (Kiro, OpenCode, a user's ACP agent). Blocking (files): a worker thread is better
PublishResult publish_odin_skills(const std::string& engine);
PublishResult unpublish_odin_skills(const std::string& engine);

} // namespace ed::engine
