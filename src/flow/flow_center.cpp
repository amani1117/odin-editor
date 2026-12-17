#include "flow/flow_center.hpp"

#include "app/editor_app.hpp"
#include "board/board.hpp"
#include "session/agent_view.hpp"
#include "session/chat_view.hpp"
#include "session/sessions.hpp"
#include "core/files.hpp"
#include "editor/document_manager.hpp"
#include "core/modal_panel.hpp"
#include "core/process.hpp"
#include "core/toast.hpp"
#include "core/ui_kit.hpp"
#include "engine/engine.hpp"
#include "engine/engine_detect.hpp"
#include "flow/worktrees.hpp"
#include "inbox/inbox.hpp"
#include "app/status_bar.hpp"
#include "team/team.hpp"
#include "team/workflow.hpp"
#include "workspace/workspace.hpp"

#include <algorithm>
#include <chrono>
#include <cstring>
#include <format>

namespace ed {

namespace {

int64_t epoch() { return std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count(); }

std::string trimmed(std::string s) {
	while (!s.empty() && (s.back() == '\n' || s.back() == '\r' || s.back() == ' ')) s.pop_back();
	return s;
}

std::string one_line(std::string s, size_t max = 120) {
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

bool engine_known(const std::string& id) {
	if (id.empty()) return true;
	for (const auto& e : engine::Registry::get().all()) {
		if (e->id() == id) return true;
	}
	return false;
}

std::set<std::string> engine_ids() {
	std::set<std::string> out;
	for (const auto& e : engine::Registry::get().all()) out.insert(e->id());
	return out;
}

fs::path worktrees_dir() { return files::config_dir() / "worktrees"; }
fs::path graphs_dir() { return files::config_dir() / "flows"; }

// the user's STATUS words (their CLAUDE.md, the workflow profile), else the default ones
flow::Vocabulary vocab_of(const Team& team, bool& user) {
	flow::Vocabulary v;
	user = false;
	if (const team::WorkflowProfile* p = team.workflow(); p && p->has_orchestrator) {
		if (!p->vocab.ok.empty() || !p->vocab.warn.empty() || !p->vocab.error.empty()) {
			if (!p->vocab.ok.empty()) v.ok = p->vocab.ok;
			if (!p->vocab.warn.empty()) v.warn = p->vocab.warn;
			if (!p->vocab.error.empty()) v.error = p->vocab.error;
			user = true;
		}
	}
	return v;
}

} // namespace

// ---------------------------------------------------------------------------
//  The host: real sessions
// ---------------------------------------------------------------------------

struct FlowCenter::Running {
	std::string key, node, session;
	flow::LaunchRequest request;
	std::function<void(const std::string&)> progress;
	std::function<void(flow::LaunchResult)> done;
	bool turn_seen = false, reminded = false, model_checked = false;
	double cost_base = 0.0;
	int64_t tokens = 0;
	std::string last_step;
	std::unique_ptr<Timer> timeout;
	// a flow step's bubble in the caller's chat (its task id there, "flw-<n>"; "" none: a delegation has its own)
	std::string mirror_id;
};

class FlowCenter::AppHost : public flow::Host {
public:
	explicit AppHost(FlowCenter& center) : c_(center), app_(center.app_) {}

	std::string skills(const std::string& teammate, const std::string& engine) override {
		const team::Teammate* t = app_.team().find(teammate);
		if (!t) return {};
		// a carried persona has them in its definition already (Team::persona_plan): said once
		if (app_.team().persona_plan(*t, app_.team().skills_engine(*t, engine)).kind == team::PersonaPlan::Kind::Carried) return {};
		return app_.team().skills_handoff(*t, engine);
	}

	std::string launch(const flow::LaunchRequest& r, std::function<void(const std::string&)> progress, std::function<void(flow::LaunchResult)> done) override {
		auto fail = [&](const std::string& why) {
			flow::LaunchResult res;
			res.failed = true;
			res.error = why;
			done(res);
			return std::string();
		};
		if (!engine_known(r.engine)) return fail(flow::unknown_engine_message(r.engine, engine_ids()));
		std::string model = r.model;
		if (!model.empty()) {
			std::string error;
			model = flow::resolve_model(r.model, c_.models_of(engine::choice_engine(r.engine)), error);
			if (!error.empty()) return fail(error);
		}
		const engine::Engine& eng = engine::Registry::get().engine(r.engine);
		if (!eng.available()) {
			const engine::EngineProfile* p = eng.profile_of();
			return fail(std::format("{} is not installed{}", eng.name(), p && !p->install.empty() ? " (" + p->install + ")" : std::string()));
		}
		std::string key;
		if (!r.resume.empty()) {
			if (session::AgentView* v = app_.sessions().session_view(r.resume)) {
				key = r.resume;
				v->session().send(r.prompt);
			}
		}
		if (key.empty()) {
			Sessions::Background how;
			how.title = r.title; // (no ⇶ glyph: the row shows its teammate; the Flow tab, the delegation)
			how.agent = r.teammate;
			how.mode = r.mode.empty() ? std::string("default") : r.mode;
			how.engine = r.engine;
			how.model = model;
			how.origin = "flow";
			key = app_.sessions().start_background(fs::path(r.cwd), r.prompt, how, {});
		}
		if (key.empty()) return fail("the session could not start in " + r.cwd);
		auto run = std::make_unique<Running>();
		run->key = key;
		run->node = r.node_id;
		run->session = r.session;
		run->request = r;
		run->request.model = model;
		run->progress = std::move(progress);
		run->done = std::move(done);
		if (session::AgentView* v = app_.sessions().session_view(key)) {
			run->cost_base = v->session().conversation().last_turn().cost_usd;
			hook(key, *v);
		}
		if (r.timeout_s > 0) {
			run->timeout = std::make_unique<Timer>();
			std::weak_ptr<bool> alive = c_.alive_;
			run->timeout->start(r.timeout_s, false, [this, alive, key] {
				if (const auto a = alive.lock(); a && *a) stop(key, "timed out");
			});
		}
		// a flow's step: its own bubble in the chat of the session that runs the flow (as a delegation has)
		if (const flow::Graph* g = c_.orch_->graph(r.session); g && r.caller != key && !r.caller.empty()) {
			if (const flow::Node* n = g->node(r.node_id); n && n->kind == "step") run->mirror_id = std::format("flw-{}", ++c_.mirror_seq_);
		}
		Running& placed = *run;
		running_[key] = std::move(run);
		if (!placed.mirror_id.empty()) c_.mirror_step(placed, "started", {});
		c_.activity_timer_.start(20.0, true, [this] {
			for (auto& [k, rr] : running_) evaluate(k);
			if (running_.empty()) c_.activity_timer_.cancel();
		});
		return key;
	}

	void cancel(const std::string& node) override {
		for (auto& [key, r] : running_) {
			if (r->node == node) {
				stop(key, "stopped");
				return;
			}
		}
	}

	void stop(const std::string& key, const std::string& why) {
		auto it = running_.find(key);
		if (it == running_.end()) return;
		if (session::AgentView* v = app_.sessions().session_view(key)) v->session().interrupt();
		flow::LaunchResult res;
		res.stopped = true;
		res.error = why;
		finish(key, std::move(res));
	}

	void approve(const std::string& session, const std::string& title, const std::string& body, const std::vector<std::string>& actions,
		std::function<void(std::string)> answer) override {
		Inbox::Approval a;
		a.session = session;
		a.title = title;
		a.body = body;
		a.actions = actions;
		a.timeout_s = 7 * 24 * 3600;
		std::weak_ptr<bool> alive = c_.alive_;
		a.reply = [alive, answer](Json response) {
			post_ui([alive, answer, response] {
				const auto live = alive.lock();
				if (!live || !*live) return;
				const std::string text = response["result"]["text"].as_string();
				const std::string prefix = "The user chose: ";
				answer(text.starts_with(prefix) ? text.substr(prefix.size()) : std::string());
			});
		};
		app_.inbox().request_approval(std::move(a));
	}

	void choose(const flow::Choice& choice, std::function<void(int)> pick) override {
		// the sheet side by side, and a card in the inbox (the first answer wins)
		auto once = std::make_shared<bool>(false);
		auto chosen = [once, pick](int i) {
			if (*once) return;
			*once = true;
			pick(i);
		};
		c_.open_choice(choice, chosen);
		std::vector<std::string> actions;
		for (const auto& b : choice.branches) actions.push_back("Use " + b.label);
		if (choice.judge) actions.push_back("Ask the judge");
		std::string body;
		for (const auto& b : choice.branches) {
			body += std::format("### {} \xE2\x80\x94 {}{}\n{}\n\n", b.label, b.teammate, b.engine.empty() ? "" : " on " + b.engine + (b.model.empty() ? "" : " (" + b.model + ")"),
				b.failed ? "(failed: " + b.note + ")" : one_line(b.report, 600));
		}
		approve(choice.session, choice.title, body, actions, [choice, chosen](std::string a) {
			if (a.empty()) return chosen(-2);
			if (a == "Ask the judge") return chosen(-1);
			for (size_t i = 0; i < choice.branches.size(); ++i) {
				if (a == "Use " + choice.branches[i].label) return chosen(static_cast<int>(i));
			}
		});
	}

	void make_worktree(const std::string& cwd, const std::string& name, std::function<void(std::string, std::string, std::string)> done) override {
		std::weak_ptr<bool> alive = c_.alive_;
		run_async([alive, cwd, name, done] {
			const flow::WorktreeResult w = flow::make_worktree(cwd, worktrees_dir(), name);
			post_ui([alive, w, done] {
				if (const auto a = alive.lock(); a && *a) done(w.path, w.base, w.error);
			});
		});
	}
	void diff_worktree(const std::string& path, const std::string& base, std::function<void(std::string, std::vector<std::string>, std::string)> done) override {
		std::weak_ptr<bool> alive = c_.alive_;
		run_async([alive, path, base, done] {
			std::string patch, error;
			std::vector<std::string> list;
			flow::diff_worktree(path, base, patch, list, error);
			post_ui([alive, patch, list, error, done] {
				if (const auto a = alive.lock(); a && *a) done(patch, list, error);
			});
		});
	}
	void apply_patch(const std::string& cwd, const std::string& patch, std::function<void(std::string)> done) override {
		std::weak_ptr<bool> alive = c_.alive_;
		run_async([alive, cwd, patch, done] {
			std::string error;
			flow::apply_patch(cwd, patch, error);
			post_ui([alive, error, done] {
				if (const auto a = alive.lock(); a && *a) done(error);
			});
		});
	}
	void remove_worktree(const std::string& cwd, const std::string& path) override {
		run_async([cwd, path] { flow::remove_worktree(cwd, path, worktrees_dir()); });
	}
	void snapshot(const std::string& cwd, std::function<void(std::string)> done) override {
		std::weak_ptr<bool> alive = c_.alive_;
		run_async([alive, cwd, done] {
			std::string base = trimmed(Process::run({ "git", "-C", cwd, "stash", "create", "odin flow base" }, cwd).out);
			if (base.empty()) base = trimmed(Process::run({ "git", "-C", cwd, "rev-parse", "--verify", "-q", "HEAD" }, cwd).out);
			post_ui([alive, base, done] {
				if (const auto a = alive.lock(); a && *a) done(base);
			});
		});
	}
	void workspace(const std::string& cwd, const std::string& base, std::function<void(flow::WorkspaceInfo)> done) override {
		std::weak_ptr<bool> alive = c_.alive_;
		run_async([alive, cwd, base, done] {
			flow::WorkspaceInfo w;
			w.branch = trimmed(Process::run({ "git", "-C", cwd, "branch", "--show-current" }, cwd).out);
			if (!base.empty()) {
				w.diff_stat = trimmed(Process::run({ "git", "-C", cwd, "diff", "--stat", base }, cwd).out);
				const std::string names = Process::run({ "git", "-C", cwd, "diff", "--name-only", base }, cwd).out;
				const std::string untracked = Process::run({ "git", "-C", cwd, "ls-files", "--others", "--exclude-standard" }, cwd).out;
				for (const std::string* list : { &names, &untracked }) {
					size_t at = 0;
					while (at < list->size()) {
						const size_t nl = list->find('\n', at);
						const std::string f = trimmed(list->substr(at, nl == std::string::npos ? std::string::npos : nl - at));
						if (!f.empty() && std::find(w.files.begin(), w.files.end(), f) == w.files.end()) w.files.push_back(f);
						if (nl == std::string::npos) break;
						at = nl + 1;
					}
				}
			}
			post_ui([alive, w, done] {
				if (const auto a = alive.lock(); a && *a) done(w);
			});
		});
	}
	void graph_changed(const std::string& session) override { c_.graph_changed(session); }
	void delegation_event(const std::string& id, const std::string& what, const std::string& text) override { c_.mirror(id, what, text); }
	void run_event(const std::string& run, const std::string& what, const std::string& text) override {
		const auto* info = c_.orch_ ? c_.orch_->run_info(run) : nullptr;
		const std::string name = info ? info->name : run;
		if (what == "done") app_.toast().show(Toast::Kind::Info, std::format("Flow {} finished", name), "Show", [this, run] { open_run(run); }, 8.0);
		else if (what == "failed" || what == "stopped")
			app_.toast().show(Toast::Kind::Error, std::format("Flow {} {}: {}", name, what, one_line(text, 160)), "Show", [this, run] { open_run(run); }, 12.0);
		else if (what == "started") app_.status("Flow {} started.", name);
	}
	SessionFace session_face(const std::string& session) override {
		SessionFace f;
		if (const session::SessionRecord* r = app_.sessions().find_record(session)) {
			f.teammate = r->agent.empty() ? std::string("maestro") : r->agent;
			f.engine = engine::record_engine(r->engine);
			f.model = r->model;
			f.title = r->title.empty() ? std::string("Session") : r->title;
		}
		return f;
	}
	int64_t now() override { return epoch(); }

