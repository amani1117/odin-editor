#include "flow/orchestrator.hpp"

#include "core/files.hpp"

#include <algorithm>
#include <cctype>
#include <format>
#include <optional>
#include <set>

namespace ed::flow {

namespace {

std::string cut(std::string s, size_t max) {
	if (s.size() <= max) return s;
	size_t n = max;
	while (n > 0 && (static_cast<unsigned char>(s[n]) & 0xC0) == 0x80) --n;
	return s.substr(0, n) + "\n[\xE2\x80\xA6 cut]";
}

std::string one_line(std::string s, size_t max) {
	for (char& c : s) {
		if (c == '\n' || c == '\r' || c == '\t') c = ' ';
	}
	if (s.size() > max) {
		size_t n = max;
		while (n > 0 && (static_cast<unsigned char>(s[n]) & 0xC0) == 0x80) --n;
		s = s.substr(0, n) + "\xE2\x80\xA6";
	}
	return s;
}

// a session's title from its task: the first line without the queue's marks ("☰ Task q14 from
// Maestro (your queue) — thread q14" reads "Task q14 from Maestro"): no raw symbol glyphs in the
// AI SESSIONS rows and the tabs
std::string task_title(const std::string& task, size_t max) {
	std::string s = task.substr(0, task.find('\n'));
	if (s.starts_with("\xE2\x98\xB0 ")) s.erase(0, 4); // ☰
	if (const size_t q = s.find(" (your queue)"); q != std::string::npos) s.erase(q);
	while (!s.empty() && s.front() == ' ') s.erase(0, 1);
	return one_line(s.empty() ? task : s, max);
}

void add_files(std::vector<std::string>& to, const std::vector<std::string>& from) {
	for (const auto& f : from) {
		if (std::find(to.begin(), to.end(), f) == to.end()) to.push_back(f);
	}
}

int kind_rank(const std::string& kind) { return kind == "error" ? 3 : kind == "warn" ? 2 : kind.empty() ? 1 : 0; }

} // namespace

Orchestrator::Orchestrator(Host& host, fs::path graphs_dir) : host_(host), dir_(std::move(graphs_dir)) {}

Orchestrator::~Orchestrator() { *alive_ = false; }

// ---------------------------------------------------------------------------
//  Graphs
// ---------------------------------------------------------------------------

Graph& Orchestrator::graph_for(const std::string& session) {
	auto it = graphs_.find(session);
	if (it != graphs_.end()) return it->second;
	Graph g;
	std::string text;
	if (!dir_.empty() && files::read(graph_file(dir_, session), text)) {
		if (const auto j = Json::parse(text)) g = graph_from_json(*j);
	}
	g.session = session;
	return graphs_.emplace(session, std::move(g)).first->second;
}

const Graph* Orchestrator::graph(const std::string& session) {
	if (session.empty()) return nullptr;
	const Graph& g = graph_for(session);
	return g.empty() ? nullptr : &g;
}

void Orchestrator::changed(const std::string& session) {
	auto it = graphs_.find(session);
	if (it == graphs_.end()) return;
	++it->second.revision;
	if (!dir_.empty() && !it->second.empty()) {
		std::error_code ec;
		fs::create_directories(dir_, ec);
		files::write(graph_file(dir_, session), to_json(it->second).dump());
	}
	host_.graph_changed(session);
}

std::string Orchestrator::graph_session_of(const std::string& session) const {
	std::string s = session;
	for (int guard = 0; guard < 16; ++guard) {
		auto it = session_graph_.find(s);
		if (it == session_graph_.end() || it->second == s) return s;
		s = it->second;
	}
	return s;
}

// the node a session's work hangs from in its graph: a callee's own node, else the session's root
std::string Orchestrator::root_of(const std::string& session) {
	if (auto it = session_node_.find(session); it != session_node_.end()) return it->second;
	Graph& g = graph_for(session);
	if (!g.node("root")) {
		const Host::SessionFace face = host_.session_face(session);
		Node& r = g.upsert("root");
		r.kind = "session";
		r.teammate = face.teammate.empty() ? std::string("maestro") : face.teammate;
		r.engine = face.engine;
		r.model = face.model;
		r.title = face.title.empty() ? std::string("Session") : face.title;
		r.session = session;
		r.state = NodeState::Running;
		r.start = host_.now();
		r.rounds = 1;
	}
	return "root";
}

void Orchestrator::note_agent(const std::string& session, const AgentEvent& event) {
	const std::string gs = graph_session_of(session);
	auto node_it = session_node_.find(session);
	Graph& g = graph_for(gs);
	// a session with no graph yet gets one at its first agent (Started), not on progress of old ones
	if (g.empty() && event.kind != AgentEvent::Kind::Started) return;
	const std::string root = node_it != session_node_.end() ? node_it->second : root_of(gs);
	AgentEvent e = event;
	// ids of different sessions never clash in one graph
	if (gs != session) {
		e.id = session + ":" + e.id;
		if (!e.parent.empty()) e.parent = session + ":" + e.parent;
	}
	if (e.at == 0) e.at = host_.now();
	if (apply_event(graph_for(gs), e, root)) changed(gs);
}

bool Orchestrator::running() const {
	for (const auto& [k, g] : graphs_) {
		(void)k;
		for (const Node& n : g.nodes) {
			if (n.kind != "session" && (n.state == NodeState::Running || n.state == NodeState::Waiting)) return true;
		}
	}
	return false;
}

// ---------------------------------------------------------------------------
//  The concurrency cap
// ---------------------------------------------------------------------------

void Orchestrator::submit(LaunchRequest request, std::function<void(const std::string&)> progress, std::function<void(LaunchResult)> done) {
	queue_.push_back({ std::move(request), std::move(progress), std::move(done) });
	pump();
}

void Orchestrator::pump() {
	while (active_ < max_parallel_ && !queue_.empty()) {
		Pending p = std::move(queue_.front());
		queue_.pop_front();
		++active_;
		const std::string node_id = p.request.node_id, gs = p.request.session;
		if (Node* n = graph_for(gs).node(node_id)) {
			n->state = NodeState::Running;
			n->start = host_.now();
			changed(gs);
		}
		auto once = std::make_shared<bool>(false);
		// a host that answers inside launch(): the answer waits until the session is recorded
		auto in_launch = std::make_shared<bool>(true);
		auto early = std::make_shared<std::optional<LaunchResult>>();
		std::weak_ptr<bool> alive = alive_;
		auto finish = std::make_shared<std::function<void(LaunchResult)>>([this, alive, once, d = std::move(p.done)](LaunchResult r) {
			const auto a = alive.lock();
			if (!a || !*a || *once) return;
			*once = true;
			--active_;
			d(std::move(r));
			pump();
		});
		auto done = [in_launch, early, finish](LaunchResult r) {
			if (*in_launch) {
				if (!early->has_value()) *early = std::move(r);
				return;
			}
			(*finish)(std::move(r));
		};
		const std::string key = host_.launch(p.request, std::move(p.progress), done);
		*in_launch = false;
		if (!key.empty()) {
			session_node_[key] = node_id;
			session_graph_[key] = gs;
			node_session_[gs + "\n" + node_id] = key;
			if (Node* n = graph_for(gs).node(node_id)) {
				n->session = key;
				changed(gs);
			}
		}
		if (early->has_value()) {
			LaunchResult r = std::move(**early);
			early->reset();
			(*finish)(std::move(r));
			return; // finish pumped already
		}
	}
	// what waits for a free place
	for (const Pending& p : queue_) {
		if (Node* n = graph_for(p.request.session).node(p.request.node_id); n && n->note.empty()) {
			n->note = std::format("queued: {} bots run at most at once", max_parallel_);
			changed(p.request.session);
		}
	}
}

// ---------------------------------------------------------------------------
//  Delegations
// ---------------------------------------------------------------------------

std::string Orchestrator::delegate(DelegateArgs args, std::string& error) {
	if (args.teammate.empty()) {
		error = "delegate needs a bot";
		return {};
	}
	if (args.task.find_first_not_of(" \t\r\n") == std::string::npos) {
		error = "delegate needs a task";
		return {};
	}
	if (args.cwd.empty()) {
		error = "no working folder for the delegated session";
		return {};
	}
	// depth: a delegated session may delegate too, up to max_depth_
	int depth = 0;
	for (std::string s = args.caller; depth <= max_depth_;) {
		auto it = std::find_if(delegations_.begin(), delegations_.end(), [&](const auto& d) { return d.second.callee == s && !s.empty(); });
		if (it == delegations_.end()) break;
		++depth;
		s = it->second.caller;
	}
	if (depth >= max_depth_) {
		error = std::format("too deep: delegations nest at most {} levels", max_depth_);
		return {};
	}
	const std::string id = std::format("d{}", ++next_delegation_);
	const std::string gs = graph_session_of(args.caller);
	const std::string parent = args.caller.empty() ? std::string() : (session_node_.count(args.caller) ? session_node_[args.caller] : root_of(gs));
	if (Node* cn = graph_for(gs).node(parent); cn && cn->kind == "session" && cn->state != NodeState::Running) cn->state = NodeState::Running;
	Graph& g = graph_for(gs);
	// ids of this editor run restart at d1: a graph read from its file may have one already
	std::string node_id = "dlg-" + id;
	for (int k = 2; g.node(node_id); ++k) node_id = std::format("dlg-{}-{}", id, k);
	Node& n = g.upsert(node_id);
	n.kind = "delegation";
	n.parent = parent;
	n.teammate = args.teammate;
	n.engine = args.engine;
	n.model = args.model;
	n.task = args.task;
	n.title = one_line(args.task, 80);
	n.state = NodeState::Queued;
	n.start = host_.now();
	n.rounds = 1;
	if (!parent.empty()) g.link(parent, node_id, "spawned-by");
	Delegation d;
	d.id = id;
	d.session = gs;
	d.node_id = node_id;
	d.caller = args.caller;
	d.tool_use_id = args.tool_use_id;
	d.started = host_.now();
	d.outcome.teammate = args.teammate;
	d.outcome.engine = args.engine_name.empty() ? args.engine : args.engine_name;
	d.outcome.model = args.model;
	Handoff h;
	h.teammate_name = args.teammate_name;
	h.caller_name = args.caller_name;
	h.task = args.task;
	h.context = args.context;
	h.files = args.files;
	h.cwd = args.cwd;
	h.engine_name = args.engine_name;
	h.vocab = args.vocab;
	h.user_vocab = args.user_vocab;
	h.rules = args.rules;
	h.rules_source = args.rules_source;
	h.skills = host_.skills(args.teammate, args.engine);
	h.report = args.report;
	h.worktree = args.worktree;
	LaunchRequest req;
	req.node_id = node_id;
	req.session = gs;
	req.caller = args.caller;
	req.teammate = args.teammate;
	req.engine = args.engine;
	req.model = args.model;
	req.cwd = args.cwd;
	req.prompt = handoff_prompt(h);
	req.title = std::format("{} \xC2\xB7 {}", args.teammate_name.empty() ? args.teammate : args.teammate_name, task_title(args.task, 60));
	req.mode = args.mode;
	req.timeout_s = args.timeout_s;
	req.vocab = args.vocab;
	d.args = std::move(args);
	delegations_[id] = std::move(d);
	changed(gs);
	host_.delegation_event(id, "started", {});
	std::weak_ptr<bool> alive = alive_;
	submit(
		std::move(req),
		[this, alive, id](const std::string& step) {
			const auto a = alive.lock();
			if (!a || !*a) return;
			auto it = delegations_.find(id);
			if (it == delegations_.end() || it->second.done || it->second.step == step) return;
			it->second.step = step;
			host_.delegation_event(id, "progress", step);
		},
		[this, alive, id](LaunchResult r) {
			const auto a = alive.lock();
			if (a && *a) finish_delegation(id, r);
		});
	// the callee's key (pump ran it at once when there was room)
	if (auto it = delegations_.find(id); it != delegations_.end()) {
		if (auto s = node_session_.find(gs + "\n" + node_id); s != node_session_.end()) it->second.callee = s->second;
	}
	return id;
}

void Orchestrator::finish_delegation(const std::string& id, const LaunchResult& r) {
	auto it = delegations_.find(id);
	if (it == delegations_.end() || it->second.done) return;
	Delegation& d = it->second;
	if (d.callee.empty()) {
		if (auto s = node_session_.find(d.session + "\n" + d.node_id); s != node_session_.end()) d.callee = s->second;
	}
	d.done = true;
	Outcome& o = d.outcome;
	o.state = r.stopped ? NodeState::Stopped : r.failed ? NodeState::Failed : NodeState::Done;
	o.report = r.report;
	o.status_word = status_word(r.report);
	o.files = r.files;
	o.cost_usd = r.cost_usd;
	o.tokens = r.tokens;
	o.seconds = host_.now() - d.started;
	o.note = r.error;
	if (Node* n = graph_for(d.session).node(d.node_id)) {
		n->state = o.state;
		n->end = host_.now();
		n->report = cut(r.report, 4000);
		n->status_word = o.status_word;
		n->files = r.files;
		n->cost_usd = r.cost_usd;
		n->tokens = r.tokens;
		n->note = r.error;
	}
	changed(d.session);
	host_.delegation_event(id, "ended", r.report);
	auto ws = std::move(waiters_[id]);
	waiters_.erase(id);
	for (auto& fn : ws) {
		auto again = delegations_.find(id);
		if (again != delegations_.end()) fn(again->second);
	}
}

const Delegation* Orchestrator::delegation(const std::string& id) const {
	auto it = delegations_.find(id);
	return it == delegations_.end() ? nullptr : &it->second;
}

const Delegation* Orchestrator::delegation_of_session(const std::string& session) const {
	for (const auto& [id, d] : delegations_) {
		(void)id;
		if (!session.empty() && d.callee == session) return &d;
	}
	return nullptr;
}

void Orchestrator::when_done(const std::string& id, std::function<void(const Delegation&)> fn) {
	auto it = delegations_.find(id);
	if (it == delegations_.end()) return;
	if (it->second.done) fn(it->second);
	else waiters_[id].push_back(std::move(fn));
}

bool Orchestrator::cancel_delegation(const std::string& id) {
	auto it = delegations_.find(id);
	if (it == delegations_.end() || it->second.done) return false;
	const std::string node = it->second.node_id;
	// still queued: it never started
	for (auto q = queue_.begin(); q != queue_.end(); ++q) {
		if (q->request.node_id == node && q->request.session == it->second.session) {
			auto done = std::move(q->done);
			queue_.erase(q);
			LaunchResult r;
			r.stopped = true;
			r.error = "stopped before it started";
			done(std::move(r));
			return true;
		}
	}
	host_.cancel(node);
	return true;
}

// ---------------------------------------------------------------------------
//  Flow runs
// ---------------------------------------------------------------------------

Orchestrator::Run* Orchestrator::run(const std::string& id) {
	auto it = runs_.find(id);
	return it == runs_.end() ? nullptr : it->second.get();
}

std::string Orchestrator::run_flow(const FlowSpec& spec, const std::map<std::string, std::string>& inputs, const std::string& session,
	const std::string& cwd, const std::string& mode, std::string& error) {
	std::vector<Issue> issues;
	validate(spec, {}, issues);
	if (has_errors(issues)) {
		error = format_issues(issues, spec.file.empty() ? std::string() : spec.file.filename().string());
		return {};
	}
	for (const Input& in : spec.inputs) {
		auto it = inputs.find(in.name);
		if (in.required && in.default_value.empty() && (it == inputs.end() || it->second.empty())) {
			error = std::format("flow \"{}\" needs the input \"{}\"{}", spec.name, in.name, in.description.empty() ? "" : " (" + in.description + ")");
			return {};
		}
	}
	if (cwd.empty()) {
		error = "no working folder for the flow";
		return {};
	}
	auto r = std::make_unique<Run>();
	const std::string gs = graph_session_of(session);
	r->info.id = std::format("f{}", ++next_run_);
	Graph& g = graph_for(gs);
	while (g.node(r->info.id)) r->info.id = std::format("f{}", ++next_run_);
	r->info.session = gs;
	r->info.name = spec.name;
	r->info.state = NodeState::Running;
	r->spec = spec;
	r->inputs = inputs;
	for (const Input& in : spec.inputs) {
		if (r->inputs[in.name].empty()) r->inputs[in.name] = in.default_value;
	}
	r->cwd = cwd;
	r->mode = mode;
	const std::string parent = session_node_.count(session) ? session_node_[session] : root_of(gs);
	Node& n = g.upsert(r->info.id);
	n.kind = "flow";
	n.parent = parent;
	n.teammate = "maestro";
	n.title = "flow: " + spec.name;
	n.task = r->inputs.count("input") ? r->inputs["input"] : std::string();
	n.state = NodeState::Running;
	n.start = host_.now();
	n.rounds = 1;
	n.flow_run = r->info.id;
	if (!parent.empty()) g.link(parent, r->info.id, "spawned-by");
	r->root = r->info.id;
	for (const Step& s : spec.steps) {
		StepState st;
		st.gate_open = !s.approve;
		r->steps[s.id] = std::move(st);
		// every step is on the graph from the start (queued), so the user sees the plan
		Node& sn = g.upsert(node_of(*r, s.id));
		sn.kind = s.parallel.empty() ? "step" : "fanout";
		sn.teammate = s.parallel.empty() ? s.run.teammate : (s.judge.teammate.empty() ? std::string("maestro") : s.judge.teammate);
		sn.engine = s.parallel.empty() ? s.run.engine : s.judge.engine;
		sn.model = s.parallel.empty() ? s.run.model : s.judge.model;
		sn.title = s.title.empty() ? s.id : s.title;
		sn.flow_run = r->info.id;
		sn.step = s.id;
		sn.parent = r->info.id;
		if (!s.parallel.empty()) {
			sn.title = (s.title.empty() ? s.id : s.title) + " \xC2\xB7 merge: " + (s.merge.empty() ? std::string("all") : s.merge);
			for (const Runner& b : s.parallel) {
				Node& bn = g.upsert(node_of(*r, s.id) + ":" + b.label);
				bn.kind = "branch";
				bn.teammate = b.teammate;
				bn.engine = b.engine;
				bn.model = b.model;
				bn.title = (s.title.empty() ? s.id : s.title) + " \xC2\xB7 " + b.label;
				bn.flow_run = r->info.id;
				bn.step = s.id;
				bn.parent = node_of(*r, s.id);
			}
		}
	}
	// edges: the run -> its first steps, deps -> steps (a fan-out: through its branches)
	for (const Step& s : spec.steps) {
		std::vector<std::string> froms;
		if (s.after.empty()) froms.push_back(r->info.id);
		for (const auto& a : s.after) froms.push_back(node_of(*r, a));
		const std::string kind = s.after.empty() ? "spawned-by" : "handoff-after";
		if (s.parallel.empty()) {
			for (const auto& f : froms) g.link(f, node_of(*r, s.id), kind);
		} else {
			for (const Runner& b : s.parallel) {
				for (const auto& f : froms) g.link(f, node_of(*r, s.id) + ":" + b.label, kind);
				g.link(node_of(*r, s.id) + ":" + b.label, node_of(*r, s.id), "handoff-after");
			}
		}
	}
	const std::string id = r->info.id;
	r->goal = r->inputs.count("input") ? r->inputs["input"] : std::string();
	for (const auto& [k, v] : r->inputs) {
		if (k != "input" && !v.empty()) r->goal += (r->goal.empty() ? "" : "\n") + k + ": " + v;
	}
	// the flow notebook: .odin/runs/<when>-<id>/notebook.md at the top of the repository (ignored by git)
	{
		fs::path top = fs::path(cwd);
		std::error_code ec;
		for (fs::path d = top; !d.empty(); d = d.parent_path()) {
			if (fs::exists(d / ".git", ec)) {
				top = d;
				break;
			}
			if (d == d.parent_path()) break;
		}
		const fs::path runs_dir = top / ".odin" / "runs";
		const fs::path dir = runs_dir / std::format("{}-{}", host_.now(), id);
		fs::create_directories(dir, ec);
		if (!ec) {
			if (!fs::exists(runs_dir / ".gitignore", ec)) files::write(runs_dir / ".gitignore", "# the editor's flow notebooks: not part of the project\n*\n");
			r->notebook = files::generic(dir / "notebook.md");
			files::write(r->notebook, std::format("# Flow {}\n\nGoal: {}\nStarted: {}\nSteps: {}\n", spec.name, r->goal.empty() ? std::string("(none)") : r->goal,
				host_.now(), [&] {
					std::string list;
					for (const Step& st : spec.steps) list += (list.empty() ? "" : " \xE2\x86\x92 ") + st.id;
					return list;
				}()));
		}
	}
	runs_[id] = std::move(r);
	changed(gs);
	host_.run_event(id, "started", spec.name);
	// the checkout now: what "changed since the flow started" is measured against
	std::weak_ptr<bool> alive = alive_;
	host_.snapshot(cwd, [this, alive, id](std::string base) {
		const auto a = alive.lock();
		if (!a || !*a) return;
		if (Run* run_ptr = run(id)) {
			run_ptr->base = base;
			schedule(*run_ptr);
		}
	});
	return id;
}

std::vector<Orchestrator::RunInfo> Orchestrator::runs() const {
	std::vector<RunInfo> out;
	for (const auto& [id, r] : runs_) {
		(void)id;
		out.push_back(r->info);
	}
	return out;
}

const Orchestrator::RunInfo* Orchestrator::run_info(const std::string& id) const {
	auto it = runs_.find(id);
	return it == runs_.end() ? nullptr : &it->second->info;
}

void Orchestrator::when_run_done(const std::string& id, std::function<void(const RunInfo&)> fn) {
	Run* r = run(id);
	if (!r) return;
	if (finished(r->info.state)) fn(r->info);
	else r->waiters.push_back(std::move(fn));
}

std::map<std::string, std::string> Orchestrator::vars(const Run& r, const Step& step) const {
	std::map<std::string, std::string> v;
	for (const auto& [k, val] : r.inputs) {
		v["input." + k] = val;
		if (k == "input") v["input"] = val;
	}
	if (!v.count("input") && !r.inputs.empty()) v["input"] = r.inputs.begin()->second;
	for (const auto& [id, st] : r.steps) {
		v["steps." + id + ".report"] = st.report;
		v["steps." + id + ".status"] = st.word;
		std::string files;
		for (const auto& f : st.files) files += (files.empty() ? "" : ", ") + f;
		v["steps." + id + ".files"] = files.empty() ? std::string("(none)") : files;
	}
	if (auto it = r.steps.find(step.id); it != r.steps.end() && !it->second.feedback.empty()) {
		v["previous.report"] = it->second.feedback;
		v["feedback"] = "Feedback from the last round, address it:\n" + it->second.feedback;
	}
	return v;
}

void Orchestrator::schedule(Run& r) {
	if (finished(r.info.state)) return;
	const std::string run_id = r.info.id;
	bool any_open = false;
	for (const Step& s : r.spec.steps) {
		Run* again = run(run_id);
		if (!again || finished(again->info.state)) return;
		StepState& st = again->steps[s.id];
		if (st.state != NodeState::Queued) {
			if (!finished(st.state) || !st.gate_open) any_open = true;
			continue;
		}
		bool ready = true;
		for (const auto& a : s.after) {
			const StepState& dep = again->steps[a];
			if (dep.state != NodeState::Done || !dep.gate_open) ready = false;
		}
		if (!ready) {
			any_open = true;
			continue;
		}
		any_open = true;
		start_step(*again, s);
	}
	Run* again = run(run_id);
	if (!again || finished(again->info.state)) return;
	// nothing runs, waits or can start: the run is over
	bool active = false, failed = false;
	for (const Step& s : again->spec.steps) {
		const StepState& st = again->steps[s.id];
		if (st.state == NodeState::Running || st.state == NodeState::Waiting || (st.state == NodeState::Done && !st.gate_open)) active = true;
		if (st.state == NodeState::Failed || st.state == NodeState::Stopped) failed = true;
		if (st.state == NodeState::Queued) {
			bool blocked = false;
			for (const auto& a : s.after) {
				const NodeState ds = again->steps[a].state;
				if (ds == NodeState::Failed || ds == NodeState::Stopped || ds == NodeState::Skipped) blocked = true;
			}
			if (!blocked) active = true;
		}
	}
	(void)any_open;
	if (!active) {
		// steps that never ran (after a failed one): skipped
		Graph& g = graph_for(again->info.session);
		for (const Step& s : again->spec.steps) {
			if (again->steps[s.id].state == NodeState::Queued) {
				again->steps[s.id].state = NodeState::Skipped;
				if (Node* n = g.node(node_of(*again, s.id))) n->state = NodeState::Skipped;
			}
		}
		end_run(*again, failed ? NodeState::Failed : NodeState::Done, failed ? "a step failed" : "");
	}
}

void Orchestrator::start_step(Run& r, const Step& s) {
	StepState& st = r.steps[s.id];
	const int max_rounds = s.max_rounds > 0 ? s.max_rounds : (!s.loop_until.empty() || !s.on.empty() ? 3 : 1000);
	if (st.rounds >= max_rounds) {
		step_done(r, s, st.report, st.word, st.files, true,
			std::format("{} ran {} times (max_rounds) without {}", s.id, st.rounds, s.loop_until.empty() ? std::string("going on") : s.loop_until));
		return;
	}
	const std::string budget = over_budget(r.spec.budget, r.info.cost_usd, r.info.tokens, r.started + 1);
	if (!budget.empty()) {
		end_run(r, NodeState::Stopped, budget);
		return;
	}
	++st.rounds;
	st.state = NodeState::Running;
	st.branches.clear();
	Graph& g = graph_for(r.info.session);
	if (Node* n = g.node(node_of(r, s.id))) {
		n->state = s.parallel.empty() ? NodeState::Queued : NodeState::Running;
		n->rounds = st.rounds;
		n->start = n->start ? n->start : host_.now();
		n->end = 0;
		n->note.clear();
		n->task = render(s.prompt, vars(r, s));
	}
	changed(r.info.session);
	const std::string run_id = r.info.id, step_id = s.id;
	if (!s.parallel.empty()) {
		st.pending = s.parallel.size();
		st.branches.resize(s.parallel.size());
		for (size_t i = 0; i < s.parallel.size(); ++i) {
			Branch& b = st.branches[i];
			b.label = s.parallel[i].label;
			b.teammate = s.parallel[i].teammate;
			b.engine = s.parallel[i].engine;
			b.model = s.parallel[i].model;
			b.node_id = node_of(r, s.id) + ":" + b.label;
		}
		for (size_t i = 0; i < s.parallel.size(); ++i) {
			Run* again = run(run_id);
			if (!again || finished(again->info.state)) return;
			start_branch(*again, s, i);
		}
		return;
	}
	++r.started;
	LaunchRequest req;
	req.node_id = node_of(r, s.id);
	req.session = r.info.session;
	req.caller = r.info.session;
	req.teammate = s.run.teammate;
	req.engine = s.run.engine;
	req.model = s.run.model;
	req.cwd = s.cwd.empty() ? r.cwd : files::generic(fs::path(r.cwd) / s.cwd);
	req.prompt = render(s.prompt, vars(r, s));
	req.title = std::format("{} \xC2\xB7 {}", r.spec.name, s.title.empty() ? s.id : s.title);
	req.mode = r.mode;
	req.timeout_s = s.timeout_s;
	req.vocab = vocab_;
	std::weak_ptr<bool> alive = alive_;
	prepare(run_id, step_id, std::move(req),
		[this, alive, run_id, step_id](LaunchResult res) {
			const auto a = alive.lock();
			if (!a || !*a) return;
			Run* again = run(run_id);
			if (!again) return;
			const Step* sp = again->spec.step(step_id);
			if (!sp) return;
			spend(*again, res.cost_usd, res.tokens);
			again = run(run_id);
			if (!again || finished(again->info.state)) return;
			if (Node* n = graph_for(again->info.session).node(node_of(*again, step_id))) {
				n->cost_usd += res.cost_usd;
				n->tokens += res.tokens;
			}
			step_done(*again, *sp, res.report, status_word(res.report), res.files, res.failed || res.stopped,
				res.stopped ? (res.error.empty() ? std::string("stopped") : res.error) : res.error);
		});
}

void Orchestrator::start_branch(Run& r, const Step& s, size_t index) {
	const std::string run_id = r.info.id, step_id = s.id;
	std::weak_ptr<bool> alive = alive_;
	auto launch = [this, alive, run_id, step_id, index](std::string cwd) {
		const auto a = alive.lock();
		if (!a || !*a) return;
		Run* again = run(run_id);
		if (!again || finished(again->info.state)) return;
		const Step* sp = again->spec.step(step_id);
		if (!sp || index >= sp->parallel.size()) return;
		const std::string budget = over_budget(again->spec.budget, again->info.cost_usd, again->info.tokens, again->started + 1);
		if (!budget.empty()) {
			end_run(*again, NodeState::Stopped, budget);
			return;
		}
		++again->started;
		const Runner& b = sp->parallel[index];
		LaunchRequest req;
		req.node_id = node_of(*again, step_id) + ":" + b.label;
		req.session = again->info.session;
		req.caller = again->info.session;
		req.teammate = b.teammate;
		req.engine = b.engine;
		req.model = b.model;
		req.cwd = cwd;
		req.prompt = render(sp->prompt, vars(*again, *sp));
		req.title = std::format("{} \xC2\xB7 {} \xC2\xB7 {}", again->spec.name, sp->title.empty() ? sp->id : sp->title, b.label);
		req.mode = again->mode;
		req.timeout_s = sp->timeout_s;
		req.vocab = vocab_;
		if (Node* n = graph_for(again->info.session).node(req.node_id)) {
			n->rounds = again->steps[step_id].rounds;
			n->end = 0;
			n->task = req.prompt;
		}
		prepare(run_id, step_id, std::move(req), [this, alive, run_id, step_id, index](LaunchResult res) {
			const auto a2 = alive.lock();
			if (a2 && *a2) branch_done(run_id, step_id, index, std::move(res));
		});
	};
	const std::string base_cwd = s.cwd.empty() ? r.cwd : files::generic(fs::path(r.cwd) / s.cwd);
	if (!s.worktrees) {
		launch(base_cwd);
		return;
	}
	const std::string name = std::format("{}-{}-{}", r.info.id, s.id, s.parallel[index].label);
	host_.make_worktree(base_cwd, name, [this, alive, run_id, step_id, index, launch](std::string path, std::string base, std::string error) {
		const auto a = alive.lock();
		if (!a || !*a) return;
		Run* again = run(run_id);
		if (!again || finished(again->info.state)) {
			if (!path.empty() && again) host_.remove_worktree(again->cwd, path);
			return;
		}
		StepState& st = again->steps[step_id];
		if (index >= st.branches.size()) return;
		if (!error.empty() || path.empty()) {
			LaunchResult res;
			res.failed = true;
			res.error = "no worktree: " + error;
			branch_done(run_id, step_id, index, std::move(res));
			return;
		}
		st.branches[index].worktree = path;
		st.branches[index].base = base;
		if (Node* n = graph_for(again->info.session).node(st.branches[index].node_id)) n->worktree = path;
		launch(path);
	});
}

void Orchestrator::branch_done(const std::string& run_id, const std::string& step_id, size_t index, LaunchResult res) {
	Run* r = run(run_id);
	if (!r) return;
	spend(*r, res.cost_usd, res.tokens);
	r = run(run_id);
	if (!r) return;
	StepState& st = r->steps[step_id];
	if (index >= st.branches.size()) return;
	Branch& b = st.branches[index];
	b.report = res.report;
	b.status_word = status_word(res.report);
	b.failed = res.failed || res.stopped;
	b.note = res.error;
	b.files = res.files;
	b.cost_usd = res.cost_usd;
	b.tokens = res.tokens;
	Graph& g = graph_for(r->info.session);
	if (Node* n = g.node(b.node_id)) {
		n->state = res.stopped ? NodeState::Stopped : b.failed ? NodeState::Failed : NodeState::Done;
		n->end = host_.now();
		if (n->start == 0) n->start = n->end;
		n->report = cut(res.report, 4000);
		n->status_word = b.status_word;
		n->files = res.files;
		n->cost_usd += res.cost_usd;
		n->tokens += res.tokens;
		n->note = res.error;
	}
	changed(r->info.session);
	note(*r, notebook_entry(step_id + " \xC2\xB7 " + b.label, b.teammate + (b.engine.empty() ? "" : " on " + b.engine) + (b.model.empty() ? "" : " (" + b.model + ")"),
				 r->steps[step_id].rounds, b.failed ? "failed: " + b.note : b.report));
	auto finish_one = [this, run_id, step_id] {
		Run* again = run(run_id);
		if (!again) return;
		StepState& s2 = again->steps[step_id];
		if (s2.pending > 0) --s2.pending;
		if (s2.pending == 0 && !finished(again->info.state)) {
			if (const Step* sp = again->spec.step(step_id)) merge(*again, *sp);
		}
	};
	if (!b.worktree.empty() && !b.failed) {
		const std::string path = b.worktree, base = b.base;
		std::weak_ptr<bool> alive = alive_;
		host_.diff_worktree(path, base, [this, alive, run_id, step_id, index, finish_one](std::string patch, std::vector<std::string> files, std::string error) {
			const auto a = alive.lock();
			if (!a || !*a) return;
			Run* again = run(run_id);
			if (!again) return;
			StepState& s2 = again->steps[step_id];
			if (index < s2.branches.size()) {
				s2.branches[index].patch = patch;
				if (!files.empty()) s2.branches[index].files = files;
				if (!error.empty()) s2.branches[index].note = "diff: " + error;
				if (Node* n = graph_for(again->info.session).node(s2.branches[index].node_id); n && !files.empty()) n->files = files;
			}
			finish_one();
		});
		return;
	}
	finish_one();
}

void Orchestrator::merge(Run& r, const Step& s) {
	StepState& st = r.steps[s.id];
	size_t ok = 0;
	for (const Branch& b : st.branches) ok += b.failed ? 0 : 1;
	Graph& g = graph_for(r.info.session);
	if (ok == 0) {
		std::string notes;
		for (const Branch& b : st.branches) notes += (notes.empty() ? "" : "; ") + b.label + ": " + (b.note.empty() ? std::string("failed") : b.note);
		for (const Branch& b : st.branches) {
			if (!b.worktree.empty()) r.kept_worktrees.push_back(b.worktree);
		}
		step_done(r, s, {}, {}, {}, true, "every branch failed (" + notes + ")");
		return;
	}
	const std::string mode = s.merge.empty() ? "all" : s.merge;
	if (mode == "all") {
		// the reports together; the status: the same word everywhere, else the worst one
		std::string report, word;
		std::vector<std::string> files;
		int worst = -1;
		bool same = true;
		std::string first;
		for (const Branch& b : st.branches) {
			report += std::format("### {} ({}{}{})\n{}\n\n", b.label, b.teammate, b.engine.empty() ? "" : " on " + b.engine, b.model.empty() ? "" : " \xC2\xB7 " + b.model,
				b.failed ? "(failed: " + b.note + ")" : b.report);
			const std::string w = b.failed ? std::string("ERROR") : b.status_word;
			if (first.empty()) first = w;
			else if (w != first) same = false;
			const int rank = kind_rank(status_kind(w, {}));
			if (rank > worst || (rank == worst && w != s.loop_until && word == s.loop_until)) {
				worst = rank;
				word = w;
			}
			add_files(files, b.files);
		}
		if (same) word = first;
		// a word every branch did not agree on is not the loop's goal
		if (!same && word == s.loop_until) {
			for (const Branch& b : st.branches) {
				if (b.status_word != s.loop_until) word = b.failed ? "ERROR" : b.status_word;
			}
		}
		// code changes in worktrees are not merged in "all": kept, with their patches
		bool patches = false;
		for (const Branch& b : st.branches) patches = patches || !b.patch.empty();
		if (patches) {
			for (const Branch& b : st.branches) {
				if (!b.worktree.empty()) r.kept_worktrees.push_back(b.worktree);
			}
		} else {
			for (const Branch& b : st.branches) {
				if (!b.worktree.empty()) host_.remove_worktree(r.cwd, b.worktree);
			}
		}
		step_done(r, s, report, word, files, false, patches ? "merge: all keeps every branch's worktree (choose with merge: user or judge to apply one)" : "");
		return;
	}
	if (mode == "judge") {
		judge(r, s);
		return;
	}
	// user: side by side
	st.state = NodeState::Waiting;
	if (Node* n = g.node(node_of(r, s.id))) {
		n->state = NodeState::Waiting;
		n->note = "waiting for your choice";
	}
	changed(r.info.session);
	Choice c;
	c.run = r.info.id;
	c.session = r.info.session;
	c.step = s.id;
	c.title = std::format("{} \xC2\xB7 {}: pick a result", r.spec.name, s.title.empty() ? s.id : s.title);
	c.branches = st.branches;
	c.judge = !s.judge.teammate.empty();
	const std::string run_id = r.info.id, step_id = s.id;
	std::weak_ptr<bool> alive = alive_;
	host_.choose(c, [this, alive, run_id, step_id](int pick) {
		const auto a = alive.lock();
		if (!a || !*a) return;
		Run* again = run(run_id);
		if (!again || finished(again->info.state)) return;
		const Step* sp = again->spec.step(step_id);
		if (!sp || again->steps[step_id].state != NodeState::Waiting) return;
		if (pick == -1) judge(*again, *sp);
		else if (pick < 0 || static_cast<size_t>(pick) >= again->steps[step_id].branches.size()) {
			for (const Branch& b : again->steps[step_id].branches) {
				if (!b.worktree.empty()) again->kept_worktrees.push_back(b.worktree);
			}
			step_done(*again, *sp, {}, {}, {}, true, "stopped: no result was chosen");
		} else use_branch(*again, *sp, pick, {}, {});
	});
}

void Orchestrator::judge(Run& r, const Step& s) {
	StepState& st = r.steps[s.id];
	st.state = NodeState::Running;
	bool code = false;
	for (const Branch& b : st.branches) code = code || !b.patch.empty();
	Runner j = s.judge.teammate.empty() ? Runner{ "maestro", {}, {}, {} } : s.judge;
	Graph& g = graph_for(r.info.session);
	if (Node* n = g.node(node_of(r, s.id))) {
		n->state = NodeState::Queued;
		n->teammate = j.teammate;
		n->engine = j.engine;
		n->model = j.model;
		n->note = "the judge compares the results";
		n->kind = "judge";
	}
	changed(r.info.session);
	++r.started;
	LaunchRequest req;
	req.node_id = node_of(r, s.id);
	req.session = r.info.session;
	req.caller = r.info.session;
	req.teammate = j.teammate;
	req.engine = j.engine;
	req.model = j.model;
	req.cwd = r.cwd;
	req.prompt = judge_prompt(render(s.prompt, vars(r, s)), st.branches, code);
	req.title = std::format("{} \xC2\xB7 judge", r.spec.name);
	req.mode = "plan"; // the judge reads, it does not edit
	req.vocab = vocab_;
	const std::string run_id = r.info.id, step_id = s.id;
	std::weak_ptr<bool> alive = alive_;
	submit(std::move(req), [](const std::string&) {}, [this, alive, run_id, step_id, code](LaunchResult res) {
		const auto a = alive.lock();
		if (!a || !*a) return;
		Run* again = run(run_id);
		if (!again) return;
		spend(*again, res.cost_usd, res.tokens);
		again = run(run_id);
		if (!again || finished(again->info.state)) return;
		const Step* sp = again->spec.step(step_id);
		if (!sp) return;
		if (Node* n = graph_for(again->info.session).node(node_of(*again, step_id))) {
			n->cost_usd += res.cost_usd;
			n->tokens += res.tokens;
		}
		StepState& st2 = again->steps[step_id];
		if (res.failed || res.stopped) {
			for (const Branch& b : st2.branches) {
				if (!b.worktree.empty()) again->kept_worktrees.push_back(b.worktree);
			}
			step_done(*again, *sp, res.report, {}, {}, true, "the judge failed: " + (res.error.empty() ? std::string("no report") : res.error));
			return;
		}
		const int pick = judge_choice(res.report, st2.branches);
		if (code) {
			if (pick < 0) {
				for (const Branch& b : st2.branches) {
					if (!b.worktree.empty()) again->kept_worktrees.push_back(b.worktree);
				}
				step_done(*again, *sp, res.report, {}, {}, true, "the judge named no branch (CHOICE: <label>)");
				return;
			}
			use_branch(*again, *sp, pick, res.report, {});
			return;
		}
		// plans: the judge's synthesis is the result
		const std::string word = status_word(res.report);
		use_branch(*again, *sp, pick, res.report, word.empty() ? std::string("READY") : word);
	});
}

void Orchestrator::use_branch(Run& r, const Step& s, int index, const std::string& report_override, const std::string& word_override) {
	StepState& st = r.steps[s.id];
	const Branch chosen = index >= 0 && static_cast<size_t>(index) < st.branches.size() ? st.branches[static_cast<size_t>(index)] : Branch{};
	const std::string report = report_override.empty() ? chosen.report : report_override;
	const std::string word = !word_override.empty() ? word_override : chosen.status_word;
	if (Node* n = graph_for(r.info.session).node(node_of(r, s.id))) {
		n->note = chosen.label.empty() ? std::string("merged by the judge") : "chose " + chosen.label;
	}
	const std::string run_id = r.info.id, step_id = s.id;
	auto cleanup = [this, run_id, step_id](bool keep_all) {
		Run* again = run(run_id);
		if (!again) return;
		for (const Branch& b : again->steps[step_id].branches) {
			if (b.worktree.empty()) continue;
			if (keep_all) again->kept_worktrees.push_back(b.worktree);
			else host_.remove_worktree(again->cwd, b.worktree);
		}
	};
	if (chosen.patch.empty()) {
		cleanup(false);
		step_done(r, s, report, word, chosen.files, false, {});
		return;
	}
	// the chosen code goes into the flow's folder (git apply: all or nothing, never over the user's changes)
	std::weak_ptr<bool> alive = alive_;
	host_.apply_patch(r.cwd, chosen.patch, [this, alive, run_id, step_id, report, word, chosen, cleanup](std::string error) {
		const auto a = alive.lock();
		if (!a || !*a) return;
		Run* again = run(run_id);
		if (!again || finished(again->info.state)) return;
		const Step* sp = again->spec.step(step_id);
		if (!sp) return;
		if (!error.empty()) {
			cleanup(true);
			step_done(*again, *sp, report, word, chosen.files, true,
				std::format("could not apply {}'s changes ({}); its worktree is kept: {}", chosen.label, error, chosen.worktree));
			return;
		}
		cleanup(false);
		step_done(*again, *sp, report, word, chosen.files, false, "applied " + chosen.label + "'s changes");
	});
}

void Orchestrator::step_done(Run& r, const Step& s, const std::string& report, const std::string& word, std::vector<std::string> files, bool failed,
	const std::string& note) {
	StepState& st = r.steps[s.id];
	st.report = report;
	st.word = word;
	add_files(st.files, files);
	Graph& g = graph_for(r.info.session);
	Node* n = g.node(node_of(r, s.id));
	if (n) {
		n->end = host_.now();
		n->report = cut(report, 4000);
		n->status_word = word;
		n->files = st.files;
		if (!note.empty()) n->note = note;
	}
	const std::string kind = status_kind(word, vocab_);
	{
		std::string who = s.parallel.empty() ? s.run.teammate : (n && !n->note.empty() ? n->note : std::string("merge"));
		if (s.parallel.empty() && !s.run.engine.empty()) who += " on " + s.run.engine + (s.run.model.empty() ? "" : " (" + s.run.model + ")");
		this->note(r, notebook_entry(s.id, who, st.rounds, failed ? "failed: " + note + (report.empty() ? "" : "\n" + report) : report));
	}
	if (failed) {
		st.state = NodeState::Failed;
		if (n) n->state = NodeState::Failed;
		changed(r.info.session);
		host_.run_event(r.info.id, "step", std::format("{} failed{}", s.id, note.empty() ? "" : ": " + note));
		end_run(r, NodeState::Failed, std::format("step {} failed{}", s.id, note.empty() ? "" : ": " + note));
		return;
	}
	// where its STATUS sends the flow
	std::string target;
	if (!s.loop_until.empty() || !s.on.empty()) {
		if (auto it = s.on.find(word); it != s.on.end()) target = it->second;
		else if (!s.loop_until.empty() && word != s.loop_until) target = s.after.empty() ? std::string() : s.after.front();
		else if (s.loop_until.empty() && kind == "error") target = "stop";
	}
	if (target.empty() && s.loop_until.empty() && s.on.empty() && kind == "error") target = "stop";
	if (target == "stop") {
		st.state = NodeState::Done;
		if (n) n->state = NodeState::Done;
		changed(r.info.session);
		end_run(r, kind == "error" ? NodeState::Failed : NodeState::Stopped, std::format("{} ended with STATUS: {}", s.id, word.empty() ? "(none)" : word));
		return;
	}
	if (!target.empty() && target != "continue" && r.spec.step(target)) {
		// a loop: back to `target` (and what follows it), with this report as its feedback
		const int max_rounds = s.max_rounds > 0 ? s.max_rounds : 3;
		if (st.rounds >= max_rounds) {
			st.state = NodeState::Failed;
			if (n) {
				n->state = NodeState::Failed;
				n->note = std::format("{} rounds without {}", st.rounds, s.loop_until.empty() ? std::string("going on") : s.loop_until);
			}
			changed(r.info.session);
			end_run(r, NodeState::Failed, std::format("{}: max_rounds ({}) reached, last STATUS: {}", s.id, max_rounds, word.empty() ? "(none)" : word));
			return;
		}
		// the steps to run again: the target and every step after it (transitively), this one included
		std::set<std::string> again = { target };
		for (bool grew = true; grew;) {
			grew = false;
			for (const Step& x : r.spec.steps) {
				if (again.count(x.id)) continue;
				for (const auto& a : x.after) {
					if (again.count(a)) {
						again.insert(x.id);
						grew = true;
						break;
					}
				}
			}
		}
		for (const auto& id : again) {
			StepState& x = r.steps[id];
			x.state = NodeState::Queued;
			if (const Step* xs = r.spec.step(id)) x.gate_open = !xs->approve;
			if (Node* xn = g.node(node_of(r, id))) {
				xn->state = NodeState::Queued;
				xn->note.clear();
			}
		}
		r.steps[target].feedback = report;
		const std::string from = node_of(r, s.id), to = node_of(r, target);
		g.link(from, to, "review-of", word);
		for (Edge& e : g.edges) {
			if (e.from == from && e.to == to && e.kind == "review-of") e.label = std::format("{} \xC3\x97{}", s.id, e.count + 1);
		}
		if (n) n->note = std::format("STATUS: {} \xE2\x86\x92 back to {}", word.empty() ? "(none)" : word, target);
		changed(r.info.session);
		host_.run_event(r.info.id, "loop", std::format("{}: {} \xE2\x86\x92 {}", s.id, word, target));
		schedule(r);
		return;
	}
	st.state = NodeState::Done;
	if (n) n->state = NodeState::Done;
	changed(r.info.session);
	host_.run_event(r.info.id, "step", s.id + " done");
	if (s.approve && !st.gate_open) {
		if (n) {
			n->state = NodeState::Waiting;
			n->note = "waiting for your approval (inbox)";
		}
		changed(r.info.session);
		const std::string run_id = r.info.id, step_id = s.id;
		std::weak_ptr<bool> alive = alive_;
		host_.approve(r.info.session, std::format("Flow {}: approve \"{}\" to go on", r.spec.name, s.title.empty() ? s.id : s.title), cut(report, 20000),
			{ "Continue" }, [this, alive, run_id, step_id](std::string choice) {
				const auto a = alive.lock();
				if (!a || !*a) return;
				Run* again = run(run_id);
				if (!again || finished(again->info.state)) return;
				const Step* sp = again->spec.step(step_id);
				if (!sp) return;
				if (choice.empty()) {
					if (Node* nn = graph_for(again->info.session).node(node_of(*again, step_id))) {
						nn->state = NodeState::Stopped;
						nn->note = "declined in the inbox";
					}
					end_run(*again, NodeState::Stopped, std::format("{} was not approved", step_id));
					return;
				}
				after_gate(*again, *sp);
			});
		return;
	}
	st.gate_open = true;
	schedule(r);
}

void Orchestrator::after_gate(Run& r, const Step& s) {
	r.steps[s.id].gate_open = true;
	if (Node* n = graph_for(r.info.session).node(node_of(r, s.id))) {
		n->state = NodeState::Done;
		n->note = "approved";
	}
	changed(r.info.session);
	schedule(r);
}

void Orchestrator::spend(Run& r, double cost, int64_t tokens) {
	r.info.cost_usd += cost;
	r.info.tokens += tokens;
	if (Node* n = graph_for(r.info.session).node(r.info.id)) {
		n->cost_usd = r.info.cost_usd;
		n->tokens = r.info.tokens;
	}
	const std::string budget = over_budget(r.spec.budget, r.info.cost_usd, r.info.tokens, 0);
	if (!budget.empty() && !finished(r.info.state)) end_run(r, NodeState::Stopped, budget);
}

void Orchestrator::stop_run(const std::string& id, const std::string& why) {
	if (Run* r = run(id); r && !finished(r->info.state)) end_run(*r, NodeState::Stopped, why);
}

void Orchestrator::end_run(Run& r, NodeState state, const std::string& note) {
	if (finished(r.info.state)) return;
	r.info.state = state;
	r.info.note = note;
	Graph& g = graph_for(r.info.session);
	// what still runs is stopped; what never started is skipped
	std::vector<std::string> to_cancel;
	for (const Step& s : r.spec.steps) {
		StepState& st = r.steps[s.id];
		if (!r.steps[s.id].report.empty()) r.info.report = st.report;
		auto stop_node = [&](const std::string& node_id) {
			Node* n = g.node(node_id);
			if (!n) return;
			if (n->state == NodeState::Running || n->state == NodeState::Waiting) {
				n->state = NodeState::Stopped;
				n->end = host_.now();
				if (n->note.empty() || n->note.starts_with("waiting")) n->note = note;
				to_cancel.push_back(node_id);
			} else if (n->state == NodeState::Queued) n->state = NodeState::Skipped;
		};
		if (st.state == NodeState::Running || st.state == NodeState::Waiting) st.state = NodeState::Stopped;
		else if (st.state == NodeState::Queued) st.state = NodeState::Skipped;
		stop_node(node_of(r, s.id));
		for (const Runner& b : s.parallel) stop_node(node_of(r, s.id) + ":" + b.label);
		for (const Branch& b : st.branches) {
			if (!b.worktree.empty() && state != NodeState::Done && std::find(r.kept_worktrees.begin(), r.kept_worktrees.end(), b.worktree) == r.kept_worktrees.end())
				r.kept_worktrees.push_back(b.worktree);
		}
	}
	// queued launches of this run never start
	for (auto q = queue_.begin(); q != queue_.end();) {
		if (q->request.session == r.info.session && q->request.node_id.starts_with(r.info.id + ":")) q = queue_.erase(q);
		else ++q;
	}
	if (Node* n = g.node(r.info.id)) {
		n->state = state;
		n->end = host_.now();
		n->note = note;
		if (!r.kept_worktrees.empty()) {
			std::string list;
			for (const auto& w : r.kept_worktrees) list += (list.empty() ? "" : ", ") + w;
			n->note += (n->note.empty() ? "" : "; ") + std::string("worktrees kept: ") + list;
			r.info.note = n->note;
		}
	}
	changed(r.info.session);
	for (const auto& node_id : to_cancel) host_.cancel(node_id);
	host_.run_event(r.info.id, state == NodeState::Done ? "done" : state == NodeState::Failed ? "failed" : "stopped", r.info.note);
	auto ws = std::move(r.waiters);
	r.waiters.clear();
	const RunInfo info = r.info;
	for (auto& fn : ws) fn(info);
}

// ---------------------------------------------------------------------------
//  The judge
// ---------------------------------------------------------------------------

int judge_choice(std::string_view report, const std::vector<Branch>& branches) {
	std::string up(report);
	for (char& c : up) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
	int pick = -1;
	for (size_t at = up.find("CHOICE:"); at != std::string::npos; at = up.find("CHOICE:", at + 1)) {
		size_t i = at + 7;
		while (i < up.size() && (up[i] == ' ' || up[i] == '*' || up[i] == '`')) ++i;
		std::string w;
		while (i < up.size() && (std::isalnum(static_cast<unsigned char>(up[i])) || up[i] == '_' || up[i] == '-')) w += up[i++];
		if (w.empty()) continue;
		for (size_t k = 0; k < branches.size(); ++k) {
			std::string label = branches[k].label;
			for (char& c : label) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
			const std::string letter(1, static_cast<char>('A' + k));
			if (w == label || w == letter || w == std::to_string(k + 1)) pick = static_cast<int>(k);
		}
	}
	return pick;
}

std::string judge_prompt(const std::string& task, const std::vector<Branch>& branches, bool code) {
	std::string out = "You are the judge of a fan-out: the same task was given to several bots (on different engines). Compare their "
					  "results and decide.\n\n## The task\n" +
		task + "\n";
	for (size_t k = 0; k < branches.size(); ++k) {
		const Branch& b = branches[k];
		out += std::format("\n## {} \xE2\x80\x94 {} ({}{}{})\n", static_cast<char>('A' + k), b.label, b.teammate, b.engine.empty() ? "" : " on " + b.engine,
			b.model.empty() ? "" : ", " + b.model);
		if (b.failed) {
			out += "(failed: " + b.note + ")\n";
			continue;
		}
		out += cut(b.report, 12000) + "\n";
		if (!b.patch.empty()) out += "\n```diff\n" + cut(b.patch, 16000) + "\n```\n";
	}
	if (code)
		out += "\n## What to return\nThe changes cannot be mixed: choose the best one. Explain in a few lines why (correctness, tests, "
			   "simplicity), then end with a line `CHOICE: <letter>` (e.g. CHOICE: A) and `STATUS: READY`.\n";
	else
		out += "\n## What to return\nMerge the best of these into one result (keep what is right in each, drop the rest, say what you "
			   "took from which). If one is clearly better, you may return it as is. End with `CHOICE: <letter>` of the closest one and "
			   "`STATUS: READY`.\n";
	return out;
}

} // namespace ed::flow

