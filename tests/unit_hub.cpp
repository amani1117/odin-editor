// The Claude hub's pure side (src/hub/hub_model): the user's MCP servers read from their files,
// the live status of a session's init line, skills, team packs (round trip, rejected packs,
// import plan), templates, and the deliverable previews (CSV, HTML -> Markdown).
#include "hub/hub_model.hpp"

#include <cstdio>
#include <fstream>
#include <string>

namespace {

int g_failures = 0;
int g_checks = 0;

#define CHECK(condition)                                                                  \
	do {                                                                                  \
		++g_checks;                                                                       \
		if (!(condition)) {                                                               \
			++g_failures;                                                                 \
			std::fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #condition); \
		}                                                                                 \
	} while (0)

namespace fs = std::filesystem;
using namespace ed;

void write(const fs::path& file, const std::string& text) {
	std::error_code error;
	fs::create_directories(file.parent_path(), error);
	std::ofstream(file, std::ios::binary) << text;
}

const hub::McpServer* find(const std::vector<hub::McpServer>& list, const std::string& name) {
	for (const auto& s : list)
		if (s.name == name) return &s;
	return nullptr;
}

void test_mcp(const fs::path& dir) {
	const fs::path claude = dir / ".claude", json = dir / ".claude.json", proj = dir / "proj", plugin = dir / "plugins" / "sentry";
	write(json, R"({"mcpServers":{"railway":{"command":"npx","args":["-y","@railway/mcp"],"env":{"TOKEN":"secret"}}},
		"projects":{")" + proj.generic_string() + R"(":{"mcpServers":{"pg":{"type":"stdio","command":"pg-mcp"}},"enabledMcpjsonServers":["docs"]}}})");
	write(proj / ".mcp.json", R"({"mcpServers":{"docs":{"type":"http","url":"https://docs.example/mcp"},"other":{"command":"x"}}})");
	write(claude / "settings.json", R"({"disabledMcpjsonServers":["other"],"enabledPlugins":{"sentry@m":true,"off@m":false}})");
	write(claude / "plugins" / "installed_plugins.json", R"({"plugins":{"sentry@m":[{"installPath":")" + plugin.generic_string() +
		R"("}],"off@m":[{"installPath":"/nowhere"}]}})");
	write(plugin / ".mcp.json", R"({"sentry":{"type":"http","url":"https://mcp.sentry.dev/mcp"}})");
	const auto list = hub::mcp_servers(claude, json, { proj });
	CHECK(list.size() == 5);
	const auto* railway = find(list, "railway");
	CHECK(railway && railway->scope == "user" && railway->transport == "stdio" && railway->target == "npx -y @railway/mcp");
	CHECK(railway && railway->env_keys.size() == 1 && railway->env_keys[0] == "TOKEN"); // the name, never the value
	const auto* pg = find(list, "pg");
	CHECK(pg && pg->scope == "local" && pg->project == proj);
	const auto* docs = find(list, "docs");
	CHECK(docs && docs->scope == "project" && docs->transport == "http" && !docs->needs_approval && !docs->disabled);
	const auto* other = find(list, "other");
	CHECK(other && other->disabled && !other->needs_approval);
	const auto* sentry = find(list, "plugin:sentry:sentry");
	CHECK(sentry && sentry->scope == "plugin" && sentry->plugin == "sentry");
	CHECK(list.front().scope == "user" && list.back().scope == "plugin");
	CHECK(hub::mcp_remove_command(*railway) == "claude mcp remove \"railway\" -s user");
	CHECK(hub::mcp_remove_command(*sentry) == "claude plugin disable sentry");

	// a session's init line: statuses and tool counts
	const auto j = Json::parse(R"({"type":"system","subtype":"init","mcp_servers":[{"name":"railway","status":"connected"},
		{"name":"plugin:sentry:sentry","status":"needs-auth"}],"tools":["Bash","mcp__railway__list","mcp__railway__deploy","mcp__plugin_sentry_sentry__whoami"]})");
	CHECK(j.has_value());
	const auto live = hub::mcp_live_of(*j, 100);
	CHECK(live.size() == 2);
	CHECK(live.at("railway").status == "connected" && live.at("railway").tools == 2);
	CHECK(live.at("plugin:sentry:sentry").status == "needs-auth" && live.at("plugin:sentry:sentry").tools == 1);
	hub::clear_mcp_live();
	hub::note_mcp_init(*j);
	CHECK(hub::mcp_live().size() == 2);
	hub::note_mcp_init(*Json::parse(R"({"type":"system","subtype":"init"})")); // none: nothing forgotten
	CHECK(hub::mcp_live().size() == 2);
	// mcp_status (a session's engine asked): the error and the tools' names; a later init line with the
	// same status keeps them, one with another status (signed in) does not
	{
		engine::McpServerState sentry;
		sentry.name = "plugin:sentry:sentry";
		sentry.status = "needs-auth";
		sentry.error = "needs authentication";
		sentry.transport = "http";
		hub::note_mcp_states({ sentry });
		CHECK(hub::mcp_live().at("plugin:sentry:sentry").error == "needs authentication");
		hub::note_mcp_init(*j);
		CHECK(hub::mcp_live().at("plugin:sentry:sentry").error == "needs authentication" && hub::mcp_live().at("plugin:sentry:sentry").transport == "http");
		sentry.status = "connected";
		sentry.error.clear();
		sentry.tools = { "whoami", "search_issues" };
		hub::note_mcp_states({ sentry });
		const auto now = hub::mcp_live().at("plugin:sentry:sentry");
		CHECK(now.status == "connected" && now.error.empty() && now.tools == 2 && now.tool_names.size() == 2);
	}
	// per engine: a Codex session's report is Codex's only; without an engine, the engine in use
	{
		engine::McpServerState gh;
		gh.name = "github";
		gh.status = "failed";
		hub::note_mcp_states("codex", { gh });
		CHECK(hub::mcp_live("codex").at("github").status == "failed" && !hub::mcp_live().contains("github") && hub::mcp_live("agy").empty());
		hub::set_mcp_default_engine([] { return std::string("agy"); });
		gh.status = "connected";
		hub::note_mcp_states({ gh });
		CHECK(hub::mcp_live("agy").at("github").status == "connected" && hub::mcp_live("codex").at("github").status == "failed");
		hub::set_mcp_default_engine({});
		hub::note_mcp_states("", { gh }); // "" is Claude Code's
		CHECK(hub::mcp_live("claude").contains("github"));
	}
	hub::clear_mcp_live();

	team::Teammate a, b;
	a.id = "ops";
	a.tools = { "Bash", "mcp__railway__deploy" };
	b.id = "rev";
	b.tools = { "Read" };
	const auto users = hub::teammates_using(*railway, { a, b });
	CHECK(users.size() == 1 && users[0] == "ops");
}

