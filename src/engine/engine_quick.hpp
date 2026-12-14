// A one-shot "quick prompt" on an engine: one question, one answer, no tools, no MCP, no session
// kept (a merge request's title and description, a bot's first definition, a skill written from a
// turn, the workflow review). Each engine's non-interactive mode:
//
//   Claude Code   claude -p --model haiku --tools "" --strict-mcp-config --no-session-persistence  (stdin)
//   Codex         codex exec --ephemeral --skip-git-repo-check -s read-only -o <file> -           (stdin)
//   Antigravity   agy --disable-slash-commands --print <prompt>
//   Kiro          kiro-cli chat --no-interactive --trust-tools= --wrap never <prompt>
//   OpenCode      opencode run <prompt>
//   Gemini CLI    gemini -p "…" (the prompt on stdin)
//
// The program is the engine's profile's command (a user's [ai.engines.<id>] command is respected;
// Codex: its CLI, the profile's version program, not the ACP adapter). An engine without a one-shot
// mode (an ACP agent of the user's) or not installed falls back to the first installed engine that
// has one (the default engine first, then the registry's order), named in the command (`name`,
// `note`); none: the request says why it cannot run ("Not available on <engine>").
#pragma once

#include <filesystem>
#include <functional>
#include <string>
#include <vector>

#include "engine/engine_catalog.hpp"

namespace ed::engine {

namespace fs = std::filesystem;

enum class Tier {
	Cheap,   // the engine's cheapest way to answer (Claude: haiku; Codex: low reasoning effort)
	Default, // the engine's default model
};

struct QuickRequest {
	std::string prompt;
	std::string system_prompt; // Claude: --system-prompt; the others: before the prompt
	Tier tier = Tier::Cheap;
	std::string claude_model;  // Claude only: this model instead of the tier's ("" the tier's)
	bool json = false;         // Claude: --output-format json (the answer in its envelope's "result")
};

// How a quick prompt runs: the engine that answers, its command line and what goes on its stdin
struct QuickCommand {
	std::string engine_id;  // the engine that runs it (another one when the asked one fell back)
	std::string asked_id;   // the engine asked for
	std::string name;       // its short name: "Claude", "Codex" (texts: "<name> is writing…")
	std::vector<std::string> argv;
	std::string input;      // stdin
	bool output_file = false; // argv holds kQuickOutFile: the answer is that file (Codex's -o)
	std::string error;      // why it cannot run ("" it can)
	std::string note;       // when it fell back: "Kiro is not on the PATH: Codex answers." ("" it did not)
	bool fell_back() const { return !engine_id.empty() && engine_id != asked_id; }
};

inline constexpr const char* kQuickOutFile = "{out}";

// the program an engine's one-shot mode runs by default ("" the engine has none)
std::string quick_program(const std::string& engine_id);
// the one-shot program of an engine's profile: its command (a user's [ai.engines.<id>] command
// included); Codex: its CLI (the version program) unless the command is the codex CLI itself.
// "" the engine has no one-shot mode
std::string quick_program(const EngineProfile& profile);
// the command line of a quick prompt on `engine_id` (its program first; kQuickOutFile where the
// answer file goes), {} when the engine has no one-shot mode. The prompt is in it or on stdin
// (quick_input).
std::vector<std::string> quick_prompt_argv(const std::string& engine_id, const std::string& prompt, Tier tier);
// What quick_command looks at: the PATH, the engines' names and profiles, the default engine
struct QuickEnv {
	std::function<std::string(const std::string&)> which;   // a program's full path ("" not found)
	std::function<std::string(const std::string&)> name_of; // an engine's short name ("Codex")
	// the engines in the registry's order (their command; the fallback's order); empty: the built-in
	// programs, in the built-in order
	std::vector<EngineProfile> profiles;
	std::string default_id = "claude"; // tried first when the asked engine cannot answer
};
// The whole command for `request` on `engine_id` ("" the default): the engine's own when its program
// is installed, else the first installed engine with a one-shot mode (the default one first), else
// `error` set. Pure (unit tested).
QuickCommand quick_command(const std::string& engine_id, const QuickRequest& request, const QuickEnv& env);
// the same with the built-in programs, the default engine Claude Code
QuickCommand quick_command(const std::string& engine_id, const QuickRequest& request, const std::function<std::string(const std::string&)>& which,
	const std::function<std::string(const std::string&)>& name_of);
// the answer as printed: escape sequences gone, Kiro's "> " prompt gone, trimmed
std::string quick_clean_output(const std::string& engine_id, const std::string& out);

// ---- running one (src/engine/engine_quick.cpp; the registry and the PATH) ----

struct QuickResult {
	bool ok = false;        // it ran and exited 0 with an answer
	bool started = false;
	std::string text;       // the answer (cleaned)
	std::string error;      // what went wrong (stderr's tail, "not available on …")
	std::string engine_id, name; // the engine that answered
};

// quick_command with the PATH and the registry's names (call it on the UI thread)
QuickCommand quick_command_for(const std::string& engine_id, const QuickRequest& request);
// runs it to the end in `cwd` (created when missing). Blocks: call it from a worker (run_async_slow).
QuickResult run_quick(const QuickCommand& command, const fs::path& cwd);
// quick_command_for + run_quick on a worker, `done` on the UI thread. Returns the command (its
// engine's name for the "… is writing" status; error set: nothing runs and `done` is not called).
QuickCommand quick_prompt_async(const std::string& engine_id, const QuickRequest& request, const fs::path& cwd,
	std::function<void(QuickResult)> done);

} // namespace ed::engine
