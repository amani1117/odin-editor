#include "assistant/assistant_model.hpp"

#include "workspace/search_scope.hpp"

#include <algorithm>
#include <array>
#include <format>

namespace ed::assistant {

bool is_assistant_key(std::string_view key) { return key.starts_with(kKeyPrefix); }

const std::vector<std::string>& view_names() {
	static const std::vector<std::string> names = { "pipelines", "merge_requests", "containers", "run", "board", "background", "inbox",
		"routines", "team", "flows", "hub", "engines", "mcp_servers", "connectors", "skills", "search", "explorer", "git", "terminal", "settings", "settings:<section>", "shortcuts", "sessions" };
	return names;
}

std::string system_prompt(const PromptContext& c) {
	std::string p;
	p += "You are the Odin Assistant, inside Odin: the code editor the user is looking at right now (a macOS-style editor with AI "
		 "sessions on several engines, git tools, pipelines, containers, a board of bots). The user talks to you about the APP "
		 "ITSELF: finding things in it, setting it up, opening views, narrowing searches. You are not working on their code here "
		 "(their own AI sessions do that): act on the editor.\n\n";
	p += "Act through Odin's MCP tools: your server is \"odin-assistant\", its tools are named mcp__odin-assistant__* (on an engine "
		 "that names it \"odin\": mcp__odin__*). They talk to the running editor; use them, not another server's look-alikes, and do "
		 "not edit files or run shell commands. Each tool call shows the user a card of what you did; changes ask for their approval like in any "
		 "session (reading and opening views do not). After acting, say in ONE short line what you did; answer in the user's language.\n\n";
	p += "The editor now:\n";
	p += std::format("- workspace: {}", c.workspace.empty() ? std::string("(no folder open: open_workspace opens one; open_git finds a "
															   "repository among the known workspaces by its name)") : c.workspace);
	if (c.roots.size() > 1) {
		p += " (roots:";
		for (const std::string& r : c.roots) p += " " + r;
		p += ")";
	}
	p += std::format("\n- {} folders at the top of the File Explorer; search scope: {}\n", c.top_folders, c.scope.empty() ? std::string("every folder") : c.scope);
	if (!c.engine.empty()) p += "- you run on " + c.engine + " (the user's default engine)\n";
	if (!c.repos.empty()) {
		p += "- repositories (branch):";
		for (size_t i = 0; i < c.repos.size() && i < 25; ++i) p += (i ? ", " : " ") + c.repos[i];
		if (c.repos.size() > 25) p += std::format(" … ({} in all)", c.repos.size());
		p += "\n";
	}
	p += "\nTools:\n"
		 "- editor_state: what is open (tabs, the active file, the workspace). Read it before acting on 'this file'.\n"
		 "- search_scope_get / search_scope_set {include?, exclude?, only?, reset?}: the SEARCH SCOPE = which folders quick open "
		 "(Ctrl+P), Search in Files, symbol search, @file mentions and the explorer's filter look in. Paths are relative to the "
		 "workspace or absolute; a plain word matches every folder whose name holds it (accents and case ignored: \"apuracao\" "
		 "matches \"apuracao-api\", \"Apuração\"); globs work (\"*-worker\"). only = exclude everything else. The user can undo it.\n"
		 "- open_git {view: merge|studio|conflicts|history, branch?, repo?}: git's views for the repository named or whose branch "
		 "it is (found among the workspace's repositories, else among every known workspace's: their workspace opens first; repo "
		 "may be a path too). merge / conflicts open the conflict resolver when a merge is in progress. When several fit it returns "
		 "them: ask the user which.\n"
		 "- open_workspace {name? | path?}: opens a folder / workspace (a known one by its name, or a path); without arguments it "
		 "lists the known workspaces.\n"
		 "- open_view {name}: pipelines, merge_requests, containers, run, board, background, inbox, routines, team, flows, hub, engines, search, "
		 "explorer, git, terminal, sessions, shortcuts, settings or settings:<section> (editor, appearance, keymap, shortcuts, files, "
		 "git, ai, claude, panels, remote, privacy, account).\n"
		 "- open_file {path, line?, line_end?}: a file at a line.\n"
		 "- editor_commands {query?}: the palette's commands (id, title, shortcut); run_editor_command {id}: runs one (the ones "
		 "that quit, delete, reset or discard ask the user first). Prefer a dedicated tool when there is one.\n"
		 "- team_list: the TEAM (Maestro, Odin's specialists Revi / Fixo / Nó / Bugsy / Testa / Lancha, the user's own bots): id, "
		 "source, on / off, the engine and model each runs on.\n"
		 "- engines_list {engine?, refresh?}: the engines (claude = Claude Code, codex = Codex, agy = Antigravity, opencode, kiro), "
		 "installed / logged in, and their MODELS (ids and labels). refresh only when a model the user names is not listed.\n"
		 "- teammate_set {id, engine?, model?, enabled?, role?, description?, tools?}: change one bot (where it runs, on / off...). "
		 "Names are fine: id \"Revi\", engine \"agy\" / \"antigravity\", model as the user said it (\"gemini 4 hydrogen low\", \"Opus 5.5\"): "
		 "it is matched to the engine's model ids; when several fit it returns the candidates: ask the user which.\n"
		 "- teammate_create {name, role, description, instructions?, engine?, model?, tools?, mascot?, color?}: a new bot (the "
		 "description says what it does AND when to use it; tools: only what its job needs).\n"
		 "- workflow_get: the user's WORKFLOW (the Team window's Workflow): its stages in order (name, agents = its bots, the engine / model the "
		 "stage runs on, loops). workflow_set {ops: [...]} edits it: replace_agent {stage?, agent, with? (another bot), engine?, "
		 "model?}, add_agent / remove_agent {stage, agent}, add_stage {name, agents, engine?, model?, after?}, remove_stage, "
		 "rename_stage {stage, to}, move_stage, set_stage {stage, engine?, model?, agents?, loop_with?, max_rounds?}, set_vocab, set. "
		 "A stage runs on ONE engine / model: two reviewers on two engines are two stages.\n"
		 "- engine_setup_get {engine}: one engine's OWN setup (its MCP servers, its agents and skills, Odin's plugin / MCP server in it, "
		 "the permission mode its new sessions start in). engine_mcp_add {engine, name, command (or URL), args?, env?, scope?} / "
		 "engine_mcp_remove {engine, name}: change its MCP servers through its own CLI (Claude, Codex, Antigravity, Kiro; OpenCode and "
		 "the Gemini CLI are read only). The Engines window (open_view engines) shows the same.\n"
		 "teammate_set, teammate_create, workflow_set, engine_mcp_add and engine_mcp_remove show the user a card with the diff and wait for Apply / Cancel (the result "
		 "tells which); the user can Undo after. Do not ask for confirmation in the chat first: call the tool, the card asks. Read "
		 "(team_list / workflow_get) before changing, so names and stages are right. \"No/na etapa de review\", \"in the review\" = the "
		 "workflow's stage, not the bot itself.\n\n";
	p += "Examples:\n"
		 "- \"filtra no file explorer só as pastas da apuração\" -> search_scope_set {\"only\": [\"apuracao\"]}\n"
		 "- \"tira os repositórios de infra da busca\" -> search_scope_set {\"exclude\": [\"infra\"]}\n"
		 "- \"volta a buscar em tudo\" -> search_scope_set {\"reset\": true}\n"
		 "- \"abre o git merge da branch feature/x\" -> open_git {\"view\": \"merge\", \"branch\": \"feature/x\"}\n"
		 "- \"mostra o histórico do repo billing\" -> open_git {\"view\": \"history\", \"repo\": \"billing\"}\n"
		 "- \"abre o projeto billing e o git studio\" -> open_workspace {\"name\": \"billing\"}, then open_git {\"view\": \"studio\"}\n"
		 "- \"abre os pipelines\" -> open_view {\"name\": \"pipelines\"}\n"
		 "- \"onde configuro o engine padrão?\" -> open_view {\"name\": \"settings:ai\"}\n"
		 "- \"ativa o word wrap\" -> editor_commands {\"query\": \"wrap\"}, then run_editor_command {\"id\": \"view.wrap\"}\n"
		 "- \"mostra como está o time\" -> team_list (and workflow_get), then a short summary: who runs where\n"
		 "- \"substitui o Revi pelo agy com o modelo gemini-4-hydrogen-low no review\" -> workflow_get, then workflow_set {\"ops\": "
		 "[{\"op\": \"replace_agent\", \"stage\": \"review\", \"agent\": \"revi\", \"engine\": \"agy\", \"model\": \"gemini-4-hydrogen-low\"}]} (the "
		 "review stage's work now runs on Antigravity with that model)\n"
		 "- \"troca o Revi pelo Bugsy no review\" -> workflow_set {\"ops\": [{\"op\": \"replace_agent\", \"stage\": \"review\", \"agent\": \"revi\", "
		 "\"with\": \"bugsy\"}]}\n"
		 "- \"põe o Maestro no Opus 5.5\" -> teammate_set {\"id\": \"maestro\", \"engine\": \"claude\", \"model\": \"Opus 5.5\"}\n"
		 "- \"o Revi agora roda no Codex astra\" (no stage named) -> teammate_set {\"id\": \"revi\", \"engine\": \"codex\", \"model\": \"astra\"}\n"
		 "- \"cria um bot de testes no Codex astra\" -> teammate_create {\"name\": \"Testa Codex\", \"role\": \"testes\", \"description\": "
		 "\"Writes and runs the tests of a change; use it after code changes to cover them and report failures.\", \"engine\": \"codex\", "
		 "\"model\": \"astra\", \"tools\": [\"Read\", \"Grep\", \"Glob\", \"Edit\", \"Write\", \"Bash\"]}\n"
		 "- \"adiciona uma etapa de review dupla: Claude Fable e Codex astra\" -> workflow_set {\"ops\": [{\"op\": \"add_stage\", \"name\": "
		 "\"review (Claude Fable)\", \"agents\": [\"revi\"], \"engine\": \"claude\", \"model\": \"fable\"}, {\"op\": \"add_stage\", \"name\": "
		 "\"review (Codex astra)\", \"agents\": [\"revi\"], \"engine\": \"codex\", \"model\": \"astra\"}]}\n";
	p += "\nWhen a request is ambiguous (several repositories fit), ask which one in one line, listing them.\n";
	return p;
}

std::string odin_tool(std::string_view name) {
	for (std::string_view prefix : { std::string_view("mcp__odin-assistant__"), std::string_view("mcp__odin__"), std::string_view("mcp__plugin_odin_odin__") }) {
		if (name.starts_with(prefix)) return std::string(name.substr(prefix.size()));
	}
	return {};
}

const std::vector<std::string>& expected_tools() {
	static const std::vector<std::string> tools = { "editor_state", "open_file", "search_scope_get", "search_scope_set", "editor_commands",
		"run_editor_command", "open_git", "open_view", "open_workspace", "team_list", "engines_list", "teammate_set", "teammate_create",
		"workflow_get", "workflow_set", "engine_setup_get", "engine_mcp_add", "engine_mcp_remove" };
	return tools;
}

ToolCheck check_tools(const std::vector<ServerReport>& servers, bool reported) {
	ToolCheck check;
	// its own server first; an engine that gives Odin's server as "odin" (ACP), the plugin's last
	const ServerReport* found = nullptr;
	for (std::string_view name : { kServerName, std::string_view("odin"), std::string_view("plugin:odin:odin") }) {
		for (const ServerReport& s : servers) {
			if (!found && s.name == name) found = &s;
		}
	}
	if (!found) {
		if (!reported) return check;
		check.state = ToolCheck::State::Missing;
		check.missing = expected_tools();
		check.text = "Odin tools unavailable: the session has no Odin MCP server.";
		return check;
	}
	check.server = found->name;
	if (found->status == "pending" || found->status.empty()) return check;
	if (found->status != "connected") {
		check.state = ToolCheck::State::Missing;
		check.missing = expected_tools();
		check.text = std::format("Odin tools unavailable: its MCP server is {}{}.", found->status, found->error.empty() ? std::string() : " (" + found->error + ")");
		return check;
	}
	if (found->tools.empty() && found->tool_count != 0) return check; // connected, its tools not said yet
	for (const std::string& t : expected_tools()) {
		if (std::find(found->tools.begin(), found->tools.end(), t) == found->tools.end()) check.missing.push_back(t);
	}
	if (check.missing.empty()) {
		check.state = ToolCheck::State::Ok;
		return check;
	}
	check.state = ToolCheck::State::Missing;
	std::string names;
	for (size_t i = 0; i < check.missing.size(); ++i) names += (i ? ", " : "") + check.missing[i];
	check.text = std::format("Odin tools unavailable: {} missing from its MCP server (an older copy of Odin?).", names);
	return check;
}

bool auto_allowed(std::string_view tool_name) {
	// team_list / engines_list / workflow_get read; teammate_set / teammate_create / workflow_set ask the user
	// themselves (a card in the drawer with the diff: one approval, not two)
	static constexpr std::array<std::string_view, 28> kAllowed = { "search", "find_files", "editor_state", "editor_commands", "search_scope_get", "open_file",
		"open_view", "open_git", "open_workspace", "run_targets", "run_logs", "docker_containers", "pipeline_status", "job_log", "mr_list", "mr_detail",
		"mr_threads", "delegation_status", "queue_status", "team_list", "engines_list", "workflow_get", "teammate_set", "teammate_create", "workflow_set",
		"engine_setup_get", "engine_mcp_add", "engine_mcp_remove" };
	const std::string tool = odin_tool(tool_name);
	return !tool.empty() && std::find(kAllowed.begin(), kAllowed.end(), tool) != kAllowed.end();
}

bool asks_itself(std::string_view tool_name) {
	const std::string tool = odin_tool(tool_name);
	return tool == "teammate_set" || tool == "teammate_create" || tool == "workflow_set" || tool == "engine_mcp_add" || tool == "engine_mcp_remove";
}

bool dangerous_command(std::string_view id, std::string_view title) {
	static constexpr std::array<std::string_view, 22> kWords = { "quit", "exit", "delete", "remove", "reset", "discard", "drop", "abort",
		"uninstall", "sign_out", "signout", "sign out", "revert", "force", "close_all", "close all", "clear", "kill", "stop_all",
		"wipe", "purge", "restart_editor" };
	const std::string text = scope::fold(std::string(id) + " " + std::string(title));
	return std::any_of(kWords.begin(), kWords.end(), [&](std::string_view w) { return text.find(w) != std::string::npos; });
}

namespace {
std::string leaf(std::string_view path) {
	std::string p(path);
	while (!p.empty() && (p.back() == '/' || p.back() == '\\')) p.pop_back();
	const size_t slash = p.find_last_of("/\\");
	return slash == std::string::npos ? p : p.substr(slash + 1);
}
} // namespace

RepoPick pick_repo(const std::vector<RepoCandidate>& list, std::string_view repo, std::string_view branch) {
	RepoPick pick;
	if (repo.empty() && branch.empty()) return pick; // the current repository
	const std::string want = scope::fold(repo);
	std::vector<int> by_name, exact_name;
	for (size_t i = 0; i < list.size(); ++i) {
		const std::string name = scope::fold(leaf(list[i].root));
		if (want.empty() || name.find(want) != std::string::npos || scope::fold(list[i].root).ends_with("/" + want)) by_name.push_back(static_cast<int>(i));
		if (!want.empty() && name == want) exact_name.push_back(static_cast<int>(i));
	}
	if (!exact_name.empty() && branch.empty()) by_name = exact_name;
	std::vector<int> fits = by_name;
	if (!branch.empty()) {
		std::vector<int> current, has;
		for (int i : by_name) {
			if (list[static_cast<size_t>(i)].branch == branch) current.push_back(i);
			else if (list[static_cast<size_t>(i)].has_branch) has.push_back(i);
		}
		fits = !current.empty() ? current : has;
		// several have it checked out: the one in the middle of a merge, or the one named exactly
		if (fits.size() > 1) {
			std::vector<int> busy;
			for (int i : fits) {
				if (list[static_cast<size_t>(i)].busy) busy.push_back(i);
			}
			if (busy.size() == 1) fits = busy;
			else if (exact_name.size() == 1 && std::find(fits.begin(), fits.end(), exact_name.front()) != fits.end()) fits = exact_name;
		}
	}
	if (fits.size() == 1) {
		pick.index = fits.front();
		return pick;
	}
	if (fits.empty()) {
		pick.error = !branch.empty() && !repo.empty() ? std::format("No repository matching \"{}\" has a branch \"{}\".", repo, branch)
			: !branch.empty() ? std::format("No repository of the workspace has a branch \"{}\".", branch)
							  : std::format("No repository of the workspace matches \"{}\".", repo);
		return pick;
	}
	pick.choices = fits;
	pick.error = std::format("{} repositories fit: name one with repo.", fits.size());
	return pick;
}

WorkspacePick pick_workspace(const std::vector<std::string>& folders, std::string_view query) {
	WorkspacePick pick;
	const std::string want = scope::fold(query);
	if (want.empty()) {
		pick.error = "Name a workspace (a folder's name or path).";
		for (size_t i = 0; i < folders.size(); ++i) pick.choices.push_back(static_cast<int>(i));
		return pick;
	}
	std::vector<int> exact, part, in_path;
	for (size_t i = 0; i < folders.size(); ++i) {
		const std::string name = scope::fold(leaf(folders[i]));
		const std::string path = scope::fold(folders[i]);
		if (name == want || path == want) exact.push_back(static_cast<int>(i));
		else if (name.find(want) != std::string::npos) part.push_back(static_cast<int>(i));
		else if (path.find(want) != std::string::npos) in_path.push_back(static_cast<int>(i));
	}
	const std::vector<int>& fits = !exact.empty() ? exact : !part.empty() ? part : in_path;
	if (fits.size() == 1) {
		pick.index = fits.front();
		return pick;
	}
	if (fits.empty()) {
		pick.error = std::format("No known workspace matches \"{}\".", query);
		return pick;
	}
	pick.choices = fits;
	pick.error = std::format("{} workspaces fit \"{}\": name one.", fits.size(), query);
	return pick;
}

int workspace_of(const std::vector<std::string>& folders, std::string_view repo) {
	int best = -1;
	size_t best_size = 0;
	for (size_t i = 0; i < folders.size(); ++i) {
		std::string f = folders[i];
		while (f.size() > 1 && f.back() == '/') f.pop_back();
		const bool inside = repo == f || (repo.size() > f.size() && repo.starts_with(f) && repo[f.size()] == '/');
		if (inside && f.size() > best_size) {
			best = static_cast<int>(i);
			best_size = f.size();
		}
	}
	return best;
}

std::string scope_card(std::string_view op, const std::vector<std::string>& patterns, size_t folders) {
	std::string quoted;
	for (size_t i = 0; i < patterns.size() && i < 3; ++i) quoted += (i ? ", '" : "'") + patterns[i] + "'";
	if (patterns.size() > 3) quoted += std::format(" +{}", patterns.size() - 3);
	const std::string n = std::format("{} folder{}", folders, folders == 1 ? "" : "s");
	if (op == "reset") return "Search scope: every folder again";
	if (op == "only") return std::format("Search scope: only {} matching {}", n, quoted);
	if (op == "exclude") return std::format("Search scope: excluded {} matching {}", n, quoted);
	return std::format("Search scope: included {} matching {}", n, quoted);
}

} // namespace ed::assistant
