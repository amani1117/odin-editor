// Multi-engine orchestration (src/flow, docs/flows.md): the flow YAML and its validation, STATUS
// parsing, the execution graph built from event streams and its layout, the handoff package and its
// trimming, the per-engine "step done" signals, budgets and round limits, model matching; then the
// orchestrator for real: delegations through the MCP tool to fake engines (a Claude-shaped caller,
// a Codex-shaped ACP callee, tests/fakes/fake_flow_agent.py), a flow with a review loop, and a fan-out
// in git worktrees of a temporary repository (merged back without touching the user's own changes).
#include "session/agent_protocol.hpp"
#include "core/files.hpp"
#include "core/process.hpp"
#include "engine/acp_protocol.hpp"
#include "engine/engine_setup.hpp"
#include "flow/flow_model.hpp"
#include "flow/flow_yaml.hpp"
#include "flow/orchestrator.hpp"
#include "flow/worktrees.hpp"
#include "mcp/mcp_server.hpp"
#include "team/claude_config.hpp"
#include "team/teammate.hpp"

#include <chrono>
#include <cstdio>
#include <deque>
#include <format>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <thread>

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
using namespace ed::flow;

std::string read(const fs::path& p) {
	std::string s;
	files::read(p, s);
	return s;
}

// ---------------------------------------------------------------------------
//  YAML
// ---------------------------------------------------------------------------

void test_yaml() {
	YamlError e;
	auto j = parse_yaml(R"(# a comment
name: feature   # trailing comment
count: 3
ratio: 2.5
on: true
none: ~
quoted: "a # not a comment: \"x\""
single: 'it''s'
list:
  - a
  - b: 1
    c: [x, "y, z", { k: v }]
  -
    - nested
inline: { a: 1, b: [1, 2] }
multi: [one,
  two, three]
text: |
  line one
    indented
  # not a comment

  after blank
folded: >-
  a
  b
seq_same_indent:
- p
- q
)",
		e);
	CHECK(j.has_value());
	if (!j) {
		std::fprintf(stderr, "yaml error %d: %s\n", e.line, e.message.c_str());
		return;
	}
	const Json& d = *j;
	CHECK(d["name"].as_string() == "feature");
	CHECK(d["count"].as_number() == 3.0 && d["ratio"].as_number() == 2.5);
	CHECK(d["on"].as_bool() && d["none"].is_null());
	CHECK(d["quoted"].as_string() == "a # not a comment: \"x\"");
	CHECK(d["single"].as_string() == "it's");
	CHECK(d["list"].size() == 3 && d["list"][0].as_string() == "a" && d["list"][1]["b"].as_number() == 1.0);
	CHECK(d["list"][1]["c"][1].as_string() == "y, z" && d["list"][1]["c"][2]["k"].as_string() == "v");
	CHECK(d["list"][2][0].as_string() == "nested");
	CHECK(d["inline"]["b"].size() == 2 && d["multi"].size() == 3 && d["multi"][2].as_string() == "three");
	CHECK(d["text"].as_string() == "line one\n  indented\n# not a comment\n\nafter blank\n");
	CHECK(d["folded"].as_string() == "a b");
	CHECK(d["seq_same_indent"].size() == 2);
	// errors with their line
	CHECK(!parse_yaml("a: 1\n\tb: 2\n", e) && e.line == 2 && e.message.find("tabs") != std::string::npos);
	CHECK(!parse_yaml("a: [1, 2\n", e));
	CHECK(!parse_yaml("a: 1\na: 2\n", e) && e.line == 2);
	CHECK(!parse_yaml("a: *ref\n", e) && e.message.find("not supported") != std::string::npos);
	CHECK(!parse_yaml("a: 1\n   b: 2\n", e) && e.line == 2);
	CHECK(!parse_yaml("just a line\n", e) && e.line == 1);
	CHECK(parse_yaml("", e).has_value());
}

// ---------------------------------------------------------------------------
//  Specs and validation
// ---------------------------------------------------------------------------

void test_specs() {
	// the templates are valid
	Known known;
	known.check_teammates = known.check_engines = true;
	known.teammates = { "maestro", "fixo", "revi", "bugsy", "testa" };
	known.engines = { "claude", "codex", "gemini" };
	for (const auto& [name, yaml] : templates()) {
		std::vector<Issue> issues;
		auto s = parse_flow(yaml, name, issues);
		CHECK(s.has_value());
		if (s) validate(*s, known, issues);
		if (has_errors(issues)) std::fprintf(stderr, "template %s: %s\n", name.c_str(), format_issues(issues, name).c_str());
		CHECK(!has_errors(issues));
	}
	{
		std::vector<Issue> issues;
		auto s = parse_flow(templates()[0].second, "feature", issues);
		CHECK(s && s->steps.size() == 3 && s->steps[2].loop_until == "APPROVED" && s->steps[2].max_rounds == 3);
		CHECK(s && s->steps[2].on.at("CHANGES_REQUESTED") == "implement" && s->steps[0].approve);
		CHECK(s && s->budget.max_cost_usd == 10.0 && s->inputs.size() == 1 && s->inputs[0].required);
	}
	// mistakes, with clear messages
	const char* bad = R"(name: bad
stepz: 1
steps:
  - id: plan
    teammate: maestro
    promt: hi
  - id: review
    teammate: revi
    engine: astra
    after: [plann]
    prompt: review
    on: { BLOCKED: triag }
    loop_until: approved
  - id: fan
    prompt: x
    parallel:
      - { teammate: revi, engine: codex, model: astra }
      - { teammate: nobody, engine: claude }
    merge: judge
)";
	std::vector<Issue> issues;
	auto s = parse_flow(bad, "bad", issues);
	CHECK(s.has_value());
	if (s) validate(*s, known, issues);
	const std::string all = format_issues(issues, "bad.yml");
	auto has = [&](const char* text) {
		const bool found = all.find(text) != std::string::npos;
		if (!found) std::fprintf(stderr, "missing in issues: %s\n---\n%s\n", text, all.c_str());
		return found;
	};
	CHECK(has("unknown key \"stepz\" (did you mean \"steps\"?)"));
	CHECK(has("unknown key \"promt\" (did you mean \"prompt\"?)"));
	CHECK(has("bad.yml:6:"));
	CHECK(has("step \"plan\": no prompt"));
	CHECK(has("after: names no step \"plann\", did you mean \"plan\"?"));
	CHECK(has("on.BLOCKED names no step \"triag\""));
	CHECK(has("no engine \"astra\" is configured"));
	CHECK(has("engine: codex, model: astra"));
	CHECK(has("[ai.engines.astra]"));
	CHECK(has("no teammate \"nobody\""));
	CHECK(has("merge: judge needs judge:"));
	CHECK(s && s->steps[1].loop_until == "APPROVED"); // upper case
	// cycles in after:
	issues.clear();
	auto c = parse_flow("name: c\nsteps:\n  - { id: a, teammate: x, prompt: p, after: [b] }\n  - { id: b, teammate: x, prompt: p, after: [a] }\n", "c", issues);
	CHECK(c.has_value());
	if (c) validate(*c, {}, issues);
	CHECK(format_issues(issues, {}).find("makes a cycle") != std::string::npos);
	// a broken YAML: the line
	issues.clear();
	CHECK(!parse_flow("name: x\nsteps:\n  - id: a\n\tteammate: b\n", "x", issues));
	CHECK(!issues.empty() && issues[0].line == 4);
	// render
	CHECK(render("Do {{ input }} after {{steps.plan.report}}{{missing}}.", { { "input", "X" }, { "steps.plan.report", "P" } }) == "Do X after P.");
	// load: a project flow replaces a template of the same name, a broken one is listed with its issues
	const fs::path dir = fs::temp_directory_path() / "odin_flow_specs";
	std::error_code ec;
	fs::remove_all(dir, ec);
	fs::create_directories(dir, ec);
	files::write(dir / "feature.yml", "name: feature\ndescription: mine\nsteps:\n  - { id: a, teammate: maestro, prompt: hi }\n");
	files::write(dir / "broken.yaml", "steps: [\n");
	const auto loaded = load_flows({ { dir, "project" } });
	bool mine = false, broken = false;
	for (const auto& l : loaded) {
		if (l.spec.name == "feature") mine = l.spec.description == "mine" && l.spec.scope == "project";
		if (l.spec.name == "broken") broken = has_errors(l.issues);
	}
	CHECK(mine && broken && loaded.size() == templates().size() + 1);
	fs::remove_all(dir, ec);
}

void test_status() {
	CHECK(status_word("done\n\nSTATUS: READY") == "READY");
	CHECK(status_word("## STATUS: changes_requested\nmore") == "CHANGES_REQUESTED");
	CHECK(status_word("**STATUS:** APPROVED") == "APPROVED");
	CHECK(status_word("Status: blocked — need the key") == "BLOCKED");
	CHECK(status_word("STATUS: A\n...\nSTATUS: B") == "B");
	CHECK(status_word("no status here, MYSTATUS: X") == "");
	CHECK(status_word("") == "");
	CHECK(status_kind("APPROVED", {}) == "ok" && status_kind("BLOCKED", {}) == "warn" && status_kind("ERROR", {}) == "error");
	Vocabulary mine;
	mine.ok = { "CONCORDA" };
	mine.warn = { "DIVERGE" };
	mine.error = { "REPROVADO" };
	CHECK(status_kind("concorda", mine) == "ok" && status_kind("XYZ", mine).empty());
	const std::string reminder = status_reminder(mine);
	CHECK(reminder.find("CONCORDA, DIVERGE, REPROVADO") != std::string::npos);
}

// ---------------------------------------------------------------------------
//  Graph, layout
// ---------------------------------------------------------------------------

