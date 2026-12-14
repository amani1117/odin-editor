// Each engine's own setup (src/engine/engine_setup): what each engine supports, the CLI calls that
// change its MCP servers (claude / codex / agy / kiro-cli argv), the read-only parsing of each
// tool's files (Antigravity's mcp_config.json, Kiro's mcp.json, OpenCode's opencode.json, the Gemini
// CLI's settings.json, Claude Code's .claude.json / .mcp.json), `codex mcp list --json`, the
// integration (Odin's MCP server registered or not), the permission mode in editor.toml. A fake
// CLI (tests/fakes/fake_mcp_cli.py, with python when there is one) answers and records the calls;
// the files are fixtures in a temporary home. No real tool's configuration is touched.
#include "core/files.hpp"
#include "core/json.hpp"
#include "core/process.hpp"
#include "engine/engine_catalog.hpp"
#include "engine/engine_setup.hpp"
#include "engine/engine_usage.hpp"
#include "engine/mcp_all.hpp"
#include "engine/skill_dirs.hpp"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <string>

namespace {

int g_failures = 0;
int g_checks = 0;

#define CHECK(condition)                                                                       \
	do {                                                                                       \
		++g_checks;                                                                            \
		if (!(condition)) {                                                                    \
			++g_failures;                                                                      \
			std::fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #condition); \
		}                                                                                      \
	} while (0)

namespace fs = std::filesystem;
using namespace ed;
using namespace ed::engine;
using Argv = std::vector<std::string>;

void write(const fs::path& file, const std::string& text) {
	std::error_code error;
	fs::create_directories(file.parent_path(), error);
	std::ofstream(file, std::ios::binary) << text;
}

void unset(const char* name) {
#ifdef _WIN32
	_putenv_s(name, "");
#else
	unsetenv(name);
#endif
}

EngineProfile profile(const std::string& id) {
	const std::vector<EngineProfile> all = builtin_profiles();
	const EngineProfile* p = find_profile(all, id);
	return p ? *p : EngineProfile{};
}

std::shared_ptr<const Setup> setup(const std::string& id) { return make_setup(profile(id)); }

const McpEntry* find(const std::vector<McpEntry>& list, const std::string& name) {
	for (const McpEntry& e : list) {
		if (e.name == name) return &e;
	}
	return nullptr;
}

std::vector<Json> calls(const fs::path& state) {
	std::vector<Json> out;
	std::string text;
	files::read(state / "calls.jsonl", text);
	size_t at = 0;
	while (at < text.size()) {
		const size_t nl = text.find('\n', at);
		if (auto j = Json::parse(text.substr(at, nl - at))) out.push_back(*j);
		if (nl == std::string::npos) break;
		at = nl + 1;
	}
	return out;
}

// the call ran in `dir` (the temporary folder may be a symbolic link: /var -> /private/var)
bool ran_in(const Json& call, const fs::path& dir) {
	std::error_code a, b;
	return fs::equivalent(fs::path(call["cwd"].as_string()), dir, a) && !a && !b;
}

Argv argv_of(const Json& call) {
	Argv out;
	for (const Json& a : call["argv"].items()) out.push_back(a.as_string());
	return out;
}

void test_caps() {
	const SetupCaps claude = setup("claude")->caps();
	CHECK(claude.mcp && claude.mcp_write && claude.agents && claude.skills && claude.integration && claude.permissions);
	CHECK((claude.mcp_scopes == Argv{ "user", "project", "local" }));
	const SetupCaps codex = setup("codex")->caps();
	CHECK(codex.mcp && codex.mcp_write && !codex.agents && codex.skills && codex.integration && codex.permissions);
	const SetupCaps agy = setup("agy")->caps();
	CHECK(agy.mcp && agy.mcp_write && agy.agents && agy.skills && agy.permissions && (agy.mcp_scopes == Argv{ "global" }));
	const SetupCaps kiro = setup("kiro")->caps();
	CHECK(kiro.mcp && kiro.mcp_write && kiro.agents && !kiro.skills && !kiro.permissions); // Kiro's modes are its agents
	CHECK((kiro.mcp_scopes == Argv{ "global", "workspace" }));
	const SetupCaps opencode = setup("opencode")->caps();
	CHECK(opencode.mcp && !opencode.mcp_write && opencode.agents && !opencode.skills && opencode.permissions);
	const SetupCaps gemini = setup("gemini")->caps();
	CHECK(gemini.mcp && !gemini.mcp_write && !gemini.agents);
	// a user's own ACP agent: status, models, permissions (none mapped: none)
	EngineProfile mine;
	mine.id = "mine";
	mine.name = "Mine";
	mine.command = "mine-acp";
	const SetupCaps generic = make_setup(mine)->caps();
	CHECK(!generic.mcp && !generic.mcp_write && !generic.agents && !generic.skills && !generic.integration && !generic.permissions);
}

void test_argv() {
	std::string error;
	McpSpec s;
	s.name = "fs";
	s.command = "npx";
	s.args = { "-y", "@x/fs", "/work dir" };
	s.env = { "K=v" };
	s.scope = "project";
	CHECK((setup("claude")->mcp_add_argv(s, error) == Argv{ "claude", "mcp", "add", "-s", "project", "-t", "stdio", "fs", "-e", "K=v", "--", "npx", "-y", "@x/fs", "/work dir" }));
	CHECK((setup("codex")->mcp_add_argv(s, error) == Argv{ "codex", "mcp", "add", "fs", "--env", "K=v", "--", "npx", "-y", "@x/fs", "/work dir" }));
	CHECK((setup("agy")->mcp_add_argv(s, error) == Argv{ "agy", "mcp", "add", "--env", "K=v", "fs", "--", "npx", "-y", "@x/fs", "/work dir" }));
	s.scope = "workspace";
	CHECK((setup("kiro")->mcp_add_argv(s, error) ==
		Argv{ "kiro-cli", "mcp", "add", "--name", "fs", "--scope", "workspace", "--command", "npx", "--args=[\"-y\",\"@x/fs\",\"/work dir\"]", "--env", "K=v" }));
	McpSpec h;
	h.name = "api";
	h.transport = "http";
	h.command = "https://example.com/mcp";
	CHECK((setup("claude")->mcp_add_argv(h, error) == Argv{ "claude", "mcp", "add", "-s", "user", "-t", "http", "api", "https://example.com/mcp" }));
	CHECK((setup("codex")->mcp_add_argv(h, error) == Argv{ "codex", "mcp", "add", "api", "--url", "https://example.com/mcp" }));
	CHECK((setup("agy")->mcp_add_argv(h, error) == Argv{ "agy", "mcp", "add", "--type", "http", "api", "https://example.com/mcp" }));
	CHECK((setup("kiro")->mcp_add_argv(h, error) == Argv{ "kiro-cli", "mcp", "add", "--name", "api", "--scope", "global", "--url", "https://example.com/mcp" }));
	// remove
	CHECK((setup("claude")->mcp_remove_argv("gh", "local", error) == Argv{ "claude", "mcp", "remove", "-s", "local", "gh" }));
	CHECK((setup("codex")->mcp_remove_argv("gh", "global", error) == Argv{ "codex", "mcp", "remove", "gh" }));
	CHECK((setup("agy")->mcp_remove_argv("gh", "global", error) == Argv{ "agy", "mcp", "remove", "gh" }));
	CHECK((setup("kiro")->mcp_remove_argv("gh", "workspace", error) == Argv{ "kiro-cli", "mcp", "remove", "--name", "gh", "--scope", "workspace" }));
	// a plugin's server is not removed on its own; OpenCode / Gemini: no CLI
	error.clear();
	CHECK(setup("claude")->mcp_remove_argv("plugin:sentry:sentry", "plugin", error).empty() && !error.empty());
	error.clear();
	CHECK(setup("opencode")->mcp_add_argv(s, error).empty() && error.find("OpenCode") != std::string::npos);
	error.clear();
	CHECK(setup("gemini")->mcp_remove_argv("x", "user", error).empty() && !error.empty());
}

void test_parsers() {
	std::string error;
	// codex mcp list --json (codex-cli 0.6x)
	const auto codex = parse_codex_mcp(R"([{"name":"foo","enabled":true,"transport":{"type":"stdio","command":"npx","args":["-y","srv"],"env":{"A":"1"}},"auth_status":"unsupported"},
		{"name":"web","enabled":false,"transport":{"type":"streamable_http","url":"https://x.example/mcp"},"auth_status":"not_logged_in"},
		{"name":"odin","enabled":true,"transport":{"type":"stdio","command":"/Applications/Odin.app/Contents/MacOS/odin-editor","args":["--mcp"]}}])",
		error);
	CHECK(error.empty() && codex.size() == 3);
	CHECK(codex[0].transport == "stdio" && codex[0].target == "npx -y srv" && codex[0].env_keys == Argv{ "A" } && !codex[0].odin);
	CHECK(codex[1].transport == "http" && codex[1].target == "https://x.example/mcp" && !codex[1].enabled && codex[1].status == "needs-auth");
	CHECK(codex[2].odin);
	CHECK(parse_codex_mcp("not json", error).empty() && !error.empty());
	// Antigravity's mcp_config.json (as `agy mcp add` writes it)
	error.clear();
	const auto agy = parse_mcp_servers_json(R"({"mcpServers":{"api":{"disabled":false,"serverUrl":"https://example.com/mcp"},
		"fs":{"args":["-y","@x/fs","/work"],"command":"npx","disabled":true,"env":{"K":"v"}}}})",
		"global", "/h/.gemini/config/mcp_config.json", error);
	CHECK(agy.size() == 2 && agy[0].name == "api" && agy[0].transport == "http" && agy[0].target == "https://example.com/mcp");
	CHECK(agy[1].target == "npx -y @x/fs /work" && !agy[1].enabled && agy[1].env_keys == Argv{ "K" } && agy[1].scope == "global");
	// the Gemini CLI: url (sse) / httpUrl
	const auto gem = parse_mcp_servers_json(R"({"mcpServers":{"a":{"httpUrl":"https://a/mcp"},"b":{"url":"https://b/sse","type":"sse"}}})", "user", "s.json", error);
	CHECK(gem.size() == 2 && gem[0].transport == "http" && gem[1].transport == "sse");
	// OpenCode
	const auto oc = parse_opencode_mcp(R"({"$schema":"https://opencode.ai/config.json","mcp":{"local1":{"type":"local","command":["bun","x","--flag"],"enabled":true,"environment":{"T":"1"}},
		"remote1":{"type":"remote","url":"https://r/mcp","enabled":false}}})",
		"global", "opencode.json", error);
	CHECK(oc.size() == 2 && oc[0].target == "bun x --flag" && oc[0].env_keys == Argv{ "T" } && oc[1].transport == "http" && !oc[1].enabled);
	// Odin's own server
	McpEntry e;
	e.name = "x";
	e.target = "/opt/odin/odin-editor --mcp";
	CHECK(is_odin_server(e));
	e.target = "/opt/odin/odin-editor";
	CHECK(!is_odin_server(e));
	e.name = "plugin:odin:odin";
	CHECK(is_odin_server(e));
}

