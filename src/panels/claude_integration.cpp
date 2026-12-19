#include "panels/claude_integration.hpp"
#include "core/brand.hpp"

#include "core/files.hpp"
#include "core/json.hpp"
#include "core/process.hpp"
#include "engine/engine.hpp"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <ctime>
#include <format>

namespace ed::panels {

namespace {

fs::path state_file() { return files::config_dir() / "claude-integration.json"; }

std::string json_string(std::string_view text) {
	std::string out;
	append_quoted(out, text);
	return out;
}

#ifdef _WIN32
// PowerShell: reads the hook's JSON from stdin, appends one line; never fails the hook
constexpr const char* kScript = R"PS(# Odin: one line per Claude Code hook call, for the editor's "Claude" panel.
param([string]$Event = "")
$ErrorActionPreference = "SilentlyContinue"
try {
	$raw = [Console]::In.ReadToEnd()
	$hook = $raw | ConvertFrom-Json
	$message = ""
	if ($hook.message) { $message = [string]$hook.message }
	elseif ($hook.last_assistant_message) { $message = [string]$hook.last_assistant_message }
	if ($message.Length -gt 200) { $message = $message.Substring(0, 200) }
	$name = $Event
	if (-not $name) { $name = [string]$hook.hook_event_name }
	$line = [ordered]@{
		session = [string]$hook.session_id
		cwd = [string]$hook.cwd
		event = $name
		time = (Get-Date).ToUniversalTime().ToString("yyyy-MM-ddTHH:mm:ssZ")
		message = $message
	} | ConvertTo-Json -Compress
	$utf8 = New-Object System.Text.UTF8Encoding $false
	$log = "@LOG@"
	# the editor that started this Claude says where its log is
	if ($env:ODIN_EVENTS) { $log = $env:ODIN_EVENTS }
	elseif ($env:CUSTOM_EDITOR_EVENTS) { $log = $env:CUSTOM_EDITOR_EVENTS }
	[System.IO.File]::AppendAllText($log, $line + "`n", $utf8)
} catch { }
exit 0
)PS";
#endif
// POSIX sh with sed only (no jq, no node): the values are taken as they are escaped in
// the hook's JSON, so the line written is JSON too (also the scripts of a remote's plugin)
constexpr const char* kScriptSh = R"SH(#!/bin/sh
# Odin: one line per Claude Code hook call, for the editor's "Claude" panel.
event="$1"
input=$(cat 2>/dev/null)
field() {
	printf '%s' "$input" | tr '\n' ' ' | sed -n -E "s/.*\"$1\"[[:space:]]*:[[:space:]]*\"(([^\"\\\\]|\\\\.)*)\".*/\\1/p" | head -n 1
}
session=$(field session_id)
cwd=$(field cwd)
[ -z "$event" ] && event=$(field hook_event_name)
message=$(field message)
[ -z "$message" ] && message=$(field last_assistant_message)
# at most 200 characters, never ending inside an escape
message=$(printf '%s' "$message" | cut -c1-200 | sed -E 's/\\u[0-9a-fA-F]{0,3}$//; s/(^|[^\\])(\\\\)*\\$/\1\2/')
time=$(date -u +%Y-%m-%dT%H:%M:%SZ 2>/dev/null)
printf '{"session":"%s","cwd":"%s","event":"%s","time":"%s","message":"%s"}\n' \
	"$session" "$cwd" "$event" "$time" "$message" >> "${ODIN_EVENTS:-${CUSTOM_EDITOR_EVENTS:-@LOG@}}" 2>/dev/null
exit 0
)SH";
#ifndef _WIN32
constexpr const char* kScript = kScriptSh;
#endif