void test_graph() {
	Graph g;
	g.session = "s1";
	Node& root = g.upsert("root");
	root.kind = "session";
	// a stream of a session's side work: a subagent that starts a background agent, both end
	AgentEvent a;
	a.id = "toolu_1";
	a.agent_type = "revi";
	a.description = "Review the change";
	a.at = 100;
	CHECK(apply_event(g, a, "root"));
	AgentEvent b;
	b.id = "toolu_2";
	b.parent = "toolu_1";
	b.agent_type = "testa";
	b.description = "Run the tests";
	b.background = true;
	b.at = 110;
	CHECK(apply_event(g, b, "root"));
	AgentEvent p = a;
	p.kind = AgentEvent::Kind::Progress;
	p.tokens = 1200;
	p.files = { "src/a.cpp" };
	CHECK(apply_event(g, p, "root"));
	AgentEvent end_b = b;
	end_b.kind = AgentEvent::Kind::Ended;
	end_b.failed = true;
	end_b.report = "tests fail\nSTATUS: BLOCKED";
	end_b.at = 150;
	CHECK(apply_event(g, end_b, "root"));
	AgentEvent end_a = a;
	end_a.kind = AgentEvent::Kind::Ended;
	end_a.report = "looks good\nSTATUS: APPROVED";
	end_a.at = 160;
	CHECK(apply_event(g, end_a, "root"));
	CHECK(!apply_event(g, end_a, "root")); // twice: nothing new
	const Node* na = g.node("sa:toolu_1");
	const Node* nb = g.node("sa:toolu_2");
	CHECK(na && na->state == NodeState::Done && na->status_word == "APPROVED" && na->tokens == 1200 && na->files.size() == 1 && na->parent == "root");
	CHECK(nb && nb->state == NodeState::Failed && nb->kind == "background" && nb->parent == "sa:toolu_1" && nb->status_word == "BLOCKED");
	CHECK(g.edges.size() == 2 && g.edges[1].from == "sa:toolu_1" && g.edges[1].kind == "spawned-by");
	// a loop edge counts its rounds
	g.link("sa:toolu_2", "sa:toolu_1", "review-of", "review");
	g.link("sa:toolu_2", "sa:toolu_1", "review-of", "review \xC3\x97" "2");
	CHECK(g.edges.back().count == 2 && g.edges.back().label == "review \xC3\x97" "2");
	// JSON round trip (a running node read back is stopped: the editor closed)
	g.upsert("x").state = NodeState::Running;
	const Graph back = graph_from_json(to_json(g));
	CHECK(back.nodes.size() == g.nodes.size() && back.edges.size() == g.edges.size());
	CHECK(back.node("sa:toolu_1")->report == g.node("sa:toolu_1")->report && back.node("x")->state == NodeState::Stopped); // (not `na`: upsert may move the nodes)
	CHECK(graph_file("/tmp/f", "17-2/x") == fs::path("/tmp/f/17-2_x.json"));
	// layout: root | toolu_1, x | toolu_2; the review-of edge goes back
	const Layout l = layout(g, 200, 80, 60, 20);
	std::map<std::string, Placed> at;
	for (const auto& n : l.nodes) at[n.id] = n;
	CHECK(at["root"].layer == 0 && at["sa:toolu_1"].layer == 1 && at["sa:toolu_2"].layer == 2);
	CHECK(at["sa:toolu_2"].x == 2 * (200 + 60));
	bool back_edge = false;
	for (const auto& e : l.edges) back_edge = back_edge || (e.kind == "review-of" && e.back);
	CHECK(back_edge && l.width == 3 * 200 + 2 * 60);
	// a cycle of forward edges does not hang the layout
	Graph cyc;
	cyc.upsert("a");
	cyc.upsert("b");
	cyc.link("a", "b", "handoff-after");
	cyc.link("b", "a", "handoff-after");
	const Layout lc = layout(cyc, 10, 10, 5, 5);
	CHECK(lc.nodes.size() == 2 && lc.nodes[0].layer != lc.nodes[1].layer);
	// 5 nodes in a diamond: rows by barycenter
	Graph d;
	for (const char* id : { "plan", "a", "b", "merge", "review" }) d.upsert(id);
	d.link("plan", "a", "handoff-after");
	d.link("plan", "b", "handoff-after");
	d.link("a", "merge", "handoff-after");
	d.link("b", "merge", "handoff-after");
	d.link("merge", "review", "handoff-after");
	const Layout ld = layout(d, 100, 50, 40, 10);
	CHECK(ld.nodes[3].layer == 2 && ld.nodes[4].layer == 3 && ld.nodes[1].row != ld.nodes[2].row);
	CHECK(g.summary().find("bots") != std::string::npos);
}

// ---------------------------------------------------------------------------
//  Handoff package, done signals, models
// ---------------------------------------------------------------------------

void test_package() {
	// a structured report, parsed back
	const std::string report = "## Summary\nAdded the endpoint.\nTwo lines.\n## Files changed\nsrc/api.go\n## Risks\nnone\n## Open questions\nauth?\nSTATUS: READY\n";
	const ReportParts p = parse_report(report);
	CHECK(p.summary == "Added the endpoint.\nTwo lines." && p.files == "src/api.go" && p.questions == "auth?" && p.status == "READY");
	CHECK(parse_report("just some words\nSTATUS: BLOCKED").summary == "just some words");
	// the notebook: entries appended, trimmed to a budget (newest whole, older summarized, oldest dropped)
	std::string notebook = "# Flow feature\n\nGoal: add the endpoint\n";
	for (int i = 1; i <= 12; ++i)
		notebook += notebook_entry(std::format("step{}", i), "fixo on codex (astra)", 1,
			std::format("## Summary\nsummary {}\n{}\n## Files changed\nf{}.go\nSTATUS: READY\n", i, std::string(400, 'x'), i));
	CHECK(notebook.find("## step3 \xC2\xB7 fixo on codex (astra)") != std::string::npos);
	const std::string small = trim_notebook(notebook, 1500);
	CHECK(small.size() <= 1500);
	CHECK(small.find("Goal: add the endpoint") != std::string::npos);
	CHECK(small.find("summary 12") != std::string::npos && small.find(std::string(400, 'x')) != std::string::npos); // the newest whole
	CHECK(small.find("(summarized)") != std::string::npos);
	CHECK(small.find("older entr") != std::string::npos);
	CHECK(trim_notebook("short", 100) == "short");
	// the package: goal, task, workspace + diff stat, notebook, rules for a non-Claude engine, the contract
	PackageInput in;
	in.flow_name = "feature";
	in.step_id = "review";
	in.goal = "add the endpoint";
	in.task = "Review the change";
	in.cwd = "/repo";
	in.branch = "feat/x";
	in.diff_stat = " src/api.go | 10 +++++\n 1 file changed";
	in.changed_files = { "src/api.go" };
	in.notebook = notebook;
	in.notebook_chars = 2000;
	in.rules = "Always run go test.";
	in.rules_source = "/repo/CLAUDE.md";
	const std::string pkg = build_package(in);
	for (const char* part : { "## Goal of the flow", "## Your task\nReview the change", "branch feat/x", "src/api.go | 10", "## Flow notebook",
			 "## The project's rules (/repo/CLAUDE.md", "Always run go test.", "## Summary", "## Files changed", "STATUS: <word>" })
		CHECK(pkg.find(part) != std::string::npos);
	CHECK(pkg.find(std::string(400, 'x') + "\n### Files changed\nf1.go") == std::string::npos); // the oldest entry not whole
	// a later round, resumed in the same session: short, with what changed since its last round
	in.resumed = true;
	in.round = 2;
	in.since_last_round = " src/api.go | 2 +-";
	const std::string again = build_package(in);
	CHECK(again.find("Round 2") != std::string::npos && again.find("since your last round") != std::string::npos && again.find("project's rules") == std::string::npos);
	CHECK(again.size() < pkg.size());
	// project rules: CLAUDE.md for a non-Claude engine, nothing for Claude (it reads it itself)
	const fs::path dir = fs::temp_directory_path() / "odin_flow_rules";
	std::error_code ec;
	fs::remove_all(dir, ec);
	fs::create_directories(dir / ".git", ec);
	fs::create_directories(dir / "sub", ec);
	files::write(dir / "CLAUDE.md", "# Rules\nUse tabs.\n");
	files::write(dir / "AGENTS.md", "x");
	std::string source;
	const std::string rules = project_rules(dir / "sub", "codex", source);
	CHECK(rules.find("Use tabs.") != std::string::npos && rules.find("AGENTS.md") != std::string::npos && source.ends_with("CLAUDE.md"));
	// each engine gets only what it does not read itself (its profile's instructions_files): Claude Code the AGENTS.md
	const std::string to_claude = project_rules(dir / "sub", "claude", source);
	CHECK(to_claude.starts_with("x") && source.ends_with("AGENTS.md") && to_claude.find("CLAUDE.md in") != std::string::npos);
	// unless its own file has it already (@-imported, or the same text)
	files::write(dir / "CLAUDE.md", "# Rules\n@AGENTS.md\n");
	CHECK(project_rules(dir / "sub", "claude", source).empty());
	// Antigravity reads AGENTS.md and GEMINI.md itself: CLAUDE.md carried
	CHECK(project_rules(dir / "sub", "agy", source).find("@AGENTS.md") != std::string::npos && source.ends_with("CLAUDE.md"));
	fs::remove(dir / "CLAUDE.md", ec);
	CHECK(project_rules(dir / "sub", "codex", source).empty()); // only its own AGENTS.md left
	fs::remove_all(dir, ec);
	// the delegation prompt has the contract and the user's words
	Handoff h;
	h.task = "Fix the bug";
	h.caller_name = "Maestro";
	h.engine_name = "Codex";
	h.vocab.ok = { "CONCORDA" };
	h.vocab.warn = { "DIVERGE" };
	h.vocab.error = { "REPROVADO" };
	h.user_vocab = true;
	const std::string hp = handoff_prompt(h);
	CHECK(hp.find("Maestro hands you a task (you run on Codex)") != std::string::npos && hp.find("CONCORDA, DIVERGE, REPROVADO") != std::string::npos);
	CHECK(hp.find("the user's own status words") != std::string::npos);
	CHECK(!light_report(h) && hp.find("## Open questions") != std::string::npos); // code work: the full contract
}