void test_files(const fs::path& dir) {
	const fs::path home = dir / "home", project = dir / "proj";
	// Claude Code: ~/.claude.json (user + this project's local), the project's .mcp.json
	write(home / ".claude.json", Json::object({ { "mcpServers", Json::object({ { "github", Json::object({ { "command", "npx" }, { "args", Json::array({ "-y", "gh" }) },
																							   { "env", Json::object({ { "TOKEN", "secret" } }) } }) } }) } })
									 .dump());
	write(project / ".mcp.json", R"({"mcpServers":{"pg":{"type":"http","url":"https://pg/mcp"}}})");
	write(home / ".claude" / "agents" / "impl.md", "---\nname: impl\ndescription: Implements things\n---\nbody");
	write(home / ".claude" / "skills" / "deploy" / "SKILL.md", "---\nname: deploy\ndescription: Deploys it\n---\n");
	// Antigravity, Kiro, OpenCode, the Gemini CLI, Codex's skills
	write(home / ".gemini" / "config" / "mcp_config.json", R"({"mcpServers":{"fs":{"command":"npx","args":["-y","fs"]}}})");
	write(home / ".gemini" / "config" / "agents" / "revisor.md", "---\nname: revisor\ndescription: Reviews\n---\n");
	write(home / ".gemini" / "config" / "skills" / "lint" / "SKILL.md", "---\nname: lint\ndescription: Lints\n---\n");
	write(home / ".kiro" / "settings" / "mcp.json", R"({"mcpServers":{"k1":{"command":"uvx","args":["k1"],"disabled":true}}})");
	write(project / ".kiro" / "settings" / "mcp.json", R"({"mcpServers":{"k2":{"url":"https://k2/mcp"}}})");
	write(home / ".config" / "opencode" / "opencode.json", R"({"mcp":{"o1":{"type":"local","command":["o1"]}}})");
	write(home / ".gemini" / "settings.json", R"({"mcpServers":{"g1":{"command":"g1"}}})");
	write(home / ".codex" / "skills" / "railway" / "SKILL.md", "---\nname: use-railway\ndescription: Railway\n---\n");

	SetupContext ctx;
	ctx.home = home;
	ctx.roots = { project };
	ctx.exe = "/opt/odin/odin-editor";
	ctx.run = [](const Argv&, const fs::path&) { return ProcessResult{}; }; // no CLI (not started)

	std::string error;
	const auto claude = setup("claude")->mcp_servers(ctx, error);
	const McpEntry* gh = find(claude, "github");
	const McpEntry* pg = find(claude, "pg");
	CHECK(gh && gh->scope == "user" && gh->transport == "stdio" && gh->env_keys == Argv{ "TOKEN" });
	CHECK(pg && pg->scope == "project" && pg->transport == "http" && pg->project == project);
	const SetupSnapshot cs = read_setup(*setup("claude"), ctx);
	CHECK(cs.agents.size() == 1 && cs.agents[0].name == "impl" && cs.agents[0].scope == "global");
	bool deploy = false;
	for (const SetupItem& s : cs.skills) deploy = deploy || s.name == "deploy";
	CHECK(deploy);
	CHECK(cs.integration.supported && cs.integration.can_change && !cs.integration.what.empty()); // the plugin (its state: the editor's config)

	const SetupSnapshot as = read_setup(*setup("agy"), ctx);
	CHECK(as.mcp.size() == 1 && as.mcp[0].name == "fs" && as.mcp[0].scope == "global");
	CHECK(as.agents.size() == 1 && as.agents[0].name == "revisor" && as.skills.size() == 1 && as.skills[0].name == "lint");
	CHECK(as.integration.supported && as.integration.can_change && !as.integration.installed);

	const SetupSnapshot ks = read_setup(*setup("kiro"), ctx);
	CHECK(ks.mcp.size() == 2 && find(ks.mcp, "k1")->scope == "global" && !find(ks.mcp, "k1")->enabled);
	CHECK(find(ks.mcp, "k2")->scope == "workspace" && find(ks.mcp, "k2")->project == project);

	const SetupSnapshot os = read_setup(*setup("opencode"), ctx);
	CHECK(os.mcp.size() == 1 && os.mcp[0].target == "o1" && os.integration.supported && !os.integration.can_change);
	const SetupSnapshot gs = read_setup(*setup("gemini"), ctx);
	CHECK(gs.mcp.size() == 1 && gs.mcp[0].scope == "user");

	// Codex lists through its CLI: not installed here
	const SetupSnapshot xs = read_setup(*setup("codex"), ctx);
	CHECK(xs.mcp.empty() && xs.mcp_error.find("codex") != std::string::npos);
	CHECK(xs.skills.size() == 1 && xs.skills[0].name == "use-railway");

	// unsupported: nothing runs, the reason is said
	McpSpec spec;
	spec.name = "x";
	spec.command = "x";
	const OpResult r = setup("opencode")->add_mcp(ctx, spec);
	CHECK(!r.ok && !r.error.empty() && r.command.empty());
	CHECK(!setup("gemini")->remove_mcp(ctx, "g1", "user").ok);

	// the snapshot as the assistant's tool answers it: what an engine does not have says so
	const Json oj = snapshot_json(os);
	CHECK(oj["mcp"]["supported"].as_bool() && !oj["mcp"]["can_add_remove"].as_bool() && !oj["skills"]["supported"].as_bool());
	CHECK(oj["mcp"]["servers"][0]["name"].as_string() == "o1" && !oj["mcp"]["servers"][0]["removable"].as_bool());
	const Json cj = snapshot_json(cs);
	CHECK(cj["mcp"]["can_add_remove"].as_bool() && cj["agents"]["list"].size() == 1 && cj["permissions"]["supported"].as_bool());
	// the values of a server's environment never leave: names only
	CHECK(cj.dump().find("secret") == std::string::npos && cj.dump().find("TOKEN") != std::string::npos);
}

void test_fake_cli(const fs::path& dir) {
	std::string python = Process::which("python3");
	if (python.empty()) python = Process::which("python");
	if (!python.empty() && Process::run({ python, "-c", "print(42)" }, fs::temp_directory_path()).out.find("42") == std::string::npos) python.clear();
	if (python.empty()) {
		std::printf("(no python: the fake CLIs are not run)\n");
		return;
	}
	const fs::path home = dir / "fhome", project = dir / "fproj", state = dir / "state";
	std::error_code ec;
	fs::create_directories(home, ec);
	fs::create_directories(project, ec);
	SetupContext ctx;
	ctx.home = home;
	ctx.roots = { project };
	ctx.exe = "/opt/odin/odin-editor";
	ctx.run = [python, state](const Argv& argv, const fs::path& cwd) {
		Argv real = { python, (fs::path(FAKES_DIR) / "fake_mcp_cli.py").string(), state.string() };
		real.insert(real.end(), argv.begin(), argv.end());
		return Process::run(real, cwd);
	};
	auto codex = setup("codex");
	std::string error;
	CHECK(codex->mcp_servers(ctx, error).empty() && error.empty());

	McpSpec spec;
	spec.name = "fs";
	spec.command = "npx";
	spec.args = { "-y", "@x/fs" };
	spec.env = { "K=v" };
	OpResult r = codex->add_mcp(ctx, spec);
	CHECK(r.ok && r.command == "codex mcp add fs --env K=v -- npx -y @x/fs");
	auto list = codex->mcp_servers(ctx, error);
	CHECK(list.size() == 1 && list[0].name == "fs" && list[0].target == "npx -y @x/fs" && list[0].env_keys == Argv{ "K" });

	// the integration: Odin's MCP server registered through the same CLI, then removed
	CHECK(!codex->integration(ctx, list).installed);
	CHECK(codex->install_integration(ctx).ok);
	list = codex->mcp_servers(ctx, error);
	const McpEntry* odin = find(list, "odin");
	CHECK(odin && odin->odin && odin->target == "/opt/odin/odin-editor --mcp" && codex->integration(ctx, list).installed);
	CHECK(codex->uninstall_integration(ctx).ok && !find(codex->mcp_servers(ctx, error), "odin"));

	// the CLI's refusal comes back as said
	spec.name = "bad";
	r = codex->add_mcp(ctx, spec);
	CHECK(!r.ok && r.error.find("invalid server") != std::string::npos);
	r = codex->remove_mcp(ctx, "nothing", "global");
	CHECK(!r.ok && r.error.find("No MCP server named") != std::string::npos);
	CHECK(codex->remove_mcp(ctx, "fs", "global").ok && codex->mcp_servers(ctx, error).empty());

	// checked before any CLI: a bad name, no command, a scope the engine does not have, KEY=value
	const size_t before = calls(state).size();
	spec.name = "has space";
	CHECK(!codex->add_mcp(ctx, spec).ok);
	spec.name = "ok";
	spec.command = "";
	CHECK(!codex->add_mcp(ctx, spec).ok);
	spec.command = "npx";
	spec.scope = "project";
	CHECK(!codex->add_mcp(ctx, spec).ok);
	spec.scope = "";
	spec.env = { "NOVALUE" };
	CHECK(!codex->add_mcp(ctx, spec).ok);
	CHECK(calls(state).size() == before);

	// Claude Code: a project's server is added in the project (claude mcp add -s project runs there)
	McpSpec c;
	c.name = "pg";
	c.command = "https://pg/mcp";
	c.scope = "project";
	r = setup("claude")->add_mcp(ctx, c);
	CHECK(r.ok);
	std::vector<Json> all = calls(state);
	CHECK(!all.empty() && all.back()["tool"].as_string() == "claude" &&
		(argv_of(all.back()) == Argv{ "mcp", "add", "-s", "project", "-t", "http", "pg", "https://pg/mcp" }) &&
		ran_in(all.back(), project));
	CHECK(setup("claude")->remove_mcp(ctx, "github", "user").ok);
	all = calls(state);
	CHECK((argv_of(all.back()) == Argv{ "mcp", "remove", "-s", "user", "github" }) && ran_in(all.back(), home));
	// Antigravity: flags before the name; Kiro: a workspace server in its project
	McpSpec a;
	a.name = "odin";
	a.command = "/opt/odin/odin-editor";
	a.args = { "--mcp" };
	CHECK(setup("agy")->add_mcp(ctx, a).ok);
	all = calls(state);
	CHECK(all.back()["tool"].as_string() == "agy" && (argv_of(all.back()) == Argv{ "mcp", "add", "odin", "--", "/opt/odin/odin-editor", "--mcp" }));
	a.scope = "workspace";
	CHECK(setup("kiro")->add_mcp(ctx, a).ok);
	all = calls(state);
	CHECK(all.back()["tool"].as_string() == "kiro-cli" && ran_in(all.back(), project) &&
		(argv_of(all.back()) == Argv{ "mcp", "add", "--name", "odin", "--scope", "workspace", "--command", "/opt/odin/odin-editor", "--args=[\"--mcp\"]" }));
	CHECK(setup("kiro")->remove_mcp(ctx, "k2", "workspace", project).ok);
	all = calls(state);
	CHECK((argv_of(all.back()) == Argv{ "mcp", "remove", "--name", "k2", "--scope", "workspace" }));
}

void test_permissions() {
	// the editor's own setting: [ai.engines.<id>] permission_mode
	const std::string toml = with_permission_mode("[ai]\nengine = \"claude\"\n", "codex", "plan");
	CHECK(toml.find("[ai.engines.codex]") != std::string::npos && toml.find("permission_mode = \"plan\"") != std::string::npos);
	CHECK(toml.find("engine = \"claude\"") != std::string::npos);
	EngineOverride o;
	o.id = "codex";
	o.permission_mode = "plan";
	const auto profiles = resolve_profiles({ o });
	const EngineProfile* codex = find_profile(profiles, "codex");
	CHECK(codex && codex->permission_mode == "plan");
	const SetupPermissions p = make_setup(*codex)->permissions();
	CHECK(p.supported && p.current == "plan" && p.choices.front().value.empty());
	bool bypass = false, plan = false;
	for (const PermissionChoice& c : p.choices) {
		bypass = bypass || c.value == "bypassPermissions";
		plan = plan || c.value == "plan";
	}
	CHECK(plan && !bypass); // bypass is never a default
	CHECK(!setup("kiro")->permissions().supported);
	// Claude Code's modes are the editor's own
	CHECK(setup("claude")->permissions().choices.size() == 6);
}

} // namespace

// the usage the status bar shows: Claude's rate_limit_event, Codex's rollout rate_limits
static void test_usage() {
	using namespace ed::engine;
	auto claude = [](const char* text) { return claude_usage_of(*ed::Json::parse(text), 1.0); };
	auto u = claude(R"({"type":"rate_limit_event","rate_limit_info":{"status":"allowed_warning","rateLimitType":"five_hour","resetsAt":4102444800,"utilization":0.5}})");
	CHECK(u && static_cast<int>(u->percent) == 50 && u->window == "5h" && u->resets_at == 4102444800);
	CHECK(u && usage_label(*u) == "50%");
	u = claude(R"({"type":"rate_limit_event","rate_limit_info":{"status":"allowed","unifiedWindows":{"five_hour":{"utilization":0.2,"resetsAt":1},"seven_day":{"utilization":0.81,"resetsAt":2}}}})");
	CHECK(u && static_cast<int>(u->percent) == 81 && u->window == "7d");
	u = claude(R"({"type":"rate_limit_event","rate_limit_info":{"status":"rejected","rateLimitType":"seven_day","resetsAt":5}})");
	CHECK(u && u->percent == 100.0);
	u = claude(R"({"type":"rate_limit_event","rate_limit_info":{"status":"allowed"}})");
	CHECK(u && u->percent < 0 && usage_label(*u).empty());
	CHECK(!claude(R"({"type":"assistant"})"));
	const std::string rollout = std::string(R"({"type":"event_msg","payload":{"type":"token_count","rate_limits":{"primary":{"used_percent":12.0,"window_minutes":300,"resets_in_seconds":60},"secondary":{"used_percent":3.0,"window_minutes":10080}}}})") + "\n" +
		R"({"type":"event_msg","payload":{"type":"token_count","rate_limits":{"primary":{"used_percent":64.4,"window_minutes":300},"secondary":{"used_percent":90.0,"window_minutes":10080,"resets_at":4102444800}}}})" + "\n" +
		R"({"type":"response_item","payload":{}})" + "\n";
	u = codex_usage_of(rollout, 1.0);
	CHECK(u && static_cast<int>(u->percent) == 90 && u->window == "7d" && u->resets_at == 4102444800);
	CHECK(!codex_usage_of("{\"type\":\"x\"}\n", 1.0));
}

// every engine's MCP servers and skills as one list (engine/mcp_all: the hub's MCP Servers and Skills views)
void test_mcp_all() {
	auto entry = [](std::string name, std::string scope, std::string target = "npx x") {
		McpEntry e;
		e.name = std::move(name);
		e.scope = std::move(scope);
		e.transport = "stdio";
		e.target = std::move(target);
		return e;
	};
	EngineMcpList claude{ "claude", "Claude", true, { "user", "project", "local" }, { entry("github", "user"), entry("Sentry", "project"), entry("github", "local") }, "" };
	EngineMcpList codex{ "codex", "Codex", true, { "user" }, { entry("github", "user"), entry("fs", "user", "uvx fs") }, "" };
	EngineMcpList opencode{ "opencode", "OpenCode", false, {}, { entry("fs", "global") }, "" };
	McpEntry odin = entry("odin", "user", "/Applications/Odin --mcp");
	odin.odin = true;
	codex.servers.push_back(odin);
	const std::vector<McpRow> rows = merge_mcp({ claude, codex, opencode });
	// one row per name, sorted case-insensitively: fs, github, odin, Sentry
	CHECK(rows.size() == 4);
	CHECK(rows.size() == 4 && rows[0].name == "fs" && rows[1].name == "github" && rows[2].name == "odin" && rows[3].name == "Sentry");
	if (rows.size() == 4) {
		// github: two scopes of Claude Code's and Codex's; its engines once each, in the lists' order
		CHECK(rows[1].on.size() == 3 && rows[1].engines() == std::vector<std::string>({ "claude", "codex" }));
		CHECK(rows[1].on[0].engine == "claude" && rows[1].on[1].entry.scope == "local" && rows[1].on[2].engine == "codex");
		// fs: Codex can remove it, OpenCode is read only
		CHECK(rows[0].engines() == std::vector<std::string>({ "codex", "opencode" }) && rows[0].on[0].can_write && !rows[0].on[1].can_write);
		CHECK(rows[0].first().target == "uvx fs");
		CHECK(rows[2].odin() && !rows[1].odin());
		// the filter: name, engine id or name, command, scope
		CHECK(mcp_row_matches(rows[0], "") && mcp_row_matches(rows[0], "uvx") && mcp_row_matches(rows[0], "opencode"));
		CHECK(mcp_row_matches(rows[3], "sent") && mcp_row_matches(rows[3], "project") && !mcp_row_matches(rows[3], "codex"));
	}
	CHECK(merge_mcp({}).empty());
	// where an added server goes on each engine
	CHECK(mcp_scope_for({ "user", "project", "local" }, false) == "user" && mcp_scope_for({ "user", "project", "local" }, true) == "project");
	CHECK(mcp_scope_for({ "global", "workspace" }, false) == "global" && mcp_scope_for({ "global", "workspace" }, true) == "workspace");
	CHECK(mcp_scope_for({ "user" }, true).empty() && mcp_scope_for({}, false).empty());
	// skills: merged by name, the first description kept
	SetupItem a{ "review", "Reviews a diff", "user", {} }, b{ "review", "", "project", {} }, c{ "deploy", "Ships it", "global", {} };
	const std::vector<SkillRow> skills = merge_skills({ { "claude", "Claude", { a } }, { "kiro", "Kiro", { b, c } } });
	CHECK(skills.size() == 2 && skills[0].name == "deploy" && skills[1].name == "review");
	if (skills.size() == 2) {
		CHECK(skills[1].description == "Reviews a diff" && skills[1].engines() == std::vector<std::string>({ "claude", "kiro" }));
		CHECK(skill_row_matches(skills[0], "kiro") && skill_row_matches(skills[0], "ships") && !skill_row_matches(skills[0], "claude"));
	}
}

// where a new skill can go: each engine's own skills folder, the one its Setup reads back
void test_skill_dirs(const fs::path& dir) {
	const fs::path home = dir / "skill-home";
	SkillTargetEnv env;
	env.home = home;
	env.project = dir / "proj";
	env.editor_skills = dir / "odin-skills";
	env.engines = { { "claude", "Claude" }, { "codex", "Codex" }, { "kiro", "Kiro" }, { "agy", "Antigravity" } };
	const std::vector<SkillTarget> t = skill_targets(env);
	std::vector<std::string> ids;
	for (const SkillTarget& x : t) ids.push_back(x.id);
	CHECK((ids == Argv{ "claude-project", "claude-user", "editor", "codex", "agy" })); // Kiro keeps no skills folder
	CHECK(t[0].dir == env.project / ".claude" / "skills" && t[1].dir == home / ".claude" / "skills" && t[2].dir == env.editor_skills);
	CHECK(t[3].dir == home / ".codex" / "skills" && t[4].dir == home / ".gemini" / "config" / "skills");
	CHECK(t[0].label.find("Claude") == 0 && t[3].label == "Codex");
	// the default engine's ticked: Claude Code's project folder when one is open, else the editor's own
	CHECK((default_skill_targets(t, "claude") == Argv{ "claude-project" }));
	CHECK((default_skill_targets(t, "codex") == Argv{ "codex" }));
	CHECK((default_skill_targets(t, "agy") == Argv{ "agy" }));
	CHECK((default_skill_targets(t, "kiro") == Argv{ "claude-project" })); // none of its own: the first
	SkillTargetEnv no_project = env;
	no_project.project.clear();
	CHECK((default_skill_targets(skill_targets(no_project), "claude") == Argv{ "editor" }));
	SkillTargetEnv only_codex = env;
	only_codex.engines = { { "codex", "Codex" } };
	only_codex.codex_home = files::generic(dir / "chome");
	const std::vector<SkillTarget> c = skill_targets(only_codex);
	CHECK(c.size() == 1 && c[0].dir == dir / "chome" / "skills");
	CHECK(skills_dir("opencode", env).empty() && skills_dir("claude", no_project, true).empty());
	// a skill written there is what each engine's Setup lists
	write(t[3].dir / "deploy" / "SKILL.md", "---\nname: deploy\ndescription: Ship it\n---\nSteps\n");
	write(t[4].dir / "deploy" / "SKILL.md", "---\nname: deploy\ndescription: Ship it\n---\nSteps\n");
	write(t[0].dir / "deploy" / "SKILL.md", "---\nname: deploy\ndescription: Ship it\n---\nSteps\n");
	SetupContext ctx;
	ctx.home = home;
	ctx.roots = { env.project };
	for (const char* id : { "codex", "agy", "claude" }) {
		const std::vector<SetupItem> list = setup(id)->skills(ctx);
		CHECK(std::any_of(list.begin(), list.end(), [](const SetupItem& i) { return i.name == "deploy"; }));
	}
}

// Odin's own skills copied into the engines that read a skills folder (their integration installed)
void test_publish_odin_skills(const fs::path& dir) {
	SkillTargetEnv env;
	env.home = dir / "pub-home";
	env.editor_skills = dir / "pub-odin";
	write(env.editor_skills / "review" / "SKILL.md", "---\nname: review\ndescription: Reviews\n---\nSteps\n");
	write(env.editor_skills / "review" / "scripts" / "check.sh", "echo ok\n");
	write(env.editor_skills / "ship" / "SKILL.md", "---\nname: ship\ndescription: Ships\n---\n");
	write(env.editor_skills / "notes" / "README.md", "not a skill\n"); // no SKILL.md: not one
	const fs::path codex = env.home / ".codex" / "skills";
	write(codex / "ship" / "SKILL.md", "mine\n"); // the user's own of that name: left alone
	PublishResult r = publish_odin_skills("codex", env);
	CHECK(r.ok && r.dir == codex && (r.written == Argv{ "review" }) && (r.skipped == Argv{ "ship" }) && r.removed.empty());
	std::string text;
	CHECK(files::read(codex / "review" / "scripts" / "check.sh", text) && text == "echo ok\n");
	CHECK(fs::exists(codex / "review" / kOdinSkillMark) && !fs::exists(codex / "notes"));
	CHECK(files::read(codex / "ship" / "SKILL.md", text) && text == "mine\n");
	// again: nothing changes
	r = publish_odin_skills("codex", env);
	CHECK(r.ok && r.written.empty() && (r.kept == Argv{ "review" }));
	// a changed skill is rewritten (a file gone from it goes too); one Odin no longer has is dropped
	write(env.editor_skills / "review" / "SKILL.md", "---\nname: review\ndescription: Reviews v2\n---\n");
	fs::remove(env.editor_skills / "review" / "scripts" / "check.sh");
	r = publish_odin_skills("codex", env);
	CHECK(r.ok && (r.written == Argv{ "review" }) && !fs::exists(codex / "review" / "scripts" / "check.sh"));
	fs::remove_all(env.editor_skills / "review");
	r = publish_odin_skills("codex", env);
	CHECK(r.ok && (r.removed == Argv{ "review" }) && !fs::exists(codex / "review") && fs::exists(codex / "ship" / "SKILL.md"));
	// Antigravity's folder; its Setup lists the copy
	write(env.editor_skills / "lint" / "SKILL.md", "---\nname: lint\ndescription: Lints\n---\n");
	r = publish_odin_skills("agy", env);
	CHECK(r.ok && r.dir == env.home / ".gemini" / "config" / "skills" && (r.written == Argv{ "lint", "ship" }) && r.skipped.empty());
	SetupContext ctx;
	ctx.home = env.home;
	const std::vector<SetupItem> list = setup("agy")->skills(ctx);
	CHECK(std::any_of(list.begin(), list.end(), [](const SetupItem& i) { return i.name == "lint"; }));
	// Claude Code (its plugin carries them), an engine with no skills folder: nothing written
	CHECK(!publish_odin_skills("claude", env).ok && !publish_odin_skills("kiro", env).ok && !fs::exists(env.home / ".claude"));
	// removed: Odin's copies only
	r = unpublish_odin_skills("agy", env);
	CHECK(r.ok && (r.removed == Argv{ "lint", "ship" }) && !fs::exists(env.home / ".gemini" / "config" / "skills" / "lint"));
	r = unpublish_odin_skills("codex", env);
	CHECK(r.ok && r.removed.empty() && fs::exists(codex / "ship" / "SKILL.md"));
}


// what the team reads of each engine (M2: the engine in use's setup, never ~/.claude for another engine): its own
// agents' folders, its agents as bots (their origin), its MCP servers' names without a CLI, its instructions as
// the workflow review's text, where a project's bot goes, Odin's bots published as its own agents (temp home)
void test_team_setup(const fs::path& dir) {
	const fs::path home = dir / "team-home", project = dir / "team-proj";
	write(home / ".claude" / "agents" / "impl.md", "---\nname: impl\ndescription: Implements\n---\nBuild it.\n");
	write(home / ".claude" / "CLAUDE.md", "Claude rules.\n");
	write(home / ".gemini" / "config" / "agents" / "revisor.md", "---\nname: revisor\ndescription: Reviews diffs\ntools: Read\n---\nReview.\n");
	write(project / ".agents" / "agents" / "bare" / "agent.json", R"({"name": "bare-agent", "description": "Clean slate."})");
	write(home / ".gemini" / "GEMINI.md", "# Agy rules\nOrchestrate: delegate to subagents.\n");
	write(project / "AGENTS.md", "Project rules for agents.\n");
	write(home / ".config" / "opencode" / "agent" / "docs.md", "---\ndescription: Writes docs\ntools:\n  write: false\n---\nDocs.\n");
	write(home / ".kiro" / "agents" / "ops.json", R"({"name": "ops", "description": "Runs ops"})");
	write(home / ".kiro" / "steering" / "style.md", "Kiro style.\n");
	write(home / ".codex" / "config.toml", "model = \"x\"\n[mcp_servers.fs]\ncommand = \"npx\"\n[mcp_servers.fs.env]\nA = \"1\"\n[mcp_servers.\"my.srv\"]\nurl = \"https://x\"\n");
	write(home / ".codex" / "AGENTS.md", "Codex global rules.\n");
	SetupContext ctx;
	ctx.home = home;
	ctx.roots = { project };
	ctx.run = [](const Argv&, const fs::path&) {
		CHECK(false); // the team's reads never run a CLI
		return ProcessResult{};
	};

	// each engine's own agents, from its own folders only
	auto names = [](const std::vector<team::NativeAgent>& list) {
		Argv out;
		for (const team::NativeAgent& a : list) out.push_back(a.name);
		return out;
	};
	CHECK((names(setup("agy")->native_agents(ctx)) == Argv{ "bare-agent", "revisor" }));
	CHECK((names(setup("claude")->native_agents(ctx)) == Argv{ "impl" }));
	CHECK((names(setup("opencode")->native_agents(ctx)) == Argv{ "docs" }));
	CHECK((names(setup("kiro")->native_agents(ctx)) == Argv{ "ops" }));
	CHECK(setup("codex")->native_agents(ctx).empty() && setup("gemini")->native_agents(ctx).empty());

	// the team of Antigravity: its agents as bots (not Claude Code's), Antigravity's by origin, no Claude tool names
	const team::EngineSetup agy = setup("agy")->discover(ctx);
	CHECK(agy.agents.size() == 2);
	for (const team::Teammate& t : agy.agents) {
		CHECK(t.origin == "agy" && t.id != "impl");
		if (t.id == "revisor") CHECK(t.scope == team::Scope::User && t.description == "Reviews diffs" && t.instructions.find("Review.") != std::string::npos && t.tools.empty());
		if (t.id == "bare-agent") CHECK(t.scope == team::Scope::Project);
	}
	CHECK(agy.skills.empty() && agy.mcp_servers.empty());
	const team::EngineSetup kiro = setup("kiro")->discover(ctx);
	CHECK(kiro.agents.size() == 1 && kiro.agents[0].origin == "kiro");
	CHECK(setup("claude")->discover(ctx).agents.size() == 1 && setup("claude")->discover(ctx).agents[0].origin == "claude");
	// Codex: its MCP servers' names read from config.toml (`codex mcp list` is not run for the roster)
	CHECK((setup("codex")->discover(ctx).mcp_servers == Argv{ "fs", "my.srv" }));
	CHECK((codex_mcp_names("[mcp_servers.a]\n[mcp_servers.a.env]\n[other]\n[mcp_servers.'b']\n") == Argv{ "a", "b" }));

	// the workflow review reads the engine's own instructions, not CLAUDE.md
	const team::SetupText agy_text = setup("agy")->setup_text(ctx);
	CHECK(agy_text.text.find("Orchestrate: delegate") != std::string::npos && agy_text.text.find("Project rules for agents.") != std::string::npos);
	CHECK(agy_text.text.find("Claude rules.") == std::string::npos && agy_text.text.find("- revisor: Reviews diffs") != std::string::npos);
	const team::SetupText codex_text = setup("codex")->setup_text(ctx);
	CHECK(codex_text.text.find("Codex global rules.") != std::string::npos && codex_text.text.find("Project rules for agents.") != std::string::npos);
	CHECK(codex_text.text.find("Claude rules.") == std::string::npos && codex_text.hash != agy_text.hash);
	CHECK(setup("kiro")->setup_text(ctx).text.find("Kiro style.") != std::string::npos);
	CHECK(setup("claude")->setup_text(ctx).text.find("Claude rules.") != std::string::npos);

	// where a project's bot made in Odin goes; the folders as the UI names them
	CHECK(setup("claude")->project_bots_dir(project) == project / ".claude" / "agents" && setup("kiro")->project_bots_dir(project) == project / ".kiro" / "agents");
	CHECK(setup("codex")->project_bots_dir(project) == project / ".odin" / "agents" && setup("agy")->project_bots_dir(project) == project / ".odin" / "agents");
	CHECK(setup("agy")->user_agents_label() == "~/.gemini/config/agents" && setup("codex")->user_agents_label().empty());
	CHECK(setup("agy")->config_dir(home) == home / ".gemini" / "config" && setup("codex")->config_dir(home) == home / ".codex");

	// Odin's bots as Antigravity's / OpenCode's / Kiro's own agents: odin-<id> files, the stale ones removed
	team::Teammate revi;
	revi.id = "revi";
	revi.name = "Revi";
	revi.description = "Reviews: carefully";
	CHECK(setup("agy")->caps().publish && setup("opencode")->caps().publish && setup("kiro")->caps().publish);
	CHECK(!setup("codex")->caps().publish && !setup("claude")->caps().publish && !setup("codex")->publish_agents(ctx, { { revi, "x" } }).ok);
	const fs::path agy_dir = home / ".gemini" / "config" / "agents";
	write(agy_dir / "odin-gone.md", "---\nname: odin-gone\n---\n");
	OpResult r = setup("agy")->publish_agents(ctx, { { revi, "You review." } });
	std::string text;
	CHECK(r.ok && files::read(agy_dir / "odin-revi.md", text) && text.starts_with("---\nname: odin-revi\ndescription: \"Reviews: carefully\"\n---\nYou review."));
	CHECK(!fs::exists(agy_dir / "odin-gone.md") && fs::exists(agy_dir / "revisor.md"));
	CHECK((names(setup("agy")->native_agents(ctx)) == Argv{ "bare-agent", "revisor" })); // Odin's own left out of the user's agents
	CHECK(setup("agy")->published_agent(ctx, "revi") == agy_dir / "odin-revi.md");
	r = setup("opencode")->publish_agents(ctx, { { revi, "Docs." } });
	CHECK(r.ok && files::read(home / ".config" / "opencode" / "agent" / "odin-revi.md", text) && text.starts_with("---\ndescription: \"Reviews: carefully\"\n---\n"));
	r = setup("kiro")->publish_agents(ctx, { { revi, "Ops." } });
	CHECK(r.ok && files::read(home / ".kiro" / "agents" / "odin-revi.json", text) && text.find("\"prompt\":\"Ops.\"") != std::string::npos);
	CHECK((names(setup("kiro")->native_agents(ctx)) == Argv{ "ops" }));
	r = setup("agy")->unpublish_agents(ctx);
	CHECK(r.ok && !fs::exists(agy_dir / "odin-revi.md") && fs::exists(agy_dir / "revisor.md"));
}

int main() {
	for (const char* v : { "CLAUDE_CONFIG_DIR", "CODEX_HOME", "KIRO_HOME" }) unset(v);
	const fs::path dir = fs::temp_directory_path() / "odin-engine-setup-test";
	std::error_code ec;
	fs::remove_all(dir, ec);
	fs::create_directories(dir, ec);
	test_caps();
	test_argv();
	test_parsers();
	test_files(dir);
	test_fake_cli(dir);
	test_permissions();
	test_usage();
	test_mcp_all();
	test_skill_dirs(dir);
	test_publish_odin_skills(dir);
	test_team_setup(dir);
	fs::remove_all(dir, ec);
	std::printf("%d checks, %d failures\n", g_checks, g_failures);
	return g_failures == 0 ? 0 : 1;
}