#ifdef _WIN32
// SessionStart: the context, only while an editor runs (its endpoint in the environment, or current.json)
constexpr const char* kSessionScript = R"PS(# Odin: tells Claude that the editor is attached (SessionStart).
$ErrorActionPreference = "SilentlyContinue"
try { [Console]::In.ReadToEnd() | Out-Null } catch { }
if (-not $env:ODIN_IPC -and -not $env:CUSTOM_EDITOR_IPC -and -not (Test-Path -LiteralPath "@CURRENT@")) { exit 0 }
$utf8 = New-Object System.Text.UTF8Encoding $false
[Console]::OutputEncoding = $utf8
[Console]::Out.Write([System.IO.File]::ReadAllText("@CONTEXT@", $utf8))
exit 0
)PS";
#endif
constexpr const char* kSessionScriptSh = R"SH(#!/bin/sh
# Odin: tells Claude that the editor is attached (SessionStart).
cat >/dev/null 2>&1
[ -n "$ODIN_IPC" ] || [ -n "$CUSTOM_EDITOR_IPC" ] || [ -f "@CURRENT@" ] || exit 0
cat "@CONTEXT@" 2>/dev/null
exit 0
)SH";
#ifndef _WIN32
constexpr const char* kSessionScript = kSessionScriptSh;
#endif

std::string replace_all(std::string text, std::string_view what, std::string_view with) {
	for (size_t at = 0; (at = text.find(what, at)) != std::string::npos; at += with.size()) text.replace(at, what.size(), with);
	return text;
}

// The script by its absolute path in the editor's own copy of the plugin (<config>/claude-plugin),
// forward slashes: the same text works in Git Bash, cmd and PowerShell. ${CLAUDE_PLUGIN_ROOT} is
// not used: Claude Code leaves it to the shell to expand, and on Windows the hooks run in a shell
// (PowerShell, cmd) where "${CLAUDE_PLUGIN_ROOT}" is no environment variable: the script was
// never found and no event was ever written.
std::string hook_command(const char* event, const char* name = "event") {
#ifdef _WIN32
	const std::string script = files::generic(plugin_root() / kPlugin / "hooks" / (std::string(name) + ".ps1"));
	return std::format("powershell.exe -NoProfile -NonInteractive -ExecutionPolicy Bypass -File \"{}\" {}", script, event);
#else
	const std::string script = files::generic(plugin_root() / kPlugin / "hooks" / (std::string(name) + ".sh"));
	return std::format("sh \"{}\" {}", script, event);
#endif
}

fs::path context_file() { return plugin_root() / kPlugin / "hooks" / "session-context.json"; }

ProcessResult run_claude(const std::vector<std::string>& args, std::string& log) {
	std::vector<std::string> argv = { "claude" };
	argv.insert(argv.end(), args.begin(), args.end());
	std::string line;
	for (const auto& a : argv) line += (line.empty() ? "" : " ") + a;
	const ProcessResult r = Process::run(argv, files::home());
	log += std::format("$ {}\n{}{}(exit {})\n", line, r.out, r.err, r.started ? r.exit_code : -1);
	return r;
}

// the plugin of before the rename, where Claude Code still has it: uninstalled with its CLI (its
// marketplace was the editor's own folder: removed too), after the new one is in. `claude` runs
// the CLI (locally or on a remote host); `cache`: Claude Code's cached copy, the editor's to remove.
void remove_legacy_plugin(const std::string& marketplaces, const std::function<ProcessResult(std::vector<std::string>)>& claude,
	const std::function<void(const std::string&)>& remove_cache) {
	if (!cli_lists(marketplaces, kLegacyMarketplace)) return;
	claude({ "plugin", "uninstall", std::format("{}@{}", kLegacyPlugin, kLegacyMarketplace), "--scope", "user" });
	claude({ "plugin", "marketplace", "remove", kLegacyMarketplace });
	if (remove_cache) remove_cache(kLegacyMarketplace);
}

} // namespace

bool cli_lists(const std::string& output, std::string_view name) {
	size_t at = 0;
	while (at <= output.size()) {
		size_t end = output.find('\n', at);
		if (end == std::string::npos) end = output.size();
		std::string_view line(output.data() + at, end - at);
		// the bullet ("❯ ", "* ", "- ") and the indentation before the name
		size_t i = 0;
		while (i < line.size() && !std::isalnum(static_cast<unsigned char>(line[i]))) ++i;
		line.remove_prefix(i);
		size_t j = 0;
		while (j < line.size() && line[j] != ' ' && line[j] != '\t' && line[j] != '(' && line[j] != '@' && line[j] != '\r') ++j;
		if (line.substr(0, j) == name) return true;
		at = end + 1;
	}
	return false;
}

