// Multi-engine orchestration, the pure part (no widgets, no processes; unit tested):
//   - the declarative flows (.odin/flows/*.yml, <config>/flows/*.yml): their spec, read from YAML
//     and validated with clear errors, the built-in templates
//   - the execution graph of a session: every delegation, flow step, subagent and background agent
//     as a node, with its edges (spawned-by, handoff-after, review-of), kept as JSON per session
//     (<config>/flows/<session>.json), and its layered layout (left to right)
//   - the STATUS a report ends with, the handoff prompt a delegated teammate gets, budgets
// docs/flows.md says how to use it.
#pragma once

#include "core/json.hpp"

#include <cstdint>
#include <filesystem>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

namespace ed::flow {

namespace fs = std::filesystem;

// ---------------------------------------------------------------------------
//  STATUS lines
// ---------------------------------------------------------------------------

// The status words a report must end with: the user's own (their CLAUDE.md's "STATUS:" words,
// team/workflow's profile) when they have some, else READY / BLOCKED / ERROR.
struct Vocabulary {
	std::vector<std::string> ok = { "READY" }, warn = { "BLOCKED" }, error = { "ERROR" };
	std::vector<std::string> all() const;
};
// "STATUS: APPROVED" (the last one; "## STATUS: x", "**STATUS:** x", "Status: x" too): the word, upper
// case, "" when the report has none. Any word made of letters, digits, '_' and '-'.
std::string status_word(std::string_view report);
// ok / warn / error / "" for a word, by the vocabulary (the default words always count)
std::string status_kind(std::string_view word, const Vocabulary& vocab);

// ---------------------------------------------------------------------------
//  Flow specs
// ---------------------------------------------------------------------------

// One way to run a step: who, on which engine and model ("" the teammate's / the session's)
struct Runner {
	std::string teammate, engine, model;
	std::string label; // a fan-out branch's name ("codex"): its worktree, its column
};

struct Step {
	std::string id;
	std::string title;  // shown on its card ("" the id)
	Runner run;         // a single step
	std::string prompt; // its task: {{input}} / {{input.<name>}}, {{steps.<id>.report|files|status}},
	                    // {{previous.report}} (the report that sent the flow back here), {{feedback}}
	std::vector<std::string> after; // the steps it waits for
	// fan-out: the same task on every branch in parallel (`parallel:`), then a merge
	std::vector<Runner> parallel;
	std::string merge;        // "user" (side by side, the user picks / asks the judge), "judge", "all" (reports joined)
	Runner judge;             // merge: judge (or the user's "Ask the judge")
	bool worktrees = false;   // each branch in its own git worktree (code changes compared as diffs)
	// loops and branches on the STATUS its report ends with
	std::string loop_until;   // e.g. APPROVED: any other status sends the flow back (see `on`)
	int max_rounds = 0;       // how many times it may run (with loop_until: 3 when not given)
	std::map<std::string, std::string> on; // STATUS -> the step to go to; "stop" ends the flow, "continue" goes on
	bool approve = false;     // an approval card in the inbox before the steps after it start
	std::string cwd;          // a folder relative to the flow's ("" the flow's)
	int timeout_s = 0;        // 0: none
};

struct Budget {
	double max_cost_usd = 0.0; // 0: no limit
	int64_t max_tokens = 0;
	int max_steps = 0;         // steps started in all (loops count every round); 0: 50
};

struct Input {
	std::string name, description, default_value;
	bool required = false;
};

struct FlowSpec {
	std::string name;        // "feature" (the file's name when it gives none)
	std::string description;
	std::vector<Input> inputs; // none: one input, "input" (what follows /flow <name>)
	Budget budget;
	std::vector<Step> steps;
	fs::path file;           // where it was read ("" built in)
	std::string scope;       // "project", "user", "builtin"
	const Step* step(std::string_view id) const;
};

struct Issue {
	int line = 0;          // in the file, when known
	std::string message;
	bool error = true;     // false: a warning (it still runs)
};

// what validation checks besides the shape: the teammates and engines there are
struct Known {
	std::set<std::string> teammates; // ids
	std::set<std::string> engines;   // engine ids ("claude", "codex", the [ai.engines.*] ones)
	bool check_teammates = false, check_engines = false;
};

// a flow from its YAML text; issues has every problem (none with error = true: it can run)
std::optional<FlowSpec> parse_flow(std::string_view yaml, std::string_view fallback_name, std::vector<Issue>& issues);
// the checks that need more than the text: ids, deps, cycles, loops, merges, teammates, engines
void validate(const FlowSpec& spec, const Known& known, std::vector<Issue>& issues);
bool has_errors(const std::vector<Issue>& issues);
// "feature.yml:12: step \"review\": on.BLOCKED names no step \"triag\" (steps: plan, implement, review)"
std::string format_issues(const std::vector<Issue>& issues, std::string_view file);
// the message for an engine id nobody configured: how to add it ([ai.engines.<id>] for an ACP agent)
std::string unknown_engine_message(std::string_view id, const std::set<std::string>& known);

// the built-in templates: name -> YAML (feature, compare-plans, bugfix)
const std::vector<std::pair<std::string, std::string>>& templates();

// every flow of the folders (later ones replace earlier ones of the same name), the templates first
struct Loaded {
	FlowSpec spec;
	std::vector<Issue> issues;
};
std::vector<Loaded> load_flows(const std::vector<std::pair<fs::path, std::string>>& dirs_and_scope);

// {{...}} filled in: `vars` has "input", "input.<name>", "steps.<id>.report", "previous.report"...;
// an unknown name is left empty
std::string render(std::string_view tmpl, const std::map<std::string, std::string>& vars);

// ---------------------------------------------------------------------------
//  The execution graph
// ---------------------------------------------------------------------------

enum class NodeState : uint8_t { Queued, Running, Waiting, Done, Failed, Stopped, Skipped, Stalled };
const char* state_key(NodeState state);
NodeState state_from(std::string_view key);
bool finished(NodeState state);

struct Node {
	std::string id;          // "d3" (a delegation), "<run>:<step>", "sa:<tool_use_id>"
	std::string parent;      // the node that spawned it ("" the session itself)
	std::string kind;        // "delegation", "step", "fanout", "branch", "judge", "gate", "subagent", "background"
	std::string teammate, engine, model;
	std::string title, task; // its card's line, the task as given
	int64_t start = 0, end = 0; // epoch seconds (0 not yet)
	NodeState state = NodeState::Queued;
	std::string status_word; // the STATUS its report ended with
	std::vector<std::string> files;
	int64_t tokens = 0;
	double cost_usd = 0.0;
	int rounds = 0;          // times it ran (a loop's step: "review ×2")
	std::string session;     // the session that ran it (its editor key): its transcript
	std::string report;      // its final report (the start of it)
	std::string note;        // why it failed / was stopped, a kept worktree
	std::string flow_run, step; // a flow step: its run and step id
	std::string worktree;    // a fan-out branch: its worktree
	std::string context;     // the handoff package it was sent ("Context sent" in its detail)
	std::string wait;        // why it waits / is stalled ("a permission", "usage limit until 14:05")
};

struct Edge {
	std::string from, to;
	std::string kind;  // "spawned-by" (from: the parent), "handoff-after" (from: the step before), "review-of" (from: the reviewer, to: what it sends back to)
	std::string label; // "review ×2", "BLOCKED"
	int count = 1;     // a loop's edge: how many times it was taken
};

struct Graph {
	std::string session;     // the editor's session key
	std::string title;
	std::vector<Node> nodes;
	std::vector<Edge> edges;
	uint64_t revision = 0;   // bumped on every change (the view redraws)

