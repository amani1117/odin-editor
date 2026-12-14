// The orchestration engine, without widgets or processes of its own: delegations (the MCP tool
// `delegate`: a teammate's headless session on ITS engine / model, its report back to the caller),
// flow runs (flow_model's specs: deps, parallel fan-outs with merges, loops on STATUS, approval
// gates, budgets) and the execution graph of each session they draw. What it needs of the world —
// start a session, stop it, ask the user, git worktrees, the clock — goes through `Host`: the editor's
// one (flow/flow_center) runs real sessions, the tests' runs scripted or fake engines.
// Everything happens on one thread (the UI thread in the editor); callbacks may come later or at once.
#pragma once

#include "flow/flow_model.hpp"

#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <vector>

namespace ed::flow {

struct LaunchRequest {
	std::string node_id;       // the graph node it runs as
	std::string session;       // the session whose graph has the node
	std::string caller;        // the session that asked (a delegation's caller, a flow's session)
	std::string teammate, engine, model;
	std::string cwd, prompt, title;
	std::string mode;          // the caller's permission mode ("" default)
	int timeout_s = 0;
	std::string resume;        // a loop's later round: the session of its last round (it remembers), "" a new one
	Vocabulary vocab;          // the STATUS words (a report without one is asked once for it)
};

// the shared checkout as a step sees it
struct WorkspaceInfo {
	std::string branch, diff_stat;
	std::vector<std::string> files;
};

struct LaunchResult {
	std::string report;
	bool failed = false, stopped = false;
	std::string error;          // why it could not start / failed (a note on its node)
	double cost_usd = 0.0;
	int64_t tokens = 0;
	std::vector<std::string> files; // changed (absolute or relative to its cwd)
};

// a fan-out's branch, as the merge sees it
struct Branch {
	std::string label, teammate, engine, model;
	std::string report, status_word, patch, worktree, base, note, node_id;
	std::vector<std::string> files;
	bool failed = false;
	double cost_usd = 0.0;
	int64_t tokens = 0;
};

struct Choice {
	std::string run, session, step, title;
	std::vector<Branch> branches;
	bool judge = false; // a judge can be asked
};

class Host {
public:
	virtual ~Host() = default;
	// starts a headless session; `progress` with its current step, `done` once (also when it
	// could not start: failed with an error). Returns the session's key ("" when it did not start).
	virtual std::string launch(const LaunchRequest& request, std::function<void(const std::string& step)> progress,
		std::function<void(LaunchResult)> done) = 0;
	// stops it: `done` comes with stopped = true
	virtual void cancel(const std::string& node_id) = 0;
	// an approval card in the inbox; `answer` gets the chosen action ("" declined / timed out)
	virtual void approve(const std::string& session, const std::string& title, const std::string& body, const std::vector<std::string>& actions,
		std::function<void(std::string)> answer) = 0;
	// a fan-out's results side by side; `pick` gets a branch index, -1: ask the judge, -2: stop
	virtual void choose(const Choice& choice, std::function<void(int)> pick) = 0;
	// git worktrees for the branches of a fan-out (from the user's current state, never touching it)
	virtual void make_worktree(const std::string& cwd, const std::string& name, std::function<void(std::string path, std::string base, std::string error)> done) = 0;
	virtual void diff_worktree(const std::string& path, const std::string& base, std::function<void(std::string patch, std::vector<std::string> files, std::string error)> done) = 0;
	virtual void apply_patch(const std::string& cwd, const std::string& patch, std::function<void(std::string error)> done) = 0;
	virtual void remove_worktree(const std::string& cwd, const std::string& path) = 0;
	// the checkout's state now as a commit (git stash create, else HEAD; "" outside git)
	virtual void snapshot(const std::string& cwd, std::function<void(std::string base)> done) { (void)cwd, done({}); }
	// the branch and what changed since `base` (diff --stat, files; untracked ones too)
	virtual void workspace(const std::string& cwd, const std::string& base, std::function<void(WorkspaceInfo)> done) { (void)cwd, (void)base, done({}); }
	// the project's rules for an engine that does not read CLAUDE.md itself
	virtual std::string rules(const std::string& cwd, const std::string& engine, std::string& source) { return project_rules(cwd, engine, source); }
	// what a bot is told of its skills on the engine it runs on (team::skills_handoff), "" nothing
	virtual std::string skills(const std::string& teammate, const std::string& engine) { (void)teammate, (void)engine; return {}; }
	// the graph of a session changed (save it, redraw)
	virtual void graph_changed(const std::string& session) { (void)session; }
	// a delegation started / progressed / ended (the caller's chat shows it as the teammate's bubble)
	virtual void delegation_event(const std::string& id, const std::string& what, const std::string& text) { (void)id, (void)what, (void)text; }
	// a flow run changed state (toasts, the palette)
	virtual void run_event(const std::string& run, const std::string& what, const std::string& text) { (void)run, (void)what, (void)text; }
	// the session's own face for the root node of its graph
	struct SessionFace {
		std::string teammate, engine, model, title;
	};
	virtual SessionFace session_face(const std::string& session) { (void)session; return {}; }
	virtual int64_t now() = 0;
};

struct DelegateArgs {
	std::string caller;        // the calling session's key
	std::string teammate, engine, model; // resolved (the teammate's own, else the caller's)
	std::string engine_name;   // "Codex"
	std::string task, context, cwd, mode;
	std::vector<std::string> files;
	std::string caller_name, teammate_name;
	Vocabulary vocab;
	bool user_vocab = false;
	int timeout_s = 0;
	std::string tool_use_id;   // the caller's MCP call (its chat bubble hangs from it)
	std::string rules, rules_source; // the project's rules (a non-Claude engine)
	std::string report;        // the report asked for: "full", "light", "" auto (flow_model's light_report)
	bool worktree = false;     // a worktree / folder of its own was given
};

struct Delegation {
	std::string id, session, node_id, caller, tool_use_id;
	DelegateArgs args;
	Outcome outcome;
	bool done = false;
	std::string step;          // what it does now
	std::string callee;        // the session that runs it
	int64_t started = 0;
};

class Orchestrator {
public:
	Orchestrator(Host& host, fs::path graphs_dir);
	~Orchestrator();