// the report as the user reads it (the bot's bubble) and the light contract of a question
void test_friendly_report() {
	// a full report whose sections say nothing: only the answer is left, the STATUS apart
	const std::string trivial = "## Summary\nSão 14:32 (horário de Brasília).\n## Files changed\nnone\n## Risks\nNone \xE2\x80\x94 just a question.\n"
								"## Open questions\nnone\n\nSTATUS: READY\n";
	FriendlyReport f = friendly_report(trivial);
	CHECK(f.structured && f.status == "READY" && f.files.empty() && f.risks.empty() && f.questions.empty());
	CHECK(f.body == "São 14:32 (horário de Brasília).");
	std::string md = friendly_markdown(f);
	CHECK(md == "São 14:32 (horário de Brasília).");
	CHECK(md.find("STATUS") == std::string::npos && md.find("##") == std::string::npos && md.find("none") == std::string::npos);
	// **bold** headings and "- none" are none too
	f = friendly_report("**Summary:**\nDone.\n**Files changed:**\n- none\n**Risks:**\nn/a\nSTATUS: READY");
	CHECK(f.body == "Done." && f.files.empty() && f.risks.empty() && friendly_markdown(f) == "Done.");
	// a light report: the natural answer, the STATUS line gone
	f = friendly_report("Agora são 14:32 \xF0\x9F\x95\x91\n\nQualquer coisa, chama!\nSTATUS: READY\n");
	CHECK(!f.structured && f.status == "READY" && f.body == "Agora são 14:32 \xF0\x9F\x95\x91\n\nQualquer coisa, chama!");
	// a light report with files: the answer before the sections is the message
	f = friendly_report("Fixed the off-by-one.\n## Files changed\n- `src/a.cpp` (loop bound)\nsrc/b.cpp\nSTATUS: READY");
	CHECK(f.structured && f.body == "Fixed the off-by-one." && f.files == std::vector<std::string>({ "src/a.cpp", "src/b.cpp" }));
	CHECK(parse_report("Fixed it.\n## Files changed\na.cpp\nSTATUS: READY").summary == "Fixed it.");
	// a code task's report: files (with diff links, relative to the folder), risks and questions as notes
	const std::string code = "## Summary\nAdded the endpoint.\n## Files changed\nsrc/api.go\n## Risks\nAuth not tested.\n## Open questions\nRate limit?\n"
							 "STATUS: BLOCKED";
	f = friendly_report(code);
	CHECK(f.status == "BLOCKED" && f.risks == "Auth not tested." && f.questions == "Rate limit?");
	md = friendly_markdown(f, { "/repo/src/api.go", "/repo/my dir/x (1).go" }, "/repo");
	CHECK(md.starts_with("Added the endpoint.\n\n**Files changed (2)**\n"));
	CHECK(md.find("- `src/api.go` \xC2\xB7 [diff](odin-diff:/repo/src/api.go)") != std::string::npos);
	CHECK(md.find("[diff](odin-diff:/repo/my%20dir/x%20%281%29.go)") != std::string::npos);
	CHECK(diff_link_path("odin-diff:/repo/my%20dir/x%20%281%29.go") == "/repo/my dir/x (1).go" && diff_link_path("https://x").empty());
	CHECK(md.find("> \xE2\x9A\xA0\xEF\xB8\x8F **Risks:** Auth not tested.") != std::string::npos);
	CHECK(md.find("**Open questions:** Rate limit?") != std::string::npos && md.find("STATUS") == std::string::npos);
	// the report's own files when the session's edits are not known; no diff links where asked
	CHECK(friendly_markdown(f, {}, {}, false).find("- `src/api.go`\n") != std::string::npos);
	// folded / open: the answer with "▸ details" and the chips; open: the files, notes and the raw report under "▾"
	CHECK(report_chips(f, 2) == "2 files \xC2\xB7 1 risk \xC2\xB7 1 question");
	ReportView rv = report_view(f, code, { "/repo/src/api.go", "/repo/b.go" }, "/repo");
	CHECK(rv.folded == "Added the endpoint.\n\n[\xE2\x96\xB8 details](odin-details:) \xC2\xB7 2 files \xC2\xB7 1 risk \xC2\xB7 1 question");
	CHECK(rv.open.starts_with("Added the endpoint.\n\n[\xE2\x96\xBE details](odin-details:) \xC2\xB7 2 files"));
	CHECK(rv.open.find("[diff](odin-diff:/repo/src/api.go)") != std::string::npos && rv.open.find("**Risks:** Auth not tested.") != std::string::npos);
	CHECK(rv.open.find("**Raw report**\n```text\n## Summary") != std::string::npos && rv.open.find("STATUS: BLOCKED\n```") != std::string::npos);
	CHECK(rv.folded.find("STATUS") == std::string::npos && rv.folded.find("src/api.go") == std::string::npos);
	// a full report with nothing in its sections: the answer, "▸ details" with no chips (the raw report is there)
	rv = report_view(friendly_report(trivial), trivial);
	CHECK(rv.folded == "São 14:32 (horário de Brasília).\n\n[\xE2\x96\xB8 details](odin-details:)" && rv.open.find("**Raw report**") != std::string::npos);
	// a plain answer: no details at all
	rv = report_view(friendly_report("Agora são 14:32.\nSTATUS: READY"), "Agora são 14:32.\nSTATUS: READY");
	CHECK(rv.folded == "Agora são 14:32." && rv.open.empty());
	// the Background card: the answer first, then the chips and the notes, plain
	const std::string card = report_card_text(f, { "/repo/src/api.go" });
	CHECK(card == "Added the endpoint.\n1 file \xC2\xB7 1 risk \xC2\xB7 1 question\nFiles: api.go\nRisk: Auth not tested.\nQuestion: Rate limit?");
	CHECK(report_card_text(friendly_report(trivial)) == "São 14:32 (horário de Brasília).");
	// a risk that says something is kept ("No tests were run" is no "none")
	CHECK(!empty_section("No tests were run for the importer.") && empty_section("None.") && empty_section("(none)") && empty_section("nenhum") &&
		  empty_section("Nothing \xE2\x80\x94 read only") && !empty_section("Nothing was checked on Windows"));
	// the light contract: a question with no files and no worktree; the full one for code work, or as asked
	CHECK(question_like("que horas são?") && question_like("What does the importer do") && question_like("explique o fluxo de login"));
	CHECK(!question_like("Fix the failing test") && !question_like("Can you fix the bug?") && !question_like("corrija o teste") &&
		  !question_like("The importer"));
	Handoff h;
	h.task = "que horas são?";
	h.caller_name = "Maestro";
	CHECK(light_report(h));
	std::string hp = handoff_prompt(h);
	CHECK(hp.find("Answer naturally") != std::string::npos && hp.find("STATUS: <word>") != std::string::npos && hp.find("## Summary") == std::string::npos);
	CHECK(hp.find("Work on it on your own and answer.") != std::string::npos);
	h.files = { "src/a.cpp" };
	CHECK(!light_report(h));
	h.files.clear();
	h.worktree = true;
	CHECK(!light_report(h));
	h.worktree = false;
	h.report = "full";
	CHECK(!light_report(h) && handoff_prompt(h).find("## Summary") != std::string::npos);
	h.task = "Implement the endpoint";
	h.report = "light";
	CHECK(light_report(h));
	h.report = "";
	CHECK(!light_report(h));
	// both parse back the same way: the STATUS line
	CHECK(status_word("Agora são 14:32.\nSTATUS: READY") == "READY" && parse_report("Agora são 14:32.\nSTATUS: READY").summary == "Agora são 14:32.");
}

void test_done_signals() {
	TurnSignal s;
	CHECK(judge_turn(s).phase == StepPhase::Running);
	s.pending_approvals = 1;
	CHECK(judge_turn(s).phase == StepPhase::Waiting && judge_turn(s).reason == "waiting for your permission");
	s.pending_approvals = 0;
	s.paused = true;
	CHECK(judge_turn(s).phase == StepPhase::Waiting); // a usage limit: never done
	s.turn_ended = true;
	CHECK(judge_turn(s).phase == StepPhase::Waiting);
	s.paused = false;
	s.turn_ended = false;
	s.stalled = true;
	CHECK(judge_turn(s).phase == StepPhase::Stalled);
	s.stalled = false;
	s.exited = true;
	CHECK(judge_turn(s).phase == StepPhase::Failed);
	s.exited = false;
	// Claude: the result came but a background task still runs: not done
	s.turn_ended = true;
	s.stop_reason = "end_turn";
	s.running_tasks = 1;
	CHECK(judge_turn(s).phase == StepPhase::Running && judge_turn(s).reason.find("background") != std::string::npos);
	s.running_tasks = 0;
	CHECK(judge_turn(s).phase == StepPhase::Done);
	// ACP stop reasons
	for (const char* r : { "max_tokens", "refusal", "cancelled", "max_turn_requests" }) {
		s.stop_reason = r;
		CHECK(judge_turn(s).phase == StepPhase::Failed && !judge_turn(s).reason.empty());
	}
	s.stop_reason.clear();
	s.error = true;
	CHECK(judge_turn(s).phase == StepPhase::Failed);
	s.stopped_by_user = true;
	CHECK(judge_turn(s).phase == StepPhase::Stopped);
	// the conversation model gives the stop reason of both shapes
	session::Conversation c;
	c.apply_line(R"({"type":"result","subtype":"success","is_error":false,"stop_reason":"max_tokens","usage":{}})");
	CHECK(c.last_turn().stop_reason == "max_tokens");
}

void test_models() {
	const std::vector<ModelOption> codex = { { "gpt-5", "GPT-5", "" }, { "astra", "Astra", "" }, { "gpt-5-mini", "GPT-5 mini", "" } };
	std::string err;
	CHECK(resolve_model("Astra", codex, err) == "astra" && err.empty());
	// the models probe runs the engine asked: Claude stays Claude when the default is another engine
	// (a session's "" engine is the DEFAULT one, not Claude)
	CHECK(models_engine("claude", "codex") == "claude");
	CHECK(models_engine("", "codex") == "codex");
	CHECK(models_engine("gemini", "claude") == "gemini");
	CHECK(resolve_model("ASTRA", codex, err) == "astra");
	CHECK(resolve_model("gpt-5", codex, err) == "gpt-5"); // exact wins over the word in gpt-5-mini
	CHECK(resolve_model("nova", codex, err).empty() && err.find("not available") != std::string::npos && err.find("astra (Astra)") == std::string::npos &&
		err.find("astra") != std::string::npos);
	const std::vector<ModelOption> claude = { { "default", "Default (Opus 5.5)", "claude-opus-5-5" }, { "claude-fable-5-2", "Fable 5.2", "claude-fable-5-2" },
		{ "claude-sonnet-5-5", "Sonnet 5.5", "" } };
	CHECK(resolve_model("fable", claude, err) == "claude-fable-5-2");
	CHECK(resolve_model("claude-opus-5-5", claude, err) == "default");
	CHECK(resolve_model("5", claude, err).empty() && err.find("several") != std::string::npos);
	CHECK(resolve_model("anything", {}, err) == "anything"); // not known yet
}

// ---------------------------------------------------------------------------
//  The orchestrator with a scripted host
// ---------------------------------------------------------------------------

struct ScriptHost : Host {
	struct Launched {
		LaunchRequest request;
		std::function<void(LaunchResult)> done;
		std::string key;
	};
	std::vector<Launched> launched;
	std::deque<size_t> open; // not finished yet
	std::function<LaunchResult(const LaunchRequest&)> script; // set: answered at once
	std::vector<std::string> approvals, events;
	std::string approve_answer = "Continue";
	int choose_pick = 0;
	std::vector<Choice> choices;
	std::vector<std::string> removed;
	int64_t clock = 1000;
	int keys = 0;
	std::string launch(const LaunchRequest& r, std::function<void(const std::string&)>, std::function<void(LaunchResult)> done) override {
		const std::string key = r.resume.empty() ? std::format("k{}", ++keys) : r.resume;
		launched.push_back({ r, done, key });
		if (script) done(script(r));
		else open.push_back(launched.size() - 1);
		return key;
	}
	void cancel(const std::string& node) override {
		for (size_t i : open) {
			if (launched[i].request.node_id == node) {
				LaunchResult r;
				r.stopped = true;
				auto d = launched[i].done;
				open.erase(std::find(open.begin(), open.end(), i));
				d(r);
				return;
			}
		}
	}
	void finish(size_t i, LaunchResult r) {
		open.erase(std::find(open.begin(), open.end(), i));
		launched[i].done(std::move(r));
	}
	void approve(const std::string&, const std::string& title, const std::string&, const std::vector<std::string>&, std::function<void(std::string)> answer) override {
		approvals.push_back(title);
		answer(approve_answer);
	}
	void choose(const Choice& c, std::function<void(int)> pick) override {
		choices.push_back(c);
		pick(choose_pick);
	}
	void make_worktree(const std::string&, const std::string& name, std::function<void(std::string, std::string, std::string)> done) override {
		done("/wt/" + name, "base", {});
	}
	void diff_worktree(const std::string& path, const std::string&, std::function<void(std::string, std::vector<std::string>, std::string)> done) override {
		done("diff of " + path, { path + "/f.txt" }, {});
	}
	void apply_patch(const std::string&, const std::string&, std::function<void(std::string)> done) override { done({}); }
	void remove_worktree(const std::string&, const std::string& path) override { removed.push_back(path); }
	void run_event(const std::string&, const std::string& what, const std::string& text) override { events.push_back(what + ":" + text); }
	int64_t now() override { return clock++; }
};