void test_skills(const fs::path& dir) {
	const fs::path claude = dir / "sk" / ".claude", proj = dir / "sk" / "proj", editor = dir / "sk" / "editor-skills";
	write(claude / "skills" / "deploy" / "SKILL.md", "---\nname: deploy\ndescription: \"Use when deploying\"\n---\nbody\n");
	write(proj / ".claude" / "skills" / "lint" / "SKILL.md", "---\nname: lint\ndescription: Use when linting\n---\n");
	write(editor / "mine" / "SKILL.md", "---\nname: mine\ndescription: Use when mine\n---\n");
	const auto skills = hub::all_skills(claude, { proj }, editor);
	CHECK(skills.size() == 3);
	CHECK(skills.size() == 3 && skills[0].name == "deploy" && skills[0].description == "Use when deploying" && skills[0].source == "user");
	CHECK(skills.size() == 3 && skills[1].source == "project" && skills[2].source == "editor");

	CHECK(hub::skill_slug("Deploy the API!") == "deploy-the-api");
	CHECK(hub::skill_slug("  ") == "skill");
	hub::TurnDigest turn;
	turn.prompt = "Bump the Go version in every service and fix the build";
	turn.steps = { { "Bash", "go version" }, { "Edit", "svc/a/go.mod" }, { "Edit", "svc/a/go.mod" }, { "Bash", "go build ./..." } };
	turn.files = { "svc/a/go.mod", "svc/b/go.mod" };
	turn.commands = { "go build ./...", "go build ./..." };
	turn.answer = "All services build with Go 1.24.";
	const std::string md = hub::skill_template(turn, "go-bump");
	CHECK(md.starts_with("---\nname: go-bump\n"));
	CHECK(hub::skill_problem(md).empty());
	CHECK(md.find("3. Bash: go build ./...") != std::string::npos); // the repeated Edit folded
	CHECK(md.find("`svc/a/*.mod`") != std::string::npos);
	CHECK(md.find("go build ./...\ngo build") == std::string::npos); // commands once each
	CHECK(hub::skill_prompt(turn).find("Bump the Go version") != std::string::npos);
	const std::string reply = "Here it is:\n```markdown\n---\nname: x-y\ndescription: Use when x\n---\n# x\n```\nDone.";
	CHECK(hub::skill_from_reply(reply) == "---\nname: x-y\ndescription: Use when x\n---\n# x\n");
	CHECK(hub::skill_from_reply("no skill here").empty());
	CHECK(!hub::skill_problem("# no frontmatter").empty());
	CHECK(!hub::skill_problem("---\nname: Bad Name\ndescription: d\n---\n").empty());
	CHECK(!hub::skill_problem("---\nname: ok\n---\n").empty());
}