fs::path events_log() { return files::config_dir() / "claude-events.jsonl"; }
fs::path plugin_root() { return files::config_dir() / "claude-plugin"; }

std::string hook_script() {
	std::string log = files::generic(events_log());
#ifdef _WIN32
	log = replace_all(log, "/", "\\");
#endif
	return replace_all(kScript, "@LOG@", log);
}

std::string session_context() {
	return "Odin (the editor) is attached to this Claude Code session: the user reviews your work in it. Its MCP tools (server "
		   "\"odin\"):\n"
		   "- mark_for_review: when you finish a step that changed files, list them with a one-line note each.\n"
		   "- set_status: at the start and at the end of long work (a few words; state working/waiting/done/error).\n"
		   "- open_file: when you hand work back, open the most relevant place (path + line range).\n"
		   "- ask_user: for a decision you need to go on (a dialog in the editor; it waits for the answer); request_approval: a step "
		   "that needs the user's approval while they may be away (a card in their inbox; it waits).\n"
		   "- editor_state: what the user has open and selected; show_diff when useful; search / find_files: find code (text or regex, "
		   "file names) in the folders of the user's search scope only, no build output: prefer them to grep / find over a big tree.\n"
		   "- add_place: when you create or start working in a git worktree or another repository outside the session folder, "
		   "call it with its path (the editor shows it to the user).\n"
		   "- run_targets / run_logs / run_start / run_stop / run_restart: the services and programs the user runs in the editor "
		   "(Docker Compose, Go, Spring Boot): read a failing service's log yourself instead of asking for it; restart it after a fix.\n"
		   "- docker_containers: every Docker container of the machine (state, health, ports, compose project); after docker compose "
		   "up / docker run, check which one is unhealthy or exited, then run_logs with target \"container:<name>\" for its log.\n"
		   "- pipeline_status / job_log / mr_list / mr_detail / mr_threads (read-only): a branch's CI pipeline (GitLab / GitHub, nested "
		   "downstream pipelines), a job's log with its file:line errors, merge requests and their review threads: read them yourself after a push.\n"
		   "- save_clip: when the user asks to keep something (test scenarios, a command, an id), save each piece as its own clip.\n"
		   "Keep calls cheap: one mark_for_review per step, not per file.";
}

std::string session_start_script() {
	std::string current = files::generic(files::config_dir() / "ipc" / "current.json");
	std::string context = files::generic(context_file());
#ifdef _WIN32
	current = replace_all(current, "/", "\\");
	context = replace_all(context, "/", "\\");
#endif
	return replace_all(replace_all(kSessionScript, "@CURRENT@", current), "@CONTEXT@", context);
}

std::string mcp_json(const fs::path& exe) {
	Json args = Json::array();
	args.push("--mcp");
	Json server = Json::object({ { "command", files::generic(exe) }, { "args", std::move(args) } });
	return Json::object({ { "mcpServers", Json::object({ { "odin", std::move(server) } }) } }).dump() + "\n";
}

std::string mcp_json(const fs::path& exe, std::string_view name, const std::vector<std::string>& env) {
	Json args = Json::array();
	args.push("--mcp");
	Json server = Json::object({ { "command", files::generic(exe) }, { "args", std::move(args) } });
	Json vars = Json::object();
	for (const std::string& e : env) {
		const size_t eq = e.find('=');
		if (eq != std::string::npos && eq > 0) vars.set(e.substr(0, eq), e.substr(eq + 1));
	}
	if (vars.size() > 0) server.set("env", std::move(vars));
	return Json::object({ { "mcpServers", Json::object({ { std::string(name), std::move(server) } }) } }).dump() + "\n";
}

bool integration_serves(const IntegrationState& state, const fs::path& exe) {
	return state.installed && state.version == kPluginVersion && files::same_path(fs::path(state.exe), exe);
}