LaunchResult said(const std::string& report, double cost = 0.1, int64_t tokens = 100) {
	LaunchResult r;
	r.report = report;
	r.cost_usd = cost;
	r.tokens = tokens;
	return r;
}

void test_orchestrator_script(const fs::path& dir) {
	const fs::path work = dir / "script";
	std::error_code ec;
	fs::create_directories(work / ".git", ec);
	// the review loop: CHANGES_REQUESTED once, then APPROVED
	{
		ScriptHost host;
		int reviews = 0;
		host.script = [&](const LaunchRequest& r) {
			if (r.node_id.ends_with(":review")) return said(++reviews == 1 ? "fix the name\nSTATUS: CHANGES_REQUESTED" : "ok\nSTATUS: APPROVED");
			return said("did it\nSTATUS: READY");
		};
		Orchestrator o(host, dir / "graphs");
		std::vector<Issue> issues;
		auto spec = parse_flow(templates()[0].second, "feature", issues);
		std::string error;
		const std::string id = o.run_flow(*spec, { { "input", "add X" } }, "sess", files::generic(work), "acceptEdits", error);
		CHECK(!id.empty() && error.empty());
		const auto* info = o.run_info(id);
		CHECK(info && info->state == NodeState::Done);
		CHECK(host.approvals.size() == 1 && reviews == 2);
		// plan, implement, review, implement (with the review's feedback), review
		CHECK(host.launched.size() == 5);
		if (host.launched.size() == 5) {
			CHECK(host.launched[3].request.node_id.ends_with(":implement") && host.launched[3].request.prompt.find("fix the name") != std::string::npos);
			// the second round of review is the same session, told what changed since
			CHECK(host.launched[4].request.resume == host.launched[2].key && host.launched[4].request.prompt.find("Round 2") != std::string::npos);
			CHECK(host.launched[1].request.prompt.find("## Flow notebook") != std::string::npos);
			CHECK(host.launched[1].request.mode == "acceptEdits");
		}
		const Graph* g = o.graph("sess");
		CHECK(g != nullptr);
		if (g) {
			const Node* review = g->node(id + ":review");
			CHECK(review && review->rounds == 2 && review->status_word == "APPROVED" && review->state == NodeState::Done && !review->context.empty());
			bool loop = false;
			for (const Edge& e : g->edges) loop = loop || (e.kind == "review-of" && e.label == "review \xC3\x97" "2" && e.to == id + ":implement");
			CHECK(loop);
			CHECK(g->node(id)->cost_usd > 0.49 && g->node("root") != nullptr);
		}
		// persisted
		CHECK(fs::exists(graph_file(dir / "graphs", "sess")));
		// the notebook has every step's entry and is ignored by git
		const std::string nb = read(o.notebook_of(id));
		CHECK(nb.find("## plan") != std::string::npos && nb.find("## review") != std::string::npos && nb.find("round 2") != std::string::npos);
		CHECK(fs::exists(work / ".odin" / "runs" / ".gitignore"));
	}
	// round limit: never approved
	{
		ScriptHost host;
		host.script = [&](const LaunchRequest& r) {
			if (r.node_id.ends_with(":review")) return said("no\nSTATUS: CHANGES_REQUESTED");
			return said("did it\nSTATUS: READY");
		};
		Orchestrator o(host, {});
		std::vector<Issue> issues;
		auto spec = parse_flow(templates()[0].second, "feature", issues);
		spec->steps[0].approve = false;
		std::string error;
		const std::string id = o.run_flow(*spec, { { "input", "x" } }, "s2", files::generic(work), "", error);
		const auto* info = o.run_info(id);
		CHECK(info && info->state == NodeState::Failed && info->note.find("max_rounds (3)") != std::string::npos);
		int reviews = 0;
		for (const auto& l : host.launched) reviews += l.request.node_id.ends_with(":review");
		CHECK(reviews == 3);
	}
	// budget: the cost limit stops the run
	{
		ScriptHost host;
		host.script = [&](const LaunchRequest&) { return said("ok\nSTATUS: READY", 3.0); };
		Orchestrator o(host, {});
		std::vector<Issue> issues;
		auto spec = parse_flow("name: b\nbudget: { max_cost_usd: 5 }\nsteps:\n  - { id: a, teammate: x, prompt: p }\n  - { id: b, teammate: x, prompt: p, after: [a] }\n  - { id: c, teammate: x, prompt: p, after: [b] }\n",
			"b", issues);
		std::string error;
		const std::string id = o.run_flow(*spec, {}, "s3", files::generic(work), "", error);
		const auto* info = o.run_info(id);
		CHECK(info && info->state == NodeState::Stopped && info->note.find("budget exceeded") != std::string::npos);
		CHECK(host.launched.size() == 2);
		// max_steps
		ScriptHost host2;
		host2.script = [&](const LaunchRequest&) { return said("STATUS: CHANGES_REQUESTED", 0); };
		Orchestrator o2(host2, {});
		auto spec2 = parse_flow("name: m\nbudget: { max_steps: 4 }\nsteps:\n  - { id: a, teammate: x, prompt: p }\n  - { id: r, teammate: x, prompt: p, after: [a], loop_until: APPROVED, max_rounds: 10 }\n",
			"m", issues);
		const std::string id2 = o2.run_flow(*spec2, {}, "s4", files::generic(work), "", error);
		CHECK(o2.run_info(id2)->state == NodeState::Stopped && host2.launched.size() == 4);
	}
	// an approval declined stops the run; on: BLOCKED: stop
	{
		ScriptHost host;
		host.approve_answer = "";
		host.script = [&](const LaunchRequest&) { return said("plan\nSTATUS: READY"); };
		Orchestrator o(host, {});
		std::vector<Issue> issues;
		auto spec = parse_flow(templates()[0].second, "feature", issues);
		std::string error;
		const std::string id = o.run_flow(*spec, { { "input", "x" } }, "s5", files::generic(work), "", error);
		CHECK(o.run_info(id)->state == NodeState::Stopped && host.launched.size() == 1);
		std::string missing;
		CHECK(o.run_flow(*spec, {}, "s5", files::generic(work), "", missing).empty() && missing.find("needs the input \"input\"") != std::string::npos);
	}
	// concurrency: three delegations, at most two at once; cancel the queued one
	{
		ScriptHost host;
		Orchestrator o(host, {});
		o.set_max_parallel(2);
		std::vector<std::string> ids;
		for (int i = 0; i < 3; ++i) {
			DelegateArgs a;
			a.caller = "caller";
			a.teammate = "revi";
			a.engine = "codex";
			a.model = "astra";
			a.task = std::format("task {}", i);
			a.cwd = files::generic(work);
			std::string error;
			ids.push_back(o.delegate(a, error));
		}
		CHECK(host.launched.size() == 2 && host.open.size() == 2);
		CHECK(o.graph("caller")->node(o.delegation(ids[2])->node_id)->state == NodeState::Queued);
		CHECK(o.cancel_delegation(ids[2]) && o.delegation(ids[2])->done && o.delegation(ids[2])->outcome.state == NodeState::Stopped);
		bool told = false;
		o.when_done(ids[0], [&](const Delegation& d) { told = d.outcome.status_word == "READY" && d.outcome.files.size() == 1; });
		LaunchResult r = said("## Summary\nok\n## Files changed\na.go\nSTATUS: READY");
		r.files = { "a.go" };
		host.finish(0, r);
		CHECK(told);
		CHECK(o.cancel_delegation(ids[1]) && o.delegation(ids[1])->outcome.state == NodeState::Stopped);
		CHECK(host.launched.size() == 2); // the cancelled queued one never started
		// the text the caller gets
		const std::string text = outcome_text(o.delegation(ids[0])->outcome);
		CHECK(text.find("revi on codex (astra) finished") != std::string::npos && text.find("- a.go") != std::string::npos &&
			text.find("STATUS: READY") != std::string::npos);
		// nested: the callee of d1 delegates: its node hangs from d1's node in the caller's graph
		DelegateArgs nested;
		nested.caller = host.launched[0].key;
		nested.teammate = "testa";
		nested.task = "run tests";
		nested.cwd = files::generic(work);
		std::string error;
		const std::string nid = o.delegate(nested, error);
		CHECK(!nid.empty() && o.delegation(nid)->session == "caller");
		CHECK(o.graph("caller")->node(o.delegation(nid)->node_id)->parent == o.delegation(ids[0])->node_id);
		// too deep
		o.set_max_depth(1);
		DelegateArgs deep = nested;
		deep.caller = host.launched.back().key;
		CHECK(o.delegate(deep, error).empty() && error.find("too deep") != std::string::npos);
	}
	// a fan-out: user picks; judge picks; merge: all (dual review)
	{
		ScriptHost host;
		host.choose_pick = 1;
		host.script = [&](const LaunchRequest& r) { return said(r.node_id + "\nSTATUS: READY"); };
		Orchestrator o(host, {});
		std::vector<Issue> issues;
		auto spec = parse_flow(templates()[1].second, "compare-plans", issues);
		spec->steps[0].worktrees = true;
		std::string error;
		const std::string id = o.run_flow(*spec, { { "input", "plan X" } }, "s6", files::generic(work), "", error);
		CHECK(o.run_info(id)->state == NodeState::Done);
		CHECK(host.choices.size() == 1 && host.choices[0].branches.size() == 2 && host.choices[0].branches[0].patch.starts_with("diff of /wt/"));
		CHECK(host.removed.size() == 2); // both worktrees removed after the merge
		// the implement step got the chosen (claude) plan
		CHECK(host.launched.back().request.prompt.find(id + ":plans:claude") != std::string::npos);
		const Graph* g = o.graph("s6");
		CHECK(g && g->node(id + ":plans:codex") && g->node(id + ":plans:codex")->worktree == "/wt/" + id + "-plans-codex");
	}
	{
		ScriptHost host;
		host.script = [&](const LaunchRequest& r) {
			if (r.node_id.ends_with(":plans")) return said("The second is better.\nCHOICE: B\nSTATUS: READY");
			return said(r.node_id + "\nSTATUS: READY");
		};
		Orchestrator o(host, {});
		std::vector<Issue> issues;
		auto spec = parse_flow(templates()[1].second, "compare-plans", issues);
		spec->steps[0].merge = "judge";
		std::string error;
		const std::string id = o.run_flow(*spec, { { "input", "plan X" } }, "s7", files::generic(work), "", error);
		CHECK(o.run_info(id)->state == NodeState::Done);
		CHECK(host.launched.size() == 4 && host.launched[2].request.prompt.find("You are the judge") != std::string::npos && host.launched[2].request.mode == "plan");
		CHECK(o.graph("s7")->node(id + ":plans")->kind == "judge");
	}
	{
		// dual review: Claude/Fable and Codex/Astra in parallel; goes on only when both approve
		const char* dual = R"(name: dual
steps:
  - id: implement
    teammate: fixo
    prompt: do it
  - id: review
    after: [implement]
    prompt: review it
    parallel:
      - { label: fable, teammate: revi, engine: claude, model: claude-fable-5-2 }
      - { label: astra, teammate: revi, engine: codex, model: astra }
    merge: all
    loop_until: APPROVED
    max_rounds: 3
    on: { CHANGES_REQUESTED: implement }
)";
		ScriptHost host;
		int astra = 0;
		host.script = [&](const LaunchRequest& r) {
			if (r.node_id.ends_with(":fable")) return said("fine\nSTATUS: APPROVED");
			if (r.node_id.ends_with(":astra")) return said(++astra == 1 ? "naming\nSTATUS: CHANGES_REQUESTED" : "fine\nSTATUS: APPROVED");
			return said("done\nSTATUS: READY");
		};
		Orchestrator o(host, {});
		std::vector<Issue> issues;
		auto spec = parse_flow(dual, "dual", issues);
		std::string error;
		const std::string id = o.run_flow(*spec, {}, "s8", files::generic(work), "", error);
		CHECK(error.empty() && o.run_info(id)->state == NodeState::Done);
		CHECK(astra == 2 && host.launched.size() == 6); // implement, 2 reviews, implement, 2 reviews
		const Node* m = o.graph("s8")->node(id + ":review");
		CHECK(m && m->rounds == 2 && m->status_word == "APPROVED");
		CHECK(o.graph("s8")->node(id + ":review:astra")->model == "astra");
	}
	fs::remove_all(work, ec);
}