void test_packs(const fs::path& dir) {
	hub::Pack pack;
	pack.name = "Team";
	pack.agents.push_back({ "revi", "---\nname: revi\ndescription: Reviews\ntools: Read, Bash\nmascot: revi\n---\nYou review.\n" });
	pack.skills.push_back({ "deploy", { { "SKILL.md", "---\nname: deploy\ndescription: d\n---\n" }, { "run.sh", "#!/bin/sh\necho hi\n" } } });
	std::string error;
	const auto back = hub::pack_from_json(hub::pack_to_json(pack), error);
	CHECK(back.has_value());
	CHECK(back && back->agents.size() == 1 && back->agents[0].text == pack.agents[0].text);
	CHECK(back && back->skills.size() == 1 && back->skills[0].files.size() == 2);
	CHECK(hub::has_scripts(pack.skills[0]));

	// rejected: another format, a path out of the folder, an agent without a description, a binary file
	CHECK(!hub::pack_from_json(R"({"format":"x"})", error));
	CHECK(!hub::pack_from_json(R"({"format":"custom-editor-pack","version":1,"skills":[{"name":"a","files":[{"path":"../../.bashrc","text":"x"}]}]})", error));
	CHECK(error.find("outside") != std::string::npos);
	CHECK(!hub::pack_from_json(R"({"format":"custom-editor-pack","version":1,"skills":[{"name":"a","files":[{"path":"/etc/x","text":"x"}]}]})", error));
	CHECK(!hub::pack_from_json(R"({"format":"custom-editor-pack","version":1,"agents":[{"id":"a","text":"no frontmatter"}]})", error));
	CHECK(!hub::pack_from_json(R"({"format":"custom-editor-pack","version":1,"skills":[{"name":"a","files":[{"path":"x.md","text":"x"}]}]})", error)); // no SKILL.md
	CHECK(!hub::pack_from_json(R"({"format":"custom-editor-pack","version":9,"agents":[]})", error));
	CHECK(!hub::pack_from_json(R"({"format":"custom-editor-pack","version":1})", error)); // empty

	// the plan: new, replaced (with a diff summary), same
	const auto plan = hub::plan_import(pack, { { "revi", "---\nname: revi\ndescription: old\n---\nold\n" } },
		{ { "deploy", "---\nname: deploy\ndescription: d\n---\n" } });
	CHECK(plan.size() == 2);
	CHECK(plan[0].action == hub::ImportItem::Action::Replace && plan[0].note.find("runs shell commands") != std::string::npos);
	CHECK(plan[1].action == hub::ImportItem::Action::Same && plan[1].note.find("has scripts") != std::string::npos);
	CHECK(hub::diff_summary("a\nb\n", "a\nc\nd\n") == "+2 \xE2\x88\x92" "1 lines");

	// a repository's .claude folder -> a pack
	const fs::path repo = dir / "repo" / ".claude";
	write(repo / "agents" / "a.md", "---\nname: a\ndescription: A\n---\nx\n");
	write(repo / "agents" / "a.memory.md", "notes, not an agent\n");
	write(repo / "agents" / "broken.md", "no frontmatter\n");
	write(repo / "skills" / "s" / "SKILL.md", "---\nname: s\ndescription: S\n---\n");
	write(repo / "skills" / "s" / "ref" / "notes.md", "more\n");
	const hub::Pack folder = hub::pack_from_folder(repo / "agents", repo / "skills", "repo");
	CHECK(folder.agents.size() == 1 && folder.agents[0].id == "a");
	CHECK(folder.skills.size() == 1 && folder.skills[0].files.size() == 2 && folder.skills[0].files[1].first == "ref/notes.md");
	// every engine's project format: Codex's .agents/skills, OpenCode's, Kiro's; the first folder wins a name
	const fs::path root = dir / "repo";
	write(root / ".agents" / "skills" / "s" / "SKILL.md", "---\nname: s\ndescription: other\n---\n");
	write(root / ".agents" / "skills" / "lint" / "SKILL.md", "---\nname: lint\ndescription: Lints\n---\n");
	write(root / ".opencode" / "skill" / "ship" / "SKILL.md", "---\nname: ship\ndescription: Ships\n---\n");
	write(root / ".kiro" / "agents" / "k.md", "---\nname: k\ndescription: K\n---\nx\n");
	write(root / "skills" / "plain" / "SKILL.md", "---\nname: plain\ndescription: P\n---\n"); // dot-folders found: not read
	const hub::Pack all = hub::pack_from_repo(root, "repo");
	CHECK(all.agents.size() == 2 && all.skills.size() == 3);
	CHECK(all.skills.size() == 3 && all.skills[0].name == "s" && all.skills[0].files[0].second.find("description: S") != std::string::npos);
	const fs::path bare = dir / "bare";
	write(bare / "skills" / "plain" / "SKILL.md", "---\nname: plain\ndescription: P\n---\n");
	CHECK(hub::pack_from_repo(bare, "bare").skills.size() == 1);
	CHECK(hub::project_layout("claude") && hub::project_layout("codex") && hub::project_layout("codex")->agents.empty() && !hub::project_layout("kiro"));

	// templates: valid agent definitions, distinct ids
	const auto& t = hub::templates();
	CHECK(t.size() == 4);
	for (const auto& tpl : t) {
		const auto parsed = team::parse_markdown(team::to_markdown(tpl.teammate));
		CHECK(parsed && parsed->id == tpl.teammate.id && !parsed->description.empty());
		CHECK(!tpl.teammate.tools.empty() && team::mascot(tpl.teammate.mascot) != nullptr);
	}
}