	void set_max_parallel(int n) { max_parallel_ = n < 1 ? 1 : n; }
	int max_parallel() const { return max_parallel_; }
	void set_max_depth(int n) { max_depth_ = n; }
	// the STATUS words of the user (their CLAUDE.md), else READY / BLOCKED / ERROR
	void set_vocabulary(Vocabulary vocab, bool user) {
		vocab_ = std::move(vocab);
		user_vocab_ = user;
	}

	// ---- delegations ----
	// starts (or queues) one; its id ("d<n>"), "" with `error`
	std::string delegate(DelegateArgs args, std::string& error);
	const Delegation* delegation(const std::string& id) const;
	// `fn` when it ends (at once when it has)
	void when_done(const std::string& id, std::function<void(const Delegation&)> fn);
	bool cancel_delegation(const std::string& id);
	// the delegation a session runs as (its callee), nullptr when none
	const Delegation* delegation_of_session(const std::string& session) const;

	// ---- flows ----
	// starts a run of `spec` in `session` (its graph), working in `cwd`; its id, "" with `error`
	std::string run_flow(const FlowSpec& spec, const std::map<std::string, std::string>& inputs, const std::string& session, const std::string& cwd,
		const std::string& mode, std::string& error);
	struct RunInfo {
		std::string id, session, name, note;
		NodeState state = NodeState::Running;
		double cost_usd = 0.0;
		int64_t tokens = 0;
		std::string report; // the last step's
	};
	std::vector<RunInfo> runs() const;
	const RunInfo* run_info(const std::string& id) const;
	void stop_run(const std::string& id, const std::string& why = "stopped by the user");
	// when a run ends
	void when_run_done(const std::string& id, std::function<void(const RunInfo&)> fn);