bool integration_outdated(const IntegrationState& state) {
	return state.installed && state.version != kPluginVersion;
}

bool integration_moved(const IntegrationState& state) {
	return state.installed && state.version == kPluginVersion && state.exe != files::generic(files::executable_path());
}

namespace {
std::function<std::vector<std::pair<std::string, std::string>>()> g_plugin_agents;
std::function<std::vector<std::pair<std::string, std::string>>()> g_plugin_skills;
} // namespace

void set_plugin_agents(std::function<std::vector<std::pair<std::string, std::string>>()> provider) { g_plugin_agents = std::move(provider); }

void set_plugin_skills(std::function<std::vector<std::pair<std::string, std::string>>()> provider) { g_plugin_skills = std::move(provider); }

std::string plugin_agents_hash() {
	if (!g_plugin_agents) return {};
	uint64_t h = 1469598103934665603ull;
	for (const auto& [name, text] : g_plugin_agents()) {
		for (char c : name + "\n" + text) h = (h ^ static_cast<unsigned char>(c)) * 1099511628211ull;
	}
	// the skills count too (none: the hash is the agents' alone, as before)
	if (g_plugin_skills) {
		for (const auto& [name, text] : g_plugin_skills()) {
			for (char c : "skills/" + name + "\n" + text) h = (h ^ static_cast<unsigned char>(c)) * 1099511628211ull;
		}
	}
	return std::format("{:016x}", h).substr(0, 8);
}

bool write_plugin_files() {
	const fs::path root = plugin_root();
	const fs::path plugin = root / kPlugin;
	std::error_code error;
	fs::create_directories(root / ".claude-plugin", error);
	fs::create_directories(plugin / ".claude-plugin", error);
	fs::create_directories(plugin / "hooks", error);
	const std::string marketplace = std::format(
		"{{\n  \"name\": \"{}\",\n  \"owner\": {{ \"name\": \"Odin\" }},\n"
		"  \"plugins\": [ {{ \"name\": \"{}\", \"source\": \"./{}\", \"description\": \"Tells Odin when Claude Code sessions finish or wait for you\" }} ]\n}}\n",
		kMarketplace, kPlugin, kPlugin);
	const std::string manifest = std::format(
		"{{\n  \"name\": \"{}\",\n  \"version\": \"{}\",\n  \"description\": \"Odin: the editor's MCP tools for Claude (review, status, questions) and the events of the Claude panel\"\n}}\n",
		kPlugin, plugin_agents_hash().empty() ? std::string(kPluginVersion) : std::string(kPluginVersion) + "+" + plugin_agents_hash());
	auto entry = [](const char* event) {
		return std::format("    \"{}\": [ {{ \"hooks\": [ {{ \"type\": \"command\", \"command\": {} }} ] }} ]", event, json_string(hook_command(event)));
	};
	const std::string session_start = std::format("    \"SessionStart\": [ {{ \"hooks\": [ {{ \"type\": \"command\", \"command\": {} }} ] }} ]",
		json_string(hook_command("SessionStart", "session-start")));
	const std::string hooks = std::format("{{\n  \"hooks\": {{\n{},\n{},\n{},\n{}\n  }}\n}}\n", entry("Stop"), entry("SubagentStop"), entry("Notification"), session_start);
	const std::string context = Json::object({ { "hookSpecificOutput",
		Json::object({ { "hookEventName", "SessionStart" }, { "additionalContext", session_context() } }) } }).dump() + "\n";
	bool ok = files::write(root / ".claude-plugin" / "marketplace.json", marketplace);
	ok = files::write(plugin / ".claude-plugin" / "plugin.json", manifest) && ok;
	ok = files::write(plugin / "hooks" / "hooks.json", hooks) && ok;
	ok = files::write(plugin / ".mcp.json", mcp_json(files::executable_path())) && ok;
	ok = files::write(context_file(), context) && ok;
	// the editor's teammates as the plugin's agents (the ones it no longer has go)
	if (g_plugin_agents) {
		const fs::path agents = plugin / "agents";
		fs::remove_all(agents, error);
		fs::create_directories(agents, error);
		for (const auto& [name, text] : g_plugin_agents()) ok = files::write(agents / name, text) && ok;
	}
	// the editor's own skills (the ones it no longer has go)
	{
		const fs::path skills = plugin / "skills";
		fs::remove_all(skills, error);
		if (g_plugin_skills) {
			for (const auto& [name, text] : g_plugin_skills()) {
				fs::create_directories((skills / name).parent_path(), error);
				ok = files::write(skills / name, text) && ok;
			}
		}
	}
#ifdef _WIN32
	ok = files::write(plugin / "hooks" / "event.ps1", hook_script()) && ok;
	ok = files::write(plugin / "hooks" / "session-start.ps1", session_start_script()) && ok;
#else
	ok = files::write(plugin / "hooks" / "event.sh", hook_script()) && ok;
	ok = files::write(plugin / "hooks" / "session-start.sh", session_start_script()) && ok;
	for (const char* script : { "event.sh", "session-start.sh" })
		fs::permissions(plugin / "hooks" / script, fs::perms::owner_exec | fs::perms::group_exec, fs::perm_options::add, error);
#endif
	return ok;
}