// ---------------------------------------------------------------------------
//  Real processes: fake engines (Claude stream-json, ACP) behind a host
// ---------------------------------------------------------------------------

std::string python() {
	std::string p = Process::which("python3");
	if (p.empty()) p = Process::which("python");
	if (!p.empty() && Process::run({ p, "-c", "print(42)" }, fs::temp_directory_path()).out.find("42") == std::string::npos) p.clear();
	return p;
}

// a session run by a fake engine: the conversation model reads it, the done signals decide
struct Proc {
	std::unique_ptr<Process> process;
	std::mutex mutex;
	std::vector<std::string> lines;
	std::string partial;
	bool exited = false;
	bool acp = false;
	engine::acp::Client client;
	session::Conversation chat;
	LaunchRequest request;
	std::function<void(LaunchResult)> done;
	bool reminded = false, finished = false, turn_ended = false;
	double cost = 0;
	int64_t tokens = 0;
};

struct ProcessHost : Host {
	std::string py;
	fs::path state, log, worktrees;
	std::map<std::string, std::shared_ptr<Proc>> procs; // by node id
	std::map<std::string, std::shared_ptr<Proc>> by_key;
	int keys = 0;
	int64_t clock = 5000;
	int choose_pick = 0;
	std::vector<std::string> events;
	// the bots' skills on their engines (the editor's: Team::skills_handoff); none by default
	std::function<std::string(const std::string& teammate, const std::string& engine)> skills_of;
	std::string skills(const std::string& teammate, const std::string& engine) override { return skills_of ? skills_of(teammate, engine) : std::string(); }
	std::string launch(const LaunchRequest& r, std::function<void(const std::string&)>, std::function<void(LaunchResult)> done) override {
		// a later round: the same process, a new turn
		if (!r.resume.empty() && by_key.count(r.resume)) {
			auto p = by_key[r.resume];
			p->request = r;
			p->done = done;
			p->finished = p->reminded = p->turn_ended = false;
			procs[r.node_id] = p;
			send(*p, r.prompt);
			return r.resume;
		}
		auto p = std::make_shared<Proc>();
		p->acp = r.engine != "claude" && !r.engine.empty();
		p->request = r;
		p->done = done;
		std::vector<std::string> argv = { py, (fs::path(FAKES_DIR) / "fake_flow_agent.py").string() };
		if (p->acp) argv.push_back("--acp");
		std::weak_ptr<Proc> weak = p;
		p->process = Process::spawn(
			argv, fs::path(r.cwd),
			[weak](std::string_view chunk) {
				auto s = weak.lock();
				if (!s) return;
				std::lock_guard lock(s->mutex);
				for (char c : chunk) {
					if (c == '\n') {
						s->lines.push_back(std::move(s->partial));
						s->partial.clear();
					} else if (c != '\r') s->partial += c;
				}
			},
			[weak](int) {
				if (auto s = weak.lock()) {
					std::lock_guard lock(s->mutex);
					s->exited = true;
				}
			},
			{ "FAKE_FLOW_LOG=" + log.string(), "FAKE_FLOW_STATE=" + state.string() }, [](std::string_view) {});
		if (!p->process) {
			LaunchResult res;
			res.failed = true;
			res.error = "could not start";
			done(res);
			return {};
		}
		const std::string key = std::format("proc{}", ++keys);
		procs[r.node_id] = p;
		by_key[key] = p;
		if (p->acp) {
			engine::acp::Options o;
			o.cwd = r.cwd;
			o.model = r.model;
			engine::acp::Out out;
			p->client.begin(o, out);
			for (const auto& s : out.send) p->process->write(s);
		}
		send(*p, r.prompt);
		return key;
	}
	void send(Proc& p, const std::string& text) {
		p.chat.add_user(text);
		p.chat.activity().begin_turn();
		if (p.acp) {
			engine::acp::Out out;
			p.client.prompt(text, {}, out);
			for (const auto& s : out.send) p.process->write(s);
		} else {
			p.process->write(session::user_message_line(text) + "\n");
		}
	}
	void cancel(const std::string& node) override {
		auto it = procs.find(node);
		if (it == procs.end() || it->second->finished) return;
		auto p = it->second;
		p->finished = true;
		p->process->terminate();
		LaunchResult r;
		r.stopped = true;
		p->done(r);
	}
	// reads what the fakes wrote; decides with judge_turn; true while something runs
	bool pump() {
		bool any = false;
		for (auto& [node, p] : std::map<std::string, std::shared_ptr<Proc>>(procs)) {
			(void)node;
			if (p->finished) continue;
			any = true;
			std::vector<std::string> lines;
			bool exited = false;
			{
				std::lock_guard lock(p->mutex);
				lines.swap(p->lines);
				exited = p->exited;
			}
			for (const std::string& l : lines) {
				if (p->acp) {
					engine::acp::Out out;
					p->client.receive(l, out);
					for (const auto& s : out.send) p->process->write(s);
					for (const auto& e : out.events) p->chat.apply(e);
				} else {
					p->chat.apply_line(l);
				}
			}
			if (p->chat.take_turn_finished()) {
				p->turn_ended = true;
				p->cost += p->chat.last_turn().cost_usd;
				p->tokens += p->chat.last_turn().input_tokens + p->chat.last_turn().output_tokens;
			}
			TurnSignal sig;
			sig.turn_ended = p->turn_ended;
			sig.error = p->chat.last_turn().error;
			sig.stop_reason = p->chat.last_turn().stop_reason;
			sig.running_tasks = static_cast<int>(p->chat.activity().running());
			sig.pending_approvals = static_cast<int>(p->chat.pending_approvals());
			sig.exited = exited;
			const StepVerdict v = judge_turn(sig);
			if (v.phase == StepPhase::Running || v.phase == StepPhase::Waiting) continue;
			std::string report;
			for (size_t i = p->chat.size(); i-- > 0;) {
				const auto& b = p->chat.blocks()[i];
				if (b.kind == session::Block::Kind::User) break;
				if (b.kind == session::Block::Kind::Text && b.agent.empty()) report = b.text + (report.empty() ? "" : "\n" + report);
			}
			if (v.phase == StepPhase::Done && status_word(report).empty() && !p->reminded) {
				p->reminded = true;
				p->turn_ended = false;
				events.push_back("reminder");
				send(*p, status_reminder(p->request.vocab));
				continue;
			}
			p->finished = true;
			LaunchResult r;
			r.report = report;
			r.failed = v.phase != StepPhase::Done || status_word(report).empty();
			r.error = v.phase != StepPhase::Done ? v.reason : status_word(report).empty() ? std::string("no STATUS line after a reminder") : std::string();
			r.cost_usd = p->cost;
			r.tokens = p->tokens;
			for (const auto& [f, n] : p->chat.edited()) {
				(void)n;
				r.files.push_back(f);
			}
			p->cost = 0;
			p->tokens = 0;
			p->done(r);
		}
		return any;
	}
	void approve(const std::string&, const std::string&, const std::string&, const std::vector<std::string>&, std::function<void(std::string)> a) override { a("Continue"); }
	void choose(const Choice&, std::function<void(int)> pick) override { pick(choose_pick); }
	void make_worktree(const std::string& cwd, const std::string& name, std::function<void(std::string, std::string, std::string)> done) override {
		const WorktreeResult w = flow::make_worktree(cwd, worktrees, name);
		done(w.path, w.base, w.error);
	}
	void diff_worktree(const std::string& path, const std::string& base, std::function<void(std::string, std::vector<std::string>, std::string)> done) override {
		std::string patch, error;
		std::vector<std::string> list;
		flow::diff_worktree(path, base, patch, list, error);
		done(patch, list, error);
	}
	void apply_patch(const std::string& cwd, const std::string& patch, std::function<void(std::string)> done) override {
		std::string error;
		flow::apply_patch(cwd, patch, error);
		done(error);
	}
	void remove_worktree(const std::string& cwd, const std::string& path) override { flow::remove_worktree(cwd, path, worktrees); }
	void snapshot(const std::string& cwd, std::function<void(std::string)> done) override {
		std::string base = Process::run({ "git", "stash", "create" }, cwd).out;
		while (!base.empty() && base.back() == '\n') base.pop_back();
		if (base.empty()) {
			base = Process::run({ "git", "rev-parse", "HEAD" }, cwd).out;
			while (!base.empty() && base.back() == '\n') base.pop_back();
		}
		done(base);
	}
	void workspace(const std::string& cwd, const std::string& base, std::function<void(WorkspaceInfo)> done) override {
		WorkspaceInfo w;
		if (!base.empty()) w.diff_stat = Process::run({ "git", "diff", "--stat", base }, cwd).out;
		done(w);
	}
	void run_event(const std::string&, const std::string& what, const std::string& text) override { events.push_back(what + ":" + text); }
	int64_t now() override { return clock++; }
	void wait_until(const std::function<bool()>& cond, int seconds = 30) {
		const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(seconds);
		while (!cond() && std::chrono::steady_clock::now() < until) {
			if (!pump()) std::this_thread::sleep_for(std::chrono::milliseconds(5));
			else std::this_thread::sleep_for(std::chrono::milliseconds(5));
		}
	}
	~ProcessHost() override {
		for (auto& [k, p] : procs) {
			(void)k;
			if (p->process) p->process->terminate();
		}
	}
};