	Node* node(std::string_view id);
	const Node* node(std::string_view id) const;
	Node& upsert(const std::string& id);
	// an edge; the same (from, to, kind) again: its count goes up (and the label with it for review-of)
	void link(const std::string& from, const std::string& to, const std::string& kind, const std::string& label = {});
	bool empty() const { return nodes.empty(); }
	// counts for a header: "5 agents · 2 running · $0.42"
	std::string summary() const;
};

Json to_json(const Graph& graph);
Graph graph_from_json(const Json& json);
// <dir>/<session>.json (the session key made a file name)
fs::path graph_file(const fs::path& dir, std::string_view session);

// What a session reports of its side work (session/activity's SideTask, the parts the graph needs):
// a subagent / background agent of the session becomes a node spawned by the session (or by the
// agent that started it), with its state, tokens and report.
struct AgentEvent {
	enum class Kind : uint8_t { Started, Progress, Ended };
	Kind kind = Kind::Started;
	std::string id;          // its tool_use_id / task id
	std::string parent;      // the agent that started it ("" the session's main agent)
	std::string agent_type;  // the teammate ("revi")
	std::string description;
	bool background = false;
	bool failed = false, stopped = false;
	std::string report;
	int64_t tokens = -1;
	std::vector<std::string> files;
	int64_t at = 0;          // epoch seconds
	std::string engine;      // the session's engine
};
// applied to the graph; true when it changed. `root`: the node subagents of the main agent hang
// from ("" none: the session itself)
bool apply_event(Graph& graph, const AgentEvent& event, const std::string& root = {});

// ---------------------------------------------------------------------------
//  Layout: layered, left to right
// ---------------------------------------------------------------------------

struct Placed {
	std::string id;
	int layer = 0, row = 0;
	float x = 0, y = 0; // the card's top-left
};
struct PlacedEdge {
	size_t from = 0, to = 0; // indexes in Layout::nodes
	std::string kind, label;
	int count = 1;
	bool back = false; // goes right to left (a loop): drawn as an arc below
};
struct Layout {
	std::vector<Placed> nodes;
	std::vector<PlacedEdge> edges;
	float width = 0, height = 0;
};
// layers by the longest path over spawned-by / handoff-after edges (review-of edges and cycles do
// not move nodes), rows ordered by their parents' rows (barycenters, two sweeps)
Layout layout(const Graph& graph, float card_w, float card_h, float gap_x, float gap_y);

// ---------------------------------------------------------------------------
//  Delegation
// ---------------------------------------------------------------------------

struct Handoff {
	std::string teammate_name, caller_name; // "Revi", "Maestro"
	std::string task, context;
	std::vector<std::string> files;
	std::string cwd;
	std::string engine_name;                 // "Codex"
	Vocabulary vocab;
	bool user_vocab = false;                 // the words are the user's (their CLAUDE.md)
	std::string rules, rules_source;         // the project's rules for a non-Claude engine (CLAUDE.md), where they come from
	std::string skills;                      // its skills on its engine (team::skills_handoff), "" none
	std::string report;                      // the report it asks for: "full", "light", "" auto (light_report)
	bool worktree = false;                   // it works in a worktree of its own (code work: the full report)
};

// ---- the handoff package of a flow step (docs/flows.md, "How handoffs work") ----
// the sections every report must have, so the next step reads them reliably
std::string report_contract(const Vocabulary& vocab, bool user_vocab);
// a report's sections ("## Summary", "## Files changed", "## Risks", "## Open questions") and STATUS
struct ReportParts {
	std::string summary, files, risks, questions, status;
	bool structured = false; // it had at least one of the sections
};
ReportParts parse_report(std::string_view report);
// the lighter contract of a conversational task: a natural answer, the sections only when they have
// something to say, the STATUS line last (parsed the same way)
std::string report_contract_light(const Vocabulary& vocab, bool user_vocab);
// a task that only asks something ("que horas são?", "why does X fail?"): no code verb in it
bool question_like(std::string_view task);
// the light contract for this handoff: "light" / "full" as asked, else (auto) a question-like task
// with no files and no worktree of its own
bool light_report(const Handoff& handoff);
// a section with nothing in it: "none", "None.", "n/a", "-", "nenhum"...
bool empty_section(std::string_view text);
// a report as the user reads it (the bot's bubble, its card, its node): the summary (or the whole
// answer) as the message, the files changed, risks and questions only when they have something,
// the STATUS apart (the header's badge), never in the body
struct FriendlyReport {
	std::string body;
	std::vector<std::string> files;  // from "Files changed" (paths only)
	std::string risks, questions;    // "" when none
	std::string status;
	bool structured = false;         // it had the contract's sections
};
FriendlyReport friendly_report(std::string_view report);
// its Markdown: the body; the files (`real_files` when given: the session's own edits, else the
// report's) as a compact list, each with a [diff](odin-diff:<path>) link when `diff_links`, shown
// relative to `cwd`; risks / questions as short quoted notes
std::string friendly_markdown(const FriendlyReport& report, const std::vector<std::string>& real_files = {}, std::string_view cwd = {},
	bool diff_links = true);
// "2 files · 1 risk · 1 question" ("" when it has none of them); `files`: how many changed
std::string report_chips(const FriendlyReport& report, size_t files);
// the report folded and open: `folded` the answer and, when there is more, a "[▸ details](odin-details:)"
// link with the chips; `open` the same with "▾" and under it the files (diff links), risks, questions
// and the raw report. `open` is "" when there is nothing more than the answer (a plain answer).
struct ReportView {
	std::string folded, open;
};
ReportView report_view(const FriendlyReport& report, std::string_view raw, const std::vector<std::string>& real_files = {}, std::string_view cwd = {},
	bool diff_links = true);
// the report as a few plain lines for a card (the Background drawer): the answer on the first line,
// then the chips, files, risks, questions
std::string report_card_text(const FriendlyReport& report, const std::vector<std::string>& real_files = {});
// the path an odin-diff: link names ("" when it is none)
std::string diff_link_path(std::string_view url);
// one step's entry in the flow notebook (.odin/runs/<run>/notebook.md)
std::string notebook_entry(std::string_view step, std::string_view who, int round, std::string_view report);
// the notebook cut to `max_chars`: the newest entries whole, older ones reduced to their heading,
// summary (first lines) and STATUS, the oldest dropped last with a note
std::string trim_notebook(std::string_view notebook, size_t max_chars);
struct PackageInput {
	std::string flow_name, step_id, goal, task;
	std::string cwd, branch;
	std::string diff_stat;                   // `git diff --stat` since the flow started
	std::vector<std::string> changed_files;  // since the flow started
	std::string since_last_round;            // a loop's later round: the diff stat since its last round
	std::string notebook;                    // the notebook so far (trimmed here)
	std::string rules, rules_source;         // the project's rules, for a non-Claude engine
	std::string skills;                      // the step's bot's skills on its engine (team::skills_handoff), "" none
	Vocabulary vocab;
	bool user_vocab = false;
	int round = 1;
	bool resumed = false;                    // sent to the same session as its last round (it remembers)
	size_t notebook_chars = 24000;           // about 6k tokens
};
// the prompt a flow step starts with: never the raw transcript of the steps before
std::string build_package(const PackageInput& input);

// ---- knowing a step is done (per engine, not guessed) ----
struct TurnSignal {
	bool turn_ended = false;     // Claude: the turn's `result` line; ACP: session/prompt answered
	bool error = false;          // the result says so
	std::string stop_reason;     // ACP stopReason / Claude's stop_reason ("end_turn", "max_tokens", "refusal", "cancelled")
	int running_tasks = 0;       // background tasks of the session still running (task_started without its notification)
	int pending_approvals = 0;   // permissions / questions waiting for the user
	bool paused = false;         // a usage limit: it goes on by itself later
	bool stalled = false;        // no word from it for [ai] stall_minutes
	bool exited = false;         // its process ended
	bool stopped_by_user = false;
};
enum class StepPhase : uint8_t { Running, Waiting, Stalled, Done, Failed, Stopped };
struct StepVerdict {
	StepPhase phase = StepPhase::Running;
	std::string reason;
};
StepVerdict judge_turn(const TurnSignal& signal);
// the message that asks a session once for the STATUS line it forgot
std::string status_reminder(const Vocabulary& vocab);
// the compact prompt a delegated teammate starts with: the task, the context, the files, what
// to report and the STATUS line to end with
std::string handoff_prompt(const Handoff& handoff);
// the rules of the project for an engine that does not read CLAUDE.md: its text (bounded), and where it is
std::string project_rules(const fs::path& cwd, std::string_view engine, std::string& source, size_t max_chars = 6000);

// the result a delegation returns to its caller (the MCP tool's text)
struct Outcome {
	std::string teammate, engine, model;
	NodeState state = NodeState::Done;
	std::string report, status_word, note;
	std::vector<std::string> files;
	double cost_usd = 0.0;
	int64_t tokens = 0, seconds = 0;
};
std::string outcome_text(const Outcome& outcome);

// a budget's verdict on what was spent: "" within it, else why not
std::string over_budget(const Budget& budget, double cost_usd, int64_t tokens, int steps);

// ---- models: what a step / teammate asks for, matched against the engine's own list ----
struct ModelOption {
	std::string value, label, resolved; // as the engine lists them ("astra", "Astra", "")
};
// the engine's value for `wanted`: the same value, label or resolved id in any case, else the one
// whose value / label contains it as a word ("fable" -> "claude-fable-5-2"); "" with `error` (the
// models there are) when none matches. An empty list (not known yet) takes `wanted` as is.
std::string resolve_model(std::string_view wanted, const std::vector<ModelOption>& models, std::string& error);
// the engine whose models are listed (and probed) for `asked`: it as is, the default one when "".
// "claude" stays "claude": a session started with "" runs the DEFAULT engine (engine::Registry), so
// the probe passes this id unchanged, never the records' "" for Claude.
std::string models_engine(std::string_view asked, std::string_view default_id);

// ---------------------------------------------------------------------------
//  The Flow tab's team strip and cards (what the view draws, decided here)
// ---------------------------------------------------------------------------

// a bot of the team, as the strip needs it
struct TeamBot {
	std::string id;
	bool orchestrator = false; // Maestro
	bool enabled = true;
};
// the bot whose node it is (its id in `bots`): its teammate by id, a plugin's "odin:revi" by its
// name, a flow's node is Maestro's; "" none (a general-purpose subagent, an unknown type)
std::string node_bot(const Node& node, const std::vector<TeamBot>& bots);

// Absent: no node of it in the graph (dimmed); Present: it has one; Working: one of its nodes runs
// or waits (the session's own root node does not count: it is "running" all the session long)
enum class Presence : uint8_t { Absent, Present, Working };
struct StripEntry {
	size_t bot = 0;                 // index in the bots given
	Presence presence = Presence::Absent;
	std::vector<std::string> nodes; // its nodes' ids, in the graph's order
};
// the strip: Maestro first, then the enabled bots in the team's order, then a disabled one only
// when it is in the graph
std::vector<StripEntry> team_strip(const Graph& graph, const std::vector<TeamBot>& bots);

// a card's two lines: the title (what it does: the task / description, the session's name) and the
// small line under it (who: "general-purpose · background bot", "Revi · Antigravity · gemini-low",
// the session's "Claude · opus")
struct CardWho {
	std::string name;          // the bot's display name ("Revi"), "" for a subagent type of no bot
	bool bot = false;          // a bot of the team (not general-purpose / an unknown type)
	std::string engine;        // the engine's display name ("Antigravity"), "" unknown
	std::string session_title; // the session node: the session's current name
};
struct CardText {
	std::string title, secondary;
};
CardText card_text(const Node& node, const CardWho& who);

// "1m 05s"
std::string elapsed_text(int64_t seconds);
// "$0.42", "<$0.01", "" for 0
std::string cost_text(double usd);

} // namespace ed::flow