IntegrationState load_integration_state() {
	IntegrationState state;
	std::string text;
	if (!files::read(state_file(), text)) return state;
	if (const auto v = Json::parse(text); v && v->is_object()) {
		state.installed = (*v)["installed"].as_bool();
		state.offered = (*v)["offered"].as_bool();
		state.marketplace_added = (*v)["marketplace_added"].as_bool();
		state.version = (*v)["version"].as_string();
		state.exe = (*v)["exe"].as_string();
		state.attempted = (*v)["attempted"].as_string();
		state.agents = (*v)["agents"].as_string();
	}
	return state;
}

void save_integration_state(const IntegrationState& state) {
	files::write(state_file(), Json::object({ { "installed", state.installed }, { "offered", state.offered },
								   { "marketplace_added", state.marketplace_added }, { "version", state.version }, { "exe", state.exe }, { "attempted", state.attempted }, { "agents", state.agents } })
								   .dump() + "\n");
}

bool install_integration(std::string& log) {
	if (!write_plugin_files()) {
		log += "cannot write the plugin files in " + files::generic(plugin_root()) + "\n";
		return false;
	}
	IntegrationState state = load_integration_state();
	// the local marketplace: added unless Claude Code knows it already
	const ProcessResult list = run_claude({ "plugin", "marketplace", "list" }, log);
	if (!list.started) {
		log += "`claude` was not found on PATH\n";
		return false;
	}
	if (!cli_lists(list.out, kMarketplace)) {
		const ProcessResult add = run_claude({ "plugin", "marketplace", "add", files::generic(plugin_root()) }, log);
		if (add.exit_code != 0) return false;
		state.marketplace_added = true;
	} else {
		run_claude({ "plugin", "marketplace", "update", kMarketplace }, log); // the scripts may have changed
	}
	const std::string id = std::format("{}@{}", kPlugin, kMarketplace);
	const ProcessResult install = run_claude({ "plugin", "install", id, "--scope", "user" }, log);
	state.installed = install.exit_code == 0;
	// already installed: an older copy stays in Claude Code's cache until it is updated
	if (state.installed) run_claude({ "plugin", "update", id, "--scope", "user" }, log);
	if (state.installed) {
		state.version = kPluginVersion;
		state.exe = files::generic(files::executable_path());
		state.agents = plugin_agents_hash();
		// the plugin of before the rename (custom-editor-events@custom-editor) goes
		remove_legacy_plugin(list.out, [&log](std::vector<std::string> args) { return run_claude(args, log); }, [&log](const std::string& name) {
			std::error_code error;
			const fs::path cache = files::home() / ".claude" / "plugins" / "cache" / name;
			if (fs::exists(cache, error)) {
				fs::remove_all(cache, error);
				log += error ? "cannot remove " + files::generic(cache) + ": " + error.message() + "\n" : "removed " + files::generic(cache) + "\n";
			}
		});
	}
	state.offered = true;
	save_integration_state(state);
	return state.installed;
}

