#include "mcp/mcp_server.hpp"
#include "agentmsg/agentmsg_tools.hpp"
#include "core/brand.hpp"

#include "core/ipc.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <format>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <string>

#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#endif

namespace ed::mcp {

namespace {

constexpr const char* kServerName = "odin";
constexpr const char* kServerVersion = "1.0.0";
constexpr std::array<const char*, 3> kVersions = { "2025-06-18", "2025-03-26", "2024-11-05" };

Json response(const Json& id, Json result) { return Json::object({ { "jsonrpc", "2.0" }, { "id", id }, { "result", std::move(result) } }); }

Json error_response(const Json& id, int code, const std::string& message) {
	return Json::object({ { "jsonrpc", "2.0" }, { "id", id }, { "error", Json::object({ { "code", code }, { "message", message } }) } });
}

Json text_result(const std::string& text, bool is_error) {
	return Json::object({ { "content", Json::array({ Json::object({ { "type", "text" }, { "text", text } }) }) }, { "isError", is_error } });
}

Json schema(std::initializer_list<Json::Member> properties, std::initializer_list<const char*> required) {
	Json req = Json::array();
	for (const char* r : required) req.push(r);
	Json s = Json::object({ { "type", "object" }, { "properties", Json::object(properties) } });
	if (req.size() > 0) s.set("required", std::move(req));
	return s;
}

Json prop(const char* type, const char* description) { return Json::object({ { "type", type }, { "description", description } }); }

Json tool(const char* name, const char* title, const char* description, Json input, bool read_only) {
	return Json::object({ { "name", name }, { "title", title }, { "description", description }, { "inputSchema", std::move(input) },
		{ "annotations", Json::object({ { "readOnlyHint", read_only }, { "openWorldHint", false } }) } });
}

} // namespace

Server::Server(EditorLink& editor, std::string session_key, std::string cwd)
	: editor_(editor), session_key_(std::move(session_key)), cwd_(std::move(cwd)) {}

Json Server::tools() {
	Json list = Json::array();
	list.push(tool("editor_state", "Editor state",
		"What the user has open in Odin right now: the workspace / AI session, open tabs, the active file with "
		"cursor and selection, and the session's places (repositories / worktrees). Read it before acting on 'this file' or "
		"'the selection'.",
		schema({}, {}), true));
	list.push(tool("open_file", "Open file",
		"Open a file in the editor and bring it to the user's attention, with lines line..line_end selected (1-based). Use it "
		"when you hand work back, to show the most relevant place.",
		schema({ { "path", prop("string", "Absolute path, or relative to your working directory") },
			{ "line", prop("integer", "First line to select (1-based)") }, { "line_end", prop("integer", "Last line to select (1-based)") } },
			{ "path" }),
		false));
	list.push(tool("show_diff", "Show diff",
		"Open the review diff in the editor: of one file (path) or of a whole repository / worktree (place). Without arguments, "
		"everything this session changed.",
		schema({ { "path", prop("string", "A file to diff") }, { "place", prop("string", "A repository or worktree folder") } }, {}), false));
	{
		Json item = schema({ { "path", prop("string", "File path (absolute or relative to your working directory)") },
			{ "note", prop("string", "One line: what changed and what to look at") } }, { "path" });
		Json files = Json::object({ { "type", "array" }, { "items", std::move(item) }, { "description", "The files to review" } });
		Json input = Json::object({ { "type", "object" },
			{ "properties", Json::object({ { "files", std::move(files) }, { "summary", prop("string", "One line about the whole step") } }) },
			{ "required", Json::array({ "files" }) } });
		list.push(tool("mark_for_review", "Mark for review",
			"Put files at the top of the session's AI CHANGES list in the editor with a review flag and a note, so the user reviews them. Call it "
			"when you finish a step that changed files.",
			std::move(input), false));
	}
	list.push(tool("add_place", "Add place",
		"Add a repository or git worktree you work in to this session's places in the editor (the folder must have its own .git).",
		schema({ { "path", prop("string", "The repository / worktree folder") } }, { "path" }), false));
	{
		Json state = Json::object({ { "type", "string" }, { "enum", Json::array({ "working", "waiting", "done", "error" }) },
			{ "description", "working, waiting (for the user), done or error" } });
		list.push(tool("set_status", "Set status",
			"Show a short status line for this session in the editor (header and session list), e.g. 'running the tests'. Set it "
			"when a long piece of work starts and when it ends.",
			schema({ { "text", prop("string", "A few words") }, { "state", std::move(state) } }, { "text" }), false));
	}
	{
		Json options = Json::object({ { "type", "array" }, { "items", Json::object({ { "type", "string" } }) },
			{ "description", "Answers the user can pick (optional; they may also type one)" } });
		list.push(tool("ask_user", "Ask the user",
			"Ask the user a question in the editor and wait for the answer (a dialog in front of them). Prefer it to a question "
			"in plain text when you need a decision to go on. Returns the answer, or that they declined / did not answer in time.",
			schema({ { "question", prop("string", "The question") }, { "options", std::move(options) },
				{ "timeout_s", prop("integer", "Seconds to wait (default 600)") } },
				{ "question" }),
			false));
	}
	list.push(tool("run_targets", "Run targets",
		"What can run in the user's places, with its state and ports: Docker Compose services (and the whole project), Go main "
		"packages, Spring Boot apps (Maven / Gradle), [[run]] targets of editor.toml. Read it before run_logs / run_start.",
		schema({}, {}), true));
	list.push(tool("run_logs", "Run logs",
		"The last lines of a target's log (a Compose service's from docker compose logs, a program's as the editor ran it), or of "
		"any Docker container with target \"container:<name>\" (docker_containers lists them). Use it to see why a service fails "
		"(a stack trace, a panic) instead of asking the user to copy it.",
		schema({ { "target", prop("string", "Target id, name or Compose service name (run_targets lists them), or container:<name>") },
			{ "tail", prop("integer", "How many lines, from the end (default 200, at most 2000)") },
			{ "since_seconds", prop("integer", "Only the lines of the last N seconds") },
			{ "grep", prop("string", "Only lines holding this text (any case)") } },
			{ "target" }),
		true));
	list.push(tool("docker_containers", "Docker containers",
		"Every Docker container of the user's machine (docker ps -a): name, image, state and health, ports (http://localhost URLs), "
		"compose project and service, CPU / memory when known, which bot started it. Use it to check what is up after docker "
		"compose up, which one is unhealthy or exited, then run_logs \"container:<name>\" for its log.",
		schema({ { "all", prop("boolean", "Stopped ones too (default true)") }, { "project", prop("string", "Only this compose project") } }, {}),
		true));
	list.push(tool("pipeline_status", "Pipeline status",
		"The CI pipeline of a repository's branch (GitLab through glab, GitHub through gh, as the user is logged in): its stages and "
		"jobs with their state and length, downstream / child pipelines nested under their trigger jobs, the failed jobs with their "
		"ids. Read-only: start pipelines with your own Bash as the user's workflow says.",
		schema({ { "path", prop("string", "A folder of the repository / worktree (default: your working directory)") },
			{ "ref", prop("string", "Branch or tag (default: the checked-out branch)") }, { "pipeline", prop("integer", "A pipeline / run id instead of the newest") } },
			{}),
		true));
	list.push(tool("job_log", "Job log",
		"The end of a CI job's log (ANSI and GitLab section markers stripped) and the file:line errors found in it. Job ids come from "
		"pipeline_status (a downstream pipeline's job: pass its project).",
		schema({ { "job", prop("integer", "The job id") }, { "path", prop("string", "A folder of the repository (default: your working directory)") },
			{ "project", prop("integer", "GitLab: the job's project id when it is another project's (multi-project pipelines)") },
			{ "tail", prop("integer", "How many lines from the end (default 200, at most 3000)") }, { "grep", prop("string", "Only lines holding this text (any case)") } },
			{ "job" }),
		true));
	list.push(tool("mr_list", "Merge requests",
		"Open merge requests (GitLab) / pull requests (GitHub) with their state: draft, approvals, unresolved threads, conflicts, pipeline, "
		"how far behind the target.",
		schema({ { "path", prop("string", "A folder of the repository (default: your working directory)") },
			{ "scope", prop("string", "repo (default): this repository's; mine: the ones I opened; review: waiting for my review") } },
			{}),
		true));
	list.push(tool("mr_detail", "Merge request detail",
		"One merge / pull request: description, approvals, conflicts, pipeline, how far behind, and its review threads (file:line, author, "
		"text, resolved or not). Without iid: the MR of the checked-out branch.",
		schema({ { "path", prop("string", "A folder of the repository (default: your working directory)") }, { "iid", prop("integer", "The MR iid / PR number") } }, {}),
		true));
	list.push(tool("mr_threads", "Merge request threads",
		"Only the unresolved review threads of a merge / pull request (file:line, who, what), to address them. Without iid: the MR of the "
		"checked-out branch.",
		schema({ { "path", prop("string", "A folder of the repository (default: your working directory)") }, { "iid", prop("integer", "The MR iid / PR number") },
			{ "all", prop("boolean", "Resolved ones too") } },
			{}),
		true));
	list.push(tool("run_start", "Run start",
		"Start a target in the editor (docker compose up -d for a service; the program otherwise). Its log follows in the editor.",
		schema({ { "target", prop("string", "Target id or name") }, { "rebuild", prop("boolean", "Compose: build the image again (up --build)") } },
			{ "target" }),
		false));
	list.push(tool("run_stop", "Run stop", "Stop a target the editor runs (docker compose stop for a service).",
		schema({ { "target", prop("string", "Target id or name") } }, { "target" }), false));
	list.push(tool("run_restart", "Run restart",
		"Restart a target after a change (docker compose restart, or up --build with rebuild; a program is stopped and started "
		"again).",
		schema({ { "target", prop("string", "Target id or name") }, { "rebuild", prop("boolean", "Compose: build the image again") } },
			{ "target" }),
		false));
	list.push(tool("remember", "Remember",
		"Keep a short note in a bot's notes file (a fact, a preference, a command that works) so it knows it next time. "
		"One line per call.",
		schema({ { "teammate", prop("string", "The bot's id (\"revi\", \"maestro\")") }, { "text", prop("string", "The note, one line") } },
			{ "teammate", "text" }),
		false));
	{
		Json actions = Json::object({ { "type", "array" }, { "items", Json::object({ { "type", "string" } }) },
			{ "description", "The buttons, e.g. [\"Approve\", \"Approve with changes\"] (default [\"Approve\"]); Decline is always there" } });
		list.push(tool("request_approval", "Request approval",
			"Put a card in the user's \"Waiting for you\" inbox in the editor and wait until they choose (a step of the workflow that "
			"needs a human: approve a plan, a release, a reply to post). Returns the chosen button, that they declined, or that they "
			"did not choose in time. Prefer it to stopping and asking in plain text when the user may be away.",
			schema({ { "title", prop("string", "One line: what to approve") }, { "body", prop("string", "Markdown: the details (a plan, a diff summary, a draft)") },
					   { "actions", std::move(actions) }, { "timeout_s", prop("integer", "Seconds to wait (default 3600)") } },
				{ "title" }),
			false));
	}
	list.push(tool("save_clip", "Save to the session's clips",
		"Keep a piece of text in the session's clips in the editor (a test scenario, a command, an id, a query) so the user copies "
		"it in one click instead of scrolling back. Use it when the user asks to save / keep something for later.",
		schema({ { "text", prop("string", "The text to keep, exactly as it should be copied") },
				   { "label", prop("string", "A short title (optional; the first line otherwise)") } },
			{ "text" }),
		false));
	// the embedded browser (src/browser): the session's own browser tab, else the one in front
	list.push(tool("browser_open", "Browser: open a page",
		"Open a URL in the editor's embedded browser (the tab of your session: created when it has none), e.g. the app's dev "
		"server (http://localhost:4200). On a remote workspace localhost is the remote's (the port is forwarded). Returns the page's "
		"title and its console error / failed request counts once it loaded. Use it to check your change in the running app.",
		schema({ { "url", prop("string", "The URL (localhost:4200 works too)") } }, { "url" }), false));
	list.push(tool("browser_reload", "Browser: reload", "Reload the page of your session's browser tab (after an edit the dev server did not reload).",
		schema({ { "ignore_cache", prop("boolean", "Reload without the cache") } }, {}), false));
	list.push(tool("browser_screenshot", "Browser: screenshot",
		"A PNG of what your session's browser tab shows (or of one element), to verify a visual change.",
		schema({ { "selector", prop("string", "Only this element (a CSS selector)") }, { "full_page", prop("boolean", "The whole page, not only the viewport") } }, {}),
		true));
	list.push(tool("browser_console", "Browser: console",
		"The recent console messages of the page in your session's browser tab: errors and uncaught exceptions with their stack and, "
		"when the page has source maps, the source file:line.",
		schema({ { "level", prop("string", "\"error\": errors and exceptions only (default: everything)") }, { "limit", prop("integer", "How many (default 50)") },
				   { "current_page", prop("boolean", "Only since the page last loaded (default true)") } },
			{}),
		true));
	list.push(tool("browser_network_errors", "Browser: failed requests",
		"The failed requests of the page in your session's browser tab: HTTP status >= 400 and network errors (refused, CORS, DNS).",
		schema({ { "current_page", prop("boolean", "Only since the page last loaded (default true)") } }, {}), true));
	list.push(tool("browser_dom_query", "Browser: query the DOM",
		"The elements a CSS selector matches in the page of your session's browser tab: tag, text, box, visibility, attributes, key styles, HTML.",
		schema({ { "selector", prop("string", "A CSS selector") }, { "limit", prop("integer", "At most this many (default 10)") } }, { "selector" }), true));
	list.push(tool("browser_click", "Browser: click",
		"Click an element of the page (only when the user let agents control the browser; otherwise it says so).",
		schema({ { "selector", prop("string", "A CSS selector") } }, { "selector" }), false));
	list.push(tool("browser_type", "Browser: type",
		"Click an element and type text into it (only when the user let agents control the browser).",
		schema({ { "selector", prop("string", "A CSS selector (an input)") }, { "text", prop("string", "The text") } }, { "selector", "text" }), false));
	// multi-engine orchestration (src/flow, docs/flows.md)
	{
		Json files = Json::object({ { "type", "array" }, { "items", Json::object({ { "type", "string" } }) }, { "description", "Files the bot should start from" } });
		list.push(tool("delegate", "Delegate to a bot",
			"Hand a task to a bot that runs as its own headless session on ITS engine and model (its `engine:` / `model:`: Codex, "
			"Gemini, Claude...), in your working folder (or the worktree given). Its progress shows in the user's chat as that "
			"bot's bubble, in the Background panel and the flow graph; its permissions go through the user's approval rules and "
			"inbox. Returns its final report (with the files it changed, its cost and its STATUS line). For a bot on your own "
			"engine prefer your native Agent tool; use delegate for another engine or model. wait=false returns an id at once "
			"(then delegation_status / delegation_result).",
			schema({ { "teammate", prop("string", "The bot's id (\"revi\", one of the user's bots)") }, { "task", prop("string", "What to do, self-contained") },
					   { "context", prop("string", "What it needs to know: decisions so far, constraints (a summary, not the transcript)") },
					   { "files", std::move(files) }, { "wait", prop("boolean", "Wait for the report (default true)") },
					   { "timeout_s", prop("integer", "Seconds to wait at most (default 3600); it keeps running after") },
					   { "engine", prop("string", "Override the bot's engine (\"codex\")") }, { "model", prop("string", "Override its model (\"astra\")") },
					   { "worktree", prop("string", "A worktree / folder to work in instead of yours") },
					   { "stage", prop("string", "The stage of the user's workflow this is for (\"review\"): its engine / model, when the user set one, apply") },
					   { "report", Json::object({ { "type", "string" }, { "enum", Json::array({ "auto", "full", "light" }) },
									   { "description", "The report it is asked for: \"full\" (Summary / Files changed / Risks / Open questions + STATUS), "
														"\"light\" (a natural answer + STATUS, sections only when they apply), \"auto\" (default: light for "
														"a question with no files and no worktree)" } }) } },
				{ "teammate", "task" }),
			false));
	}
	list.push(tool("delegation_status", "Delegation status", "Where a delegation (delegate with wait=false) is: running / done, its current step, elapsed time.",
		schema({ { "id", prop("string", "The delegation id (\"d3\")") } }, { "id" }), true));
	list.push(tool("delegation_result", "Delegation result",
		"The report of a delegation; waits for it to end (default), or says it still runs with wait=false.",
		schema({ { "id", prop("string", "The delegation id") }, { "wait", prop("boolean", "Wait until it ends (default true)") },
				   { "timeout_s", prop("integer", "Seconds to wait at most (default 3600)") } },
			{ "id" }),
		true));
	list.push(tool("delegation_cancel", "Cancel a delegation", "Stop a delegation that runs (its session is stopped).",
		schema({ { "id", prop("string", "The delegation id") } }, { "id" }), false));
	list.push(tool("run_flow", "Run a flow",
		"Run one of the user's declarative flows (.odin/flows/*.yml, their own and the built-in templates: feature, compare-plans, "
		"dual-review, bugfix) on a task: steps on several bots / engines, review loops, parallel fan-outs, approval gates. "
		"Without a name: the list of flows.",
		schema({ { "flow", prop("string", "The flow's name") }, { "input", prop("string", "The task / input of the flow") },
				   { "wait", prop("boolean", "Wait until the flow ends (default false: its id at once; the graph shows it)") },
				   { "timeout_s", prop("integer", "Seconds to wait at most with wait (default 7200)") } },
			{}),
		false));
	// the workspace's index (features/index_search): what Search in Files and quick open look in, in the search scope
	list.push(tool("search", "Search the workspace",
		"Search the text of the workspace's files as Odin indexes them: only the folders in the user's search scope, never .git, "
		"node_modules, build output and the like. Faster and smaller than grep / find over the whole tree: use it to find code. "
		"Returns \"path:line: text\" lines (context lines \"path-line- text\"), paths relative to your working directory (else "
		"absolute), capped; when there are more it says how many: narrow the query with path / glob.",
		schema({ { "query", prop("string", "The text to find (a regular expression with regex: true)") },
				   { "regex", prop("boolean", "query is a regular expression (ECMAScript)") },
				   { "case_sensitive", prop("boolean", "Match case (default false)") },
				   { "path", prop("string", "Only under this folder (absolute, or relative to your working directory)") },
				   { "glob", prop("string", "Only files matching these globs, comma-separated (\"*.go\", \"src/**/*.ts, !*_test.go\")") },
				   { "max_results", prop("integer", "Matches shown at most (default 50)") },
				   { "context", prop("integer", "Lines of context around each match (default 1)") } },
			{ "query" }),
		true));
	list.push(tool("find_files", "Find files",
		"Find files of the workspace by name, fuzzy as the editor's quick open (\"usrctl\" finds user_controller.go), in the user's "
		"search scope only. Returns paths, best first.",
		schema({ { "query", prop("string", "Part of a file name or path") }, { "path", prop("string", "Only under this folder") },
				   { "max_results", prop("integer", "Paths at most (default 30)") } },
			{ "query" }),
		true));
	// the app itself (the Odin Assistant uses them: src/assistant, docs/features.md): the search scope,
	// the palette's commands, git's and the app's views
	list.push(tool("search_scope_get", "Search scope",
		"Which folders of the workspace are searched (quick open, Search in Files, symbol search, @file mentions, the explorer's filter): "
		"the rules, the top folders in scope and the excluded ones. Everything is searched when no rule is set.",
		schema({}, {}), true));
	{
		auto list_of = [](const char* description) {
			return Json::object({ { "type", "array" }, { "items", Json::object({ { "type", "string" } }) }, { "description", description } });
		};
		list.push(tool("search_scope_set", "Set the search scope",
			"Narrow or widen what the editor searches (the File Explorer's folder checkboxes): folders out of scope are not indexed nor "
			"searched, and stay in the tree dimmed. Each entry is a folder path (relative to the workspace, or absolute), a glob "
			"(\"*-worker\") or a word that matches every folder whose name holds it, accents and case ignored (\"apuracao\" matches "
			"\"apuracao-api\" and \"Apuração\"). Applied in order: reset, only, exclude, include. The user can undo it.",
			schema({ { "only", list_of("Search only these folders (everything else excluded)") }, { "include", list_of("Folders to search again") },
					   { "exclude", list_of("Folders to leave out") }, { "reset", prop("boolean", "Search every folder again (before the others)") } },
				{}),
			false));
	}
	list.push(tool("editor_commands", "Editor commands",
		"The commands of the editor's palette: id, title, shortcut; asks_first on those that quit, delete, reset or discard. Filter with "
		"query (a word of the id or title).",
		schema({ { "query", prop("string", "Only commands whose id or title holds this") } }, {}), true));
	list.push(tool("run_editor_command", "Run an editor command",
		"Run a command of the editor's palette by its id (editor_commands lists them; commands take no arguments). One that quits, "
		"deletes, resets or discards asks the user first and says whether they let it run.",
		schema({ { "id", prop("string", "The command id (\"view.wrap\")") }, { "args", Json::object({ { "type", "object" }, { "description", "Unused: palette commands take none" } }) } },
			{ "id" }),
		false));
	{
		Json view = Json::object({ { "type", "string" }, { "enum", Json::array({ "merge", "studio", "conflicts", "history" }) },
			{ "description", "merge: the conflict resolver of the merge in progress (Git Studio otherwise); conflicts: the list of conflicted files; studio: Git Studio; history: the commit graph" } });
		list.push(tool("open_git", "Open git",
			"Open git's views for a repository, found by its name (repo) and / or a branch it has (checked out first): "
			"\"the merge of branch feature/x\" -> view merge, branch feature/x. Looked for in the workspace, else in every workspace "
			"the editor knows (that workspace opens first: it works with no folder open). Without repo or branch: the current "
			"repository. Several fit: they are listed, ask the user which.",
			schema({ { "view", std::move(view) }, { "branch", prop("string", "A branch: the repository that has it (checked out, else a local branch)") },
					   { "repo", prop("string", "A repository's folder name (or part of it), or its path") } },
				{ "view" }),
			true));
	}
	list.push(tool("open_view", "Open a view",
		"Open one of the editor's views: pipelines, merge_requests, containers, run, board, background, inbox, routines, team, flows, hub, "
		"engines, connectors, skills, search, explorer, git, terminal, sessions, shortcuts, settings, or settings:<section> (editor, appearance, "
		"keymap, shortcuts, files, git, ai, sessions, panels, remote, privacy, account).",
		schema({ { "name", prop("string", "The view (\"pipelines\", \"settings:ai\")") } }, { "name" }), true));
	list.push(tool("open_workspace", "Open a workspace",
		"Open a folder or workspace in the editor (it replaces the one open; unsaved files are asked about): a known workspace by its "
		"name (\"billing\": the folders the editor opened before) or a path (a folder, a .ced-workspace file). Without arguments: the "
		"known workspaces. Several fit: they are listed, ask the user which.",
		schema({ { "name", prop("string", "A known workspace's folder name (or part of it)") }, { "path", prop("string", "A folder or workspace file") } }, {}),
		false));
	// the team and the workflow (the Odin Assistant: "põe o Maestro no Opus", "substitui o Revi pelo agy no review"):
	// names, engines and models are found tolerantly; changes show the user a diff to approve, with Undo after
	list.push(tool("team_list", "Team",
		"The bots (Odin's team: Maestro, its specialists, the user's / project's / plugins' bots): id, name, role, source "
		"(odin, built-in, user, project, plugin), enabled, engine and model as set (\"\" = the session's / the engine's default) and "
		"effective, tools, skills (the ones it relies on) and skill_warnings (a skill its engine lacks).",
		schema({}, {}), true));
	list.push(tool("engines_list", "Engines",
		"The AI engines Odin can run (claude, codex, agy = Antigravity, opencode, kiro...): installed, logged in, and their models "
		"(value + label, as the engine listed them). refresh asks the engines again in the background (cheap; call again after).",
		schema({ { "engine", prop("string", "Only this engine (\"agy\", \"codex\")") }, { "refresh", prop("boolean", "Ask the engines for their models again") } }, {}),
		true));
	{
		Json tools_list = Json::object({ { "type", "array" }, { "items", Json::object({ { "type", "string" } }) },
			{ "description", "Its tools (Read, Grep, Glob, Edit, Write, Bash, WebFetch, WebSearch, Agent); [\"all\"] every tool" } });
		Json skills_list = Json::object({ { "type", "array" }, { "items", Json::object({ { "type", "string" } }) },
			{ "description", "The skills it relies on (names of its engine's skills: engine_setup_get lists them); [] none" } });
		list.push(tool("teammate_set", "Change a bot",
			"Change a bot: where it runs (engine, model), on / off in Maestro's roster, its role, description, tools or skills. id may be its "
			"name (\"Revi\"); engine a name (\"agy\", \"antigravity\", \"codex\"; \"default\" = the session's); model as said (\"gemini low\", "
			"\"Opus 5.5\"; \"default\"): the closest of the engine's models, or the candidates when several fit. The user approves the diff "
			"first (the call waits); Odin's bots are saved in their file, the user's own bots get an Odin override (their file is "
			"never rewritten unless write_file is true, after the user said yes to it).",
			schema({ { "id", prop("string", "The bot (id or name)") }, { "engine", prop("string", "The engine its sessions run on") },
					   { "model", prop("string", "The model") }, { "enabled", prop("boolean", "In Maestro's roster") },
					   { "role", prop("string", "A few words") }, { "description", prop("string", "What it does and when to use it") },
					   { "tools", tools_list }, { "skills", skills_list }, { "write_file", prop("boolean", "A user / project bot: rewrite its own agent file too (ask the user first)") } },
				{ "id" }),
			false));
		list.push(tool("teammate_create", "Create a bot",
			"Add a bot to Odin's team (saved in Odin's teammates folder): name, role, description (what it does and when to use it: "
			"agents read it), its instructions (optional: a short default), engine and model, tools (default Read, Grep, Glob), skills, a mascot "
			"and color (optional). The form's checks apply; the user approves first.",
			schema({ { "name", prop("string", "\"Testa Codex\"") }, { "role", prop("string", "\"testes\"") },
					   { "description", prop("string", "What it does and when to use it (40+ characters)") },
					   { "instructions", prop("string", "Its system prompt (optional)") }, { "engine", prop("string", "The engine") },
					   { "model", prop("string", "The model") }, { "tools", tools_list }, { "skills", skills_list }, { "mascot", prop("string", "A mascot id or animal (optional)") },
					   { "color", prop("string", "#rrggbb (optional)") }, { "emoji", prop("string", "How it signs (optional)") } },
				{ "name", "role", "description" }),
			false));
	}
	list.push(tool("workflow_get", "Workflow",
		"The user's workflow as Odin keeps it (the Team window's Workflow form): its stages in order (name, bots (its agents field), the engine / model "
		"the stage runs on, the loop and its rounds), the status words, who commits. Read it before workflow_set.",
		schema({}, {}), true));
	{
		Json op = Json::object({ { "type", "object" },
			{ "description",
				"{op: \"replace_agent\", stage?, agent, with? (a bot), engine?, model?} | {op: \"add_agent\"|\"remove_agent\", stage, agent} | "
				"{op: \"add_stage\", name, agents?, engine?, model?, loop_with?, max_rounds?, position?|after?} | {op: \"remove_stage\", stage} | "
				"{op: \"rename_stage\", stage, to} | {op: \"move_stage\", stage, position|after|before} | {op: \"set_stage\", stage, engine?, model?, "
				"agents?, loop_with?, max_rounds?} | {op: \"set_vocab\", ok?, warn?, error?} | {op: \"set\", summary?, who_commits?, human_contact?}. "
				"stage: its name (or 1-based number); engine \"default\" / model \"default\" clear the stage's." } });
		Json ops = Json::object({ { "type", "array" }, { "items", std::move(op) }, { "description", "The edits, applied in order (all or none)" } });
		Json stages = Json::object({ { "type", "array" }, { "items", Json::object({ { "type", "object" } }) },
			{ "description", "Instead of ops: the whole list of stages [{name, agents, engine?, model?, loop_with?, max_rounds?}]" } });
		list.push(tool("workflow_set", "Change the workflow",
			"Change the user's workflow: edits (ops) or the whole list of stages. A stage's engine / model is where that stage's work runs "
			"(\"review on Antigravity gemini-4-hydrogen-low\"); its agents are bots (names work). Two reviewers on two engines: two stages. "
			"The user approves the diff first (the call waits); Undo after.",
			schema({ { "ops", std::move(ops) }, { "stages", std::move(stages) },
					   { "status_vocab", Json::object({ { "type", "object" }, { "description", "{ok: [...], warn: [...], error: [...]}" } }) },
					   { "summary", prop("string", "2-4 lines") }, { "who_commits", prop("string", "Who commits") } },
				{}),
			false));
	}
	// each engine's own setup (engine/engine_setup): read, and MCP servers added / removed through the engine's CLI
	list.push(tool("engine_setup_get", "Engine setup",
		"One engine's own setup as Odin sees it: installed / logged in, its models, its MCP servers (name, transport, command or URL, "
		"scope, on / off, status), its own agents and skills, what Odin installs into it (the Claude plugin, Odin's MCP server) and "
		"the permission mode its new sessions start in. A section the engine does not have says supported: false. engine: claude, "
		"codex, agy (Antigravity), kiro, opencode.",
		schema({ { "engine", prop("string", "The engine (\"codex\", \"agy\", \"claude\")") } }, { "engine" }), true));
	{
		Json args = Json::object({ { "type", "array" }, { "items", Json::object({ { "type", "string" } }) }, { "description", "The command's arguments" } });
		Json env = Json::object({ { "type", "object" }, { "description", "Environment variables of a stdio server {\"KEY\": \"value\"}" } });
		list.push(tool("engine_mcp_add", "Add an MCP server to an engine",
			"Add an MCP server to an engine's own configuration through its CLI (claude mcp add, codex mcp add, agy mcp add, kiro-cli "
			"mcp add); engines without such a CLI (OpenCode, the Gemini CLI) say so. A stdio server: command + args (+ env); an http "
			"server: command is its URL. scope: the engine's (claude: user, project, local; kiro: global, workspace; codex, agy: "
			"global). The user approves first (the call waits); Undo removes it again.",
			schema({ { "engine", prop("string", "The engine") }, { "name", prop("string", "The server's name (letters, digits, - _ .)") },
					   { "command", prop("string", "The program that starts it, or its URL") }, { "args", std::move(args) }, { "env", std::move(env) },
					   { "scope", prop("string", "Where it goes (the engine's first scope when left out)") } },
				{ "engine", "name", "command" }),
			false));
	}
	list.push(tool("engine_mcp_remove", "Remove an MCP server from an engine",
		"Remove an MCP server from an engine's own configuration through its CLI (engine_setup_get lists them; a plugin's server is "
		"not removed on its own). The user approves first (the call waits).",
		schema({ { "engine", prop("string", "The engine") }, { "name", prop("string", "The server's name") },
				   { "scope", prop("string", "Its scope, when two scopes have one of that name") } },
			{ "engine", "name" }),
		false));
	agentmsg::add_tools(list); // agent-to-agent messages and queues (src/agentmsg)
	return Json::object({ { "tools", std::move(list) } });
}

Json Server::wait_for(const std::string& method, const std::string& id, int timeout_s, const Json& progress_token, const Json& base) {
	const auto start = std::chrono::steady_clock::now();
	for (int round = 1;; ++round) {
		Json params = base;
		params.set("id", id);
		params.set("timeout_s", 25);
		std::string error;
		const auto r = editor_.call(method, params, error);
		if (!r) return text_result("Odin: " + (error.empty() ? std::string("no answer") : error), true);
		if ((*r)["done"].as_bool()) return text_result((*r)["text"].as_string(), (*r)["is_error"].as_bool());
		const auto waited = std::chrono::duration_cast<std::chrono::seconds>(std::chrono::steady_clock::now() - start).count();
		if (waited >= timeout_s)
			return text_result(std::format("{} still runs after {}s ({}). It goes on: ask delegation_result / delegation_status with id {} later.", id, waited,
								   (*r)["text"].as_string(), id),
				false);
		// a keepalive: the client sees progress (and resets its timeout when it does)
		if (notify && !progress_token.is_null()) {
			Json p = Json::object({ { "progressToken", progress_token }, { "progress", round } });
			if (const std::string& step = (*r)["text"].as_string(); !step.empty()) p.set("message", step);
			notify(Json::object({ { "jsonrpc", "2.0" }, { "method", "notifications/progress" }, { "params", std::move(p) } }).dump());
		}
	}
}

Json Server::call_tool(const std::string& name, const Json& arguments, const Json& progress_token) {
	static const std::array<const char*, 52> known = { "search", "find_files", "engine_setup_get", "engine_mcp_add", "engine_mcp_remove", "team_list", "engines_list", "workflow_get", "teammate_set", "teammate_create", "workflow_set", "search_scope_get", "search_scope_set", "editor_commands", "run_editor_command", "open_git", "open_view", "open_workspace", "delegate", "delegation_status", "delegation_result", "delegation_cancel", "run_flow", "request_approval", "editor_state", "open_file", "show_diff", "mark_for_review", "add_place", "set_status",
		"ask_user", "run_targets", "run_logs", "docker_containers", "pipeline_status", "job_log", "mr_list", "mr_detail", "mr_threads", "run_start",
		"run_stop", "run_restart", "remember", "save_clip", "browser_open", "browser_reload", "browser_screenshot", "browser_console",
		"browser_network_errors", "browser_dom_query", "browser_click", "browser_type" };
	bool found = agentmsg::is_tool(name);
	for (const char* k : known) found = found || name == k;
	if (!found) return text_result("Unknown tool: " + name, true);
	Json params = arguments.is_object() ? arguments : Json::object();
	// which session asks: set by the editor when it started Claude; the folder otherwise
	if (!session_key_.empty()) params.set("session", session_key_);
	if (!cwd_.empty()) params.set("cwd", cwd_);
	std::string error;
	if (name == "delegation_result") {
		const int timeout = std::clamp(params["timeout_s"].as_int(3600), 1, 24 * 3600);
		if (!params["wait"].as_bool(true)) {
			Json p = params;
			p.set("timeout_s", 0);
			const auto r = editor_.call("delegation_wait", p, error);
			if (!r) return text_result("Odin: " + (error.empty() ? std::string("no answer") : error), true);
			return text_result((*r)["text"].as_string(), (*r)["is_error"].as_bool());
		}
		return wait_for("delegation_wait", params["id"].as_string(), timeout, progress_token, params);
	}
	const auto result = editor_.call(name, params, error);
	if (!result) return text_result("Odin: " + (error.empty() ? std::string("no answer") : error), true);
	// delegate / run_flow: started; with wait, the report when it ends
	if ((name == "delegate" && params["wait"].as_bool(true)) || (name == "run_flow" && params["wait"].as_bool(false))) {
		const std::string id = (*result)["id"].as_string();
		if (!id.empty()) {
			const int timeout = std::clamp(params["timeout_s"].as_int(name == "delegate" ? 3600 : 7200), 1, 24 * 3600);
			return wait_for(name == "delegate" ? "delegation_wait" : "flow_wait", id, timeout, progress_token, params);
		}
	}
	// a picture (browser_screenshot): an image block, its caption after it
	if ((*result)["image"].is_string()) {
		Json content = Json::array({ Json::object({ { "type", "image" }, { "data", (*result)["image"].as_string() },
			{ "mimeType", (*result)["mime"].as_string_or("image/png") } }) });
		if ((*result)["text"].is_string()) content.push(Json::object({ { "type", "text" }, { "text", (*result)["text"].as_string() } }));
		return Json::object({ { "content", std::move(content) }, { "isError", false } });
	}
	if ((*result)["text"].is_string()) return text_result((*result)["text"].as_string(), (*result)["is_error"].as_bool());
	return text_result(result->dump(), false);
}

std::optional<std::string> Server::handle(std::string_view line) {
	const auto message = Json::parse(line);
	if (!message || !message->is_object()) return error_response(Json(), -32700, "Parse error").dump();
	const Json& msg = *message;
	const std::string method = msg["method"].as_string();
	const bool is_request = msg.has("id") && !msg["id"].is_null();
	if (!is_request) return std::nullopt; // notifications (initialized, cancelled) and stray responses
	const Json id = msg["id"];
	const Json& params = msg["params"];
	if (method == "initialize") {
		const std::string asked = params["protocolVersion"].as_string();
		std::string version = kVersions[0];
		for (const char* v : kVersions) {
			if (asked == v) version = v;
		}
		return response(id, Json::object({ { "protocolVersion", version },
					   { "capabilities", Json::object({ { "tools", Json::object({ { "listChanged", false } }) } }) },
					   { "serverInfo", Json::object({ { "name", kServerName }, { "version", kServerVersion } }) },
					   { "instructions", "Odin is the editor the user is looking at. Tools to work with it: mark files for review, "
										 "open a file at a range, show a status, ask a question in a dialog, search the workspace's code (search, "
										 "find_files: only the folders in the user's search scope)." } }))
			.dump();
	}
	if (method == "ping") return response(id, Json::object()).dump();
	if (method == "tools/list") return response(id, tools()).dump();
	if (method == "tools/call") {
		if (!params["name"].is_string()) return error_response(id, -32602, "tools/call needs a tool name").dump();
		return response(id, call_tool(params["name"].as_string(), params["arguments"], params["_meta"]["progressToken"])).dump();
	}
	return error_response(id, -32601, "Method not found: " + method).dump();
}

namespace {

// the real link: the editor over IPC (connected at the first call, again after a restart)
class IpcLink final : public EditorLink {
public:
	std::optional<Json> call(const std::string& method, const Json& params, std::string& error) override {
		const std::string endpoint = ipc::find_endpoint();
		if (endpoint.empty()) {
			error = "the editor is not running (no ODIN_IPC and no current.json)";
			return std::nullopt;
		}
		if (!client_ || client_->endpoint() != endpoint) client_ = std::make_unique<ipc::Client>(endpoint);
		return client_->call(method, params, error);
	}

private:
	std::unique_ptr<ipc::Client> client_;
};

} // namespace

int run_stdio() {
#ifdef _WIN32
	// a GUI program started with pipes: binary mode, no "\r\n" translation
	_setmode(_fileno(stdin), _O_BINARY);
	_setmode(_fileno(stdout), _O_BINARY);
#endif
	std::ios::sync_with_stdio(false);
	IpcLink link;
	std::string session;
	if (const char* s = brand::env(ipc::kSessionName); s && *s) session = s;
	std::error_code error;
	const std::string cwd = std::filesystem::current_path(error).generic_string();
	Server server(link, session, error ? std::string() : cwd);
	server.notify = [](const std::string& line) {
		std::fwrite(line.data(), 1, line.size(), stdout);
		std::fputc('\n', stdout);
		std::fflush(stdout);
	};
	std::string line;
	while (std::getline(std::cin, line)) {
		if (!line.empty() && line.back() == '\r') line.pop_back();
		if (line.empty()) continue;
		if (const auto out = server.handle(line)) {
			std::fwrite(out->data(), 1, out->size(), stdout);
			std::fputc('\n', stdout);
			std::fflush(stdout);
		}
	}
	return 0;
}

} // namespace ed::mcp
