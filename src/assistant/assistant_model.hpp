// The Odin Assistant's pure side (src/assistant/assistant.cpp is its drawer): the system prompt
// that tells the model what Odin is and to act through its MCP tools, which of those tools run
// without asking, which palette commands need the user's confirmation, how "the merge of branch
// X" finds its repository, and the line an action card shows. No UI: tested in unit_scope.
#pragma once

#include <string>
#include <string_view>
#include <vector>

namespace ed::assistant {

// the assistant's sessions ("odin-assistant-<n>"): never among the AI SESSIONS
inline constexpr std::string_view kKeyPrefix = "odin-assistant";
bool is_assistant_key(std::string_view key);

struct PromptContext {
	std::string workspace;            // the current workspace's root (the session's folder)
	std::vector<std::string> roots;   // every root of the workspace
	size_t top_folders = 0;           // folders at the top of the tree
	std::string scope;                // the search scope's chip ("" every folder)
	std::string engine;               // "Claude Code"
	std::vector<std::string> repos;   // a few repositories of the workspace ("name (branch)")
};
// The assistant's system prompt: what Odin is, its tools and when to use which, the views
// open_view knows, examples ("filtra no file explorer só as pastas da apuração" -> search_scope_set
// only ["apuracao"]), and the rules (act through the tools, say what was done in one line).
std::string system_prompt(const PromptContext& context);

// The assistant's own MCP server: the RUNNING editor's program (`<exe> --mcp`, with this editor's IPC
// endpoint and the session key), given with --mcp-config under this name whatever plugin is
// installed (the plugin's server may be an older copy without the app's tools: hidden then)
inline constexpr std::string_view kServerName = "odin-assistant";
// an MCP tool of Odin's server: "mcp__odin-assistant__open_git" / "mcp__odin__editor_state" /
// "mcp__plugin_odin_odin__open_git" -> its name ("open_git"); "" for any other tool
std::string odin_tool(std::string_view tool_name);
// the tools the assistant cannot work without (the drawer's self-check)
const std::vector<std::string>& expected_tools();

// The self-check: Odin's MCP server as the session reported it (mcp_status, the init line's tools)
struct ServerReport {
	std::string name, status, error;
	std::vector<std::string> tools; // without the mcp__<server>__ prefix
	int tool_count = -1;            // -1: not said
};
struct ToolCheck {
	enum class State { Pending, Ok, Missing };
	State state = State::Pending; // Pending: not reported yet (or still connecting)
	std::string server;            // the server found ("" none)
	std::vector<std::string> missing;
	std::string text; // the warning card's line ("" when Ok / Pending)
};
// `reported`: the session said which servers it has (absent then = missing)
ToolCheck check_tools(const std::vector<ServerReport>& servers, bool reported);
// Odin tools the assistant runs without an approval card: those that only read, or only show
// something (a file, a view, git's resolver); every other one asks like in any session
bool auto_allowed(std::string_view tool_name);
// the changes that ask the user themselves (a card in the drawer with the diff: teammate_set, teammate_create, workflow_set, engine_mcp_add, engine_mcp_remove)
bool asks_itself(std::string_view tool_name);

// a palette command that quits, deletes, resets, discards, removes, signs out...: run_editor_command
// asks the user before running it
bool dangerous_command(std::string_view id, std::string_view title);

// the views open_view knows ("pipelines", "containers", "board"... "settings:<section>")
const std::vector<std::string>& view_names();

// open_git's repository: one of the workspace's, found by its name and / or its branch
struct RepoCandidate {
	std::string root;   // the repository's folder
	std::string branch; // checked out ("" unknown)
	bool has_branch = false; // `branch` asked exists there (a local ref), checked out or not
	bool busy = false;  // a merge / rebase in progress, or conflicts
};
struct RepoPick {
	int index = -1;          // the one, or -1
	std::string error;       // why none ("" with index -1: nothing asked, the current repository)
	std::vector<int> choices; // several fit: these
};
RepoPick pick_repo(const std::vector<RepoCandidate>& candidates, std::string_view repo, std::string_view branch);

// open_workspace / open_git without a folder open: a known workspace (the folders of the repository
// index, the last project) by its name: exact folder name, else a part of it, else of its path
struct WorkspacePick {
	int index = -1;
	std::string error;
	std::vector<int> choices;
};
WorkspacePick pick_workspace(const std::vector<std::string>& folders, std::string_view query);
// the known workspace that holds `repo` (the deepest folder it is in), -1 none
int workspace_of(const std::vector<std::string>& folders, std::string_view repo);

// the line of a scope action card: "Search scope: only 3 folders matching 'apuracao'"
std::string scope_card(std::string_view op, const std::vector<std::string>& patterns, size_t folders);

} // namespace ed::assistant