void git(const fs::path& dir, std::vector<std::string> args) {
	std::vector<std::string> argv = { "git", "-C", dir.string() };
	argv.insert(argv.end(), args.begin(), args.end());
	Process::run(argv, dir);
}

// the editor's MCP link in the test: the tools go to the orchestrator; a long wait pumps the fakes
struct TestLink : mcp::EditorLink {
	Orchestrator* orch = nullptr;
	ProcessHost* host = nullptr;
	std::string cwd;
	std::vector<std::string> calls;
	std::optional<Json> call(const std::string& method, const Json& params, std::string& error) override {
		calls.push_back(method);
		if (method == "delegate") {
			DelegateArgs a;
			a.caller = params["session"].as_string();
			a.teammate = params["teammate"].as_string();
			a.engine = params["engine"].is_string() ? params["engine"].as_string() : std::string("codex"); // the teammate's own (codex) in this test
			a.model = params["model"].as_string();
			a.task = params["task"].as_string();
			a.context = params["context"].as_string();
			a.cwd = cwd;
			const std::string id = orch->delegate(a, error);
			if (id.empty()) return std::nullopt;
			return Json::object({ { "id", id }, { "text", "started " + id } });
		}
		if (method == "delegation_wait") {
			const std::string id = params["id"].as_string();
			host->wait_until([&] { return orch->delegation(id) && orch->delegation(id)->done; }, std::max(1, params["timeout_s"].as_int(20)));
			const Delegation* d = orch->delegation(id);
			if (!d) {
				error = "no delegation " + id;
				return std::nullopt;
			}
			if (!d->done) return Json::object({ { "done", false }, { "text", "still running" } });
			return Json::object({ { "done", true }, { "text", outcome_text(d->outcome) }, { "is_error", d->outcome.state != NodeState::Done } });
		}
		error = "unexpected " + method;
		return std::nullopt;
	}
};

// the MCP long-poll: a delegation still running after a slice gets a progress notification (keepalive)
void test_keepalive() {
	struct Slow : mcp::EditorLink {
		int waits = 0;
		std::optional<Json> call(const std::string& method, const Json& params, std::string&) override {
			if (method == "delegate") return Json::object({ { "id", "d9" }, { "text", "started" } });
			if (method == "delegation_wait") {
				++waits;
				if (params["timeout_s"].as_int() != 25) return std::nullopt;
				if (waits < 3) return Json::object({ { "done", false }, { "text", "Running Bash: go test" } });
				return Json::object({ { "done", true }, { "text", "revi finished.\nSTATUS: READY" } });
			}
			return std::nullopt;
		}
	} link;
	mcp::Server server(link, "s", "/tmp");
	std::vector<std::string> notes;
	server.notify = [&](const std::string& l) { notes.push_back(l); };
	const auto out = server.handle(R"({"jsonrpc":"2.0","id":1,"method":"tools/call","params":{"name":"delegate","_meta":{"progressToken":7},"arguments":{"teammate":"revi","task":"t"}}})");
	const auto j = out ? Json::parse(*out) : std::nullopt;
	CHECK(j && (*j)["result"]["content"][0]["text"].as_string().find("STATUS: READY") != std::string::npos);
	CHECK(notes.size() == 2 && link.waits == 3);
	if (!notes.empty()) {
		const auto n = Json::parse(notes[0]);
		CHECK(n && (*n)["method"].as_string() == "notifications/progress" && (*n)["params"]["progressToken"].as_number() == 7.0 &&
			(*n)["params"]["message"].as_string() == "Running Bash: go test");
	}
	// without a progress token: no notification, same answer
	Slow quiet;
	mcp::Server s2(quiet, "s", "/tmp");
	int count = 0;
	s2.notify = [&](const std::string&) { ++count; };
	CHECK(s2.handle(R"({"jsonrpc":"2.0","id":2,"method":"tools/call","params":{"name":"delegate","arguments":{"teammate":"revi","task":"t"}}})").has_value() && count == 0);
}

void test_processes(const fs::path& dir) {
	const std::string py = python();
	if (py.empty()) {
		std::printf("(no python: the fake engines are not run)\n");
		return;
	}
	const fs::path repo = dir / "repo";
	std::error_code ec;
	fs::create_directories(repo, ec);
	git(repo, { "init", "-q" });
	git(repo, { "config", "user.email", "t@t" });
	git(repo, { "config", "user.name", "t" });
	files::write(repo / "README.md", "base\n");
	files::write(repo / "app.txt", "v1\n");
	git(repo, { "add", "-A" });
	git(repo, { "commit", "-q", "-m", "init" });
	// the user's own uncommitted change, which must survive everything below
	files::write(repo / "README.md", "base\nmy local edit\n");
	fs::create_directories(dir / "state", ec);

	ProcessHost host;
	host.py = py;
	host.state = dir / "state";
	host.log = dir / "flow.log";
	host.worktrees = dir / "worktrees";
	Orchestrator o(host, dir / "graphs");

	// 1. cross-engine delegation through the MCP tool: a Claude session (the caller) asks a Codex
	// teammate (the fake ACP agent) with model astra; the tool long-polls until the report is back
	{
		TestLink link;
		link.orch = &o;
		link.host = &host;
		link.cwd = files::generic(repo);
		mcp::Server server(link, "claude-session", files::generic(repo));
		std::vector<std::string> notes;
		server.notify = [&](const std::string& line) { notes.push_back(line); };
		const auto out = server.handle(R"({"jsonrpc":"2.0","id":7,"method":"tools/call","params":{"name":"delegate","_meta":{"progressToken":"p1"},"arguments":{"teammate":"revi","model":"astra","task":"Review the change [write:review.md:looks good] [status:APPROVED]","context":"we added app.txt"}}})");
		CHECK(out.has_value());
		const auto j = out ? Json::parse(*out) : std::nullopt;
		const std::string text = j ? (*j)["result"]["content"][0]["text"].as_string() : std::string();
		CHECK(text.find("revi on codex (astra) finished") != std::string::npos);
		CHECK(text.find("STATUS: APPROVED") != std::string::npos && text.find("review.md") != std::string::npos);
		CHECK(j && !(*j)["result"]["isError"].as_bool());
		CHECK(link.calls.size() >= 2 && link.calls[0] == "delegate" && link.calls[1] == "delegation_wait");
		// the callee was the ACP fake, in the caller's folder, with the handoff prompt
		const std::string log = read(host.log);
		CHECK(log.find("\"mode\": \"acp\"") != std::string::npos && log.find("Review the change") != std::string::npos && log.find("we added app.txt") != std::string::npos);
		CHECK(read(repo / "review.md") == "looks good\n");
		fs::remove(repo / "review.md", ec);
		const Graph* g = o.graph("claude-session");
		CHECK(g && g->nodes.size() == 2 && g->nodes[1].engine == "codex" && g->nodes[1].model == "astra" && g->nodes[1].state == NodeState::Done);
		CHECK(g && g->nodes[1].cost_usd > 0.0);
		// wait = false: an id at once, then delegation_status / delegation_result
		const auto quick = server.handle(R"({"jsonrpc":"2.0","id":8,"method":"tools/call","params":{"name":"delegate","arguments":{"teammate":"revi","task":"x [status:READY]","wait":false}}})");
		const auto qj = quick ? Json::parse(*quick) : std::nullopt;
		CHECK(qj && (*qj)["result"]["content"][0]["text"].as_string().find("started d2") != std::string::npos);
		host.wait_until([&] { return o.delegation("d2") && o.delegation("d2")->done; });
	}
	// 2. a missing STATUS: the session is asked once, then it answers with one
	{
		std::string error;
		DelegateArgs a;
		a.caller = "c2";
		a.teammate = "fixo";
		a.engine = "claude";
		a.task = "Do it [nostatus]";
		a.cwd = files::generic(repo);
		const std::string id = o.delegate(a, error);
		host.wait_until([&] { return o.delegation(id)->done; });
		CHECK(o.delegation(id)->outcome.state == NodeState::Done && o.delegation(id)->outcome.status_word == "READY");
		CHECK(std::count(host.events.begin(), host.events.end(), "reminder") == 1);
		// Claude: a background task still running after the result: done only after it ended
		a.task = "Check [background] [status:READY]";
		const std::string bg = o.delegate(a, error);
		host.wait_until([&] { return o.delegation(bg)->done; });
		const auto* p = host.procs[o.delegation(bg)->node_id].get();
		CHECK(o.delegation(bg)->outcome.state == NodeState::Done && p && p->chat.activity().running() == 0);
		// ACP: max_tokens fails the step with the reason
		a.engine = "codex";
		a.task = "Too long [stop:max_tokens]";
		const std::string mt = o.delegate(a, error);
		host.wait_until([&] { return o.delegation(mt)->done; });
		CHECK(o.delegation(mt)->outcome.state == NodeState::Failed && o.delegation(mt)->outcome.note.find("max tokens") != std::string::npos);
	}
	// 3. a flow with a review loop, Claude implementing and Codex/astra reviewing (resumed in round 2)
	{
		const std::string yaml = R"(name: loop
steps:
  - id: implement
    teammate: fixo
    engine: claude
    prompt: "Implement {{input}} [write:app.txt:v2] [status:READY]"
  - id: review
    teammate: revi
    engine: codex
    model: astra
    after: [implement]
    prompt: "Review {{steps.implement.files}} [seq:review:CHANGES_REQUESTED,APPROVED]"
    loop_until: APPROVED
    on: { CHANGES_REQUESTED: implement }
)";
		std::vector<Issue> issues;
		auto spec = parse_flow(yaml, "loop", issues);
		CHECK(spec && !has_errors(issues));
		std::string error;
		const std::string id = o.run_flow(*spec, { { "input", "v2" } }, "flow-session", files::generic(repo), "acceptEdits", error);
		CHECK(!id.empty());
		host.wait_until([&] { return o.run_info(id) && finished(o.run_info(id)->state); }, 60);
		CHECK(o.run_info(id) && o.run_info(id)->state == NodeState::Done);
		const Graph* g = o.graph("flow-session");
		const Node* review = g ? g->node(id + ":review") : nullptr;
		CHECK(review && review->rounds == 2 && review->status_word == "APPROVED");
		// round 2 of the review ran in the same fake process (resumed)
		const std::string log = read(host.log);
		size_t reviews = 0, round2 = 0;
		std::set<std::string> review_sessions;
		for (size_t at = 0; (at = log.find('\n', at)) != std::string::npos; ++at) {}
		std::string line;
		for (size_t a = 0; a < log.size();) {
			const size_t nl = log.find('\n', a);
			line = log.substr(a, nl - a);
			a = nl == std::string::npos ? log.size() : nl + 1;
			const auto lj = Json::parse(line);
			if (!lj) continue;
			if ((*lj)["prompt"].as_string().find("[seq:review") != std::string::npos) {
				++reviews;
				review_sessions.insert((*lj)["session"].as_string());
				if ((*lj)["prompt"].as_string().find("Round 2") != std::string::npos) ++round2;
			}
		}
		CHECK(reviews == 2 && round2 == 1 && review_sessions.size() == 1);
		CHECK(read(repo / "app.txt") == "v1\nv2\nv2\n");
		git(repo, { "checkout", "-q", "--", "app.txt" });
	}
	// 4. a fan-out in worktrees: two engines change app.txt differently; the user picks codex's; it is
	// applied to the repository, the user's own edit stays, the worktrees go
	{
		const std::string yaml = R"(name: fan
steps:
  - id: change
    prompt: "Change it [write:app.txt:from-{{input}}]"
    worktrees: true
    merge: user
    parallel:
      - { label: claude, teammate: fixo, engine: claude }
      - { label: codex, teammate: fixo, engine: codex }
)";
		std::vector<Issue> issues;
		auto spec = parse_flow(yaml, "fan", issues);
		CHECK(spec && !has_errors(issues));
		host.choose_pick = 1;
		std::string error;
		const std::string id = o.run_flow(*spec, { { "input", "x" } }, "fan-session", files::generic(repo), "", error);
		host.wait_until([&] { return o.run_info(id) && finished(o.run_info(id)->state); }, 60);
		CHECK(o.run_info(id) && o.run_info(id)->state == NodeState::Done);
		CHECK(read(repo / "app.txt") == "v1\nfrom-x\n");
		CHECK(read(repo / "README.md") == "base\nmy local edit\n");
		// no worktree left
		const std::string list = Process::run({ "git", "-C", repo.string(), "worktree", "list" }, repo).out;
		CHECK(std::count(list.begin(), list.end(), '\n') == 1);
		std::error_code e2;
