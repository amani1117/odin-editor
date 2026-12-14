#include "engine/engine_setup.hpp"

#include "core/files.hpp"
#include "core/toml_edit.hpp"
#include "engine/kiro_model.hpp"
#include "hub/hub_model.hpp"
#include "panels/claude_integration.hpp"
#include "team/claude_config.hpp"
#include "team/persona.hpp"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <format>
#include <mutex>

namespace ed::engine {

namespace {

std::string trim(std::string_view s) {
	const size_t a = s.find_first_not_of(" \t\r\n"), b = s.find_last_not_of(" \t\r\n");
	return a == std::string_view::npos ? std::string() : std::string(s.substr(a, b - a + 1));
}

std::string join(const std::vector<std::string>& words) {
	std::string out;
	for (const std::string& w : words) {
		if (!out.empty()) out += ' ';
		out += w.find_first_of(" \t\"'") == std::string::npos && !w.empty() ? w : Json::quote(w);
	}
	return out;
}

bool is_url(std::string_view s) { return s.starts_with("http://") || s.starts_with("https://"); }

// a server name every CLI takes: letters, digits, - _ .
bool valid_name(std::string_view name) {
	if (name.empty() || name.size() > 64) return false;
	return std::all_of(name.begin(), name.end(), [](char c) { return std::isalnum(static_cast<unsigned char>(c)) || c == '-' || c == '_' || c == '.'; });
}

// one of an engine's own agents as a bot of the team (its file read for its instructions)
team::Teammate bot_of(const team::NativeAgent& a, const std::string& engine) {
	team::Teammate t;
	std::string text;
	if (a.file.extension() == ".md" && files::read(a.file, text)) {
		if (auto parsed = team::parse_markdown(text)) t = std::move(*parsed);
		else t.instructions = text;
	}
	t.id = a.name; // what the engine is told (agy --agent, the ACP mode)
	if (t.name.empty()) t.name = a.name;
	if (t.description.empty()) t.description = a.description;
	t.tools.clear(); // the engine's own words for them (OpenCode's map), not Claude Code's tool names
	t.scope = a.scope == "project" ? team::Scope::Project : team::Scope::User;
	t.file = a.file;
	t.origin = engine;
	if (t.emoji.empty()) t.emoji = "\xE2\x9C\xA8";
	return t;
}

// a value as YAML takes it in frontmatter (a JSON string is a YAML double-quoted one)
std::string yaml_value(const std::string& v) { return Json::quote(v); }

// the folders of a project's agents (for each root) then the user's
std::vector<team::AgentDir> dirs_of(const SetupContext& ctx, const std::vector<std::string>& project, team::AgentFormat format,
	const std::vector<fs::path>& global, bool odin_global) {
	std::vector<team::AgentDir> out;
	for (const fs::path& root : ctx.roots) {
		for (const std::string& d : project) out.push_back({ root / d, "project", format, false });
	}
	for (size_t i = 0; i < global.size(); ++i) out.push_back({ global[i], "global", format, odin_global && i == 0 });
	return out;
}

std::vector<SetupItem> items_of(const std::vector<team::NativeAgent>& agents) {
	std::vector<SetupItem> out;
	for (const team::NativeAgent& a : agents) out.push_back({ a.name, a.description, a.scope, a.file });
	return out;
}

std::mutex g_models_mutex;
std::function<std::vector<SetupModel>(const std::string&)> g_models_source;

// a stdio command's words, or an http server's URL: what a list shows
void fill_target(McpEntry& e, const Json& s) {
	for (const char* key : { "url", "httpUrl", "serverUrl" }) {
		if (s[key].is_string()) {
			e.transport = std::string(key) == "url" && s["type"].as_string() == "sse" ? "sse" : "http";
			e.target = s[key].as_string();
			return;
		}
	}
	e.transport = "stdio";
	if (s["command"].is_array()) { // OpenCode: the command and its arguments as one list
		std::vector<std::string> words;
		for (const Json& w : s["command"].items()) words.push_back(w.as_string());
		e.target = join(words);
		return;
	}
	std::vector<std::string> words = { s["command"].as_string() };
	for (const Json& a : s["args"].items()) words.push_back(a.as_string());
	e.target = join(words);
}

// ---------------------------------------------------------------------------
//  Claude Code: `claude mcp`, the files the hub reads, the editor's plugin
// ---------------------------------------------------------------------------

class ClaudeSetup final : public Setup {
public:
	using Setup::Setup;
	SetupCaps caps() const override {
		SetupCaps c = Setup::caps();
		c.mcp = c.mcp_write = c.agents = c.skills = c.integration = true;
		c.mcp_scopes = { "user", "project", "local" };
		return c;
	}
	std::vector<McpEntry> mcp_servers(const SetupContext& ctx, std::string&) const override {
		const auto live = hub::mcp_live();
		std::vector<McpEntry> out;
		for (const hub::McpServer& s : hub::mcp_servers(team::claude_dir(ctx.home), team::claude_json(ctx.home), ctx.roots)) {
			McpEntry e;
			e.name = s.name;
			e.transport = s.transport;
			e.target = s.target;
			e.scope = s.scope;
			e.source = s.source;
			e.project = s.project;
			e.enabled = !s.disabled;
			e.removable = s.scope != "plugin";
			e.env_keys = s.env_keys;
			if (const auto it = live.find(s.name); it != live.end()) e.status = it->second.status;
			else if (s.needs_approval) e.status = "pending approval";
			e.odin = is_odin_server(e);
			out.push_back(std::move(e));
		}
		return out;
	}
	std::vector<std::string> mcp_add_argv(const McpSpec& spec, std::string& error) const override {
		const std::string scope = spec.scope.empty() ? "user" : spec.scope;
		if (scope != "user" && scope != "project" && scope != "local") {
			error = "Claude Code's scopes are user, project and local.";
			return {};
		}
		std::vector<std::string> argv = { cli(), "mcp", "add", "-s", scope, "-t", spec.transport, spec.name };
		if (spec.transport != "stdio") {
			argv.push_back(spec.command);
			return argv;
		}
		// -e takes several values: after the name, closed by "--"
		if (!spec.env.empty()) {
			argv.push_back("-e");
			argv.insert(argv.end(), spec.env.begin(), spec.env.end());
		}
		argv.push_back("--");
		argv.push_back(spec.command);
		argv.insert(argv.end(), spec.args.begin(), spec.args.end());
		return argv;
	}
	std::vector<std::string> mcp_remove_argv(const std::string& name, const std::string& scope, std::string& error) const override {
		if (scope == "plugin") {
			error = "A plugin's MCP server goes with its plugin (claude plugin uninstall).";
			return {};
		}
		std::vector<std::string> argv = { cli(), "mcp", "remove" };
		if (scope == "user" || scope == "project" || scope == "local") argv.insert(argv.end(), { "-s", scope });
		argv.push_back(name);
		return argv;
	}
	fs::path mcp_cwd(const SetupContext& ctx, const std::string& scope) const override {
		return (scope == "project" || scope == "local") && !ctx.project().empty() ? ctx.project() : ctx.home;
	}
	std::vector<team::AgentDir> agent_dirs(const SetupContext& ctx) const override {
		return dirs_of(ctx, { ".claude/agents" }, team::AgentFormat::Markdown, { team::claude_dir(ctx.home) / "agents" }, false);
	}
	fs::path config_dir(const fs::path& home) const override { return team::claude_dir(home); }
	fs::path project_bots_dir(const fs::path& root) const override { return root / ".claude" / "agents"; }
	std::string user_agents_label() const override { return "~/.claude/agents"; }
	std::string project_agents_label() const override { return ".claude/agents"; }
	// its plugins' agents, skills and MCP servers too (team/claude_config)
	team::EngineSetup discover(const SetupContext& ctx) const override { return team::discover(team::claude_dir(ctx.home), team::claude_json(ctx.home), ctx.roots); }
	// CLAUDE.md with its imports, the agents, the skills, settings.json's hooks, ~/.claude/scripts
	team::SetupText setup_text(const SetupContext& ctx) const override { return team::collect_setup(team::claude_dir(ctx.home), ctx.roots, ctx.home); }
	std::vector<fs::path> watched(const SetupContext& ctx) const override {
		const fs::path dir = team::claude_dir(ctx.home);
		std::vector<fs::path> out = { dir / "agents", dir / "skills", dir / "plugins" / "installed_plugins.json" };
		for (const fs::path& root : ctx.roots) {
			out.push_back(root / ".claude" / "agents");
			out.push_back(root / ".claude" / "skills");
		}
		return out;
	}
	fs::path global_instructions(const fs::path& home) const override { return team::claude_dir(home) / "CLAUDE.md"; }
	std::vector<SetupItem> skills(const SetupContext& ctx) const override {
		std::vector<SetupItem> out;
		for (const hub::SkillFile& s : hub::all_skills(team::claude_dir(ctx.home), ctx.roots, ctx.editor_skills))
			out.push_back({ s.name, s.description, s.source, s.dir });
		return out;
	}
	SetupIntegration integration(const SetupContext&, const std::vector<McpEntry>&) const override {
		SetupIntegration i;
		i.supported = i.can_change = true;
		i.what = "Odin plugin (hooks for Live Bots, Odin's MCP server, the bots and skills)";
		const panels::IntegrationState st = panels::load_integration_state();
		i.installed = st.installed;
		i.outdated = st.installed && panels::integration_outdated(st);
		if (st.installed) i.detail = "version " + st.version + (i.outdated ? std::string(" (this Odin has ") + panels::kPluginVersion + ")" : std::string());
		return i;
	}
	OpResult install_integration(const SetupContext&) const override {
		OpResult r;
		r.command = "claude plugin install odin@odin";
		r.ok = panels::install_integration(r.error);
		if (r.ok) r.error.clear();
		return r;
	}
	OpResult uninstall_integration(const SetupContext&) const override {
		OpResult r;
		r.command = "claude plugin uninstall odin@odin";
		r.ok = panels::uninstall_integration(r.error);
		if (r.ok) r.error.clear();
		return r;
	}
};

// ---------------------------------------------------------------------------
//  Codex: `codex mcp list --json | add | remove` (~/.codex/config.toml is the CLI's)
// ---------------------------------------------------------------------------

fs::path codex_home(const fs::path& home) {
	if (const char* d = std::getenv("CODEX_HOME"); d && *d) return fs::path(d);
	return home / ".codex";
}

class CodexSetup final : public Setup {
public:
	using Setup::Setup;
	SetupCaps caps() const override {
		SetupCaps c = Setup::caps();
		c.mcp = c.mcp_write = c.skills = c.integration = true;
		c.mcp_scopes = { "global" };
		return c;
	}
	std::vector<McpEntry> mcp_servers(const SetupContext& ctx, std::string& error) const override {
		const ProcessResult r = ctx.run({ cli(), "mcp", "list", "--json" }, ctx.home);
		if (!r.started) {
			error = "codex is not on the PATH";
			return {};
		}
		if (r.exit_code != 0) {
			error = trim(r.err.empty() ? r.out : r.err);
			return {};
		}
		std::vector<McpEntry> out = parse_codex_mcp(r.out, error);
		for (McpEntry& e : out) e.source = codex_home(ctx.home) / "config.toml";
		return out;
	}
	std::vector<std::string> mcp_add_argv(const McpSpec& spec, std::string&) const override {
		std::vector<std::string> argv = { cli(), "mcp", "add", spec.name };
		if (spec.transport != "stdio") {
			argv.insert(argv.end(), { "--url", spec.command });
			return argv;
		}
		for (const std::string& e : spec.env) argv.insert(argv.end(), { "--env", e });
		argv.push_back("--");
		argv.push_back(spec.command);
		argv.insert(argv.end(), spec.args.begin(), spec.args.end());
		return argv;
	}
	std::vector<std::string> mcp_remove_argv(const std::string& name, const std::string&, std::string&) const override {
		return { cli(), "mcp", "remove", name };
	}
	std::vector<SetupItem> skills(const SetupContext& ctx) const override { return skills_in(codex_home(ctx.home) / "skills", "user"); }
	fs::path config_dir(const fs::path& home) const override { return codex_home(home); }
	fs::path global_instructions(const fs::path& home) const override { return codex_home(home) / "AGENTS.md"; }
	// config.toml's [mcp_servers.<name>] tables (listing runs the CLI: not for the roster)
	std::vector<std::string> mcp_names(const SetupContext& ctx) const override {
		std::string text;
		if (!files::read(codex_home(ctx.home) / "config.toml", text)) return {};
		return codex_mcp_names(text);
	}
	std::vector<fs::path> watched(const SetupContext& ctx) const override {
		return { codex_home(ctx.home) / "skills", codex_home(ctx.home) / "AGENTS.md", codex_home(ctx.home) / "config.toml" };
	}
};

// ---------------------------------------------------------------------------
//  Antigravity: ~/.gemini/config/mcp_config.json read, `agy mcp add | remove` to change it
// ---------------------------------------------------------------------------

class AgySetup final : public Setup {
public:
	using Setup::Setup;
	SetupCaps caps() const override {
		SetupCaps c = Setup::caps();
		c.mcp = c.mcp_write = c.agents = c.skills = c.integration = c.publish = true;
		c.mcp_scopes = { "global" };
		return c;
	}
	std::vector<McpEntry> mcp_servers(const SetupContext& ctx, std::string& error) const override {
		const fs::path file = ctx.home / ".gemini" / "config" / "mcp_config.json";
		std::string text;
		if (!files::read(file, text)) return {};
		return parse_mcp_servers_json(text, "global", file, error);
	}
	std::vector<std::string> mcp_add_argv(const McpSpec& spec, std::string&) const override {
		// its flags go before the name
		std::vector<std::string> argv = { cli(), "mcp", "add" };
		if (spec.transport != "stdio") {
			argv.insert(argv.end(), { "--type", "http", spec.name, spec.command });
			return argv;
		}
		for (const std::string& e : spec.env) argv.insert(argv.end(), { "--env", e });
		argv.insert(argv.end(), { spec.name, "--", spec.command });
		argv.insert(argv.end(), spec.args.begin(), spec.args.end());
		return argv;
	}
	std::vector<std::string> mcp_remove_argv(const std::string& name, const std::string&, std::string&) const override {
		return { cli(), "mcp", "remove", name };
	}
	std::vector<SetupItem> skills(const SetupContext& ctx) const override { return skills_in(ctx.home / ".gemini" / "config" / "skills", "global"); }
	// a workspace's .agents/agents (or .agent, _agents, _agent), the machine's ~/.gemini/config/agents (where Odin
	// publishes) and ~/.agents/agents
	std::vector<team::AgentDir> agent_dirs(const SetupContext& ctx) const override {
		return dirs_of(ctx, { ".agents/agents", ".agent/agents", "_agents/agents", "_agent/agents" }, team::AgentFormat::MarkdownOrFolder,
			{ ctx.home / ".gemini" / "config" / "agents", ctx.home / ".agents" / "agents" }, true);
	}
	fs::path config_dir(const fs::path& home) const override { return home / ".gemini" / "config"; }
	std::string user_agents_label() const override { return "~/.gemini/config/agents"; }
	std::string project_agents_label() const override { return ".agents/agents"; }
	fs::path global_instructions(const fs::path& home) const override { return home / ".gemini" / "GEMINI.md"; }
	fs::path published_agent(const SetupContext& ctx, const std::string& id) const override {
		return ctx.home / ".gemini" / "config" / "agents" / (team::published_name(id) + ".md");
	}
	// its agent Markdown: name and description in the frontmatter, the prompt as the body
	std::string published_text(const PublishedBot& b) const override {
		const std::string description = b.bot.description.empty() ? (b.bot.name.empty() ? b.bot.id : b.bot.name) + " (Odin bot)" : b.bot.description;
		return "---\nname: " + team::published_name(b.bot.id) + "\ndescription: " + yaml_value(description) + "\n---\n" + b.prompt + "\n";
	}
};

// ---------------------------------------------------------------------------
//  Kiro: kiro_model reads ~/.kiro/settings/mcp.json and the projects'; `kiro-cli mcp add | remove`
// ---------------------------------------------------------------------------

class KiroSetup final : public Setup {
public:
	using Setup::Setup;
	SetupCaps caps() const override {
		SetupCaps c = Setup::caps();
		c.mcp = c.mcp_write = c.agents = c.integration = c.publish = true;
		c.mcp_scopes = { "global", "workspace" };
		return c;
	}
	std::vector<McpEntry> mcp_servers(const SetupContext& ctx, std::string&) const override {
		std::vector<McpEntry> out;
		for (const kiro::McpEntry& k : kiro::mcp_servers(kiro::kiro_dir(ctx.home), ctx.roots)) {
			McpEntry e;
			e.name = k.name;
			e.transport = k.transport;
			e.target = k.target;
			e.scope = k.scope == "kiro" ? "global" : "workspace";
			e.source = k.source;
			e.project = k.project;
			e.enabled = !k.disabled;
			e.env_keys = k.env_keys;
			e.odin = is_odin_server(e);
			out.push_back(std::move(e));
		}
		return out;
	}
	std::vector<std::string> mcp_add_argv(const McpSpec& spec, std::string& error) const override {
		const std::string scope = spec.scope.empty() ? "global" : spec.scope;
		if (scope != "global" && scope != "workspace") {
			error = "Kiro's scopes are global and workspace.";
			return {};
		}
		std::vector<std::string> argv = { cli(), "mcp", "add", "--name", spec.name, "--scope", scope };
		if (spec.transport != "stdio") {
			argv.insert(argv.end(), { "--url", spec.command });
			return argv;
		}
		argv.insert(argv.end(), { "--command", spec.command });
		// its JSON-array form: an argument with a comma (or a leading dash) stays one
		if (!spec.args.empty()) {
			Json list = Json::array();
			for (const std::string& a : spec.args) list.push(a);
			argv.push_back("--args=" + list.dump());
		}
		for (const std::string& e : spec.env) argv.insert(argv.end(), { "--env", e });
		return argv;
	}
	std::vector<std::string> mcp_remove_argv(const std::string& name, const std::string& scope, std::string&) const override {
		return { cli(), "mcp", "remove", "--name", name, "--scope", scope == "workspace" ? std::string("workspace") : std::string("global") };
	}
	fs::path mcp_cwd(const SetupContext& ctx, const std::string& scope) const override {
		return scope == "workspace" && !ctx.project().empty() ? ctx.project() : ctx.home;
	}
	// a project's .kiro/agents, the user's (where Odin publishes: its odin-*.json left out)
	std::vector<team::AgentDir> agent_dirs(const SetupContext& ctx) const override {
		return dirs_of(ctx, { ".kiro/agents" }, team::AgentFormat::Kiro, { kiro::kiro_dir(ctx.home) / "agents" }, true);
	}
	fs::path config_dir(const fs::path& home) const override { return kiro::kiro_dir(home); }
	fs::path project_bots_dir(const fs::path& root) const override { return root / ".kiro" / "agents"; }
	std::string user_agents_label() const override { return "~/.kiro/agents"; }
	std::string project_agents_label() const override { return ".kiro/agents"; }
	team::EngineSetup discover(const SetupContext& ctx) const override {
		team::EngineSetup setup;
		const fs::path dir = kiro::kiro_dir(ctx.home);
		setup.agents = kiro::agents(dir, ctx.roots);
		setup.mcp_servers = mcp_names(ctx);
		return setup;
	}
	std::vector<std::string> mcp_names(const SetupContext& ctx) const override {
		std::vector<std::string> out;
		for (const kiro::McpEntry& m : kiro::mcp_servers(kiro::kiro_dir(ctx.home), ctx.roots)) {
			if (!m.disabled) out.push_back(m.scope == "kiro" ? m.name : m.name + " (project)");
		}
		return out;
	}
	// its steering: the user's and the projects'
	std::vector<std::pair<std::string, fs::path>> instructions(const SetupContext& ctx) const override {
		std::vector<std::pair<std::string, fs::path>> out;
		for (const kiro::Steering& st : kiro::steering(kiro::kiro_dir(ctx.home), ctx.roots))
			out.push_back({ std::format("Kiro steering ({}): {}", st.scope, st.name), st.file });
		return out;
	}
	std::vector<fs::path> watched(const SetupContext& ctx) const override {
		const fs::path dir = kiro::kiro_dir(ctx.home);
		std::vector<fs::path> out = { dir / "agents", dir / "steering" };
		for (const fs::path& root : ctx.roots) {
			out.push_back(root / ".kiro" / "agents");
			out.push_back(root / ".kiro" / "steering");
		}
		return out;
	}
	fs::path published_agent(const SetupContext& ctx, const std::string& id) const override {
		return kiro::kiro_dir(ctx.home) / "agents" / kiro::agent_file_name(id);
	}
	std::string published_text(const PublishedBot& b) const override { return kiro::agent_json(b.bot, b.prompt).dump() + "\n"; }
};

// ---------------------------------------------------------------------------
//  OpenCode: opencode.json read only (its `opencode mcp add` asks its questions in a terminal)
// ---------------------------------------------------------------------------

class OpenCodeSetup final : public Setup {
public:
	using Setup::Setup;
	SetupCaps caps() const override {
		SetupCaps c = Setup::caps();
		c.mcp = c.agents = c.integration = c.publish = true;
		return c;
	}
	std::vector<McpEntry> mcp_servers(const SetupContext& ctx, std::string& error) const override {
		std::vector<McpEntry> out;
		auto read = [&](const fs::path& file, const std::string& scope, const fs::path& project) {
			std::string text;
			if (!files::read(file, text)) return;
			for (McpEntry& e : parse_opencode_mcp(text, scope, file, error)) {
				e.project = project;
				out.push_back(std::move(e));
			}
		};
		const fs::path config = ctx.home / ".config" / "opencode";
		read(config / "opencode.json", "global", {});
		for (const fs::path& root : ctx.roots) read(root / "opencode.json", "project", root);
		return out;
	}
	// a project's .opencode/agent (or agents), the user's ~/.config/opencode/agent (where Odin publishes)
	std::vector<team::AgentDir> agent_dirs(const SetupContext& ctx) const override {
		const fs::path config = ctx.home / ".config" / "opencode";
		return dirs_of(ctx, { ".opencode/agent", ".opencode/agents" }, team::AgentFormat::Markdown, { config / "agent", config / "agents" }, true);
	}
	fs::path config_dir(const fs::path& home) const override { return home / ".config" / "opencode"; }
	std::string user_agents_label() const override { return "~/.config/opencode/agent"; }
	std::string project_agents_label() const override { return ".opencode/agent"; }
	fs::path global_instructions(const fs::path& home) const override { return home / ".config" / "opencode" / "AGENTS.md"; }
	fs::path published_agent(const SetupContext& ctx, const std::string& id) const override {
		return ctx.home / ".config" / "opencode" / "agent" / (team::published_name(id) + ".md");
	}
	// its agent Markdown: the file's name is the agent's, the description in the frontmatter, the prompt as the body
	std::string published_text(const PublishedBot& b) const override {
		const std::string description = b.bot.description.empty() ? (b.bot.name.empty() ? b.bot.id : b.bot.name) + " (Odin bot)" : b.bot.description;
		return "---\ndescription: " + yaml_value(description) + "\n---\n" + b.prompt + "\n";
	}
};

// ---------------------------------------------------------------------------
//  The Gemini CLI (legacy): ~/.gemini/settings.json and the projects' .gemini/settings.json, read only
// ---------------------------------------------------------------------------

class GeminiSetup final : public Setup {
public:
	using Setup::Setup;
	SetupCaps caps() const override {
		SetupCaps c = Setup::caps();
		c.mcp = c.integration = true;
		return c;
	}
	std::vector<McpEntry> mcp_servers(const SetupContext& ctx, std::string& error) const override {
		std::vector<McpEntry> out;
		auto read = [&](const fs::path& file, const std::string& scope, const fs::path& project) {
			std::string text;
			if (!files::read(file, text)) return;
			for (McpEntry& e : parse_mcp_servers_json(text, scope, file, error)) {
				e.project = project;
				out.push_back(std::move(e));
			}
		};
		read(ctx.home / ".gemini" / "settings.json", "user", {});
		for (const fs::path& root : ctx.roots) read(root / ".gemini" / "settings.json", "project", root);
		return out;
	}
	fs::path config_dir(const fs::path& home) const override { return home / ".gemini"; }
	fs::path global_instructions(const fs::path& home) const override { return home / ".gemini" / "GEMINI.md"; }
};

} // namespace

// ---------------------------------------------------------------------------
//  Setup: what every engine has (status, models, permissions) and the defaults (unsupported)
// ---------------------------------------------------------------------------

SetupCaps Setup::caps() const {
	SetupCaps c;
	c.permissions = profile_.kind == EngineKind::Claude || !profile_.modes.empty();
	return c;
}

std::string Setup::cli() const {
	if (profile_.kind == EngineKind::Claude) return "claude";
	if (profile_.id == "codex") return "codex"; // the adapter (codex-acp) runs sessions; the codex CLI keeps the setup
	if (!profile_.version_program.empty()) return profile_.version_program;
	return profile_.command.empty() ? profile_.id : profile_.command;
}

SetupStatus Setup::status(const Detection& found) const {
	SetupStatus s;
	using S = Detection::State;
	s.installed = found.state == S::Ready || found.state == S::NeedsLogin;
	s.state = found.state == S::Ready ? "ready"
		: found.state == S::NeedsLogin ? "needs-login"
		: found.state == S::Missing    ? "missing"
		: found.state == S::Checking   ? "checking"
									   : "unknown";
	s.path = found.path;
	s.version = found.version;
	s.line = status_line(profile_, found);
	s.install = profile_.install;
	s.login = profile_.login;
	return s;
}

SetupPermissions Setup::permissions() const {
	SetupPermissions p;
	p.supported = caps().permissions;
	if (!p.supported) return p;
	p.current = profile_.permission_mode;
	p.choices.push_back({ "", "The engine's default" });
	// bypassPermissions is never a default: a session is switched to it on purpose (its header's menu)
	static const PermissionChoice kModes[] = { { "manual", "Ask before acting" }, { "acceptEdits", "Accept edits" }, { "plan", "Plan only" },
		{ "auto", "Auto" }, { "dontAsk", "Don't ask (deny what would ask)" } };
	for (const PermissionChoice& m : kModes) {
		if (profile_.kind == EngineKind::Claude) {
			p.choices.push_back(m);
			continue;
		}
		for (const auto& [from, to] : profile_.modes) {
			if (from == m.value) p.choices.push_back({ m.value, m.label + " (its " + to + ")" });
		}
	}
	return p;
}

std::vector<SetupModel> Setup::models() const {
	std::function<std::vector<SetupModel>(const std::string&)> source;
	{
		std::lock_guard lock(g_models_mutex);
		source = g_models_source;
	}
	std::vector<SetupModel> out = source ? source(profile_.id) : std::vector<SetupModel>{};
	if (out.empty()) {
		for (const std::string& m : profile_.models) out.push_back({ m, m });
	}
	return out;
}

std::vector<McpEntry> Setup::mcp_servers(const SetupContext&, std::string&) const { return {}; }
std::vector<SetupItem> Setup::agents(const SetupContext& ctx) const { return items_of(native_agents(ctx)); }
std::vector<SetupItem> Setup::skills(const SetupContext&) const { return {}; }

// ---------------------------------------------------------------------------
//  What the team reads: the user's agents and skills, the instructions; Odin's bots published
// ---------------------------------------------------------------------------

std::vector<team::AgentDir> Setup::agent_dirs(const SetupContext&) const { return {}; }
std::vector<team::NativeAgent> Setup::native_agents(const SetupContext& ctx) const { return team::scan_agents(profile_.id, agent_dirs(ctx)); }
fs::path Setup::config_dir(const fs::path&) const { return {}; }
fs::path Setup::project_bots_dir(const fs::path& root) const { return root / ".odin" / "agents"; }
std::string Setup::user_agents_label() const { return {}; }
std::string Setup::project_agents_label() const { return ".odin/agents"; }
fs::path Setup::global_instructions(const fs::path&) const { return {}; }

std::vector<std::string> Setup::mcp_names(const SetupContext& ctx) const {
	std::vector<std::string> out;
	if (!caps().mcp) return out;
	std::string error;
	for (const McpEntry& e : mcp_servers(ctx, error)) {
		if (e.enabled && !e.odin) out.push_back(e.project.empty() ? e.name : e.name + " (project)");
	}
	return out;
}

team::EngineSetup Setup::discover(const SetupContext& ctx) const {
	team::EngineSetup out;
	if (caps().agents) {
		for (const team::NativeAgent& a : native_agents(ctx)) out.agents.push_back(bot_of(a, profile_.id));
	}
	if (caps().skills) {
		for (const SetupItem& s : skills(ctx)) out.skills.push_back({ s.name, s.description, s.scope });
	}
	out.mcp_servers = mcp_names(ctx);
	return out;
}

std::vector<std::pair<std::string, fs::path>> Setup::instructions(const SetupContext& ctx) const {
	std::vector<std::pair<std::string, fs::path>> out;
	if (const fs::path g = global_instructions(ctx.home); !g.empty()) out.push_back({ "The user's global " + g.filename().string(), g });
	for (const fs::path& root : ctx.roots) {
		for (const std::string& f : profile_.instructions_files) {
			if (f.find('*') == std::string::npos) out.push_back({ "Project " + f, root / f });
		}
	}
	return out;
}

team::SetupText Setup::setup_text(const SetupContext& ctx) const {
	team::SetupParts parts;
	parts.instructions = instructions(ctx);
	if (caps().agents) {
		for (const team::NativeAgent& a : native_agents(ctx)) parts.agents.push_back({ a.name, a.description });
	}
	if (caps().skills) {
		for (const SetupItem& s : skills(ctx)) parts.skills.push_back(s.name);
	}
	parts.mcp_servers = mcp_names(ctx);
	return team::collect_parts(parts, ctx.home);
}

std::vector<fs::path> Setup::watched(const SetupContext& ctx) const {
	std::vector<fs::path> out;
	for (const team::AgentDir& d : agent_dirs(ctx)) out.push_back(d.dir);
	if (const fs::path g = global_instructions(ctx.home); !g.empty()) out.push_back(g);
	return out;
}

fs::path Setup::published_agent(const SetupContext&, const std::string&) const { return {}; }
std::string Setup::published_text(const PublishedBot&) const { return {}; }

OpResult Setup::publish_agents(const SetupContext& ctx, const std::vector<PublishedBot>& bots) const {
	OpResult r;
	const fs::path probe = published_agent(ctx, "x");
	if (!caps().publish || probe.empty()) {
		r.error = profile_.name + " takes no agents from Odin.";
		return r;
	}
	const fs::path dir = probe.parent_path();
	std::error_code ec;
	fs::create_directories(dir, ec);
	std::vector<std::string> written;
	for (const PublishedBot& b : bots) {
		const fs::path file = published_agent(ctx, b.bot.id);
		if (!files::write(file, published_text(b))) {
			r.error = "cannot write " + files::generic(file);
			return r;
		}
		written.push_back(file.filename().string());
	}
	// the ones of bots no longer published (and their files of before the rename to Odin)
	std::vector<fs::path> stale;
	for (fs::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
		const std::string name = it->path().filename().string();
		if (team::published_file(name) && it->path().extension() == probe.extension() &&
			std::find(written.begin(), written.end(), name) == written.end())
			stale.push_back(it->path());
	}
	for (const fs::path& f : stale) fs::remove(f, ec);
	r.ok = true;
	r.command = std::format("{} bot{} written to {}", written.size(), written.size() == 1 ? "" : "s", files::generic(dir));
	return r;
}

OpResult Setup::unpublish_agents(const SetupContext& ctx) const {
	OpResult r;
	const fs::path probe = published_agent(ctx, "x");
	if (!caps().publish || probe.empty()) {
		r.error = profile_.name + " takes no agents from Odin.";
		return r;
	}
	std::error_code ec;
	std::vector<fs::path> owned;
	for (fs::directory_iterator it(probe.parent_path(), ec), end; !ec && it != end; it.increment(ec)) {
		if (team::published_file(it->path().filename().string()) && it->path().extension() == probe.extension()) owned.push_back(it->path());
	}
	for (const fs::path& f : owned) fs::remove(f, ec);
	r.ok = true;
	r.command = std::format("{} file{} removed from {}", owned.size(), owned.size() == 1 ? "" : "s", files::generic(probe.parent_path()));
	return r;
}

std::vector<std::string> Setup::mcp_add_argv(const McpSpec&, std::string& error) const {
	error = profile_.name + ": MCP servers are not added from Odin (no CLI for it); edit its own configuration.";
	return {};
}

std::vector<std::string> Setup::mcp_remove_argv(const std::string&, const std::string&, std::string& error) const {
	error = profile_.name + ": MCP servers are not removed from Odin (no CLI for it); edit its own configuration.";
	return {};
}

fs::path Setup::mcp_cwd(const SetupContext& ctx, const std::string&) const { return ctx.home; }

OpResult Setup::run(const SetupContext& ctx, const std::vector<std::string>& argv, const fs::path& cwd) const {
	OpResult r;
	r.command = join(argv);
	const ProcessResult p = ctx.run(argv, cwd);
	if (!p.started) {
		r.error = argv.front() + " is not on the PATH";
		return r;
	}
	r.ok = p.exit_code == 0;
	if (!r.ok) {
		r.error = trim(p.err.empty() ? p.out : p.err);
		if (r.error.size() > 600) r.error = r.error.substr(0, 600) + "\xE2\x80\xA6";
		if (r.error.empty()) r.error = "it exited with " + std::to_string(p.exit_code);
	}
	return r;
}

OpResult Setup::add_mcp(const SetupContext& ctx, const McpSpec& asked) const {
	McpSpec spec = asked;
	spec.name = trim(spec.name);
	spec.command = trim(spec.command);
	if (is_url(spec.command)) spec.transport = spec.transport == "sse" ? "sse" : "http";
	else if (spec.transport.empty()) spec.transport = "stdio";
	const SetupCaps c = caps();
	if (spec.scope.empty() && !c.mcp_scopes.empty()) spec.scope = c.mcp_scopes.front();
	OpResult r;
	if (!c.mcp_write) {
		mcp_add_argv(spec, r.error);
		return r;
	}
	if (!valid_name(spec.name)) r.error = "The server's name: letters, digits, - _ . (at most 64).";
	else if (spec.command.empty()) r.error = spec.transport == "stdio" ? "The command that starts the server is missing." : "The URL is missing.";
	else if (std::find(c.mcp_scopes.begin(), c.mcp_scopes.end(), spec.scope) == c.mcp_scopes.end())
		r.error = "Scope " + spec.scope + " is not one of " + profile_.name + "'s.";
	else if (spec.transport == "stdio" && is_url(spec.command)) r.error = "A URL is an http server.";
	if (!r.error.empty()) return r;
	for (const std::string& e : spec.env) {
		if (e.find('=') == std::string::npos || e.front() == '=') {
			r.error = "Environment variables are KEY=value (" + e + ").";
			return r;
		}
	}
	const std::vector<std::string> argv = mcp_add_argv(spec, r.error);
	if (argv.empty()) return r;
	return run(ctx, argv, mcp_cwd(ctx, spec.scope));
}

OpResult Setup::remove_mcp(const SetupContext& ctx, const std::string& name, const std::string& scope, const fs::path& project) const {
	OpResult r;
	if (!caps().mcp_write) {
		mcp_remove_argv(name, scope, r.error);
		return r;
	}
	if (!valid_name(name) && name.find(':') == std::string::npos) {
		r.error = "No MCP server named " + name + ".";
		return r;
	}
	const std::vector<std::string> argv = mcp_remove_argv(name, scope, r.error);
	if (argv.empty()) return r;
	return run(ctx, argv, project.empty() ? mcp_cwd(ctx, scope) : project);
}

SetupIntegration Setup::integration(const SetupContext& ctx, const std::vector<McpEntry>& servers) const {
	SetupIntegration i;
	const SetupCaps c = caps();
	if (!c.integration) return i;
	i.supported = true;
	i.can_change = c.mcp_write;
	i.what = "Odin's MCP server (" + files::name_of(files::generic(ctx.exe)) + " --mcp) in " + profile_.name + "'s own MCP servers";
	for (const McpEntry& e : servers) {
		if (!e.odin) continue;
		i.installed = true;
		i.detail = e.name + ": " + e.target;
	}
	return i;
}

OpResult Setup::install_integration(const SetupContext& ctx) const {
	McpSpec spec;
	spec.name = "odin";
	spec.command = files::generic(ctx.exe);
	spec.args = { "--mcp" };
	return add_mcp(ctx, spec);
}

OpResult Setup::uninstall_integration(const SetupContext& ctx) const {
	std::string error;
	for (const McpEntry& e : mcp_servers(ctx, error)) {
		if (e.odin && e.removable) return remove_mcp(ctx, e.name, e.scope, e.project);
	}
	OpResult r;
	r.error = error.empty() ? "Odin's MCP server is not registered in " + profile_.name + "." : error;
	return r;
}

// ---------------------------------------------------------------------------

std::shared_ptr<const Setup> make_setup(const EngineProfile& p) {
	if (p.kind == EngineKind::Claude) return std::make_shared<ClaudeSetup>(p);
	if (p.id == "codex") return std::make_shared<CodexSetup>(p);
	if (p.id == "agy") return std::make_shared<AgySetup>(p);
	if (p.id == "kiro") return std::make_shared<KiroSetup>(p);
	if (p.id == "opencode") return std::make_shared<OpenCodeSetup>(p);
	if (p.id == "gemini") return std::make_shared<GeminiSetup>(p);
	return std::make_shared<Setup>(p); // a user's ACP agent: status, models, permissions
}

void set_models_source(std::function<std::vector<SetupModel>(const std::string&)> source) {
	std::lock_guard lock(g_models_mutex);
	g_models_source = std::move(source);
}

SetupContext default_context(std::vector<fs::path> roots, fs::path editor_skills) {
	SetupContext ctx;
	ctx.home = files::home();
	ctx.roots = std::move(roots);
	ctx.exe = files::executable_path();
	ctx.editor_skills = std::move(editor_skills);
	ctx.run = [](const std::vector<std::string>& argv, const fs::path& cwd) { return Process::run(argv, cwd); };
	return ctx;
}

SetupSnapshot read_setup(const Setup& setup, const SetupContext& ctx) {
	SetupSnapshot s;
	s.engine = setup.id();
	s.name = setup.profile().name;
	s.caps = setup.caps();
	s.default_model = setup.profile().model;
	if (s.caps.mcp) s.mcp = setup.mcp_servers(ctx, s.mcp_error);
	if (s.caps.agents) s.agents = setup.agents(ctx);
	if (s.caps.skills) s.skills = setup.skills(ctx);
	s.integration = setup.integration(ctx, s.mcp);
	s.permissions = setup.permissions();
	s.loaded = true;
	return s;
}

team::EngineSkills engine_skills(const Setup& setup, const std::vector<SetupItem>& skills) {
	team::EngineSkills out{ setup.id(), setup.profile().name.empty() ? setup.id() : setup.profile().name, {} };
	for (const SetupItem& s : skills) out.skills.push_back({ s.name, s.description, s.scope });
	return out;
}

std::optional<team::EngineSkills> engine_skills(const Setup& setup, const SetupContext& ctx) {
	if (!setup.caps().skills) return std::nullopt;
	return engine_skills(setup, setup.skills(ctx));
}

Json snapshot_json(const SetupSnapshot& s) {
	Json j = Json::object({ { "engine", s.engine }, { "name", s.name } });
	j.set("status", Json::object({ { "installed", s.status.installed }, { "state", s.status.state }, { "path", s.status.path },
						{ "version", s.status.version }, { "install", s.status.install }, { "login", s.status.login } }));
	Json models = Json::array();
	for (const SetupModel& m : s.models) models.push(Json::object({ { "value", m.value }, { "label", m.label } }));
	j.set("models", Json::object({ { "default", s.default_model }, { "list", std::move(models) } }));
	auto unsupported = [](const char* what) { return Json::object({ { "supported", false }, { "note", std::string(what) } }); };
	if (s.caps.mcp) {
		Json list = Json::array();
		for (const McpEntry& e : s.mcp) {
			Json env = Json::array();
			for (const std::string& k : e.env_keys) env.push(k);
			Json one = Json::object({ { "name", e.name }, { "transport", e.transport }, { "target", e.target }, { "scope", e.scope },
				{ "enabled", e.enabled }, { "removable", e.removable && s.caps.mcp_write }, { "env_keys", std::move(env) } });
			if (!e.status.empty()) one.set("status", e.status);
			if (e.odin) one.set("odin", true);
			list.push(std::move(one));
		}
		Json scopes = Json::array();
		for (const std::string& sc : s.caps.mcp_scopes) scopes.push(sc);
		Json mcp = Json::object({ { "supported", true }, { "can_add_remove", s.caps.mcp_write }, { "scopes", std::move(scopes) }, { "servers", std::move(list) } });
		if (!s.mcp_error.empty()) mcp.set("error", s.mcp_error);
		j.set("mcp", std::move(mcp));
	} else {
		j.set("mcp", unsupported("this engine's MCP servers are not known to Odin"));
	}
	auto items = [](const std::vector<SetupItem>& list) {
		Json out = Json::array();
		for (const SetupItem& i : list)
			out.push(Json::object({ { "name", i.name }, { "description", i.description }, { "scope", i.scope }, { "file", files::generic(i.file) } }));
		return out;
	};
	j.set("agents", s.caps.agents ? Json::object({ { "supported", true }, { "list", items(s.agents) } }) : unsupported("no native agents"));
	j.set("skills", s.caps.skills ? Json::object({ { "supported", true }, { "list", items(s.skills) } }) : unsupported("no skills"));
	if (s.integration.supported)
		j.set("integration", Json::object({ { "supported", true }, { "what", s.integration.what }, { "installed", s.integration.installed },
								 { "outdated", s.integration.outdated }, { "can_change", s.integration.can_change }, { "detail", s.integration.detail } }));
	else j.set("integration", unsupported("nothing of Odin's goes into it"));
	if (s.permissions.supported) {
		Json choices = Json::array();
		for (const PermissionChoice& c : s.permissions.choices) choices.push(Json::object({ { "value", c.value }, { "label", c.label } }));
		j.set("permissions", Json::object({ { "supported", true }, { "default_mode", s.permissions.current }, { "choices", std::move(choices) } }));
	} else {
		j.set("permissions", unsupported("its own modes are not mapped"));
	}
	return j;
}

// ---------------------------------------------------------------------------
//  Parsers
// ---------------------------------------------------------------------------

std::vector<McpEntry> parse_codex_mcp(std::string_view text, std::string& error) {
	std::vector<McpEntry> out;
	const auto j = Json::parse(trim(text));
	if (!j || !j->is_array()) {
		error = "codex mcp list --json did not answer a list";
		return out;
	}
	for (const Json& s : j->items()) {
		McpEntry e;
		e.name = s["name"].as_string();
		if (e.name.empty()) continue;
		e.scope = "global";
		e.enabled = s["enabled"].as_bool(true);
		const Json& t = s["transport"];
		if (t["type"].as_string() == "stdio") {
			e.transport = "stdio";
			std::vector<std::string> words = { t["command"].as_string() };
			for (const Json& a : t["args"].items()) words.push_back(a.as_string());
			e.target = join(words);
			for (const auto& [k, v] : t["env"].members()) e.env_keys.push_back(k);
		} else {
			e.transport = "http";
			e.target = t["url"].as_string();
		}
		const std::string auth = s["auth_status"].as_string();
		if (auth == "not_logged_in" || auth == "notLoggedIn") e.status = "needs-auth";
		e.odin = is_odin_server(e);
		out.push_back(std::move(e));
	}
	return out;
}

std::vector<McpEntry> parse_mcp_servers_json(std::string_view text, const std::string& scope, const fs::path& source, std::string& error) {
	std::vector<McpEntry> out;
	const auto j = Json::parse(text);
	if (!j || !j->is_object()) {
		error = "could not read " + files::generic(source);
		return out;
	}
	for (const auto& [name, s] : (*j)["mcpServers"].members()) {
		McpEntry e;
		e.name = name;
		e.scope = scope;
		e.source = source;
		e.enabled = !s["disabled"].as_bool();
		fill_target(e, s);
		for (const auto& [k, v] : s["env"].members()) e.env_keys.push_back(k);
		e.odin = is_odin_server(e);
		out.push_back(std::move(e));
	}
	return out;
}

std::vector<McpEntry> parse_opencode_mcp(std::string_view text, const std::string& scope, const fs::path& source, std::string& error) {
	std::vector<McpEntry> out;
	const auto j = Json::parse(text);
	if (!j || !j->is_object()) {
		error = "could not read " + files::generic(source) + " (comments in it are not read)";
		return out;
	}
	for (const auto& [name, s] : (*j)["mcp"].members()) {
		McpEntry e;
		e.name = name;
		e.scope = scope;
		e.source = source;
		e.enabled = s["enabled"].as_bool(true);
		fill_target(e, s);
		for (const auto& [k, v] : s["environment"].members()) e.env_keys.push_back(k);
		e.odin = is_odin_server(e);
		out.push_back(std::move(e));
	}
	return out;
}

std::vector<std::string> codex_mcp_names(std::string_view toml) {
	std::vector<std::string> out;
	size_t at = 0;
	while (at < toml.size()) {
		const size_t nl = toml.find('\n', at);
		const std::string line = trim(toml.substr(at, nl == std::string_view::npos ? std::string_view::npos : nl - at));
		at = nl == std::string_view::npos ? toml.size() : nl + 1;
		constexpr std::string_view kHead = "[mcp_servers.";
		if (!line.starts_with(kHead) || !line.ends_with("]")) continue;
		std::string_view rest = std::string_view(line).substr(kHead.size(), line.size() - kHead.size() - 1);
		std::string name;
		if (!rest.empty() && (rest.front() == '"' || rest.front() == '\'')) {
			const size_t close = rest.find(rest.front(), 1);
			if (close == std::string_view::npos) continue;
			name = std::string(rest.substr(1, close - 1));
		} else {
			name = std::string(rest.substr(0, rest.find('.')));
		}
		if (!name.empty() && std::find(out.begin(), out.end(), name) == out.end()) out.push_back(name);
	}
	return out;
}

std::vector<SetupItem> skills_in(const fs::path& dir, const std::string& scope) {
	std::vector<SetupItem> out;
	std::error_code ec;
	if (!fs::is_directory(dir, ec)) return out;
	for (fs::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
		std::string text;
		if (!files::read(it->path() / "SKILL.md", text)) continue;
		auto [name, description] = hub::skill_header(text);
		if (name.empty()) name = it->path().filename().string();
		if (description.size() > 200) description = description.substr(0, 197) + "...";
		out.push_back({ name, description, scope, it->path() });
	}
	std::sort(out.begin(), out.end(), [](const SetupItem& a, const SetupItem& b) { return a.name < b.name; });
	return out;
}

bool is_odin_server(const McpEntry& e) {
	if (e.name == "odin" || e.name == "plugin:odin:odin") return true;
	const bool ours = e.target.find("odin-editor") != std::string::npos || e.target.find("odin-server") != std::string::npos;
	return ours && e.target.find("--mcp") != std::string::npos;
}

std::string with_permission_mode(std::string text, const std::string& engine, const std::string& mode) {
	return toml_edit::set(std::move(text), "ai.engines." + engine, "permission_mode", toml_edit::quote(mode));
}

} // namespace ed::engine