	void open_run(const std::string& run) {
		if (const auto* info = c_.orch_->run_info(run)) c_.open(info->session);
	}

	// ---- knowing when a session's step is done (flow_model's judge_turn) ----
	void hook(const std::string& key, session::AgentView& v) {
		if (!hooked_.insert(key).second) return;
		std::weak_ptr<bool> alive = c_.alive_;
		session::AgentSession& s = v.session();
		auto turn = s.on_turn_finished;
		s.on_turn_finished = [this, alive, key, turn] {
			if (turn) turn();
			const auto a = alive.lock();
			if (!a || !*a) return;
			if (auto it = running_.find(key); it != running_.end()) it->second->turn_seen = true;
			// after the usage-limit check of the same batch (on_usage_limit comes after this)
			post_ui([this, alive, key] {
				if (const auto a2 = alive.lock(); a2 && *a2) evaluate(key);
			});
		};
		auto changed = s.on_changed;
		s.on_changed = [this, alive, key, changed] {
			if (changed) changed();
			const auto a = alive.lock();
			if (a && *a && running_.count(key)) {
				progress(key);
				c_.sync_prompts(key); // a prompt answered / withdrawn here: its card in the caller's chat follows
			}
		};
		auto state = s.on_state;
		s.on_state = [this, alive, key, state] {
			if (state) state();
			const auto a = alive.lock();
			if (!a || !*a) return;
			check_model(key);
			post_ui([this, alive, key] {
				if (const auto a2 = alive.lock(); a2 && *a2) evaluate(key);
			});
		};
		auto approval = s.on_approval;
		s.on_approval = [this, alive, key, approval] {
			if (approval) approval();
			const auto a = alive.lock();
			if (!a || !*a) return;
			// its prompt, as a card in the caller's chat (inside the teammate's bubble); the inbox lists it too
			c_.sync_prompts(key);
			evaluate(key);
		};
	}

	void check_model(const std::string& key) {
		auto it = running_.find(key);
		if (it == running_.end() || it->second->model_checked) return;
		session::AgentView* v = app_.sessions().session_view(key);
		if (!v || v->session().models().empty()) return;
		Running& r = *it->second;
		r.model_checked = true;
		std::vector<flow::ModelOption> list;
		for (const auto& m : v->session().models()) list.push_back({ m.value, m.label, m.resolved });
		c_.models_[engine::choice_engine(r.request.engine)] = list; // an empty request engine: the default one
		if (r.request.model.empty()) return;
		std::string error;
		const std::string value = flow::resolve_model(r.request.model, list, error);
		if (!error.empty()) {
			v->session().stop();
			flow::LaunchResult res;
			res.failed = true;
			res.error = error;
			finish(key, std::move(res));
			return;
		}
		if (value != v->session().model()) v->session().set_model(value);
	}

	void progress(const std::string& key) {
		auto it = running_.find(key);
		session::AgentView* v = app_.sessions().session_view(key);
		if (it == running_.end() || !v) return;
		const std::string step = v->session().conversation().activity().label(session::Activity::now());
		std::string short_step = step;
		// "Running Bash: npm test · 41s": the step without its ticking time
		if (const size_t dot = short_step.rfind(" \xC2\xB7 "); dot != std::string::npos) short_step = short_step.substr(0, dot);
		if (short_step.empty() || short_step == it->second->last_step) return;
		it->second->last_step = short_step;
		if (it->second->progress) it->second->progress(short_step);
	}

	void evaluate(const std::string& key) {
		auto it = running_.find(key);
		if (it == running_.end()) return;
		Running& r = *it->second;
		session::AgentView* v = app_.sessions().session_view(key);
		if (!v) {
			flow::LaunchResult res;
			res.stopped = true;
			res.error = "its session was closed";
			finish(key, std::move(res));
			return;
		}
		session::AgentSession& s = v->session();
		const session::Conversation& conv = s.conversation();
		flow::TurnSignal sig;
		const auto st = s.state();
		sig.turn_ended = r.turn_seen && st != session::AgentSession::State::Working && st != session::AgentSession::State::Starting;
		sig.error = conv.last_turn().error;
		sig.stop_reason = conv.last_turn().stop_reason;
		for (const session::SideTask& t : conv.activity().tasks()) sig.running_tasks += t.background && t.state == session::SideTask::State::Running ? 1 : 0;
		sig.pending_approvals = static_cast<int>(s.pending_approvals());
		sig.paused = v->paused();
		sig.stalled = !v->stalled().empty();
		sig.exited = st == session::AgentSession::State::Exited;
		sig.stopped_by_user = s.stopped_by_user();
		const flow::StepVerdict verdict = flow::judge_turn(sig);
		switch (verdict.phase) {
		case flow::StepPhase::Running: c_.orch_->set_node_phase(r.session, r.node, flow::NodeState::Running, verdict.reason); return;
		case flow::StepPhase::Waiting:
			c_.orch_->set_node_phase(r.session, r.node, flow::NodeState::Waiting, v->paused() ? v->paused_label() : verdict.reason);
			return;
		case flow::StepPhase::Stalled: c_.orch_->set_node_phase(r.session, r.node, flow::NodeState::Stalled, verdict.reason); return;
		default: break;
		}
		std::string report;
		for (size_t i = conv.size(); i-- > 0;) {
			const session::Block& b = conv.blocks()[i];
			if (b.kind == session::Block::Kind::User) break;
			if (b.kind == session::Block::Kind::Text && b.agent.empty()) report = report.empty() ? b.text : b.text + "\n\n" + report;
		}
		if (verdict.phase == flow::StepPhase::Done && flow::status_word(report).empty() && !r.reminded) {
			// asked once for the STATUS line it forgot, in the same session
			r.reminded = true;
			r.turn_seen = false;
			s.send(flow::status_reminder(r.request.vocab));
			return;
		}
		flow::LaunchResult res;
		res.report = report;
		res.stopped = verdict.phase == flow::StepPhase::Stopped;
		res.failed = verdict.phase == flow::StepPhase::Failed || (verdict.phase == flow::StepPhase::Done && flow::status_word(report).empty());
		res.error = verdict.phase != flow::StepPhase::Done ? verdict.reason
			: flow::status_word(report).empty()           ? std::string("no STATUS line, even after a reminder")
														   : std::string();
		finish(key, std::move(res));
	}

	void finish(const std::string& key, flow::LaunchResult res) {
		auto it = running_.find(key);
		if (it == running_.end()) return;
		c_.sync_prompts(key, true); // its cards still waiting in the caller's chat: over
		std::unique_ptr<Running> r = std::move(it->second);
		running_.erase(it);
		if (session::AgentView* v = app_.sessions().session_view(key)) {
			const session::Conversation& conv = v->session().conversation();
			res.cost_usd = std::max(0.0, conv.last_turn().cost_usd - r->cost_base);
			res.tokens = conv.last_turn().input_tokens + conv.last_turn().output_tokens;
			const fs::path cwd(r->request.cwd);
			for (const auto& [path, n] : conv.edited()) {
				(void)n;
				const std::string rel = files::relative_to(fs::path(path), cwd);
				const std::string f = rel.empty() || rel.starts_with("..") ? path : rel;
				if (std::find(res.files.begin(), res.files.end(), f) == res.files.end()) res.files.push_back(f);
			}
		}
		if (!r->mirror_id.empty()) c_.mirror_step(*r, res.failed || res.stopped ? "failed" : "ended", res.report.empty() ? res.error : res.report);
		if (r->done) r->done(std::move(res));
	}