bool uninstall_integration(std::string& log) {
	IntegrationState state = load_integration_state();
	const ProcessResult r = run_claude({ "plugin", "uninstall", std::format("{}@{}", kPlugin, kMarketplace), "--scope", "user" }, log);
	if (!r.started) return false;
	bool ok = r.exit_code == 0;
	// Claude Code only marks the plugin's cached copy as orphaned: it is the editor's, removed here
	{
		std::error_code error;
		const fs::path cache = files::home() / ".claude" / "plugins" / "cache" / kMarketplace;
		if (fs::exists(cache, error)) {
			fs::remove_all(cache, error);
			log += error ? "cannot remove " + files::generic(cache) + ": " + error.message() + "\n" : "removed " + files::generic(cache) + "\n";
		}
	}
	if (state.marketplace_added) {
		const ProcessResult rm = run_claude({ "plugin", "marketplace", "remove", kMarketplace }, log);
		ok = ok && rm.exit_code == 0;
		if (rm.exit_code == 0) state.marketplace_added = false;
	}
	// the plugin of before the rename, when it is still there
	if (const ProcessResult list = run_claude({ "plugin", "marketplace", "list" }, log); list.started) {
		remove_legacy_plugin(list.out, [&log](std::vector<std::string> args) { return run_claude(args, log); }, [&log](const std::string& name) {
			std::error_code error;
			fs::remove_all(files::home() / ".claude" / "plugins" / "cache" / name, error);
		});
	}
	if (ok) state.installed = false;
	state.offered = true;
	save_integration_state(state);
	return ok;
}

fs::path integration_offers_file() { return files::config_dir() / "integration-offers.txt"; }

bool integration_offered(std::string_view offers, std::string_view place, std::string_view engine) {
	const std::string line = std::string(place) + "\t" + std::string(engine);
	size_t start = 0;
	while (start < offers.size()) {
		size_t end = offers.find('\n', start);
		if (end == std::string_view::npos) end = offers.size();
		std::string_view l = offers.substr(start, end - start);
		if (!l.empty() && l.back() == '\r') l.remove_suffix(1);
		if (l == line) return true;
		start = end + 1;
	}
	return false;
}

std::string with_integration_offered(std::string offers, std::string_view place, std::string_view engine) {
	if (engine.empty() || integration_offered(offers, place, engine)) return offers;
	if (!offers.empty() && offers.back() != '\n') offers += '\n';
	offers += std::string(place) + "\t" + std::string(engine) + "\n";
	return offers;
}

void append_event(const std::string& session, const std::string& cwd, const std::string& event, std::string message, const std::string& engine) {
	if (message.size() > 200) {
		size_t cut = 200;
		while (cut > 0 && (static_cast<unsigned char>(message[cut]) & 0xC0) == 0x80) --cut;
		message.resize(cut);
	}
	auto time_now = [] {
		const std::time_t t = std::time(nullptr);
		std::tm tm{};
#ifdef _WIN32
		gmtime_s(&tm, &t);
#else
		gmtime_r(&t, &tm);
#endif
		char buf[32];
		std::strftime(buf, sizeof(buf), "%Y-%m-%dT%H:%M:%SZ", &tm);
		return std::string(buf);
	};
	const std::string line = std::format("{{\"session\":{},\"cwd\":{},\"event\":{},\"time\":{},\"message\":{},\"engine\":{},\"source\":\"editor\"}}\n",
		json_string(session), json_string(cwd), json_string(event), json_string(time_now()), json_string(message),
		json_string(engine::record_engine(engine)));
	std::error_code error;
	fs::create_directories(events_log().parent_path(), error);
	if (std::FILE* f = std::fopen(files::generic(events_log()).c_str(), "ab")) {
		std::fwrite(line.data(), 1, line.size(), f);
		std::fclose(f);
	}
}

fs::path remote_integration_file(const std::string& target_key) {
	std::string name;
	for (char c : target_key) name += std::isalnum(static_cast<unsigned char>(c)) || c == '-' || c == '.' ? c : '_';
	return files::config_dir() / "remote" / "claude-integration" / (name + ".json");
}