#ifdef _WIN32
		// Windows keeps the folder while the fake agent still runs in it: end them, then the
		// leftover goes on the next try
		for (auto& [k, p] : host.procs) {
			(void)k;
			if (p->process) p->process->terminate();
		}
		for (int i = 0; i < 50 && flow::retry_leftover_worktrees() > 0; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(100));
#endif
		CHECK(!fs::exists(host.worktrees / (id + "-change-claude"), e2));
		// a choice that does not apply (the user changed the same line meanwhile): kept, with a note
		git(repo, { "checkout", "-q", "--", "app.txt" });
		host.choose_pick = 0;
		const std::string id2 = o.run_flow(*spec, { { "input", "y" } }, "fan-session", files::generic(repo), "", error);
		files::write(repo / "app.txt", "v0 mine\n"); // while the branches work
		host.wait_until([&] { return o.run_info(id2) && finished(o.run_info(id2)->state); }, 60);
		CHECK(o.run_info(id2) && o.run_info(id2)->state == NodeState::Failed && o.run_info(id2)->note.find("worktrees kept") != std::string::npos);
		CHECK(read(repo / "app.txt") == "v0 mine\n");
		const std::string list2 = Process::run({ "git", "-C", repo.string(), "worktree", "list" }, repo).out;
		CHECK(std::count(list2.begin(), list2.end(), '\n') == 3);
		// cleanup the kept ones as the user would
		for (const char* b : { "claude", "codex" }) flow::remove_worktree(repo, host.worktrees / (id2 + "-change-" + b), host.worktrees);
		CHECK(!flow::remove_worktree(repo, repo, host.worktrees)); // never outside its folder
	}
	// the graphs were saved
	CHECK(fs::exists(graph_file(dir / "graphs", "flow-session")) && fs::exists(graph_file(dir / "graphs", "fan-session")));
	const std::string all_prompts = read(host.log);
	std::printf("fake engines: %zu prompts run (Claude stream-json and ACP)\n", static_cast<size_t>(std::count(all_prompts.begin(), all_prompts.end(), '\n')));
}

} // namespace

// A delegated session's prompts in its caller's chat (session::sync_forwarded): each pending one gets
// a card once, speaking as the teammate inside its bubble (the delegation's task id); not counted as
// the caller's own (the inbox / status bar count the callee's); answered there or here, both follow;
// the delegation over: what still waits expires. Plus the edit preview and the engine · model chip.
void test_prompt_routing() {
	session::Conversation callee, caller;
	auto ask = [&](const std::string& rid, const std::string& tool, const std::string& input) {
		callee.apply(*Json::parse(std::format(R"({{"type":"control_request","request_id":"{}","request":{{"subtype":"can_use_tool","tool_name":"{}","input":{},"tool_use_id":"t-{}","acp_options":[{{"optionId":"a","kind":"allow_once"}},{{"optionId":"b","kind":"allow_always"}}]}}}})", rid, tool, input, rid)));
	};
	// the caller's bubble of the delegation (as flow_center's mirror makes it)
	caller.apply(*Json::parse(R"({"type":"system","subtype":"task_started","task_id":"dlg-d1","tool_use_id":"toolu_1","description":"on Antigravity","subagent_type":"revi","is_backgrounded":true,"task_type":"local_agent"})"));
	ask("acp-perm-7", "Bash", R"({"command":"ls -la"})");
	session::ForwardFace face{ "callee-1", "revi", "dlg-d1", "on Antigravity \xC2\xB7 gemini-3-flash" };
	CHECK(session::sync_forwarded(callee, caller, face));
	CHECK(!session::sync_forwarded(callee, caller, face)); // once
	const int at = caller.forwarded_index("callee-1", "acp-perm-7");
	CHECK(at >= 0);
	if (at >= 0) {
		const session::Block& b = caller.blocks()[static_cast<size_t>(at)];
		CHECK(b.kind == session::Block::Kind::Approval && b.agent == "revi" && b.agent_id == "dlg-d1" && b.tool_name == "Bash" && b.tool_arg == "ls -la");
		CHECK(b.agent_task == "on Antigravity \xC2\xB7 gemini-3-flash" && b.acp_always && b.request_id != "acp-perm-7");
	}
	CHECK(caller.pending_approvals() == 0 && caller.pending_approvals(true) == 1 && callee.pending_approvals() == 1);
	// the caller's turn ends: the card stays (the callee says when it is over)
	caller.apply(*Json::parse(R"({"type":"result","subtype":"success","is_error":false,"total_cost_usd":0.01})"));
	CHECK(caller.pending_approvals(true) == 1);
	// answered in the callee (the inbox, its own tab, a rule): the card follows
	const int own = callee.approval_index("acp-perm-7");
	CHECK(own >= 0);
	callee.block(static_cast<size_t>(own)).answer = session::Block::Answer::Allowed;
	CHECK(session::sync_forwarded(callee, caller, face));
	// (the turn's end moved the pending card to the chat's end: look it up again)
	const int moved = caller.forwarded_index("callee-1", "acp-perm-7");
	CHECK(moved >= 0 && caller.blocks()[static_cast<size_t>(moved)].answer == session::Block::Answer::Allowed && caller.pending_approvals(true) == 0);
	// an answered prompt never shows up later; a new one does; the end expires it
	ask("acp-perm-8", "Edit", R"({"file_path":"/p/a.py","old_string":"x = 1","new_string":"x = 2\ny = 3"})");
	CHECK(session::sync_forwarded(callee, caller, face) && caller.pending_approvals(true) == 1);
	CHECK(session::expire_forwarded(caller, "callee-1") && caller.pending_approvals(true) == 0);
	CHECK(!session::expire_forwarded(caller, "callee-1"));
	// the edit's preview on its card
	CHECK(session::approval_diff("Edit", R"({"old_string":"x = 1","new_string":"x = 2\ny = 3"})") == "- x = 1\n+ x = 2\n+ y = 3");
	CHECK(session::approval_diff("Write", R"({"content":"a\nb\nc"})", 2) == "+ a\n+ b\n\xE2\x80\xA6 1 more lines");
	CHECK(session::approval_diff("Bash", R"({"command":"ls"})").empty());
	// nested (A -> B -> C): C's prompt shown in B's chat, then from B's chat in A's: still C asking,
	// "through B", inside B's bubble in A (A's delegation task id); answered at the top, it reaches C
	{
		session::Conversation c_conv, b_conv, a_conv;
		c_conv.apply(*Json::parse(R"({"type":"control_request","request_id":"acp-perm-1","request":{"subtype":"can_use_tool","tool_name":"Bash","input":{"command":"sh test.sh"},"tool_use_id":"t-1"}})"));
		CHECK(session::sync_forwarded(c_conv, b_conv, session::ForwardFace{ "c-key", "testa", "dlg-d3", "on Antigravity" }));
		CHECK(session::sync_forwarded(b_conv, a_conv, session::ForwardFace{ "b-key", "fixo", "dlg-d2", "on Claude \xC2\xB7 haiku" }));
		const int top = a_conv.forwarded_index("b-key", b_conv.blocks().back().request_id);
		CHECK(top >= 0);
		if (top >= 0) {
			const session::Block& t = a_conv.blocks()[static_cast<size_t>(top)];
			CHECK(t.agent == "testa" && t.agent_id == "dlg-d2" && t.agent_task == "on Antigravity \xC2\xB7 through fixo" && t.tool_arg == "sh test.sh");
		}
	}
	// the teammate's chip
	CHECK(team::engine_model_badge("Claude Code", "haiku") == "Claude Code \xC2\xB7 haiku");
	CHECK(team::engine_model_badge("Codex", "") == "Codex \xC2\xB7 default model");
}