	std::map<std::string, std::unique_ptr<Running>> running_;

private:
	FlowCenter& c_;
	EditorApp& app_;
	std::set<std::string> hooked_;
};

// ---------------------------------------------------------------------------
//  The module
// ---------------------------------------------------------------------------

FlowCenter::FlowCenter(EditorApp& app) : Module(app) {}

FlowCenter::~FlowCenter() { *alive_ = false; }

void FlowCenter::init() {
	host_ = std::make_unique<AppHost>(*this);
	orch_ = std::make_unique<flow::Orchestrator>(*host_, graphs_dir());
	orch_->set_max_parallel(app_.config().flows_max_parallel);
	app_.commands().add("flows.run", "Flows: Run\xE2\x80\xA6 (a flow of bots on several engines)", "", [this] { run_from_palette(); });
	app_.commands().add("flows.show", "Flows: Show the Flow Graph (the session's delegations and bots)", "", [this] { open({}); });
	app_.commands().add("flows.new", "Flows: New Flow from a Template\xE2\x80\xA6", "", [this] {
		const fs::path root = app_.workspace().current_root();
		if (root.empty()) {
			app_.status("Flows: open a folder first.");
			return;
		}
		if (menu_ != R_INVALID_ID && Rwidget_is_valid(menu_)) Rwidget_destroy(menu_);
		menu_ = Rwidget_create(R_WIDGET_MENU);
		menu_actions_.clear();
		for (const auto& [name, yaml] : flow::templates()) {
			const Rid item = Rmenu_add_item(menu_, name.c_str());
			menu_actions_.push_back([this, root, name = name, yaml = yaml] {
				const fs::path file = root / ".odin" / "flows" / (name + ".yml");
				std::error_code ec;
				if (fs::exists(file, ec)) {
					app_.docs().open(file);
					return;
				}
				fs::create_directories(file.parent_path(), ec);
				files::write(file, yaml);
				app_.docs().open(file);
				app_.status("Flows: {} written; edit it, then Flows: Run\xE2\x80\xA6", files::generic(file));
			});
			Rwidget_set_user_handle(item, reinterpret_cast<void*>(static_cast<uintptr_t>(menu_actions_.size())));
			Rmenu_item_set_clicked_callback(item, [](Rid it, void* ud) {
				auto* self = static_cast<FlowCenter*>(ud);
				const size_t i = reinterpret_cast<uintptr_t>(Rwidget_get_user_handle(it));
				if (i == 0 || i > self->menu_actions_.size()) return;
				auto fn = self->menu_actions_[i - 1];
				post_ui([fn] { fn(); });
			}, this);
		}
		int w = 0, h = 0;
		Rwindow_get_size(app_.window(), &w, &h);
		Rmenu_open(menu_, app_.window(), w * 0.4f, h * 0.3f);
	});
	// the models every session lists (the teammate form's model picker reads them)
	session::AgentSession::set_models_observer([this, alive = std::weak_ptr<bool>(alive_)](const std::string& engine, const std::vector<session::ModelChoice>& models) {
		const auto a = alive.lock();
		if (!a || !*a || models.empty()) return;
		std::vector<flow::ModelOption> list;
		for (const auto& m : models) list.push_back({ m.value, m.label, m.resolved });
		// a session's engine (a record: "" is Claude Code's), never "the engine in use"
		const std::string id = engine::record_engine(engine);
		models_of(id);
		models_[id] = list;
		Json all = Json::object();
		for (const auto& [e, l] : models_) {
			Json arr = Json::array();
			for (const auto& m : l) arr.push(Json::object({ { "value", m.value }, { "label", m.label }, { "resolved", m.resolved } }));
			all.set(e, std::move(arr));
		}
		files::write(files::config_dir() / "models.json", all.dump());
		models_states_[id] = {};
		models_changed(id);
	});
	app_.sessions().on_activity([this] { watch_activity(); });
	// a delegated teammate's prompt answered in its caller's chat: answered in its own session
	session::AgentSession::Forwarder fw;
	fw.answer = [this, alive = std::weak_ptr<bool>(alive_)](const std::string& key, const std::string& id, session::Block::Answer answer) {
		const auto a = alive.lock();
		if (!a || !*a) return;
		session::AgentView* v = app_.sessions().session_view(key);
		const int at = v ? v->session().conversation().approval_index(id) : -1;
		if (at < 0) return;
		v->session().answer(static_cast<size_t>(at), answer);
		app_.sessions().activity_changed();
	};
	fw.questions = [this, alive = std::weak_ptr<bool>(alive_)](const std::string& key, const std::string& id, const std::vector<std::pair<std::string, std::string>>& answers) {
		const auto a = alive.lock();
		if (!a || !*a) return;
		session::AgentView* v = app_.sessions().session_view(key);
		const int at = v ? v->session().conversation().approval_index(id) : -1;
		if (at < 0) return;
		v->session().answer_questions(static_cast<size_t>(at), answers);
		app_.sessions().activity_changed();
	};
	session::AgentSession::set_forwarder(std::move(fw));
}

void FlowCenter::shutdown() {
	*alive_ = false;
	session::AgentSession::set_models_observer({});
	session::AgentSession::set_forwarder({});
	for (auto& w : waiters_) {
		if (w->reply) w->reply(Json::object({ { "result", Json::object({ { "done", false }, { "text", "the editor is closing" } }) } }));
	}
	waiters_.clear();
	tick_timer_.cancel();
	refresh_timer_.cancel();
	activity_timer_.cancel();
}

std::vector<flow::ModelOption> FlowCenter::models_of(const std::string& engine, bool refresh) {
	if (!models_loaded_) {
		models_loaded_ = true;
		std::string text;
		if (files::read(files::config_dir() / "models.json", text)) {
			if (const auto j = Json::parse(text); j && j->is_object()) {
				for (const auto& [e, arr] : j->members()) {
					std::vector<flow::ModelOption> l;
					for (const Json& m : arr.items()) l.push_back({ m["value"].as_string(), m["label"].as_string(), m["resolved"].as_string() });
					if (!models_.count(e)) models_[e] = std::move(l);
				}
			}
		}
	}
	const std::string id = flow::models_engine(engine, engine::Registry::get().default_id());
	if (refresh && engine_known(id) && !models_states_[id].loading) {
		const engine::Engine& eng = engine::Registry::get().engine(id);
		const engine::EngineProfile* profile = eng.profile_of();
		const engine::Detection found = engine::Detector::get().of(id);
		ModelsState& st = models_states_[id];
		st = {};
		if (!eng.available() || found.state == engine::Detection::State::Missing) {
			st.error = std::format("{} is not installed{}", eng.name(), profile && !profile->install.empty() ? " (" + profile->install + ")" : std::string());
		} else if (found.state == engine::Detection::State::NeedsLogin) {
			st.error = std::format("{} is not logged in{}", eng.name(), profile && !profile->login.empty() ? " (" + profile->login + ")" : std::string());
		} else {
			st.loading = true;
			// a session started only for its handshake (initialize + session/new: no turn, no model is asked
			// anything) in a throwaway folder, stopped once it listed its models or said why it cannot
			std::error_code ec;
			const fs::path cwd = fs::temp_directory_path(ec) / std::format("odin-models-{}-{}", id, epoch());
			fs::create_directories(cwd, ec);
			auto probe = std::make_shared<std::unique_ptr<session::AgentSession>>(
				std::make_unique<session::AgentSession>(std::format("models-{}", epoch()), cwd, id));
			std::weak_ptr<bool> alive = alive_;
			const std::vector<std::string> forget = profile ? profile->forget_session : std::vector<std::string>{};
			// the probe ends: the session stopped, the conversation an agent kept for it deleted, the folder removed
			auto finish = [probe, forget, cwd] {
				if (!*probe) return;
				const std::string session = (*probe)->session_id();
				probe->reset();
				run_async_slow([forget, session, cwd] {
					if (!forget.empty() && !session.empty()) {
						std::vector<std::string> argv = forget;
						for (auto& arg : argv) {
							if (arg == "{session}") arg = session;
						}
						Process::run(argv, cwd);
					}
					std::error_code e;
					fs::remove_all(cwd, e);
				});
			};
			auto fail = [this, alive, id](std::string error) {
				const auto a = alive.lock();
				if (!a || !*a || !models_states_[id].loading) return;
				models_states_[id] = { false, std::move(error) };
				models_changed(id);
			};
			const std::string name = eng.name(), login = profile ? profile->login : std::string();
			// why it did not list them: its error notice (session/new refused: not logged in, an account it
			// no longer serves), else the end of its stderr
			auto reason = [probe]() -> std::string {
				std::string why;
				for (const auto& b : (*probe)->conversation().blocks()) {
					if (b.kind == session::Block::Kind::Error && !b.text.empty()) why = b.text;
				}
				if (why.empty()) {
					std::string err = (*probe)->errors();
					while (!err.empty() && std::isspace(static_cast<unsigned char>(err.back()))) err.pop_back();
					// its last meaningful line (a stack trace's first line is the message)
					size_t at = err.rfind('\n');
					why = at == std::string::npos ? err : err.substr(at + 1);
					for (const char* key : { "Error", "error", "not logged", "auth", "login", "sign in" }) {
						if (const size_t k = err.rfind(key); k != std::string::npos) {
							const size_t ls = err.rfind('\n', k);
							const size_t le = err.find('\n', k);
							why = err.substr(ls == std::string::npos ? 0 : ls + 1, le == std::string::npos ? std::string::npos : le - (ls == std::string::npos ? 0 : ls + 1));
							break;
						}
					}
				}
				for (const char* prefix : { "The agent could not open a session: ", "The agent refused to start: " }) {
					if (why.starts_with(prefix)) why = why.substr(std::strlen(prefix));
				}
				const size_t first = why.find_first_not_of(" \t");
				why = first == std::string::npos ? std::string() : why.substr(first);
				if (const size_t nl = why.find("\n\n"); nl != std::string::npos) why = why.substr(0, nl);
				if (why.size() > 220) why = why.substr(0, 220) + "\xE2\x80\xA6";
				return why;
			};
			if (!(*probe)->start()) {
				models_states_[id] = { false, std::format("Cannot start {} (is it installed?)", eng.name()) };
				post_ui(finish);
			} else {
				// watched every half second: listed (done), refused (its notice), stopped, or 30 s gone
				auto guard = std::make_shared<Timer>();
				auto started = std::make_shared<int64_t>(epoch());
				guard->start(0.5, true, [probe, guard, started, fail, finish, reason, name, login] {
					if (!*probe) {
						guard->cancel();
						return;
					}
					std::string error;
					const std::string why = reason();
					const bool refused = std::any_of((*probe)->conversation().blocks().begin(), (*probe)->conversation().blocks().end(),
						[](const session::Block& b) { return b.kind == session::Block::Kind::Error; });
					if (!(*probe)->models().empty()) {
						// listed: the models observer cached them
					} else if (refused) {
						error = std::format("{} could not open a session: {}", name, why);
					} else if ((*probe)->state() == session::AgentSession::State::Exited) {
						error = std::format("{} stopped before listing its models{}", name,
							!why.empty() ? ": " + why : !login.empty() ? " (logged in? " + login + ")" : std::string());
					} else if (epoch() - *started >= 30) {
						error = std::format("{} did not list its models in 30 s{}", name, !why.empty() ? ": " + why : std::string(" (it said nothing; logged in?)"));
					} else {
						return; // still starting
					}
					guard->cancel();
					if (!error.empty()) fail(error);
					post_ui([finish, guard] { finish(); });
				});
			}
		}
		models_changed(id);
	}
	auto it = models_.find(id);
	return it == models_.end() ? std::vector<flow::ModelOption>{} : it->second;
}

FlowCenter::ModelsState FlowCenter::models_state(const std::string& engine) const {
	const auto it = models_states_.find(engine::choice_engine(engine)); // as models_of
	return it == models_states_.end() ? ModelsState{} : it->second;
}

void FlowCenter::models_changed(const std::string& engine) {
	for (const auto& fn : models_listeners_) fn(engine);
}

// ---------------------------------------------------------------------------
//  The MCP tools
// ---------------------------------------------------------------------------

bool FlowCenter::dispatch(const std::string& method, const Json& params, ipc::Server::Reply reply) {
	auto text = [](const std::string& t, bool error = false) { return Json::object({ { "result", Json::object({ { "text", t }, { "is_error", error } }) } }); };
	if (method == "delegate") {
		const std::string caller = app_.sessions().resolve_session(params["session"].as_string(), fs::path(params["cwd"].as_string()));
		const std::string who = params["teammate"].as_string();
		const team::Teammate* t = app_.team().find(who);
		if (!t) {
			std::string ids;
			for (const auto& m : app_.team().members()) {
				if (m.enabled && !m.orchestrator) ids += (ids.empty() ? "" : ", ") + m.id;
			}
			reply(text(std::format("No bot \"{}\". Bots: {}", who, ids), true));
			return true;
		}
		const session::SessionRecord* rec = app_.sessions().find_record(caller);
		flow::DelegateArgs a;
		a.caller = caller;
		a.teammate = t->id;
		a.teammate_name = t->name;
		// its engine and model: given, else the workflow stage's (the Workflow form), else the teammate's own,
		// else the caller's engine
		std::optional<team::RunOn> stage;
		if (const team::WorkflowProfile* wf = app_.team().workflow()) stage = team::stage_override(*wf, params["stage"].as_string(), t->id);
		const team::RunOn run = team::delegate_run({ params["engine"].as_string(), params["model"].as_string() }, stage, { t->engine, t->model },
			// a record without an engine is Claude Code's; no record: the default engine
			rec ? engine::record_engine(rec->engine) : engine::Registry::get().default_id(),
			engine::Registry::get().default_id());
		a.engine = run.engine;
		a.model = run.model;
		if (!engine_known(a.engine)) {
			reply(text(flow::unknown_engine_message(a.engine, engine_ids()), true));
			return true;
		}
		a.engine_name = engine::Registry::get().short_name(a.engine);
		a.task = params["task"].as_string();
		a.context = params["context"].as_string();
		for (const Json& f : params["files"].items()) {
			if (f.is_string()) a.files.push_back(f.as_string());
		}
		std::string cwd = params["worktree"].as_string();
		a.worktree = !cwd.empty();
		a.report = params["report"].as_string();
		if (!a.report.empty() && a.report != "full" && a.report != "light" && a.report != "auto") {
			reply(text("report: \"full\", \"light\" or \"auto\" (the default)", true));
			return true;
		}
		if (a.report == "auto") a.report.clear();
		if (cwd.empty() && !caller.empty()) cwd = files::generic(app_.sessions().session_folder(caller));
		if (cwd.empty()) cwd = params["cwd"].as_string();
		a.cwd = cwd;
		a.timeout_s = 0;
		a.caller_name = rec ? app_.team().who(rec->agent).name : std::string("Maestro");
		a.vocab = vocab_of(app_.team(), a.user_vocab);
		a.rules = flow::project_rules(fs::path(cwd), a.engine, a.rules_source);
		if (session::AgentView* v = app_.sessions().session_view(caller)) {
			a.mode = v->session().permission_mode();
			// the caller's MCP call: its bubble hangs from it
			const session::Conversation& conv = v->session().conversation();
			for (size_t i = conv.size(); i-- > 0;) {
				const session::Block& b = conv.blocks()[i];
				if (b.kind == session::Block::Kind::Tool && b.state == session::Block::State::Running && b.tool_name.ends_with("delegate") &&
					b.input_json.find(who) != std::string::npos) {
					a.tool_use_id = b.tool_id;
					break;
				}
			}
		}
		std::string error;
		const std::string id = orch_->delegate(std::move(a), error);
		if (id.empty()) {
			reply(text(error, true));
			return true;
		}
		const flow::Delegation* d = orch_->delegation(id);
		reply(Json::object({ { "result", Json::object({ { "id", id },
										  { "text", std::format("Delegated to {} on {}{} as {}. delegation_status / delegation_result with this id.", t->name,
											   d ? d->outcome.engine : std::string("?"), d && !d->outcome.model.empty() ? " (" + d->outcome.model + ")" : std::string(), id) } }) } }));
		return true;
	}
	if (method == "delegation_wait" || method == "flow_wait") {
		const bool is_flow = method == "flow_wait";
		const std::string id = params["id"].as_string();
		auto answer = [this, is_flow, id]() -> Json {
			if (is_flow) {
				const auto* info = orch_->run_info(id);
				if (!info) return Json::object({ { "done", true }, { "text", "No flow run " + id }, { "is_error", true } });
				if (!flow::finished(info->state)) return Json::object({ { "done", false }, { "text", "running" } });
				std::string t = std::format("Flow {} {}{}.\n", info->name, flow::state_key(info->state), info->note.empty() ? "" : ": " + info->note);
				if (info->cost_usd > 0) t += "Cost: " + flow::cost_text(info->cost_usd) + "\n";
				if (!info->report.empty()) t += "\n--- last report ---\n" + info->report + "\n";
				return Json::object({ { "done", true }, { "text", t }, { "is_error", info->state != flow::NodeState::Done } });
			}
			const flow::Delegation* d = orch_->delegation(id);
			if (!d) return Json::object({ { "done", true }, { "text", "No delegation " + id }, { "is_error", true } });
			if (!d->done) return Json::object({ { "done", false }, { "text", d->step.empty() ? std::string("working") : d->step } });
			return Json::object({ { "done", true }, { "text", flow::outcome_text(d->outcome) }, { "is_error", d->outcome.state != flow::NodeState::Done } });
		};
		Json now = answer();
		const int timeout = std::clamp(params["timeout_s"].as_int(25), 0, 60);
		if (now["done"].as_bool() || timeout == 0) {
			reply(Json::object({ { "result", std::move(now) } }));
			return true;
		}
		auto w = std::make_shared<Waiter>();
		w->id = id;
		w->flow = is_flow;
		w->reply = std::move(reply);
		w->timer = std::make_unique<Timer>();
		std::weak_ptr<Waiter> weak = w;
		auto respond = [this, weak, answer] {
			const auto ww = weak.lock();
			if (!ww || !ww->reply) return;
			auto r = std::move(ww->reply);
			ww->reply = nullptr;
			r(Json::object({ { "result", answer() } }));
			waiters_.erase(std::remove(waiters_.begin(), waiters_.end(), ww), waiters_.end());
		};
		// a slice: answered when it ends, else "still running" when the slice is over (the MCP server asks again)
		w->timer->start(timeout, false, respond);
		waiters_.push_back(w);
		std::weak_ptr<bool> alive = alive_;
		if (is_flow) orch_->when_run_done(id, [respond, alive](const flow::Orchestrator::RunInfo&) {
			if (const auto a = alive.lock(); a && *a) post_ui(respond);
		});
		else orch_->when_done(id, [respond, alive](const flow::Delegation&) {
			if (const auto a = alive.lock(); a && *a) post_ui(respond);
		});
		return true;
	}
	if (method == "delegation_status") {
		const flow::Delegation* d = orch_->delegation(params["id"].as_string());
		if (!d) {
			reply(text("No delegation " + params["id"].as_string(), true));
			return true;
		}
		const int64_t secs = (d->done ? d->started + d->outcome.seconds : epoch()) - d->started;
		reply(text(std::format("{}: {} on {}{} \xC2\xB7 {} \xC2\xB7 {}{}", d->id, d->outcome.teammate, d->outcome.engine, d->outcome.model.empty() ? "" : " (" + d->outcome.model + ")",
			d->done ? flow::state_key(d->outcome.state) : "running", flow::elapsed_text(secs), d->done || d->step.empty() ? "" : " \xC2\xB7 " + d->step)));
		return true;
	}
	if (method == "delegation_cancel") {
		reply(text(orch_->cancel_delegation(params["id"].as_string()) ? "Stopped." : "Nothing to stop (it ended, or no such id).", false));
		return true;
	}
	if (method == "run_flow") {
		const std::string name = params["flow"].as_string();
		const auto all = flows();
		if (name.empty()) {
			std::string list = "Flows:\n";
			for (const auto& l : all) list += std::format("- {} ({}){}: {}\n", l.spec.name, l.spec.scope, flow::has_errors(l.issues) ? " [invalid]" : "", l.spec.description);
			reply(text(list));
			return true;
		}
		const flow::Loaded* found = nullptr;
		for (const auto& l : all) {
			if (l.spec.name == name) found = &l;
		}
		if (!found) {
			reply(text("No flow \"" + name + "\" (run_flow without a name lists them).", true));
			return true;
		}
		if (flow::has_errors(found->issues)) {
			reply(text(flow::format_issues(found->issues, found->spec.file.filename().string()), true));
			return true;
		}
		const std::string session = app_.sessions().resolve_session(params["session"].as_string(), fs::path(params["cwd"].as_string()));
		std::string error;
		const std::string id = start_flow(found->spec, params["input"].as_string(), session, error);
		if (id.empty()) reply(text(error, true));
		else reply(Json::object({ { "result", Json::object({ { "id", id }, { "text", std::format("Flow {} started as {} (the Bots Board's Flow tab shows it).", name, id) } }) } }));
		return true;
	}
	return false;
}

std::vector<flow::Loaded> FlowCenter::flows() {
	std::vector<std::pair<fs::path, std::string>> dirs = { { files::config_dir() / "flows", "user" } };
	for (const WorkspaceRoot& r : app_.workspace().roots().list()) dirs.push_back({ r.path / ".odin" / "flows", "project" });
	auto out = flow::load_flows(dirs);
	flow::Known known;
	known.check_engines = true;
	known.engines = engine_ids();
	known.check_teammates = true;
	for (const auto& m : app_.team().members()) known.teammates.insert(m.id);
	for (auto& l : out) {
		if (!flow::has_errors(l.issues)) flow::validate(l.spec, known, l.issues);
	}
	return out;
}

std::string FlowCenter::session_for_flow() {
	std::string key = app_.sessions().context_session();
	if (key.empty()) {
		if (session::AgentView* v = app_.sessions().focus_view()) key = v->key();
	}
	return key;
}

std::string FlowCenter::start_flow(const flow::FlowSpec& spec, const std::string& input, const std::string& session_in, std::string& error) {
	std::string session = session_in.empty() ? session_for_flow() : session_in;
	std::string cwd = session.empty() ? std::string() : files::generic(app_.sessions().session_folder(session));
	if (cwd.empty()) cwd = files::generic(app_.workspace().current_root());
	if (session.empty()) session = "workspace:" + cwd;
	std::map<std::string, std::string> inputs;
	const std::string first = spec.inputs.empty() ? std::string("input") : spec.inputs.front().name;
	inputs[first] = input;
	if (first != "input") inputs["input"] = input;
	std::string mode = "acceptEdits";
	if (session::AgentView* v = app_.sessions().session_view(session)) mode = v->session().permission_mode();
	bool user = false;
	orch_->set_vocabulary(vocab_of(app_.team(), user), user);
	return orch_->run_flow(spec, inputs, session, cwd, mode, error);
}

void FlowCenter::run_from_palette() {
	const auto all = flows();
	if (menu_ != R_INVALID_ID && Rwidget_is_valid(menu_)) Rwidget_destroy(menu_);
	menu_ = Rwidget_create(R_WIDGET_MENU);
	menu_actions_.clear();
	for (const auto& l : all) {
		const bool bad = flow::has_errors(l.issues);
		const std::string label = std::format("{}{}  \xE2\x80\x94 {} ({})", bad ? "\xE2\x9A\xA0 " : "", l.spec.name, one_line(l.spec.description, 70), l.spec.scope);
		const Rid item = Rmenu_add_item(menu_, label.c_str());
		menu_actions_.push_back([this, l] {
			if (flow::has_errors(l.issues)) {
				app_.toast().show(Toast::Kind::Error, "Flow " + l.spec.name + " is not valid:\n" + flow::format_issues(l.issues, l.spec.file.filename().string()), {}, {}, 15.0);
				if (!l.spec.file.empty()) app_.docs().open(l.spec.file);
				return;
			}
			ask_task(l.spec);
		});
		Rwidget_set_user_handle(item, reinterpret_cast<void*>(static_cast<uintptr_t>(menu_actions_.size())));
		Rmenu_item_set_clicked_callback(item, [](Rid it, void* ud) {
			auto* self = static_cast<FlowCenter*>(ud);
			const size_t i = reinterpret_cast<uintptr_t>(Rwidget_get_user_handle(it));
			if (i == 0 || i > self->menu_actions_.size()) return;
			auto fn = self->menu_actions_[i - 1];
			post_ui([fn] { fn(); });
		}, this);
	}
	int w = 0, h = 0;
	Rwindow_get_size(app_.window(), &w, &h);
	Rmenu_open(menu_, app_.window(), w * 0.35f, h * 0.25f);
}

void FlowCenter::ask_task(const flow::FlowSpec& spec) {
	const std::string label = spec.inputs.empty() || spec.inputs[0].description.empty() ? std::string("The task") : spec.inputs[0].description;
	const auto input = prompt_text(app_.window(), "Run flow " + spec.name, label, "");
	if (!input) return;
	std::string error;
	const std::string id = start_flow(spec, *input, {}, error);
	if (id.empty()) app_.toast().show(Toast::Kind::Error, "Flow " + spec.name + ": " + error, {}, {}, 12.0);
	else open(orch_->run_info(id) ? orch_->run_info(id)->session : std::string());
}

bool FlowCenter::run_from_chat(const std::string& session, const std::string& args) {
	std::string a = args;
	while (!a.empty() && a.front() == ' ') a.erase(0, 1);
	const size_t sp = a.find(' ');
	const std::string name = a.substr(0, sp);
	const std::string task = sp == std::string::npos ? std::string() : a.substr(sp + 1);
	if (name.empty()) {
		run_from_palette();
		return true;
	}
	for (const auto& l : flows()) {
		if (l.spec.name != name) continue;
		if (flow::has_errors(l.issues)) {
			app_.toast().show(Toast::Kind::Error, "Flow " + name + " is not valid:\n" + flow::format_issues(l.issues, l.spec.file.filename().string()), {}, {}, 15.0);
			return true;
		}
		std::string error;
		const std::string id = start_flow(l.spec, task, session, error);
		if (id.empty()) app_.toast().show(Toast::Kind::Error, "Flow " + name + ": " + error, {}, {}, 12.0);
		else if (session::AgentView* v = app_.sessions().session_view(session)) {
			v->session().conversation().add_notice(std::format("\xE2\x87\xB6 Flow {} started ({}): the Bots Board's Flow tab follows it.", name, id));
			if (v->session().on_changed) v->session().on_changed();
		}
		return true;
	}
	app_.toast().show(Toast::Kind::Error, "No flow \"" + name + "\" (Flows: Run\xE2\x80\xA6 lists them)", {}, {}, 8.0);
	return true;
}

// ---------------------------------------------------------------------------
//  The caller's chat: the delegated teammate's bubble
// ---------------------------------------------------------------------------

void FlowCenter::sync_prompts(const std::string& key, bool ended) {
	const auto it = host_->running_.find(key);
	if (it == host_->running_.end()) return;
	const Running& r = *it->second;
	session::AgentView* callee = app_.sessions().session_view(key);
	session::AgentView* caller = r.request.caller.empty() || r.request.caller == key ? nullptr : app_.sessions().session_view(r.request.caller);
	if (!callee || !caller) return;
	session::ForwardFace face;
	face.key = key;
	face.agent = r.request.teammate;
	const flow::Delegation* d = orch_->delegation_of_session(key);
	if (d) face.agent_id = "dlg-" + d->id; // its bubble's task: the Background card says it waits
	else if (!r.mirror_id.empty()) face.agent_id = r.mirror_id; // a flow step's bubble
	const std::string engine = engine::choice_engine(r.request.engine); // an empty request engine: the default one
	const std::string model = callee->session().model().empty() ? r.request.model : callee->session().model();
	face.task = "on " + (engine_known(engine) ? engine::Registry::get().short_name(engine) : engine) + (model.empty() ? "" : " \xC2\xB7 " + model);
	if (!d && !r.request.title.empty()) face.task += " \xC2\xB7 " + one_line(r.request.title, 60); // a flow's step
	session::Conversation& conv = caller->session().conversation();
	bool changed = session::sync_forwarded(callee->session().conversation(), conv, face);
	if (ended) changed = session::expire_forwarded(conv, key) || changed;
	if (!changed) return;
	if (caller->session().on_changed) caller->session().on_changed();
	app_.sessions().activity_changed();
}

bool FlowCenter::busy_now() {
	if (!orch_) return false;
	if (orch_->running()) return true;
	for (const auto& r : orch_->runs()) {
		if (!flow::finished(r.state)) return true;
	}
	for (int i = 1; i < 200; ++i) {
		const flow::Delegation* d = orch_->delegation(std::format("d{}", i));
		if (!d) break;
		if (!d->done) return true;
	}
	return false;
}

bool FlowCenter::shown_in_caller(const std::string& key) {
	if (const auto it = host_ ? host_->running_.find(key) : decltype(host_->running_.end()){}; host_ && it != host_->running_.end() && !it->second->mirror_id.empty())
		return app_.sessions().session_view(it->second->request.caller) != nullptr; // a flow step's bubble
	const flow::Delegation* d = orch_ ? orch_->delegation_of_session(key) : nullptr;
	return d && !d->done && !d->caller.empty() && d->caller != key && app_.sessions().session_view(d->caller) != nullptr;
}

bool FlowCenter::jump_to_prompt(const std::string& key, const std::string& agent_id) {
	// a delegated session's prompt: its card in the caller's chat (the teammate's bubble), else its own
	// chat; a session's agent (`agent_id`, a delegation's "dlg-d1"): that agent's card
	std::string caller;
	if (const auto it = host_->running_.find(key); it != host_->running_.end() && it->second->request.caller != key) caller = it->second->request.caller;
	for (const std::string& where : { caller, key }) {
		if (where.empty()) continue;
		session::AgentView* v = app_.sessions().session_view(where);
		if (!v) continue;
		const session::Conversation& conv = v->session().conversation();
		for (size_t i = 0; i < conv.size(); ++i) {
			const session::Block& b = conv.blocks()[i];
			if (b.kind != session::Block::Kind::Approval || b.answer != session::Block::Answer::Pending) continue;
			if (where == caller ? b.forward_key != key : !agent_id.empty() && b.agent_id != agent_id) continue;
			if (app_.board().is_open()) app_.board().close();
			app_.sessions().open_session(where);
			v->jump_to_block(static_cast<int>(i), {});
			return true;
		}
	}
	return false;
}

namespace {
// a bot's report in the caller's chat: its answer with "▸ details" (and chips) under it; the details
// (files with diff links, risks, questions, the raw report) open in place; the STATUS is the header's
// badge (read from the raw report)
void add_friendly_report(session::Conversation& conv, const std::string& tool, const std::string& raw, bool failed, const std::string& agent,
	const std::string& task, const std::vector<std::string>& files, const std::string& cwd, const std::string& note) {
	flow::ReportView view = flow::report_view(flow::friendly_report(raw), raw, files, cwd);
	if (view.folded.empty() && view.open.empty()) view.folded = raw;
	if (!note.empty()) {
		view.folded += "\n\n_" + note + "_";
		if (!view.open.empty()) view.open += "\n\n_" + note + "_";
	}
	conv.add_report(tool, view.folded, failed, agent, task);
	for (size_t i = 0; i < conv.size(); ++i) {
		session::Block& b = conv.block(i);
		if (b.kind != session::Block::Kind::Text || b.tool_id != "report-" + tool) continue;
		const bool fresh = b.raw_report.empty();
		b.text = view.folded; // add_report keeps a longer text it had
		b.expanded = view.open;
		b.raw_report = raw + (note.empty() ? std::string() : "\n\n_" + note + "_");
		if (fresh) b.collapsed = true; // the user's open / folded stays
		++b.revision;
	}
}
// its end, as its Background card shows it: the answer (the card's line), the chips, files, risks,
// questions (the card opened); never the STATUS line or the headings
void end_task(session::Conversation& conv, const std::string& id, const std::string& tool, bool failed, const std::string& raw,
	const std::vector<std::string>& files) {
	const flow::FriendlyReport f = flow::friendly_report(raw);
	const std::string card = flow::report_card_text(f, files);
	conv.apply(Json::object({ { "type", "system" }, { "subtype", "task_notification" }, { "task_id", id }, { "tool_use_id", tool },
		{ "status", failed ? "failed" : "completed" }, { "summary", one_line(f.body.empty() ? raw : f.body, 300) },
		{ "result", card.empty() ? one_line(raw, 300) : card } }));
}
} // namespace

void FlowCenter::mirror_step(const Running& r, const std::string& what, const std::string& text) {
	session::AgentView* v = app_.sessions().session_view(r.request.caller);
	if (!v) return;
	session::Conversation& conv = v->session().conversation();
	const std::string engine = engine::choice_engine(r.request.engine); // an empty request engine: the default one
	const std::string badge = "on " + (engine_known(engine) ? engine::Registry::get().short_name(engine) : engine) +
		(r.request.model.empty() ? "" : " \xC2\xB7 " + r.request.model) + " \xC2\xB7 " + one_line(r.request.title, 60);
	engine::Event e;
	e.id = r.mirror_id;
	e.tool_id = r.mirror_id;
	if (what == "started") {
		e.kind = engine::Event::Kind::TaskStarted;
		e.name = badge;
		e.agent_type = r.request.teammate;
		e.background = true;
		conv.apply(e);
	} else end_task(conv, r.mirror_id, r.mirror_id, what == "failed", text, {});
	if (what != "started") add_friendly_report(conv, r.mirror_id, text, what == "failed", r.request.teammate, badge, {}, r.request.cwd, {});
	if (v->session().on_changed) v->session().on_changed();
	app_.sessions().activity_changed();
}

void FlowCenter::mirror(const std::string& id, const std::string& what, const std::string& text) {
	const flow::Delegation* d = orch_->delegation(id);
	if (!d) return;
	session::AgentView* v = app_.sessions().session_view(d->caller);
	if (!v) return;
	session::Conversation& conv = v->session().conversation();
	const std::string tool = d->tool_use_id.empty() ? "dlg-" + id : d->tool_use_id;
	const std::string badge = "on " + d->outcome.engine + (d->outcome.model.empty() ? "" : " \xC2\xB7 " + d->outcome.model);
	engine::Event e;
	e.id = "dlg-" + id;
	e.tool_id = tool;
	if (what == "started") {
		e.kind = engine::Event::Kind::TaskStarted;
		e.name = badge + " \xC2\xB7 " + one_line(d->args.task, 90);
		e.agent_type = d->outcome.teammate;
		e.background = true;
		conv.apply(e);
	} else if (what == "progress") {
		e.kind = engine::Event::Kind::TaskProgress;
		e.text = text;
		conv.apply(e);
	} else {
		// the user reads it friendly; the caller (its MCP result) still gets the whole report (outcome_text)
		const std::string report = text.empty() ? flow::outcome_text(d->outcome) : text;
		end_task(conv, "dlg-" + id, tool, d->outcome.state != flow::NodeState::Done, report, d->outcome.files);
		add_friendly_report(conv, tool, report, d->outcome.state != flow::NodeState::Done, d->outcome.teammate,
			badge + " \xC2\xB7 " + one_line(d->args.task, 70), d->outcome.files, d->args.cwd, d->outcome.note);
	}
	if (v->session().on_changed) v->session().on_changed();
	app_.sessions().activity_changed();
}

// ---------------------------------------------------------------------------
//  Agents' side work -> the graph
// ---------------------------------------------------------------------------

void FlowCenter::watch_activity() {
	if (refresh_timer_.active()) return;
	std::weak_ptr<bool> alive = alive_;
	refresh_timer_.start(0.3, false, [this, alive] {
		const auto a = alive.lock();
		if (!a || !*a) return;
		for (session::AgentView* v : app_.sessions().open_views()) {
			const std::string key = v->key();
			auto& seen = seen_tasks_[key];
			const session::Conversation& conv = v->session().conversation();
			for (const session::SideTask& t : conv.activity().tasks()) {
				if (t.kind != session::SideTask::Kind::Agent) continue;
				const std::string id = t.tool_use_id.empty() ? t.task_id : t.tool_use_id;
				if (id.empty() || t.task_id.starts_with("dlg-") || t.task_id.starts_with("flw-")) continue; // a delegation's / flow step's own card: its node is there already
				const int state = static_cast<int>(t.state);
				auto it = seen.find(id);
				if (it != seen.end() && it->second == state) continue;
				// a task first seen already finished (a transcript read back): not new work
				if (it == seen.end() && t.state != session::SideTask::State::Running) {
					seen[id] = state;
					continue;
				}
				flow::AgentEvent e;
				e.id = id;
				e.parent = t.parent;
				e.agent_type = t.agent_type;
				e.description = t.description;
				e.background = t.background;
				e.tokens = t.tokens;
				e.files = t.files;
				e.engine = engine::record_engine(v->session().engine_id());
				e.at = epoch();
				if (t.state == session::SideTask::State::Running) e.kind = it == seen.end() ? flow::AgentEvent::Kind::Started : flow::AgentEvent::Kind::Progress;
				else {
					e.kind = flow::AgentEvent::Kind::Ended;
					e.failed = t.state == session::SideTask::State::Failed;
					e.stopped = t.state == session::SideTask::State::Stopped;
					e.report = t.report.empty() ? t.summary : t.report;
				}
				seen[id] = state;
				orch_->note_agent(key, e);
			}
		}
	});
}

// ---------------------------------------------------------------------------
//  The Flow tab
// ---------------------------------------------------------------------------

void FlowCenter::graph_changed(const std::string& session) {
	// the session's header: "Open flow" once it delegated or ran a flow
	if (const flow::Graph* g = orch_->graph(session)) {
		bool any = false;
		for (const auto& n : g->nodes) any = any || n.kind == "delegation" || n.kind == "flow";
		if (session::AgentView* v = app_.sessions().session_view(session)) v->set_flow_button(any);
	}
	if (root_ == R_INVALID_ID || !app_.board().is_open()) return;
	if (!shown_session_.empty() && session != shown_session_) return;
	if (shown_session_.empty()) shown_session_ = session;
	std::weak_ptr<bool> alive = alive_;
	post_ui([this, alive] {
		if (const auto a = alive.lock(); a && *a) refresh_view();
	});
}

void FlowCenter::build_view(Rid parent) {
	if (root_ != R_INVALID_ID || parent == R_INVALID_ID) return;
	const std::string xml = R"x(<HBox Spacing="0" Slot.Fill="1">
		<VBox Spacing="6" Slot.Fill="1" Slot.Padding="12,8,8,8">
			<HBox Spacing="8">
				<Button Name="flow.session" Style="Flat" Class="pill" Slot.VAlign="Center" Tooltip="Whose graph: the sessions with delegations, flows or bots">Session ▾</Button>
				<Label Name="flow.summary" Class="dim" FontSize="12" Slot.VAlign="Center"/>
				<Label Class="dim" FontSize="11" Wrap="false" Slot.Fill="1" Slot.VAlign="Center">drag to pan · ⌘ wheel to zoom · double-click opens</Label>
				<Button Name="flow.fit" Style="Flat" Slot.VAlign="Center" Tooltip="Everything in view">Fit</Button>
				<Button Name="flow.run" Style="Flat" Slot.VAlign="Center" Tooltip="Flows: Run…">Run a flow…</Button>
			</HBox>
			<Border Class="plate" Padding="0" Slot.Fill="1"><VBox Name="flow.canvas" Slot.Fill="1"/></Border>
		</VBox>
		<Separator/>
		<VBox Spacing="8" Width="400" Slot.Padding="14,10,14,8">
			<HBox Spacing="10">
				<Image Name="flow.d.face" Width="34" Height="34" Slot.VAlign="Top"/>
				<Label Name="flow.d.title" Class="sheet-title" Wrap="true" Slot.Fill="1">Select a node</Label>
			</HBox>
			<HBox Spacing="6">
				<Button Name="flow.d.answer" Style="Flat" Tooltip="It waits for your permission: its card in the chat">Answer…</Button>
				<Button Name="flow.d.open" Style="Flat" Tooltip="Its session (its whole transcript)">Open session</Button>
				<Button Name="flow.d.stop" Style="Flat" Tooltip="Stop it">Stop</Button>
				<Button Name="flow.d.stoprun" Style="Flat" Tooltip="Stop the whole flow">Stop the flow</Button>
			</HBox>
			<VBox Name="flow.d.body" Slot.Fill="1"/>
		</VBox>
	</HBox>)x";
	root_ = Rwidget_create_from_xml(xml.c_str(), xml.size());
	if (root_ == R_INVALID_ID) return;
	Rwidget_add_child(parent, root_);
	Rslot_set_fill(root_, 1.0f);
	summary_label_ = Rwidget_find(root_, "flow.summary");
	session_btn_ = Rwidget_find(root_, "flow.session");
	detail_title_ = Rwidget_find(root_, "flow.d.title");
	detail_face_ = Rwidget_find(root_, "flow.d.face");
	view_ = std::make_unique<FlowGraphView>();
	if (const Rid canvas = Rwidget_find(root_, "flow.canvas"); canvas != R_INVALID_ID) {
		Rwidget_add_child(canvas, view_->widget());
		Rslot_set_fill(view_->widget(), 1.0f);
	}
	view_->face_of = [this](const flow::Node& n) {
		FlowGraphView::Face f;
		const team::Teammate& t = n.kind == "flow" ? app_.team().maestro() : app_.team().who(n.teammate);
		f.texture = app_.team().texture(t.mascot, t.color);
		if (const auto c = team::parse_hex(t.color)) f.r = c->r, f.g = c->g, f.b = c->b;
		f.bot = n.kind == "flow" || app_.team().find(n.teammate) != nullptr;
		f.name = n.kind == "flow" ? n.title : (f.bot ? t.name : n.teammate);
		// the session's name as it is now (renamed since the graph began)
		if (n.kind == "session") f.session_title = app_.sessions().session_title(n.session.empty() ? shown_session_ : n.session);
		return f;
	};
	view_->on_bot_open = [this](const std::string& id) { app_.team().edit(id); };
	{
		// the strip folded or not, as the user left it
		std::string text;
		if (files::read(files::config_dir() / "flow-view.json", text)) {
			if (const auto j = Json::parse(text); j && j->is_object()) view_->set_strip_collapsed((*j)["strip_collapsed"].as_bool(false));
		}
	}
	view_->on_strip_collapsed = [](bool collapsed) {
		files::write(files::config_dir() / "flow-view.json", Json::object({ { "strip_collapsed", Json(collapsed) } }).dump());
	};
	push_team();
	if (!team_listening_) {
		team_listening_ = true;
		std::weak_ptr<bool> alive = alive_;
		app_.team().listen([this, alive] {
			if (const auto a = alive.lock(); a && *a) push_team();
		});
	}
	view_->engine_name = [](const std::string& asked) {
		const std::string id = engine::choice_engine(asked); // a node without an engine: the engine in use
		return engine_known(id) ? engine::Registry::get().short_name(id) : id;
	};
	view_->on_select = [this](const std::string& id) { show_node(id); };
	view_->on_open = [this](const std::string& id) {
		view_->select(id, false);
		node_action("open");
	};
	detail_conv_ = std::make_unique<session::Conversation>();
	detail_ = std::make_unique<session::ChatView>(Rfont_get_default(), app_.code_font(), app_.config().font_size);
	detail_->set_conversation(detail_conv_.get());
	detail_->fold_steps = false;
	detail_->document = true;
	// a node's report: its details opened / folded, kept per node while the editor runs
	detail_->on_details = [this](size_t, bool open) {
		const std::string k = shown_session_ + "\n" + shown_node_;
		if (open) detail_open_.insert(k);
		else detail_open_.erase(k);
	};
	if (const Rid body = Rwidget_find(root_, "flow.d.body"); body != R_INVALID_ID) {
		Rwidget_add_child(body, detail_->widget());
		Rslot_set_fill(detail_->widget(), 1.0f);
	}
	static const char* const names[] = { "flow.session", "flow.fit", "flow.run", "flow.d.open", "flow.d.stop", "flow.d.stoprun", "flow.d.answer" };
	for (size_t i = 0; i < std::size(names); ++i) {
		const Rid b = Rwidget_find(root_, names[i]);
		if (b == R_INVALID_ID) continue;
		Rwidget_set_user_handle(b, reinterpret_cast<void*>(static_cast<uintptr_t>(i)));
		Rbutton_set_clicked_callback(b, [](Rid button, void* ud) {
			auto* self = static_cast<FlowCenter*>(ud);
			const size_t k = reinterpret_cast<uintptr_t>(Rwidget_get_user_handle(button));
			post_ui([self, k] {
				switch (k) {
				case 0: self->session_menu(); break;
				case 1: self->view_->fit(); break;
				case 2: self->run_from_palette(); break;
				case 3: self->node_action("open"); break;
				case 4: self->node_action("stop"); break;
				case 5: self->node_action("stoprun"); break;
				case 6: self->node_action("answer"); break;
				default: break;
				}
			});
		}, this);
		detail_buttons_.push_back(b);
	}
	show_node({});
}

void FlowCenter::session_menu() {
	if (menu_ != R_INVALID_ID && Rwidget_is_valid(menu_)) Rwidget_destroy(menu_);
	menu_ = Rwidget_create(R_WIDGET_MENU);
	menu_actions_.clear();
	// the sessions with a graph: in memory, then the saved ones of the open sessions
	std::vector<std::pair<std::string, std::string>> list;
	std::set<std::string> seen;
	auto add = [&](const std::string& key) {
		if (key.empty() || !seen.insert(key).second) return;
		const flow::Graph* g = orch_->graph(key);
		if (!g) return;
		std::string title = app_.sessions().session_title(key);
		if (title.empty()) title = key;
		list.emplace_back(key, std::format("{}  \xE2\x80\x94 {}", one_line(title, 60), g->summary()));
	};
	for (const auto& [k, g] : orch_->graphs()) {
		(void)g;
		add(k);
	}
	for (session::AgentView* v : app_.sessions().open_views()) add(v->key());
	if (list.empty()) list.emplace_back(std::string(), "No session has a graph yet");
	for (const auto& [key, label] : list) {
		const Rid item = Rmenu_add_item(menu_, label.c_str());
		menu_actions_.push_back([this, key = key] {
			if (!key.empty()) show_session(key);
		});
		Rwidget_set_user_handle(item, reinterpret_cast<void*>(static_cast<uintptr_t>(menu_actions_.size())));
		Rmenu_item_set_clicked_callback(item, [](Rid it, void* ud) {
			auto* self = static_cast<FlowCenter*>(ud);
			const size_t i = reinterpret_cast<uintptr_t>(Rwidget_get_user_handle(it));
			if (i == 0 || i > self->menu_actions_.size()) return;
			auto fn = self->menu_actions_[i - 1];
			post_ui([fn] { fn(); });
		}, this);
	}
	float x = 0, y = 0, w = 0, h = 0;
	Rwidget_get_rect(session_btn_, &x, &y, &w, &h);
	Rmenu_open(menu_, app_.window(), x, y + h + 4.0f);
}

void FlowCenter::show_session(const std::string& key) {
	shown_session_ = key.empty() ? session_for_flow() : orch_->graph_session_of(key);
	shown_revision_ = UINT64_MAX;
	refresh_view();
	if (view_) view_->fit(false);
}

void FlowCenter::open(const std::string& key) {
	app_.board().open();
	app_.board().show_flow();
	show_session(key);
}

bool FlowCenter::has_graph(const std::string& key) { return orch_->graph(key) != nullptr; }

void FlowCenter::push_team() {
	if (!view_) return;
	std::vector<FlowGraphView::StripBot> bots;
	for (const team::Teammate& t : app_.team().members()) {
		FlowGraphView::StripBot b;
		b.id = t.id;
		b.name = t.name.empty() ? t.id : t.name;
		b.texture = app_.team().texture(t.mascot, t.color);
		if (const auto c = team::parse_hex(t.color)) b.r = c->r, b.g = c->g, b.b = c->b;
		b.orchestrator = t.orchestrator;
		b.enabled = t.enabled;
		// "Codex · gpt-5"; Maestro and a bot with no engine of its own: the session's
		const std::string engine = t.engine.empty() ? std::string() : (engine_known(t.engine) ? engine::Registry::get().short_name(t.engine) : t.engine);
		b.badge = engine.empty() ? (t.model.empty() ? std::string("session's engine") : "session's \xC2\xB7 " + t.model) : engine + " \xC2\xB7 " + (t.model.empty() ? std::string("default") : t.model);
		bots.push_back(std::move(b));
	}
	view_->set_team(std::move(bots));
}

void FlowCenter::refresh_view() {
	if (!view_) return;
	const flow::Graph* g = shown_session_.empty() ? nullptr : orch_->graph(shown_session_);
	static const flow::Graph empty;
	const flow::Graph& graph = g ? *g : empty;
	if (g && g->revision == shown_revision_) return;
	shown_revision_ = g ? g->revision : 0;
	view_->set_graph(graph);
	const std::string title = shown_session_.empty() ? std::string("No session") : one_line(app_.sessions().session_title(shown_session_), 50);
	set_text(session_btn_, (title.empty() ? shown_session_ : title) + " \xE2\x96\xBE");
	set_text(summary_label_, g ? g->summary() : std::string("nothing delegated yet"));
	show_node(view_->selected());
	// the elapsed times tick only while something runs and the tab is shown
	if (orch_->running() && app_.board().is_open()) {
		if (!tick_timer_.active()) {
			std::weak_ptr<bool> alive = alive_;
			tick_timer_.start(1.0, true, [this, alive] {
				if (const auto a = alive.lock(); a && *a) tick();
			});
		}
	} else {
		tick_timer_.cancel();
	}
	if (view_) view_->tick(epoch());
}

void FlowCenter::tick() {
	if (!view_ || !app_.board().is_open() || !orch_->running()) {
		tick_timer_.cancel();
		return;
	}
	view_->tick(epoch());
	refresh_view();
}

void FlowCenter::show_node(const std::string& id) {
	if (!detail_) return;
	const flow::Graph* g = shown_session_.empty() ? nullptr : orch_->graph(shown_session_);
	const flow::Node* n = g && !id.empty() ? g->node(id) : nullptr;
	std::string md, report_folded, report_open;
	if (!n) {
		set_text(detail_title_, g ? "Select a node" : "No graph yet");
		md = "Every delegation (the `delegate` tool), flow step, subagent and background agent of the session is a node here, with who ran it, "
			 "on which engine and model, its state, cost and the STATUS it ended with. Loops show their rounds (\xC3\x97" "2); fan-outs their branches.\n\n"
			 "Run a flow with **Flows: Run\xE2\x80\xA6**, `/flow <name> <task>` in the chat, or let Maestro call `run_flow`.";
		if (detail_face_ != R_INVALID_ID) Rimage_set_texture(detail_face_, app_.team().texture(app_.team().maestro().mascot, app_.team().maestro().color));
	} else {
		const team::Teammate& t = app_.team().who(n->teammate);
		set_text(detail_title_, std::format("{} \xC2\xB7 {}", app_.team().find(n->teammate) ? t.name : n->teammate, one_line(n->title.empty() ? n->task : n->title, 60)));
		if (detail_face_ != R_INVALID_ID) Rimage_set_texture(detail_face_, app_.team().texture(t.mascot, t.color));
		const std::string engine = n->engine.empty() ? std::string() : (engine_known(n->engine) ? engine::Registry::get().short_name(n->engine) : n->engine);
		md += std::format("**{}**{}{} \xC2\xB7 {}", n->kind, engine.empty() ? "" : " \xC2\xB7 on " + engine, n->model.empty() ? "" : " \xC2\xB7 `" + n->model + "`", flow::state_key(n->state));
		const int64_t end = n->end > 0 ? n->end : epoch();
		if (n->start > 0) md += " \xC2\xB7 " + flow::elapsed_text(end - n->start);
		if (n->cost_usd > 0) md += " \xC2\xB7 " + flow::cost_text(n->cost_usd);
		if (n->tokens > 0) md += std::format(" \xC2\xB7 {} tokens", n->tokens);
		if (n->rounds > 1) md += std::format(" \xC2\xB7 {} rounds", n->rounds);
		md += "\n\n";
		if (!n->status_word.empty()) md += "**STATUS: " + n->status_word + "**\n\n";
		if (!n->wait.empty() && !flow::finished(n->state)) md += "_" + n->wait + "_\n\n";
		if (!n->note.empty()) md += "> " + n->note + "\n\n";
		if (!n->worktree.empty()) md += "Worktree: `" + n->worktree + "`\n\n";
		if (!n->task.empty() && n->kind != "session") md += "### Task\n" + n->task + "\n\n";
		if (!n->files.empty()) {
			md += "### Files\n";
			for (const auto& f : n->files) md += "- `" + f + "`\n";
			md += "\n";
		}
		if (!n->report.empty()) {
			// as the user reads it (the files are listed above, the STATUS at the top): its answer, the
			// details (risks, questions, the raw report) under "▸ details"; the rest of the page follows
			flow::FriendlyReport f = flow::friendly_report(n->report);
			if (!n->files.empty()) f.files.clear();
			const flow::ReportView rv = flow::report_view(f, n->report, {}, {}, false);
			md += "### Report\n";
			report_folded = rv.folded.empty() ? n->report : rv.folded;
			report_open = rv.open;
			md += "\x01REPORT\x01\n\n";
		}
		if (!n->context.empty()) {
			// who the bot was there: the engine's own agent, or its definition carried before the package
			std::string persona;
			if (session::AgentView* v = n->session.empty() ? nullptr : app_.sessions().session_view(n->session)) persona = v->session().persona_label();
			if (persona.empty() && app_.team().find(n->teammate)) {
				const team::Teammate* bot = app_.team().find(n->teammate);
				persona = app_.team().persona_plan(*bot, engine::choice_engine(n->engine.empty() ? bot->engine : n->engine)).label;
			}
			md += "### Context sent\n";
			if (!persona.empty()) md += "Persona: **" + persona + "**" + (persona.starts_with("carried") ? " (the bot's definition went first in its first prompt)" : "") + "\n\n";
			md += "The handoff package this step started with (never the transcripts of the steps before):\n\n```text\n" + n->context + "\n```\n";
		}
	}
	set_visible(detail_buttons_.size() > 3 ? detail_buttons_[3] : R_INVALID_ID, n && !n->session.empty());
	set_visible(detail_buttons_.size() > 4 ? detail_buttons_[4] : R_INVALID_ID, n && !flow::finished(n->state) && n->kind != "session" && n->kind != "flow");
	set_visible(detail_buttons_.size() > 5 ? detail_buttons_[5] : R_INVALID_ID, n && !n->flow_run.empty() && orch_->run_info(n->flow_run) && !flow::finished(orch_->run_info(n->flow_run)->state));
	set_visible(detail_buttons_.size() > 6 ? detail_buttons_[6] : R_INVALID_ID, n && node_waits_for_prompt(*n));
	detail_conv_->clear();
	// the report's details fold in place: the page folded (the block's text) and open (its `expanded`)
	std::string md_open;
	if (const size_t mark = md.find("\x01REPORT\x01"); mark != std::string::npos) {
		md_open = report_open.empty() ? std::string() : std::string(md).replace(mark, 8, report_open);
		md.replace(mark, 8, report_folded);
	}
	Json content = Json::array();
	content.push(Json::object({ { "type", "text" }, { "text", md } }));
	detail_conv_->apply(Json::object({ { "type", "assistant" }, { "message", Json::object({ { "id", "flow" }, { "role", "assistant" }, { "content", std::move(content) } }) } }));
	detail_conv_->settle();
	for (size_t i = 0; i < detail_conv_->size(); ++i) {
		session::Block& b = detail_conv_->block(i);
		b.revision = ++revision_;
		if (b.kind != session::Block::Kind::Text || md_open.empty()) continue;
		b.expanded = md_open;
		b.raw_report = n ? n->report : std::string();
		b.collapsed = !detail_open_.count(shown_session_ + "\n" + id); // the user's open / folded, per node
	}
	detail_->refresh();
	if (id != shown_node_) detail_->scroll_to_top();
	shown_node_ = id;
}

bool FlowCenter::node_waits_for_prompt(const flow::Node& n) {
	if (n.session.empty() || flow::finished(n.state)) return false;
	session::AgentView* v = app_.sessions().session_view(n.session);
	return v && v->session().pending_approvals() > 0;
}

void FlowCenter::node_action(const std::string& action) {
	const flow::Graph* g = shown_session_.empty() ? nullptr : orch_->graph(shown_session_);
	const flow::Node* n = g && view_ ? g->node(view_->selected()) : nullptr;
	if (!n) return;
	if (action == "answer") {
		if (!jump_to_prompt(n->session)) app_.status("Nothing of {} waits for you any more.", n->teammate);
		return;
	}
	if (action == "open") {
		if (!n->session.empty()) {
			app_.board().close();
			app_.sessions().open_session(n->session);
		}
	} else if (action == "stop") {
		for (const auto& [k, r] : host_->running_) {
			if (r->node == n->id) {
				host_->stop(k, "stopped by the user");
				break;
			}
		}
		if (n->kind == "delegation") {
			for (int i = 1; i < 10000; ++i) {
				const flow::Delegation* d = orch_->delegation(std::format("d{}", i));
				if (!d) break;
				if (d->node_id == n->id) orch_->cancel_delegation(d->id);
			}
		}
	} else if (action == "stoprun" && !n->flow_run.empty()) {
		orch_->stop_run(n->flow_run);
	}
}

// ---------------------------------------------------------------------------
//  The fan-out's results side by side
// ---------------------------------------------------------------------------

void FlowCenter::open_choice(const flow::Choice& choice, std::function<void(int)> pick) {
	const Rid find = app_.widget("findwidget");
	const Rid overlay = find != R_INVALID_ID ? Rwidget_get_parent(find) : R_INVALID_ID;
	if (overlay == R_INVALID_ID) return;
	if (!choice_modal_) {
		choice_modal_ = std::make_unique<ModalPanel>(overlay, files::generic(app_.ui_dir()), "Compare results", "grid", "flow.choice.content");
		choice_modal_->set_size_policy("flow-choice", 0.92f, 0.86f);
	}
	Rwidget_clear_children(choice_modal_->content());
	choice_convs_.clear();
	choice_views_.clear();
	choice_pick_ = std::move(pick);
	choice_modal_->set_subtitle(choice.title);
	std::string cols;
	for (size_t i = 0; i < choice.branches.size(); ++i) {
		const auto& b = choice.branches[i];
		const std::string engine = b.engine.empty() ? std::string() : (engine_known(b.engine) ? engine::Registry::get().short_name(b.engine) : b.engine);
		cols += std::format(R"x(<VBox Spacing="6" Slot.Fill="1">
			<HBox Spacing="8"><Image Name="c.{0}.face" Width="28" Height="28"/><VBox Spacing="0" Slot.Fill="1">
				<Label Class="sheet-title" FontSize="14">{1} · {2}</Label>
				<Label Class="dim" FontSize="11">{3}{4}{5}</Label></VBox>
				<Button Name="c.{0}.use" Style="Primary" Slot.VAlign="Center">Use this</Button></HBox>
			<Border Class="plate" Padding="2" Slot.Fill="1"><VBox Name="c.{0}.body" Slot.Fill="1"/></Border>
		</VBox>)x",
			i, b.label, app_.team().who(b.teammate).name, engine.empty() ? std::string("its engine") : "on " + engine, b.model.empty() ? "" : " \xC2\xB7 " + b.model,
			b.failed ? " \xC2\xB7 failed" : (b.status_word.empty() ? std::string() : " \xC2\xB7 STATUS: " + b.status_word));
	}
	const std::string xml = std::format(R"x(<VBox Spacing="10" Slot.Padding="14,10,14,12">
		<HBox Spacing="12" Slot.Fill="1">{}</HBox>
		<HBox Spacing="8"><Label Class="dim" Slot.VAlign="Center" Wrap="true" Slot.Fill="1">Pick the result the flow goes on with (its changes are applied to your folder with git apply; the others' worktrees are removed), or let the judge compare them.</Label>
			<Button Name="c.judge" Style="Flat" Visibility="{}">Ask the judge</Button><Button Name="c.stop" Style="Flat">Stop the flow</Button></HBox>
	</VBox>)x",
		cols, choice.judge ? "Visible" : "Collapsed");
	const Rid root = Rwidget_create_from_xml(xml.c_str(), xml.size());
	if (root == R_INVALID_ID) return;
	Rwidget_add_child(choice_modal_->content(), root);
	Rslot_set_fill(root, 1.0f);
	auto bind = [this, root](const std::string& name, int value) {
		const Rid b = Rwidget_find(root, name.c_str());
		if (b == R_INVALID_ID) return;
		Rwidget_set_user_handle(b, reinterpret_cast<void*>(static_cast<intptr_t>(value + 10)));
		Rbutton_set_clicked_callback(b, [](Rid button, void* ud) {
			auto* self = static_cast<FlowCenter*>(ud);
			const int v = static_cast<int>(reinterpret_cast<intptr_t>(Rwidget_get_user_handle(button))) - 10;
			post_ui([self, v] {
				auto fn = self->choice_pick_;
				self->choice_pick_ = nullptr;
				if (self->choice_modal_) self->choice_modal_->close();
				if (fn) fn(v);
			});
		}, this);
	};
	for (size_t i = 0; i < choice.branches.size(); ++i) {
		const auto& b = choice.branches[i];
		bind(std::format("c.{}.use", i), static_cast<int>(i));
		set_visible(Rwidget_find(root, std::format("c.{}.use", i).c_str()), !b.failed);
		const team::Teammate& t = app_.team().who(b.teammate);
		if (const Rid face = Rwidget_find(root, std::format("c.{}.face", i).c_str()); face != R_INVALID_ID) Rimage_set_texture(face, app_.team().texture(t.mascot, t.color));
		auto conv = std::make_unique<session::Conversation>();
		auto view = std::make_unique<session::ChatView>(Rfont_get_default(), app_.code_font(), app_.config().font_size);
		view->set_conversation(conv.get());
		view->fold_steps = false;
		view->document = true;
		std::string md = b.failed ? "**Failed**: " + b.note + "\n" : b.report + "\n";
		if (!b.files.empty()) {
			md += "\n### Files\n";
			for (const auto& f : b.files) md += "- `" + f + "`\n";
		}
		if (!b.patch.empty()) md += "\n### Changes\n```diff\n" + (b.patch.size() > 60000 ? b.patch.substr(0, 60000) + "\n[\xE2\x80\xA6]" : b.patch) + "\n```\n";
		Json content = Json::array();
		content.push(Json::object({ { "type", "text" }, { "text", md } }));
		conv->apply(Json::object({ { "type", "assistant" }, { "message", Json::object({ { "id", "c" }, { "role", "assistant" }, { "content", std::move(content) } }) } }));
		conv->settle();
		for (size_t k = 0; k < conv->size(); ++k) conv->block(k).revision = ++revision_;
		if (const Rid body = Rwidget_find(root, std::format("c.{}.body", i).c_str()); body != R_INVALID_ID) {
			Rwidget_add_child(body, view->widget());
			Rslot_set_fill(view->widget(), 1.0f);
		}
		view->refresh();
		choice_convs_.push_back(std::move(conv));
		choice_views_.push_back(std::move(view));
	}
	bind("c.judge", -1);
	bind("c.stop", -2);
	choice_modal_->open();
}