namespace ed::flow {

void Orchestrator::note(Run& r, const std::string& text) {
	if (r.notebook.empty()) return;
	std::string now;
	files::read(fs::path(r.notebook), now);
	files::write(fs::path(r.notebook), now + text);
}

std::string Orchestrator::notebook_text(const Run& r) const {
	std::string text;
	if (!r.notebook.empty()) files::read(fs::path(r.notebook), text);
	return text;
}

std::string Orchestrator::notebook_of(const std::string& id) const {
	auto it = runs_.find(id);
	return it == runs_.end() ? std::string() : it->second->notebook;
}

void Orchestrator::set_node_phase(const std::string& session, const std::string& node_id, NodeState state, const std::string& why) {
	Node* n = graph_for(session).node(node_id);
	if (!n || finished(n->state)) return;
	if (n->state == state && n->wait == why) return;
	n->state = state;
	n->wait = why;
	changed(session);
}

void Orchestrator::prepare(const std::string& run_id, const std::string& step_id, LaunchRequest req, std::function<void(LaunchResult)> done) {
	Run* r = run(run_id);
	if (!r) return;
	const std::string node = req.node_id;
	const int round = r->steps[step_id].rounds;
	// a later round of a loop: the same session as its last round (it remembers its own comments)
	if (round > 1) {
		if (auto it = node_session_.find(r->info.session + "\n" + node); it != node_session_.end()) req.resume = it->second;
	}
	std::weak_ptr<bool> alive = alive_;
	auto shared_req = std::make_shared<LaunchRequest>(std::move(req));
	auto shared_done = std::make_shared<std::function<void(LaunchResult)>>(std::move(done));
	host_.snapshot(shared_req->cwd, [this, alive, run_id, step_id, node, round, shared_req, shared_done](std::string now_base) {
		const auto a = alive.lock();
		if (!a || !*a) return;
		Run* r1 = run(run_id);
		if (!r1 || finished(r1->info.state)) return;
		std::string& last = r1->last_base[node];
		const std::string previous = last;
		last = now_base;
		host_.workspace(shared_req->cwd, r1->base, [this, alive, run_id, step_id, node, round, previous, shared_req, shared_done](WorkspaceInfo info) {
			const auto a2 = alive.lock();
			if (!a2 || !*a2) return;
			auto finish = [this, alive, run_id, step_id, node, round, info, shared_req, shared_done](std::string since) {
				const auto a3 = alive.lock();
				if (!a3 || !*a3) return;
				Run* r2 = run(run_id);
				if (!r2 || finished(r2->info.state)) return;
				const Step* sp = r2->spec.step(step_id);
				if (!sp) return;
				PackageInput in;
				in.flow_name = r2->spec.name;
				in.step_id = step_id;
				in.goal = r2->goal;
				in.task = shared_req->prompt;
				in.cwd = shared_req->cwd;
				in.branch = info.branch;
				in.diff_stat = info.diff_stat;
				in.changed_files = info.files;
				in.since_last_round = since;
				in.notebook = notebook_text(*r2);
				in.rules = host_.rules(shared_req->cwd, shared_req->engine, in.rules_source);
				in.skills = host_.skills(shared_req->teammate, shared_req->engine);
				in.vocab = vocab_;
				in.user_vocab = user_vocab_;
				in.round = round;
				in.resumed = !shared_req->resume.empty();
				shared_req->prompt = build_package(in);
				if (Node* n = graph_for(r2->info.session).node(node)) n->context = shared_req->prompt.size() > 40000 ? shared_req->prompt.substr(0, 40000) : shared_req->prompt;
				changed(r2->info.session);
				submit(std::move(*shared_req), [](const std::string&) {}, std::move(*shared_done));
			};
			if (round > 1 && !previous.empty()) {
				host_.workspace(shared_req->cwd, previous, [finish](WorkspaceInfo since) { finish(since.diff_stat.empty() ? std::string("(nothing changed)") : since.diff_stat); });
			} else {
				finish({});
			}
		});
	});
}

} // namespace ed::flow