IntegrationState load_integration_state(const fs::path& file) {
	IntegrationState state;
	std::string text;
	if (!files::read(file, text)) return state;
	if (const auto v = Json::parse(text); v && v->is_object()) {
		state.installed = (*v)["installed"].as_bool();
		state.offered = (*v)["offered"].as_bool();
		state.marketplace_added = (*v)["marketplace_added"].as_bool();
		state.version = (*v)["version"].as_string();
		state.exe = (*v)["exe"].as_string();
		state.attempted = (*v)["attempted"].as_string();
		state.agents = (*v)["agents"].as_string();
	}
	return state;
}

void save_integration_state(const IntegrationState& state, const fs::path& file) {
	std::error_code error;
	fs::create_directories(file.parent_path(), error);
	files::write(file, Json::object({ { "installed", state.installed }, { "offered", state.offered }, { "marketplace_added", state.marketplace_added },
						   { "version", state.version }, { "exe", state.exe }, { "attempted", state.attempted }, { "agents", state.agents } })
						   .dump() + "\n");
}

bool remote_integration_current(const std::string& target_key) {
	const IntegrationState s = load_integration_state(remote_integration_file(target_key));
	return s.installed && s.version == kPluginVersion;
}

bool install_remote_integration(const std::string& target_key, const fs::path& home, const std::string& server_exe, std::string& log) {
	// the host's paths (what the scripts and Claude Code there read) and the editor's (URIs)
	const std::string home_uri = files::generic(home);
	const std::string base = files::remote_base(home_uri);
	if (base.empty()) return false;
	const std::string home_path = home_uri.substr(base.size());
	const std::string root = home_path + "/" + brand::kServerDir + "/claude-plugin";
	const std::string plugin = root + "/" + kPlugin;
	const std::string events = home_path + "/" + brand::kServerDir + "/claude-events.jsonl";
	const std::string context = plugin + "/hooks/session-context.json";
	auto hook = [&](const char* event, const char* name = "event") { return std::format("sh \"{}/hooks/{}.sh\" {}", plugin, name, event); };
	auto entry = [&](const char* event) {
		return std::format("    \"{}\": [ {{ \"hooks\": [ {{ \"type\": \"command\", \"command\": {} }} ] }} ]", event, json_string(hook(event)));
	};
	std::vector<std::pair<std::string, std::string>> out; // host path, text
	out.emplace_back(root + "/.claude-plugin/marketplace.json",
		std::format("{{\n  \"name\": \"{}\",\n  \"owner\": {{ \"name\": \"Odin\" }},\n"
					"  \"plugins\": [ {{ \"name\": \"{}\", \"source\": \"./{}\", \"description\": \"Tells Odin when Claude Code sessions finish or wait for you\" }} ]\n}}\n",
			kMarketplace, kPlugin, kPlugin));
	out.emplace_back(plugin + "/.claude-plugin/plugin.json",
		std::format("{{\n  \"name\": \"{}\",\n  \"version\": \"{}\",\n  \"description\": \"Odin: the editor's MCP tools for Claude (review, status, questions) and the events of the Claude panel\"\n}}\n",
			kPlugin, plugin_agents_hash().empty() ? std::string(kPluginVersion) : std::string(kPluginVersion) + "+" + plugin_agents_hash()));
	out.emplace_back(plugin + "/hooks/hooks.json",
		std::format("{{\n  \"hooks\": {{\n{},\n{},\n{},\n    \"SessionStart\": [ {{ \"hooks\": [ {{ \"type\": \"command\", \"command\": {} }} ] }} ]\n  }}\n}}\n",
			entry("Stop"), entry("SubagentStop"), entry("Notification"), json_string(hook("SessionStart", "session-start"))));
	{
		Json args = Json::array();
		args.push("--mcp");
		out.emplace_back(plugin + "/.mcp.json", Json::object({ { "mcpServers", Json::object({ { "odin",
			Json::object({ { "command", server_exe }, { "args", std::move(args) } }) } }) } }).dump() + "\n");
	}
	out.emplace_back(context, Json::object({ { "hookSpecificOutput", Json::object({ { "hookEventName", "SessionStart" }, { "additionalContext", session_context() } }) } }).dump() + "\n");
	out.emplace_back(plugin + "/hooks/event.sh", replace_all(kScriptSh, "@LOG@", events));
	// the remote server's bridge is ODIN_IPC of what runs there: no current.json to look for
	out.emplace_back(plugin + "/hooks/session-start.sh",
		replace_all(replace_all(kSessionScriptSh, "@CURRENT@", home_path + "/" + brand::kServerDir + "/no-current"), "@CONTEXT@", context));
	if (g_plugin_agents)
		for (const auto& [name, text] : g_plugin_agents()) out.emplace_back(plugin + "/agents/" + name, text);
	if (g_plugin_skills)
		for (const auto& [name, text] : g_plugin_skills()) out.emplace_back(plugin + "/skills/" + name, text);

	// fresh copies of the folders the editor owns there, then the files
	const ProcessResult clean = Process::run({ "rm", "-rf", plugin + "/agents", plugin + "/skills" }, home);
	if (!clean.started) {
		log += "cannot reach " + target_key + "\n";
		return false;
	}
	std::vector<std::string> mkdir = { "mkdir", "-p" };
	for (const auto& [path, text] : out) {
		const std::string dir = path.substr(0, path.rfind('/'));
		if (std::find(mkdir.begin(), mkdir.end(), dir) == mkdir.end()) mkdir.push_back(dir);
	}
	Process::run(mkdir, home);
	for (const auto& [path, text] : out) {
		if (!files::write(fs::path(base + path), text)) {
			log += "cannot write " + path + " on " + target_key + "\n";
			return false;
		}
	}
	Process::run({ "chmod", "+x", plugin + "/hooks/event.sh", plugin + "/hooks/session-start.sh" }, home);

	// the remote's claude installs it in the remote's ~/.claude
	IntegrationState state = load_integration_state(remote_integration_file(target_key));
	auto claude = [&](std::vector<std::string> args) {
		args.insert(args.begin(), "claude");
		std::string line;
		for (const auto& a : args) line += (line.empty() ? "" : " ") + a;
		const ProcessResult r = Process::run(args, home);
		log += std::format("[{}] $ {}\n{}{}(exit {})\n", target_key, line, r.out, r.err, r.started ? r.exit_code : -1);
		return r;
	};
	const ProcessResult list = claude({ "plugin", "marketplace", "list" });
	if (!list.started) {
		log += "`claude` was not found on " + target_key + "\n";
		return false;
	}
	if (!cli_lists(list.out, kMarketplace)) {
		if (claude({ "plugin", "marketplace", "add", root }).exit_code != 0) return false;
		state.marketplace_added = true;
	} else {
		claude({ "plugin", "marketplace", "update", kMarketplace });
	}
	const std::string id = std::format("{}@{}", kPlugin, kMarketplace);
	state.installed = claude({ "plugin", "install", id, "--scope", "user" }).exit_code == 0;
	if (state.installed) {
		claude({ "plugin", "update", id, "--scope", "user" });
		state.version = kPluginVersion;
		state.exe = server_exe;
		state.agents = plugin_agents_hash();
		// the plugin of before the rename, on that host too (its cache: the remote's own ~/.claude)
		remove_legacy_plugin(list.out, claude, [&](const std::string& name) {
			Process::run({ "rm", "-rf", home_path + "/.claude/plugins/cache/" + name }, home);
		});
	}
	state.offered = true;
	save_integration_state(state, remote_integration_file(target_key));
	return state.installed;
}

void trim_events_log(size_t max_bytes) {
	std::string text;
	if (!files::read(events_log(), text) || text.size() <= max_bytes) return;
	size_t cut = text.size() - max_bytes / 2;
	cut = text.find('\n', cut);
	if (cut == std::string::npos) return;
	files::write(events_log(), text.substr(cut + 1));
}

} // namespace ed::panels