// the Flow tab's team strip (who is in the graph, who works) and its cards' title / small line
void test_strip_and_cards() {
	Graph g;
	auto add = [&](const std::string& id, const std::string& kind, const std::string& who, NodeState st) -> Node& {
		Node& n = g.upsert(id);
		n.kind = kind;
		n.teammate = who;
		n.state = st;
		return n;
	};
	add("root", "session", "maestro", NodeState::Running);
	add("sa:1", "background", "general-purpose", NodeState::Running);
	add("d1", "delegation", "revi", NodeState::Done);
	add("sa:2", "subagent", "odin:fixo", NodeState::Waiting);
	add("f1", "flow", "", NodeState::Done);
	const std::vector<TeamBot> bots = { { "revi", false, true }, { "maestro", true, true }, { "fixo", false, true }, { "testa", false, true }, { "bugsy", false, false },
		{ "lancha", false, false } };
	CHECK(node_bot(*g.node("sa:1"), bots).empty());
	CHECK(node_bot(*g.node("sa:2"), bots) == "fixo");
	CHECK(node_bot(*g.node("f1"), bots) == "maestro");
	auto strip = team_strip(g, bots);
	// Maestro first, then the enabled ones in order; a disabled bot only when it is in the graph
	CHECK(strip.size() == 4);
	if (strip.size() == 4) {
		CHECK(bots[strip[0].bot].id == "maestro" && bots[strip[1].bot].id == "revi" && bots[strip[2].bot].id == "fixo" && bots[strip[3].bot].id == "testa");
		// the root runs all session long: Maestro is there, not "working"; its flow node counts as its own
		CHECK(strip[0].presence == Presence::Present && strip[0].nodes == std::vector<std::string>({ "root", "f1" }));
		CHECK(strip[1].presence == Presence::Present && strip[1].nodes == std::vector<std::string>({ "d1" }));
		CHECK(strip[2].presence == Presence::Working);
		CHECK(strip[3].presence == Presence::Absent && strip[3].nodes.empty());
	}
	add("d2", "delegation", "bugsy", NodeState::Running);
	add("d3", "delegation", "revi", NodeState::Running);
	strip = team_strip(g, bots);
	CHECK(strip.size() == 5 && bots[strip.back().bot].id == "bugsy" && strip.back().presence == Presence::Working);
	CHECK(strip.size() > 1 && strip[1].presence == Presence::Working && strip[1].nodes.size() == 2);
	// an empty graph: everyone dimmed
	for (const auto& e : team_strip(Graph{}, bots)) CHECK(e.presence == Presence::Absent);

	// a general-purpose background subagent: the task is the title, its type and kind the small line
	Node sa = add("sa:9", "background", "general-purpose", NodeState::Running);
	sa.task = "Fix teammate\nengine/model   editing";
	sa.title = "Fix teammate engine/model";
	sa.engine = "claude";
	CardText c = card_text(sa, CardWho{ "", false, "Claude", "" });
	CHECK(c.title == "Fix teammate engine/model editing");
	CHECK(c.secondary == "general-purpose \xC2\xB7 background bot");
	sa.kind = "subagent";
	CHECK(card_text(sa, CardWho{}).secondary == "general-purpose \xC2\xB7 subagent");
	// a bot: its name kept, with its engine and model
	Node d = add("d9", "delegation", "revi", NodeState::Running);
	d.title = "Review the CSV export";
	d.task = "Review the CSV export change, with the tests";
	d.model = "gemini-low";
	c = card_text(d, CardWho{ "Revi", true, "Antigravity", "" });
	CHECK(c.title == "Review the CSV export" && c.secondary == "Revi \xC2\xB7 Antigravity \xC2\xB7 gemini-low");
	d.model.clear();
	CHECK(card_text(d, CardWho{ "Revi", true, "Codex", "" }).secondary == "Revi \xC2\xB7 Codex");
	// a bot run as a subagent: its description is the title
	sa.teammate = "odin:revi";
	CHECK(card_text(sa, CardWho{ "Revi", true, "Claude", "" }).secondary == "Revi \xC2\xB7 Claude");
	// nothing said what it does: who it is as the title
	Node bare = add("sa:10", "background", "general-purpose", NodeState::Running);
	c = card_text(bare, CardWho{});
	CHECK(c.title == "general-purpose" && c.secondary == "background bot");
	// the session: its current name, its engine and model
	Node r = *g.node("root");
	r.title = "Session";
	r.model = "opus";
	c = card_text(r, CardWho{ "Maestro", true, "Claude", "Add CSV export" });
	CHECK(c.title == "Add CSV export" && c.secondary == "Claude \xC2\xB7 opus");
	CHECK(card_text(r, CardWho{}).title == "Session");
}


// skills across engines: Claude Code's `deploy` and Antigravity's `lint` (a temporary home, read by each
// engine's Setup as the editor reads them); `revisor` on agy relies on lint and deploy, `impl` on claude on
// deploy. Maestro's roster lists each engine's skills and flags what a bot's engine lacks; a delegation tells
// the bot its engine's skills (and what is not there), never another engine's.
void test_skills_across_engines(const fs::path& dir) {
	const fs::path home = dir / "skills-home";
	std::error_code ec;
	fs::create_directories(home / ".claude" / "skills" / "deploy", ec);
	fs::create_directories(home / ".gemini" / "config" / "skills" / "lint", ec);
	files::write(home / ".claude" / "skills" / "deploy" / "SKILL.md", "---\nname: deploy\ndescription: Deploys the app to prod\n---\nSteps.\n");
	files::write(home / ".gemini" / "config" / "skills" / "lint" / "SKILL.md", "---\nname: lint\ndescription: Lints the code base\n---\nSteps.\n");
	engine::SetupContext ctx;
	ctx.home = home;
	const std::vector<engine::EngineProfile> profiles = engine::builtin_profiles();
	std::vector<team::EngineSkills> engines;
	for (const char* id : { "claude", "agy" }) {
		const engine::EngineProfile* p = engine::find_profile(profiles, id);
		CHECK(p != nullptr);
		if (!p) return;
		if (auto found = engine::engine_skills(*engine::make_setup(*p), ctx)) engines.push_back(std::move(*found));
	}
	CHECK(engines.size() == 2);
	const team::EngineSkills* claude = team::skills_of(engines, "claude");
	const team::EngineSkills* agy = team::skills_of(engines, "agy");
	CHECK(claude && claude->name == "Claude Code" && team::has_skill(*claude, "deploy") && !team::has_skill(*claude, "lint"));
	CHECK(agy && agy->name == "Antigravity" && team::has_skill(*agy, "lint") && !team::has_skill(*agy, "deploy"));
	if (!claude || !agy) return;
	// the bots, as their agent files declare them
	const auto revisor = team::parse_markdown("---\nname: revisor\ndescription: Reviews changes\nengine: agy\nskills: [lint, deploy]\n---\nReview.\n");
	const auto impl = team::parse_markdown("---\nname: impl\ndescription: Implements features\nengine: claude\nskills:\n  - deploy\n---\nImplement.\n");
	CHECK(revisor && impl);
	if (!revisor || !impl) return;
	std::vector<team::Teammate> roster = { team::builtin_team()[0], *revisor, *impl };
	roster[1].scope = roster[2].scope = team::Scope::User;
	// Maestro's roster: skills by engine, each bot's declared ones on its line
	const std::string section = team::maestro_section(roster, claude->skills, {}, {}, engines);
	const size_t by_engine = section.find("## Skills by engine"), on_claude = section.find("### Claude Code"), on_agy = section.find("### Antigravity");
	CHECK(by_engine != std::string::npos && on_claude != std::string::npos && on_agy != std::string::npos && on_claude < on_agy);
	CHECK(section.find("- deploy: Deploys the app to prod", on_claude) < on_agy);
	CHECK(section.find("- lint: Lints the code base", on_agy) != std::string::npos && section.find("- lint:") > on_agy);
	CHECK(section.find("[engine: agy, skills: lint, deploy (not on Antigravity)]") != std::string::npos);
	CHECK(section.find("[engine: claude, skills: deploy]") != std::string::npos);
	if (const size_t from = section.find("### The user's own"), to = section.find("## Delegating"); from != std::string::npos && to != std::string::npos && from < to)
		std::printf("--- roster (skills) ---\n%s\n", section.substr(from, to - from).c_str());

	const std::string py = python();
	if (py.empty()) {
		std::printf("(no python: the delegations are not run)\n");
		return;
	}
	const fs::path cwd = dir / "skills-work";
	fs::create_directories(cwd, ec);
	fs::create_directories(dir / "skills-state", ec);
	ProcessHost host;
	host.py = py;
	host.state = dir / "skills-state";
	host.log = dir / "skills.log";
	host.worktrees = dir / "skills-worktrees";
	host.skills_of = [&](const std::string& id, const std::string& engine) {
		const team::Teammate* bot = team::match_agent(roster, id);
		const team::EngineSkills* on = team::skills_of(engines, engine);
		return bot && on ? team::skills_handoff(*bot, *on, engine != "claude") : std::string();
	};
	Orchestrator o(host, dir / "skills-graphs");
	auto delegate = [&](const std::string& teammate, const std::string& engine, const std::string& task) {
		DelegateArgs a;
		a.caller = "maestro-session";
		a.teammate = teammate;
		a.engine = engine;
		a.engine_name = engine == "agy" ? "Antigravity" : "Claude Code";
		a.task = task;
		a.cwd = files::generic(cwd);
		std::string error;
		const std::string id = o.delegate(a, error);
		CHECK(!id.empty());
		host.wait_until([&] { return o.delegation(id) && o.delegation(id)->done; });
		CHECK(o.delegation(id) && o.delegation(id)->outcome.state == NodeState::Done);
	};
	delegate("revisor", "agy", "Review the change [say:reviewed] [status:READY]");
	delegate("impl", "claude", "Implement the feature [say:implemented] [status:READY]");
	// what each fake received (FAKE_FLOW_LOG: one JSON line per prompt)
	std::string to_revisor, to_impl, mode_revisor;
	const std::string log = read(host.log);
	for (size_t at = 0; at < log.size();) {
		size_t end = log.find('\n', at);
		if (end == std::string::npos) end = log.size();
		const auto j = Json::parse(std::string_view(log).substr(at, end - at));
		at = end + 1;
		if (!j) continue;
		const std::string prompt = (*j)["prompt"].as_string();
		if (prompt.find("Review the change") != std::string::npos) {
			to_revisor = prompt;
			mode_revisor = (*j)["mode"].as_string();
		}
		if (prompt.find("Implement the feature") != std::string::npos) to_impl = prompt;
	}
	CHECK(mode_revisor == "acp");
	CHECK(to_revisor.find("Skills available to you on Antigravity:\n- lint: Lints the code base\n") != std::string::npos);
	CHECK(to_revisor.find("Not available to you on Antigravity: deploy.") != std::string::npos);
	CHECK(to_revisor.find("Deploys the app") == std::string::npos);
	// before the report contract (the last part of the handoff)
	CHECK(to_revisor.find("## Your skills on Antigravity") < to_revisor.find("STATUS:"));
	CHECK(to_impl.find("Skills available to you on Claude Code:\n- deploy: Deploys the app to prod\n") != std::string::npos);
	CHECK(to_impl.find("lint") == std::string::npos && to_impl.find("Not available") == std::string::npos);
	if (const size_t from = to_revisor.find("## Your skills"); from != std::string::npos)
		std::printf("--- handoff to revisor (skills) ---\n%s\n", to_revisor.substr(from, 400).c_str());
	// a flow step's package carries them the same way
	PackageInput in;
	in.flow_name = "review";
	in.step_id = "review";
	in.task = "Review it";
	in.skills = host.skills_of("revisor", "agy");
	const std::string package = build_package(in);
	CHECK(package.find("Skills available to you on Antigravity") != std::string::npos && package.find("Skills available") < package.find("STATUS"));
}

int main() {
	const fs::path dir = fs::temp_directory_path() / "odin_flow_tests";
	std::error_code error;
	fs::remove_all(dir, error);
	fs::create_directories(dir, error);
	test_yaml();
	test_specs();
	test_status();
	test_graph();
	test_strip_and_cards();
	test_package();
	test_friendly_report();
	test_done_signals();
	test_models();
	test_prompt_routing();
	test_orchestrator_script(dir);
	test_keepalive();
	test_processes(dir);
	test_skills_across_engines(dir);
	fs::remove_all(dir, error);
	std::printf("%d checks, %d failures\n", g_checks, g_failures);
	return g_failures == 0 ? 0 : 1;
}