// ---------------------------------------------------------------------------
//  Tests and screenshots
// ---------------------------------------------------------------------------

void FlowCenter::test(const std::string& what) {
	if (what == "demo" || what == "demo-bubble") {
		// a 5-node flow with a review loop and a fan-out (plan -> two branches -> implement <-> review), drawn as it is after a while
		const std::string session = session_for_flow().empty() ? std::string("demo-session") : session_for_flow();
		flow::Graph g;
		g.session = session;
		const int64_t t0 = epoch() - 1800;
		auto node = [&](const std::string& id, const std::string& kind, const std::string& who, const std::string& engine, const std::string& model,
						const std::string& title, flow::NodeState state, int64_t start, int64_t end, double cost, const std::string& word, int rounds) {
			flow::Node& n = g.upsert(id);
			n.kind = kind;
			n.teammate = who;
			n.engine = engine;
			n.model = model;
			n.title = title;
			n.task = title;
			n.state = state;
			n.start = start;
			n.end = end;
			n.cost_usd = cost;
			n.status_word = word;
			n.rounds = rounds;
			n.flow_run = "f1";
			n.report = "## Summary\n" + title + " done.\n## Files changed\nsrc/api/orders.go\n## Risks\nnone\n## Open questions\nnone\nSTATUS: " + (word.empty() ? "READY" : word);
			n.context = "You are one step (\"" + id + "\") of the flow \"feature\"…\n## Goal of the flow\nAdd order export\n## Your task\n" + title;
			return &n;
		};
		node("root", "session", "maestro", "claude", "", "Add CSV export to orders", flow::NodeState::Running, t0, 0, 0, "", 1);
		node("plan", "step", "maestro", "claude", "claude-opus-5-5", "Plan the export", flow::NodeState::Done, t0 + 10, t0 + 140, 0.21, "READY", 1);
		node("plan:codex", "branch", "fixo", "codex", "gpt-5", "Implement (Codex)", flow::NodeState::Done, t0 + 150, t0 + 560, 0.38, "READY", 1);
		node("plan:claude", "branch", "fixo", "claude", "claude-sonnet-5-5", "Implement (Claude)", flow::NodeState::Done, t0 + 150, t0 + 610, 0.44, "READY", 1);
		node("implement", "judge", "revi", "claude", "claude-fable-5-2", "Merge: the judge picked codex", flow::NodeState::Done, t0 + 620, t0 + 700, 0.12, "READY", 2)->note = "chose codex";
		node("review", "step", "revi", "codex", "astra", "Review the change", flow::NodeState::Running, t0 + 710, 0, 0.29, "CHANGES_REQUESTED", 2)->wait = "";
		g.link("root", "plan", "spawned-by");
		g.link("plan", "plan:codex", "handoff-after");
		g.link("plan", "plan:claude", "handoff-after");
		g.link("plan:codex", "implement", "handoff-after");
		g.link("plan:claude", "implement", "handoff-after");
		g.link("implement", "review", "handoff-after");
		g.link("review", "implement", "review-of", "review \xC3\x97" "2");
		if (what == "demo-bubble") {
			// a delegated teammate's bubble in the session in front: Revi on Codex with model astra
			if (session::AgentView* v = app_.sessions().focus_view()) {
				session::Conversation& conv = v->session().conversation();
				conv.add_user("Implement the CSV export, then have it reviewed on Codex (astra).");
				conv.apply_line(R"({"type":"assistant","message":{"id":"m1","role":"assistant","content":[{"type":"text","text":"I'll implement it, then hand the review to Revi on Codex."}]}})");
				conv.apply_line(R"({"type":"assistant","message":{"id":"m2","role":"assistant","content":[{"type":"tool_use","id":"toolu_dlg1","name":"mcp__plugin_odin_odin__delegate","input":{"teammate":"revi","task":"Review the CSV export change"}}]}})");
				engine::Event e;
				e.kind = engine::Event::Kind::TaskStarted;
				e.id = "dlg-d1";
				e.tool_id = "toolu_dlg1";
				e.name = "on Codex \xC2\xB7 astra \xC2\xB7 Review the CSV export change";
				e.agent_type = "revi";
				e.background = true;
				conv.apply(e);
				e.kind = engine::Event::Kind::TaskEnded;
				e.text = "approved";
				conv.apply(e);
				conv.apply_line(R"({"type":"user","message":{"role":"user","content":[{"type":"tool_result","tool_use_id":"toolu_dlg1","content":"revi on Codex (astra) finished (2m 10s, $0.29).\nSTATUS: APPROVED"}]}})");
				conv.add_report("toolu_dlg1",
					"## Summary\nReviewed the CSV export: quoting and the header row are right, the streaming writer flushes per 500 rows.\n"
					"## Files changed\nnone\n## Risks\nLarge exports hold one DB cursor open.\n## Open questions\nnone\nSTATUS: APPROVED",
					false, "revi", "on Codex \xC2\xB7 astra \xC2\xB7 Review the CSV export change");
				if (v->session().on_changed) v->session().on_changed();
			}
			return;
		}
		// into the orchestrator's graphs through a file (as a saved session reads back)
		std::error_code ec;
		fs::create_directories(graphs_dir(), ec);
		Json j = flow::to_json(g);
		files::write(flow::graph_file(graphs_dir(), session), j.dump());
		// a fresh orchestrator reads it (running nodes read back as stopped: keep them running for the picture)
		orch_ = std::make_unique<flow::Orchestrator>(*host_, graphs_dir());
		if (const flow::Graph* back = orch_->graph(session)) {
			auto& gg = const_cast<flow::Graph&>(*back);
			for (auto& n : gg.nodes) {
				if (n.id == "review" || n.id == "root") {
					n.state = flow::NodeState::Running;
					n.note.clear();
				}
			}
			++gg.revision;
		}
		open(session);
		view_->select("review", true);
		return;
	}
	if (what == "demo-subagents" || what == "demo-bots") {
		// demo-subagents: a Maestro session with 11 general-purpose background subagents (some running);
		// demo-bots: bots (Revi on Antigravity, Fixo on Codex) delegated to next to a subagent
		const std::string session = session_for_flow().empty() ? std::string("demo-session") : session_for_flow();
		flow::Graph g;
		g.session = session;
		const int64_t t0 = epoch() - 900;
		std::set<std::string> running;
		auto node = [&](const std::string& id, const std::string& kind, const std::string& who, const std::string& engine, const std::string& model,
						const std::string& task, flow::NodeState state, int64_t start, int64_t end, double cost) -> flow::Node& {
			flow::Node& n = g.upsert(id);
			n.kind = kind;
			n.teammate = who;
			n.engine = engine;
			n.model = model;
			n.title = one_line(task, 80);
			n.task = task;
			n.state = state;
			n.start = start;
			n.end = end;
			n.cost_usd = cost;
			n.rounds = 1;
			if (state == flow::NodeState::Running || state == flow::NodeState::Waiting) running.insert(id);
			if (id != "root") g.link("root", id, "spawned-by");
			return n;
		};
		node("root", "session", "maestro", "claude", "claude-opus-5-5", "Odin polish pass", flow::NodeState::Running, t0, 0, 0).session = session;
		if (what == "demo-subagents") {
			static const char* const tasks[] = { "Fix teammate engine/model editing", "Flow view: team strip and node titles", "Audit the board's Flow tab for idle CPU",
				"Investigate the Windows build warnings in flow_view", "Rename agents to bots in the remaining UI strings", "Review the permission prompt forwarding",
				"Write unit tests for the strip state mapping", "Check dark mode contrast of the session cards", "Find where subagent titles are set",
				"Update docs/flows.md for the team strip", "Profile the graph layout with 200 nodes" };
			for (size_t i = 0; i < std::size(tasks); ++i) {
				const flow::NodeState st = i < 4 ? flow::NodeState::Running : i == 6 ? flow::NodeState::Failed : flow::NodeState::Done;
				node(std::format("sa:{}", i + 1), "background", "general-purpose", "claude", "", tasks[i], st, t0 + 20 + static_cast<int64_t>(i) * 30,
					st == flow::NodeState::Running ? 0 : t0 + 300 + static_cast<int64_t>(i) * 40, 0.0);
			}
		} else {
			node("d1", "delegation", "revi", "agy", "gemini-low", "Review the CSV export change before it merges", flow::NodeState::Running, t0 + 60, 0, 0.12);
			node("d2", "delegation", "fixo", "codex", "gpt-5", "Fix the failing orders export test", flow::NodeState::Done, t0 + 30, t0 + 400, 0.31).status_word = "READY";
			node("sa:1", "background", "general-purpose", "claude", "", "Find where the CSV writer flushes its buffer", flow::NodeState::Done, t0 + 10, t0 + 90, 0.0);
			node("sa:2", "subagent", "odin:testa", "claude", "", "Run the export tests on a large fixture", flow::NodeState::Running, t0 + 420, 0, 0.0);
		}
		std::error_code ec;
		fs::create_directories(graphs_dir(), ec);
		files::write(flow::graph_file(graphs_dir(), session), flow::to_json(g).dump());
		orch_ = std::make_unique<flow::Orchestrator>(*host_, graphs_dir());
		if (const flow::Graph* back = orch_->graph(session)) {
			auto& gg = const_cast<flow::Graph&>(*back);
			for (auto& n : gg.nodes) {
				if (running.count(n.id)) {
					n.state = flow::NodeState::Running;
					n.end = 0;
					n.note.clear();
				}
			}
			++gg.revision;
		}
		open(session);
		return;
	}
	if (what.starts_with("strip:") && view_) {
		// strip:fold / strip:unfold / strip:dump / strip:<bot id> (a click on its chip)
		const std::string arg = what.substr(6);
		if (arg == "fold" || arg == "unfold") {
			view_->set_strip_collapsed(arg == "fold");
			if (view_->on_strip_collapsed) view_->on_strip_collapsed(arg == "fold");
		} else if (arg == "dump") {
			std::fprintf(stderr, "[test] strip %s\n", view_->strip_text().c_str());
		} else {
			view_->click_bot(arg);
			std::fprintf(stderr, "[test] strip click %s -> selected %s\n", arg.c_str(), view_->selected().c_str());
		}
		return;
	}
	if (what.starts_with("delegate:")) {
		// delegate:<teammate>|<task>, from the session in front (as its MCP call would)
		const std::string spec = what.substr(9);
		const size_t bar = spec.find('|');
		session::AgentView* v = app_.sessions().focus_view();
		Json params = Json::object({ { "teammate", Json(spec.substr(0, bar)) }, { "task", Json(bar == std::string::npos ? std::string("say hello") : spec.substr(bar + 1)) },
			{ "session", Json(v ? v->key() : std::string()) }, { "cwd", Json(v ? files::generic(v->session().cwd()) : std::string()) } });
		dispatch("delegate", params, [](Json r) { std::fprintf(stderr, "[test] delegate: %s\n", r.dump().c_str()); });
		return;
	}
	if (what == "prompts") {
		// every session's prompts (own / shown for another), the inbox, the status bar, the delegations
		for (session::AgentView* v : app_.sessions().open_views()) {
			const session::Conversation& c = v->session().conversation();
			std::fprintf(stderr, "[test] session %s engine=%s bg=%d state=%d pending=%zu forwarded=%zu\n", v->key().c_str(), v->session().engine_id().c_str(),
				app_.sessions().is_background(v->key()) ? 1 : 0, static_cast<int>(v->session().state()), c.pending_approvals(), c.pending_approvals(true) - c.pending_approvals());
			for (size_t i = 0; i < c.size(); ++i) {
				const session::Block& b = c.blocks()[i];
				if (b.kind != session::Block::Kind::Approval) continue;
				std::fprintf(stderr, "[test]   card %zu tool=%s arg=\"%s\" answer=%d agent=%s agent_id=%s task=\"%s\" forward=%s/%s acp_always=%d\n", i, b.tool_name.c_str(),
					one_line(b.tool_arg, 80).c_str(), static_cast<int>(b.answer), b.agent.c_str(), b.agent_id.c_str(), b.agent_task.c_str(), b.forward_key.c_str(),
					b.forward_id.c_str(), b.acp_always ? 1 : 0);
			}
		}
		for (const inbox::Item& it : app_.inbox().items()) std::fprintf(stderr, "[test] inbox %s kind=%s who=%s title=\"%s\"\n", it.id.c_str(), it.kind.c_str(), it.who.c_str(), it.title.c_str());
		std::fprintf(stderr, "[test] statusbar \"%s\"\n", app_.status_bar().claude_text().c_str());
		for (int i = 1; i < 100; ++i) {
			const flow::Delegation* d = orch_->delegation(std::format("d{}", i));
			if (!d) break;
			std::fprintf(stderr, "[test] delegation %s done=%d state=%s step=\"%s\" callee=%s\n", d->id.c_str(), d->done ? 1 : 0, flow::state_key(d->outcome.state),
				one_line(d->step, 100).c_str(), d->callee.c_str());
			if (d->done) std::fprintf(stderr, "[test] report %s:\n%s\n", d->id.c_str(), flow::outcome_text(d->outcome).c_str());
		}
		return;
	}
	if (what.starts_with("answer:")) {
		// answer:<allow|always|deny>: the first card waiting in the session in front (a delegated
		// teammate's, shown in its bubble, first), as its button would
		const std::string how = what.substr(7);
		const session::Block::Answer a = how == "deny" ? session::Block::Answer::Denied : how == "always" ? session::Block::Answer::AlwaysAllowed : session::Block::Answer::Allowed;
		session::AgentView* v = app_.sessions().focus_view();
		if (!v) return;
		const session::Conversation& c = v->session().conversation();
		int pick = -1;
		for (size_t i = 0; i < c.size() && pick < 0; ++i) {
			const session::Block& b = c.blocks()[i];
			if (b.kind == session::Block::Kind::Approval && b.answer == session::Block::Answer::Pending && !b.forward_key.empty()) pick = static_cast<int>(i);
		}
		for (size_t i = 0; i < c.size() && pick < 0; ++i) {
			const session::Block& b = c.blocks()[i];
			if (b.kind == session::Block::Kind::Approval && b.answer == session::Block::Answer::Pending) pick = static_cast<int>(i);
		}
		std::fprintf(stderr, "[test] answer %s card %d\n", how.c_str(), pick);
		if (pick >= 0) {
			const session::Block& b = c.blocks()[static_cast<size_t>(pick)];
			// "Always allow…" confirmed in the rule editor: an ACP agent's allow_always
			v->session().answer(static_cast<size_t>(pick), a == session::Block::Answer::AlwaysAllowed && !b.acp_always ? session::Block::Answer::Allowed : a);
		}
		return;
	}
	if (what.starts_with("run:")) {
		// run:<flow>|<task>, from the session in front (as "/flow <flow> <task>" in its composer)
		std::string spec = what.substr(4);
		// run:<flow>|@<file>: the task read from that file (commas and all)
		if (const size_t at = spec.find("|@"); at != std::string::npos) {
			std::string task;
			if (files::read(spec.substr(at + 2), task)) spec = spec.substr(0, at + 1) + one_line(task, 2000);
		}
		const size_t bar = spec.find('|');
		session::AgentView* v = app_.sessions().focus_view();
		std::fprintf(stderr, "[test] run %s\n", spec.c_str());
		if (v) run_from_chat(v->key(), spec.substr(0, bar) + " " + (bar == std::string::npos ? std::string() : spec.substr(bar + 1)));
		return;
	}
	if (what == "focus") {
		// the first session the user opened (not a background one) in front, its chat at the bottom
		for (session::AgentView* v : app_.sessions().open_views()) {
			if (app_.sessions().is_background(v->key())) continue;
			if (app_.board().is_open()) app_.board().close();
			app_.sessions().open_session(v->key());
			break;
		}
		return;
	}
	if (what.starts_with("sendfile:")) {
		// sendfile:<path>, the file's text as a message from the user to the session in front (commas and all)
		std::string text;
		session::AgentView* v = app_.sessions().focus_view();
		if (v && files::read(what.substr(9), text)) v->session().send(text);
		return;
	}
	if (what.starts_with("send:")) {
		// send:<text>, a message from the user to the session in front
		if (session::AgentView* v = app_.sessions().focus_view()) v->session().send(what.substr(5));
		return;
	}
	if (what == "auto") {
		// every 3 s: answer what waits ("allow"), a delegated teammate's card in its caller's chat first
		std::weak_ptr<bool> alive = alive_;
		auto_seen_busy_ = false; // flowwait waits for what starts from here
		auto_timer_.start(3.0, true, [this, alive] {
			const auto a = alive.lock();
			if (!a || !*a) return;
			if (busy_now()) auto_seen_busy_ = true;
			bool done = false;
			for (int pass = 0; pass < 2 && !done; ++pass) {
				for (session::AgentView* v : app_.sessions().open_views()) {
					const session::Conversation& c = v->session().conversation();
					for (size_t i = 0; i < c.size(); ++i) {
						const session::Block& b = c.blocks()[i];
						if (b.kind != session::Block::Kind::Approval || b.answer != session::Block::Answer::Pending) continue;
						if ((pass == 0) == b.forward_key.empty()) continue;
						std::fprintf(stderr, "[auto] %ld allow %s \"%s\" in %s (%s) agent=%s forwarded_from=%s\n", static_cast<long>(std::time(nullptr)), b.tool_name.c_str(),
							one_line(b.tool_arg, 100).c_str(), v->key().c_str(), v->session().engine_id().c_str(), b.agent.c_str(), b.forward_key.c_str());
						v->session().answer(i, session::Block::Answer::Allowed);
						done = true;
						break;
					}
					if (done) break;
				}
			}
		});
		return;
	}
	if (what.starts_with("jump:")) {
		std::fprintf(stderr, "[test] jump %s -> %d\n", what.substr(5).c_str(), jump_to_prompt(what.substr(5)) ? 1 : 0);
		return;
	}
	if (what.starts_with("select:") && view_) view_->select(what.substr(7), true);
	else if (what == "dump") {
		for (const auto& [k, g] : orch_->graphs()) std::fprintf(stderr, "flow graph %s: %zu nodes, %zu edges\n", k.c_str(), g.nodes.size(), g.edges.size());
	}
}

} // namespace ed