	// ---- the graphs ----
	// the session's graph (read from its file the first time), nullptr when it has none
	const Graph* graph(const std::string& session);
	// what a session's side work did (its subagents, background agents): nodes of its graph (or of
	// the graph its delegation is in)
	void note_agent(const std::string& session, const AgentEvent& event);
	// the graph a session belongs to: its own, or its delegation's caller's (nested)
	std::string graph_session_of(const std::string& session) const;
	// any node still running (the view ticks its elapsed times)
	bool running() const;
	// the host's word on a running node: waiting (a permission, a usage limit), stalled, running again
	void set_node_phase(const std::string& session, const std::string& node_id, NodeState state, const std::string& why);
	// a run's notebook file ("" none)
	std::string notebook_of(const std::string& run) const;
	// tests: every graph in memory
	const std::map<std::string, Graph>& graphs() const { return graphs_; }

private:
	struct StepState {
		NodeState state = NodeState::Queued;
		int rounds = 0;
		std::string report, word, feedback;
		std::vector<std::string> files;
		bool gate_open = false;     // its approval came (or it needs none)
		std::string last_base;      // the checkout when its last round started (a loop's "since your last round")
		std::string session;        // the session of its last round (resumed in a loop)
		// a fan-out's branches
		std::vector<Branch> branches;
		size_t pending = 0;
	};
	struct Run {
		RunInfo info;
		FlowSpec spec;
		std::map<std::string, std::string> inputs;
		std::string cwd, mode, root;
		std::map<std::string, StepState> steps;
		int started = 0;
		std::vector<std::function<void(const RunInfo&)>> waiters;
		std::vector<std::string> kept_worktrees;
		std::string base;           // the checkout when the run started (git diff since then)
		std::string notebook;       // .odin/runs/<when>-<id>/notebook.md
		std::string goal;
		std::map<std::string, std::string> last_base; // a node -> the checkout when its last round started
	};
	struct Pending {
		LaunchRequest request;
		std::function<void(const std::string&)> progress;
		std::function<void(LaunchResult)> done;
	};

	Graph& graph_for(const std::string& session);
	void changed(const std::string& session);
	std::string root_of(const std::string& session);
	// a launch through the concurrency cap
	void submit(LaunchRequest request, std::function<void(const std::string&)> progress, std::function<void(LaunchResult)> done);
	void pump();
	void finish_delegation(const std::string& id, const LaunchResult& result);

	void schedule(Run& run);
	void start_step(Run& run, const Step& step);
	void start_branch(Run& run, const Step& step, size_t index);
	// the handoff package of a step, then its launch
	void prepare(const std::string& run_id, const std::string& step_id, LaunchRequest request, std::function<void(LaunchResult)> done);
	void note(Run& run, const std::string& text);
	std::string notebook_text(const Run& run) const;
	void branch_done(const std::string& run_id, const std::string& step_id, size_t index, LaunchResult result);
	void merge(Run& run, const Step& step);
	void judge(Run& run, const Step& step);
	void use_branch(Run& run, const Step& step, int index, const std::string& report_override, const std::string& word_override);
	void step_done(Run& run, const Step& step, const std::string& report, const std::string& word, std::vector<std::string> files, bool failed,
		const std::string& note);
	void after_gate(Run& run, const Step& step);
	void end_run(Run& run, NodeState state, const std::string& note);
	void spend(Run& run, double cost, int64_t tokens);
	std::map<std::string, std::string> vars(const Run& run, const Step& step) const;
	std::string node_of(const Run& run, const std::string& step_id) const { return run.info.id + ":" + step_id; }
	Run* run(const std::string& id);

	Host& host_;
	fs::path dir_;
	int max_parallel_ = 3, max_depth_ = 3;
	Vocabulary vocab_;
	bool user_vocab_ = false;
	int next_delegation_ = 0, next_run_ = 0;
	std::map<std::string, Graph> graphs_;
	std::map<std::string, Delegation> delegations_;
	std::map<std::string, std::vector<std::function<void(const Delegation&)>>> waiters_;
	std::map<std::string, std::string> session_node_;  // a callee session -> its node
	std::map<std::string, std::string> session_graph_; // a callee session -> the graph it is in
	std::map<std::string, std::string> node_session_;  // a node -> the callee session running it
	std::map<std::string, std::unique_ptr<Run>> runs_;
	std::deque<Pending> queue_;
	int active_ = 0;
	std::shared_ptr<bool> alive_ = std::make_shared<bool>(true);
};

// "CHOICE: B" / "CHOICE: codex" in a judge's report: the branch index, -1 when none
int judge_choice(std::string_view report, const std::vector<Branch>& branches);
// the judge's prompt: every branch's report (and diff), what to return
std::string judge_prompt(const std::string& task, const std::vector<Branch>& branches, bool code);

} // namespace ed::flow