void test_previews() {
	const auto rows = hub::parse_csv("a,b,c\n1,\"x, y\",\"say \"\"hi\"\"\"\n2,\"multi\nline\",3\r\n\n", ',');
	CHECK(rows.size() == 3);
	CHECK(rows.size() == 3 && rows[1][1] == "x, y" && rows[1][2] == "say \"hi\"" && rows[2][1] == "multi\nline");
	CHECK(hub::sniff_delimiter("a;b;c\n1;2;3\n", ".csv") == ';');
	CHECK(hub::sniff_delimiter("a,b\n", ".tsv") == '\t');
	CHECK(hub::numeric_column(rows, 0) && !hub::numeric_column(rows, 1));
	CHECK(hub::parse_csv("\xEF\xBB\xBFh\n1\n", ',')[0][0] == "h"); // BOM

	const std::string md = hub::html_to_markdown(
		"<html><head><title>x</title><style>p{}</style></head><body><h1>Report &amp; notes</h1>"
		"<script>alert(1)</script><p>Some <b>bold</b> and <a href=\"https://x.io\">a link</a> "
		"and <a href=\"javascript:evil()\">bad</a>.</p><ul><li>one</li><li>two</li></ul>"
		"<table><tr><th>K</th><th>V</th></tr><tr><td>a</td><td>1</td></tr></table><pre>x  = 1\n</pre><!-- gone --></body></html>");
	CHECK(md.find("# Report & notes") != std::string::npos);
	CHECK(md.find("alert") == std::string::npos && md.find("p{}") == std::string::npos && md.find("gone") == std::string::npos);
	CHECK(md.find("**bold**") != std::string::npos && md.find("[a link](https://x.io)") != std::string::npos);
	CHECK(md.find("javascript") == std::string::npos && md.find("bad") != std::string::npos);
	CHECK(md.find("- one\n- two") != std::string::npos);
	CHECK(md.find("| K | V |\n| --- | --- |\n| a | 1 |") != std::string::npos);
	CHECK(md.find("```\nx  = 1\n```") != std::string::npos);
	CHECK(hub::preview_kind("r.HTML") == hub::PreviewKind::Html && hub::preview_kind("a.tsv") == hub::PreviewKind::Table &&
		  hub::preview_kind("a.pdf") == hub::PreviewKind::Pdf && hub::preview_kind("a.go") == hub::PreviewKind::None);
}

} // namespace

int main() {
	const fs::path dir = fs::temp_directory_path() / "odin_hub_tests";
	std::error_code error;
	fs::remove_all(dir, error);
	fs::create_directories(dir, error);
	test_mcp(dir);
	test_skills(dir);
	test_packs(dir);
	test_previews();
	fs::remove_all(dir, error);
	std::printf("%d checks, %d failures\n", g_checks, g_failures);
	return g_failures == 0 ? 0 : 1;
}
