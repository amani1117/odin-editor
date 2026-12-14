// The user's own workflow, read from the setup of the engine in use (Claude Code's CLAUDE.md, Codex's
// AGENTS.md, Kiro's steering...). Many users already run an
// orchestrator of their own (their CLAUDE.md drives the main session: who commits, which
// agents, the review loops and their limits, the status words their agents end with). The
// editor collects that setup (read only), has it reviewed once into a profile, and Maestro
// adapts: with an orchestrator of the user's, Maestro is a thin layer that follows their
// CLAUDE.md instead of imposing the editor's rules. Pure code (unit tested).
#pragma once

#include "team/teammate.hpp"

#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace ed::team {

namespace fs = std::filesystem;

struct StatusVocab {
	std::vector<std::string> ok, warn, error;
};
// READY / APPROVED / APROVADO / CONCORDA ok, BLOCKED / CHANGES_REQUESTED / DIVERGE warn, ERROR / REPROVADO error
StatusVocab default_vocab();

struct WorkflowProfile {
	bool has_orchestrator = false;
	std::string orchestrator = "none"; // "claude-md" | "none"
	std::string summary;               // 2-4 lines, in the user's language
	struct Git {
		std::string who_commits;
		std::vector<std::string> rules;
	} git;
	struct Stage {
		std::string name;
		std::vector<std::string> agents;
		std::string loop_with;
		int max_rounds = 0;
		// an engine / model for this stage's work ("" each: the agent's own), e.g. review on Codex astra
		std::string engine, model;
	};
	std::vector<Stage> stages;
	StatusVocab vocab;
	std::vector<std::string> human_contact;
	struct Artifact {
		std::string what, path_pattern;
	};
	std::vector<Artifact> artifacts;
	struct Agent {
		std::string name, role, model;
	};
	std::vector<Agent> agents;
	// the editor's own fields
	std::string source; // "review" (a model read it), "heuristic", "edited" (the user changed it)
	std::string hash;   // of the setup it was made from
	bool approved = false;
};

// The setup as one text (what the review reads) and the hash of it.
struct SetupText {
	std::string text;
	std::string hash;
};
// Read only: the global and the projects' CLAUDE.md (with the files they @-import, one level),
// the agents (name + description), the skills' names, the hooks of settings.json (event,
// matcher, command), the names of ~/.claude/scripts. Bounded by `cap` characters.
SetupText collect_setup(const fs::path& claude_dir, const std::vector<fs::path>& project_roots, const fs::path& home, size_t cap = 60000);

// Any engine's setup from its parts (engine::Setup::setup_text says which files): its instructions files
// (with the files they @-import, one level), its agents, its skills' and MCP servers' names. Bounded by `cap`.
struct SetupParts {
	std::vector<std::pair<std::string, fs::path>> instructions; // a title ("The user's global AGENTS.md"), the file
	std::vector<std::pair<std::string, std::string>> agents;     // name, description
	std::vector<std::string> skills, mcp_servers;                // names
};
SetupText collect_parts(const SetupParts& parts, const fs::path& home, size_t cap = 60000);

// Where the user's workflow is written, as the texts name it: "CLAUDE.md" (Claude Code), "Kiro steering"
// (Kiro), the instructions files the engine reads ("AGENTS.md", "GEMINI.md or AGENTS.md": its profile's
// instructions_files), else "<name> instructions"
std::string setup_source(std::string_view engine_id, std::string_view engine_name = {}, const std::vector<std::string>& instructions = {});
// What the review model is asked (its system prompt); the setup text goes on stdin. `engine_name`: whose
// setup it is ("Claude Code", "Kiro"); `source`: setup_source's
std::string review_instructions(std::string_view engine_name = "Claude Code", std::string_view source = "CLAUDE.md");
// A profile from the model's answer: the JSON object found in it (fences, prose around it and
// the `claude -p --output-format json` envelope tolerated), missing fields defaulted.
std::optional<WorkflowProfile> parse_profile(std::string_view text);
std::string profile_json(const WorkflowProfile& p);
// the workflow form's list fields: items separated by commas (unless `commas` is false) or lines (trimmed, empty ones dropped),
// and back ("a, b" / one per line with `sep` "\n")
std::vector<std::string> split_list(std::string_view text, bool commas = true);
std::string join_list(const std::vector<std::string>& items, std::string_view sep = ", ");
// Without a model: an orchestrator is assumed when the CLAUDE.md speaks of orchestrating /
// delegating to agents; the status words come from the "STATUS:" lines it shows.
// `source`: setup_source's (the summary names it)
WorkflowProfile heuristic_profile(std::string_view setup_text, std::string_view source = "CLAUDE.md");

// Where a delegated agent runs: the engine and the model.
struct RunOn {
	std::string engine, model;
};
// The stage override that applies when `agent` is delegated to: the stage named `stage` (any case)
// when it sets an engine or a model; with no stage named, the one stage with an override that lists
// `agent` (none when no stage or several do).
std::optional<RunOn> stage_override(const WorkflowProfile& p, std::string_view stage, std::string_view agent);
// The delegation's engine and model: given ones win, then the stage's override, then the teammate's
// own, then the caller's engine, else `default_engine` (the registry's default_id). The teammate's model
// goes along only on its own engine (an opus of Claude Code's is no Codex model): the one it names, else
// the default engine (else the caller's).
RunOn delegate_run(const RunOn& given, const std::optional<RunOn>& stage, const RunOn& teammate, std::string_view caller_engine,
	std::string_view default_engine = {});
// Maestro's note of the stages that run elsewhere ("" when none does): delegate with stage=<name>.
std::string stage_overrides_prompt(const WorkflowProfile& p);

// "auto" (the profile decides), "claude-md" (always adapt), "maestro" (the editor's Maestro)
bool adaptive_mode(std::string_view mode, const WorkflowProfile* profile);
// Whose workflow Maestro follows and where it runs
struct WorkflowOn {
	std::string source = "CLAUDE.md";     // setup_source of the config engine
	std::string config_engine = "claude"; // whose setup it is (Team::config_engine_id)
	std::string session_engine = "claude";
	std::string session_name = "Claude Code";
};
// Maestro as a thin layer over the user's own workflow: who it is, that their setup (`on.source`) is the
// source of truth (read first when the session's engine does not load it), the editor's tools, and the
// roster for reference (no orchestration rules).
std::string adaptive_maestro_prompt(const Teammate& maestro, std::string_view roster, const WorkflowOn& on = {});

// The status a report ends with ("## STATUS: READY", "APPROVED", "# BLOCKED"...).
enum class StatusKind { None, Ok, Warn, Error };
struct StatusMark {
	StatusKind kind = StatusKind::None;
	std::string word;
};
StatusMark status_of(std::string_view report, const StatusVocab& vocab);

} // namespace ed::team
