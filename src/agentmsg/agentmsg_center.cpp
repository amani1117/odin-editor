#include "agentmsg/agentmsg_center.hpp"

#include "agentmsg/agentmsg_tools.hpp"
#include "app/editor_app.hpp"
#include "board/board.hpp"
#include "session/agent_view.hpp"
#include "session/sessions.hpp"
#include "core/config.hpp"
#include "core/files.hpp"
#include "core/toast.hpp"
#include "core/ui_kit.hpp"
#include "engine/engine.hpp"
#include "flow/flow_center.hpp"
#include "inbox/inbox.hpp"
#include "team/team.hpp"
#include "workspace/workspace.hpp"

#include <algorithm>
#include <chrono>
#include <ctime>
#include <format>
#include <set>

namespace ed {

using namespace agentmsg;

namespace {

int64_t epoch() { return std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count(); }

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

std::string lower(std::string s) {
	for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
	return s;
}

std::string clock_text(int64_t t) {
	const std::time_t tt = static_cast<std::time_t>(t);
	std::tm tm{};
#ifdef _WIN32
	localtime_s(&tm, &tt);
#else
	localtime_r(&tt, &tm);
#endif
	return std::format("{:02}:{:02}", tm.tm_hour, tm.tm_min);
}

std::string ago(int64_t t, int64_t now) {
	const int64_t d = std::max<int64_t>(0, now - t);
	if (d < 60) return "now";
	if (d < 3600) return std::format("{}m", d / 60);
	if (d < 86400) return std::format("{}h", d / 3600);
	return std::format("{}d", d / 86400);
}

RichList::Seg seg(std::string text, RichList::Tone tone = RichList::Tone::Text) {
	RichList::Seg s;
	s.text = std::move(text);
	s.tone = tone;
	return s;
}

RichList::Seg button(const std::string& action, const std::string& text, const std::string& tip = {}) {
	RichList::Seg s = seg(text, RichList::Tone::Text);
	s.action = action;
	s.right = true;
	s.size = -1.0f;
	s.tip = tip;
	return s;
}

RichList::Seg chip(const std::string& text, RichList::Tone tone) {
	RichList::Seg s = seg(text, tone);
	s.chip = true;
	s.size = -1.0f;
	return s;
}

RichList::Icon icon_of(ItemState s) {
	switch (s) {
	case ItemState::Queued: return RichList::Icon::Created;
	case ItemState::Running: return RichList::Icon::Running;
	case ItemState::Paused: return RichList::Icon::Pending;
	case ItemState::Done: return RichList::Icon::Passed;
	case ItemState::Failed: return RichList::Icon::Failed;
	case ItemState::Cancelled: return RichList::Icon::Canceled;
	}
	return RichList::Icon::Created;
}

// a teammate's engine / model ("Codex · astra"), "" on the default engine with its default model
std::string runs_on(const std::string& engine, const std::string& model) {
	if (engine.empty() && model.empty()) return {};
	std::string out = engine.empty() ? std::string() : engine::Registry::get().short_name(engine);
	if (!model.empty()) out += (out.empty() ? "" : " \xC2\xB7 ") + model;
	return out;
}

} // namespace

// ---------------------------------------------------------------------------
//  The host: real sessions, flow's delegation path
// ---------------------------------------------------------------------------

class AgentMessages::AppHost : public Router::Host {
public:
	explicit AppHost(AgentMessages& c) : c_(c), app_(c.app_) {}

	// screenshots / demos: nothing is launched, the session in front plays every live one
	bool dry = false;
	int dry_runs = 0;

	std::string teammate_of(const std::string& session) const {
		const session::SessionRecord* r = app_.sessions().find_record(session);
		const std::string agent = r ? r->agent : std::string();
		if (agent.empty()) return app_.team().maestro().id;
		const team::Teammate* t = app_.team().find(agent);
		return t ? t->id : agent;
	}

	std::vector<Live> live_sessions(const std::string& teammate) override {
		std::vector<Live> out;
		for (session::AgentView* v : app_.sessions().open_views()) {
			const std::string key = v->key();
			if (teammate_of(key) != teammate) continue;
			session::AgentSession& s = v->session();
			const auto st = s.state();
			if (dry) {
				out.push_back({ key, st != session::AgentSession::State::Working });
				continue;
			}
			if (st == session::AgentSession::State::Exited || !s.running()) continue;
			bool idle = st == session::AgentSession::State::Idle && !v->paused() && s.pending_approvals() == 0;
			// a delegation still being judged (its report): not interrupted by a new turn
			if (const flow::Delegation* d = app_.flows().orchestrator().delegation_of_session(key); d && !d->done) idle = false;
			out.push_back({ key, idle });
		}
		return out;
	}

	bool deliver(const std::string& session, const std::string& text) override {
		session::AgentView* v = app_.sessions().session_view(session);
		if (!v) return false;
		if (dry) {
			v->session().conversation().add_user(text);
			if (v->session().on_changed) v->session().on_changed();
			return true;
		}
		return v->session().send(text);
	}

	bool known(const std::string& teammate) override {
		const team::Teammate* t = app_.team().find(teammate);
		return t && t->enabled;
	}

	std::string roster() override {
		std::string ids;
		for (const auto& m : app_.team().members()) {
			if (m.enabled) ids += (ids.empty() ? "" : ", ") + m.id;
		}
		return ids;
	}

	std::string name_of(const std::string& teammate) override {
		if (teammate == "user") return "You";
		const team::Teammate* t = app_.team().find(teammate);
		return t ? t->name : teammate;
	}

	std::string start(const QueueItem& item, const std::string& prompt, std::string& error) override {
		if (dry) return std::format("demo-{}", ++dry_runs);
		// flow's own `delegate` (its engine / model resolution, the bubble, the graph, the approval path)
		Json params = Json::object({ { "teammate", item.owner }, { "task", prompt } });
		if (!item.from_session.empty()) params.set("session", item.from_session);
		std::string cwd = item.cwd;
		if (cwd.empty()) cwd = files::generic(app_.workspace().current_root());
		params.set("worktree", cwd);
		params.set("cwd", cwd);
		if (!item.engine.empty()) params.set("engine", item.engine);
		if (!item.model.empty()) params.set("model", item.model);
		if (!item.files.empty()) {
			Json f = Json::array();
			for (const auto& p : item.files) f.push(p);
			params.set("files", std::move(f));
		}
		params.set("context", std::format("This task came {} ({}). Other bots: message_agent / reply / inbox_agent / queue_task.",
								   item.message.empty() ? "from a bot's queue" : "as a message", item.id));
		Json answer;
		bool answered = false;
		app_.flows().dispatch("delegate", params, [&](Json r) {
			answer = std::move(r);
			answered = true;
		});
		const std::string run = answered ? answer["result"]["id"].as_string() : std::string();
		if (run.empty()) {
			error = answered ? answer["result"]["text"].as_string() : std::string("the delegation did not answer");
			return {};
		}
		std::weak_ptr<bool> alive = c_.alive_;
		app_.flows().orchestrator().when_done(run, [this, alive, run](const flow::Delegation& d) {
			const flow::Outcome o = d.outcome;
			post_ui([this, alive, run, o] {
				const auto a = alive.lock();
				if (!a || !*a) return;
				const bool stopped = o.state == flow::NodeState::Stopped;
				const bool failed = !stopped && o.state != flow::NodeState::Done;
				c_.router_->finished(run, o.report.empty() ? flow::outcome_text(o) : o.report, failed, stopped, o.note);
			});
		});
		return run;
	}

	void stop(const QueueItem& item) override {
		if (dry || item.run.empty()) return;
		app_.flows().orchestrator().cancel_delegation(item.run);
	}

	std::string session_of_run(const std::string& run) override {
		if (dry) return {};
		const flow::Delegation* d = app_.flows().orchestrator().delegation(run);
		return d ? d->callee : std::string();
	}

	std::optional<std::string> trigger_of(const std::string& session) override {
		session::AgentView* v = app_.sessions().session_view(session);
		if (!v) return std::nullopt;
		const session::Conversation& conv = v->session().conversation();
		for (size_t i = conv.size(); i-- > 0;) {
			const session::Block& b = conv.blocks()[i];
			if (b.kind != session::Block::Kind::User) continue;
			const std::string id = trigger_in(std::string_view(b.text).substr(0, 4000));
			if (!id.empty()) return id;
			return std::nullopt; // its last turn carries none: what the router delivered there last
		}
		return std::nullopt;
	}

	void ask_more(const std::string& thread, const std::string& why, std::function<void(bool)> answer) override {
		Inbox::Approval a;
		const auto msgs = c_.router_->thread(thread);
		a.session = msgs.empty() ? std::string() : msgs.back()->from_session;
		a.title = "Bots keep messaging each other";
		std::string body = why + "\n\nThe conversation so far:\n";
		for (const Message* m : msgs) {
			if (m->state == MsgState::Blocked) continue;
			body += std::format("- {} \xE2\x86\x92 {}: {}\n", name_of(m->from), name_of(m->to), one_line(m->text, 140));
		}
		body += "\nLet them go on (more messages in this conversation), or stop it here.";
		a.body = body;
		a.actions = { "Let them go on", "Stop" };
		a.timeout_s = 24 * 3600;
		std::weak_ptr<bool> alive = c_.alive_;
		a.reply = [alive, answer](Json response) {
			post_ui([alive, answer, response] {
				const auto live = alive.lock();
				if (!live || !*live) return;
				answer(response["result"]["text"].as_string().find("Let them go on") != std::string::npos);
			});
		};
		app_.inbox().request_approval(std::move(a));
	}

	void changed() override { c_.changed(); }
	void thread_changed(const std::string& thread) override { c_.render_thread(thread); }
	int64_t now() override { return epoch(); }

private:
	AgentMessages& c_;
	EditorApp& app_;
};

// ---------------------------------------------------------------------------
//  The module
// ---------------------------------------------------------------------------

AgentMessages::AgentMessages(EditorApp& app) : Module(app) {}

AgentMessages::~AgentMessages() { *alive_ = false; }

void AgentMessages::init() {
	host_ = std::make_unique<AppHost>(*this);
	router_ = std::make_unique<Router>(*host_, files::config_dir() / "queues");
	Limits l;
	const Config& cfg = app_.config();
	l.concurrency = cfg.agents_queue_concurrency;
	l.max_depth = cfg.agents_max_depth;
	l.per_thread = cfg.agents_per_thread;
	l.per_minute = cfg.agents_per_minute;
	l.ping_pong = cfg.agents_ping_pong;
	router_->set_limits(l);
	router_->load();
	changed();
	app_.commands().add("agents.queues", "Bots: Show the Queues (each bot's waiting tasks)", "", [this] { open_queue({}); });
	app_.commands().add("agents.queue_task", "Bots: Queue a Task for a Bot\xE2\x80\xA6", "", [this] { add_task(); });
	app_.sessions().on_activity([this] { schedule_pump(); });
	// what waits for an idle session, the sessions of starting tasks: looked at now and then
	std::weak_ptr<bool> alive = alive_;
	pump_timer_.start(2.0, true, [this, alive] {
		if (const auto a = alive.lock(); a && *a) router_->pump();
	});
	schedule_pump();
}

void AgentMessages::shutdown() {
	*alive_ = false;
	pump_timer_.cancel();
	refresh_timer_.cancel();
}

void AgentMessages::schedule_pump() {
	if (refresh_timer_.active()) return;
	std::weak_ptr<bool> alive = alive_;
	refresh_timer_.start(0.3, false, [this, alive] {
		if (const auto a = alive.lock(); a && *a) router_->pump();
	});
}

size_t AgentMessages::pending(const std::string& teammate) const { return router_ ? router_->store().pending(teammate) : 0; }

size_t AgentMessages::pending_total() const {
	if (!router_) return 0;
	size_t n = 0;
	for (const auto& [who, q] : router_->store().queues()) {
		(void)q;
		n += router_->store().pending(who);
	}
	return n;
}

void AgentMessages::changed() {
	fill();
	// TEAM's counts (the sidebar rows)
	std::map<std::string, size_t> counts;
	for (const auto& [who, q] : router_->store().queues()) {
		(void)q;
		if (const size_t n = router_->store().pending(who)) counts[who] = n;
	}
	app_.team().set_queue_counts(std::move(counts));
	for (const auto& fn : listeners_) fn();
}

// ---------------------------------------------------------------------------
//  The MCP tools
// ---------------------------------------------------------------------------

bool AgentMessages::dispatch(const std::string& method, const Json& params, ipc::Server::Reply reply) {
	if (!is_tool(method)) return false;
	auto text = [](const std::string& t, bool error = false) { return Json::object({ { "result", Json::object({ { "text", t }, { "is_error", error } }) } }); };
	const std::string session = app_.sessions().resolve_session(params["session"].as_string(), fs::path(params["cwd"].as_string()));
	const std::string me = session.empty() ? app_.team().maestro().id : host_->teammate_of(session);
	std::string cwd = session.empty() ? std::string() : files::generic(app_.sessions().session_folder(session));
	if (cwd.empty()) cwd = params["cwd"].as_string();
	std::string mode = "default";
	if (session::AgentView* v = app_.sessions().session_view(session)) mode = v->session().permission_mode();
	// a teammate by id, agent type ("odin:revi") or name, any case
	auto resolve = [this](const std::string& who) -> std::string {
		if (const team::Teammate* t = app_.team().find(who)) return t->id;
		for (const auto& m : app_.team().members()) {
			if (lower(m.name) == lower(who) || lower(m.id) == lower(who)) return m.id;
		}
		return who;
	};
	std::string error;
	if (method == "message_agent") {
		std::vector<std::string> files;
		for (const Json& f : params["files"].items()) {
			if (f.is_string()) files.push_back(f.as_string());
		}
		const std::string to = resolve(params["to"].as_string());
		const auto sent = router_->send(session, me, to, params["text"].as_string(), files, params["expect_reply"].as_bool(false), cwd, mode, error);
		if (!sent) {
			reply(text(error, true));
			return true;
		}
		const std::string name = host_->name_of(to);
		std::string t;
		if (sent->route == "session") t = std::format("Sent {} to {}: delivered into its running session.", sent->id, name);
		else if (sent->route == "held") t = std::format("Sent {} to {}: its session is busy; it gets the message when its turn ends.", sent->id, name);
		else {
			const team::Teammate* tm = app_.team().find(to);
			const std::string on = tm ? runs_on(tm->engine, tm->model) : std::string();
			t = std::format("Sent {} to {}: no session of it runs, so it waits in its queue as {}; a session starts for it{} when {} is free.", sent->id, name,
				sent->item, on.empty() ? "" : " (on " + on + ")", name);
		}
		if (params["expect_reply"].as_bool(false)) t += " Its answer comes back to you as a turn of this session.";
		reply(text(t));
		return true;
	}
	if (method == "reply") {
		const auto sent = router_->reply(session, me, params["message_id"].as_string(), params["text"].as_string(), error);
		if (!sent) reply(text(error, true));
		else
			reply(text(std::format("Answered as {} ({}).", sent->id,
				sent->route == "session" ? "delivered" : sent->route == "held" ? "they get it when their turn ends" : "queued: " + sent->item)));
		return true;
	}
	if (method == "inbox_agent") {
		reply(text(router_->inbox_text(me, session)));
		return true;
	}
	if (method == "queue_task") {
		const auto p = priority_from(params["priority"].as_string());
		if (!p) {
			reply(text("priority: low, normal, high or urgent", true));
			return true;
		}
		const std::string to = resolve(params["to"].as_string());
		const std::string id = router_->queue_task(session, me, to, params["task"].as_string(), *p, params["after"].as_string(), cwd, mode, error);
		if (id.empty()) {
			reply(text(error, true));
			return true;
		}
		const QueueItem* i = router_->store().find(id);
		const size_t pending = router_->store().pending(to);
		reply(text(std::format("Queued {} for {} ({}; {} in its queue). queue_status follows it.", id, host_->name_of(to),
			i ? std::string(state_key(i->state)) : std::string("queued"), pending)));
		return true;
	}
	if (method == "queue_status") {
		const std::string who = params["teammate"].as_string();
		reply(text(router_->status_text(who.empty() ? std::string() : resolve(who))));
		return true;
	}
	return false;
}

// ---------------------------------------------------------------------------
//  The chat: a thread between teammates as one compact card
// ---------------------------------------------------------------------------

void AgentMessages::render_thread(const std::string& thread) {
	const auto msgs = router_->thread(thread);
	if (msgs.empty()) return;
	const Message& first = *msgs.front();
	std::string md;
	std::set<std::string> sessions;
	for (const Message* m : msgs) {
		if (!m->from_session.empty()) sessions.insert(m->from_session);
		if (!m->to_session.empty()) sessions.insert(m->to_session);
		std::string state;
		switch (m->state) {
		case MsgState::Held: state = "waits for its turn to end"; break;
		case MsgState::Delivered: state = "delivered"; break;
		case MsgState::Queued: state = "in its queue (" + m->item + ")"; break;
		case MsgState::Replied: state = "answered"; break;
		case MsgState::Blocked: state = "\xE2\x9B\x94 not sent"; break;
		case MsgState::Failed: state = "failed"; break;
		}
		md += std::format("**{} \xE2\x86\x92 {}** \xC2\xB7 {}{} \xC2\xB7 _{}_\n\n", host_->name_of(m->from), host_->name_of(m->to), clock_text(m->created),
			m->reply_to.empty() ? "" : " \xC2\xB7 \xE2\x86\xA9 reply", state);
		std::string body = m->text;
		if (body.size() > 700) body = one_line(body, 700);
		md += body + "\n\n";
		if (!m->files.empty()) {
			md += "Files:";
			for (const auto& f : m->files) md += " `" + f + "`";
			md += "\n\n";
		}
		if (!m->note.empty()) md += "_" + m->note + "_\n\n";
	}
	const std::string title = std::format("\xE2\x9C\x89 {} \xE2\x86\x92 {}: {}", host_->name_of(first.from), host_->name_of(first.to), one_line(first.text, 60));
	const std::string tool = "amsg-" + thread;
	for (const std::string& s : sessions) {
		session::AgentView* v = app_.sessions().session_view(s);
		if (!v) continue;
		session::Conversation& conv = v->session().conversation();
		bool found = false;
		for (size_t i = 0; i < conv.size(); ++i) {
			session::Block& b = conv.block(i);
			if (b.kind != session::Block::Kind::Text || b.tool_id != "report-" + tool) continue;
			b.text = md;
			b.agent_task = title;
			b.state = msgs.back()->state == MsgState::Blocked || msgs.back()->state == MsgState::Failed ? session::Block::State::Failed : session::Block::State::Done;
			++b.revision;
			found = true;
		}
		if (!found) conv.add_report(tool, md, false, first.from, title);
		if (v->session().on_changed) v->session().on_changed();
	}
}

// ---------------------------------------------------------------------------
//  The Queue view (the Agents Board's Queue tab)
// ---------------------------------------------------------------------------

namespace {
enum : uintptr_t { kFilter = 1, kPause, kClear, kAdd };
}

void AgentMessages::build_view(Rid parent) {
	if (root_ != R_INVALID_ID || parent == R_INVALID_ID) return;
	const std::string xml = R"x(<VBox Spacing="6" Slot.Fill="1" Slot.Padding="12,8,10,8">
		<HBox Spacing="8">
			<Button Name="q.filter" Style="Flat" Class="pill" Slot.VAlign="Center" Tooltip="Whose queue">Every teammate ▾</Button>
			<Label Name="q.summary" Class="dim" FontSize="12" Slot.VAlign="Center"/>
			<Spacer Slot.Fill="1"/>
			<Label Class="dim" FontSize="11" Slot.VAlign="Center">drag to reorder · onto another teammate to reassign</Label>
			<Button Name="q.pause" Style="Flat" Slot.VAlign="Center" Visibility="Collapsed" Tooltip="Nothing new starts from this queue">Pause queue</Button>
			<Button Name="q.clear" Style="Flat" Slot.VAlign="Center" Tooltip="Archive the finished tasks">Clear finished</Button>
			<Button Name="q.add" Style="Flat" Slot.VAlign="Center" Tooltip="Put a task in a bot's queue">Queue a task…</Button>
		</HBox>
		<VBox Name="q.list" Slot.Fill="1"/>
	</VBox>)x";
	root_ = Rwidget_create_from_xml(xml.c_str(), xml.size());
	if (root_ == R_INVALID_ID) return;
	Rwidget_add_child(parent, root_);
	Rslot_set_fill(root_, 1.0f);
	summary_ = Rwidget_find(root_, "q.summary");
	filter_btn_ = Rwidget_find(root_, "q.filter");
	pause_btn_ = Rwidget_find(root_, "q.pause");
	for (const auto& [name, what] : { std::pair{ "q.filter", kFilter }, std::pair{ "q.pause", kPause }, std::pair{ "q.clear", kClear }, std::pair{ "q.add", kAdd } }) {
		const Rid b = Rwidget_find(root_, name);
		if (b == R_INVALID_ID) continue;
		Rwidget_set_user_handle(b, reinterpret_cast<void*>(what));
		Rbutton_set_clicked_callback(b, [](Rid btn, void* ud) {
			auto* self = static_cast<AgentMessages*>(ud);
			const uintptr_t w = reinterpret_cast<uintptr_t>(Rwidget_get_user_handle(btn));
			std::weak_ptr<bool> alive = self->alive_;
			post_ui([self, alive, w] {
				const auto a = alive.lock();
				if (!a || !*a) return;
				if (w == kFilter) self->filter_menu();
				else if (w == kPause && !self->filter_.empty()) {
					const QueueFile* q = self->router_->store().find_queue(self->filter_);
					self->router_->pause_queue(self->filter_, !(q && q->paused));
				} else if (w == kClear) {
					const size_t n = self->router_->store().archive_finished(self->filter_);
					self->app_.status("{} finished task{} archived.", n, n == 1 ? "" : "s");
					self->changed();
				} else if (w == kAdd) self->add_task();
			});
		}, this);
	}
	list_ = std::make_unique<RichList>();
	list_->set_grouped(true);
	list_->set_empty_text("No task waits: bots' queues fill with queue_task and with messages to bots that do not run.");
	if (const Rid box = Rwidget_find(root_, "q.list"); box != R_INVALID_ID) {
		Rwidget_add_child(box, list_->widget());
		Rslot_set_fill(list_->widget(), 1.0f);
	}
	list_->on_action = [this](int index, const std::string& action) {
		if (index < 0 || static_cast<size_t>(index) >= list_->rows().size()) return;
		const std::string key = list_->rows()[static_cast<size_t>(index)].key;
		std::weak_ptr<bool> alive = alive_;
		post_ui([this, alive, key, action] {
			if (const auto a = alive.lock(); a && *a) act(key, action);
		});
	};
	list_->on_activate = [this](int index) {
		if (index < 0 || static_cast<size_t>(index) >= list_->rows().size()) return;
		const std::string key = list_->rows()[static_cast<size_t>(index)].key;
		post_ui([this, key] { act(key, "open"); });
	};
	list_->can_drag = [this](int index) {
		if (index < 0 || static_cast<size_t>(index) >= list_->rows().size()) return false;
		const QueueItem* i = router_->store().find(list_->rows()[static_cast<size_t>(index)].key);
		return i && !finished(i->state) && i->state != ItemState::Running;
	};
	list_->on_reorder = [this](int from, int to) {
		std::weak_ptr<bool> alive = alive_;
		post_ui([this, alive, from, to] {
			if (const auto a = alive.lock(); a && *a) on_reorder(from, to);
		});
	};
	fill();
}

void AgentMessages::fill() {
	if (!list_) return;
	const int64_t now = epoch();
	std::vector<RichList::Row> rows;
	size_t running = 0, waiting = 0;
	std::vector<std::string> order;
	// every teammate with something in its queue; the filtered one even when empty
	for (const auto& [who, q] : router_->store().queues()) {
		if (!filter_.empty() && who != filter_) continue;
		if (std::any_of(q.items.begin(), q.items.end(), [](const QueueItem& i) { return !i.archived; }) || who == filter_) order.push_back(who);
	}
	if (!filter_.empty() && std::find(order.begin(), order.end(), filter_) == order.end()) order.push_back(filter_);
	for (const std::string& who : order) {
		const QueueFile* q = router_->store().find_queue(who);
		const team::Teammate* t = app_.team().find(who);
		RichList::Row h;
		h.key = "h:" + who;
		h.header = true;
		RichList::Seg name = seg(t ? t->name : who, RichList::Tone::Dim);
		name.bold = true;
		h.line1.push_back(name);
		const std::string on = t ? runs_on(t->engine, t->model) : std::string();
		if (!on.empty()) h.line1.push_back(chip(on, RichList::Tone::Info));
		const size_t pend = router_->store().pending(who);
		h.line1.push_back(chip(std::format("{}", pend), pend ? RichList::Tone::Accent : RichList::Tone::Faint));
		if (q && q->paused) h.line1.push_back(chip("queue paused", RichList::Tone::Warning));
		h.line1.push_back(button("qpause:" + who, q && q->paused ? "Resume queue" : "Pause queue"));
		h.line1.push_back(button("qadd:" + who, "+ Task", "Queue a task for " + (t ? t->name : who)));
		rows.push_back(std::move(h));
		if (!q) continue;
		for (const QueueItem& i : q->items) {
			if (i.archived) continue;
			running += i.state == ItemState::Running;
			waiting += i.state == ItemState::Queued || i.state == ItemState::Paused;
			RichList::Row r;
			r.key = i.id;
			RichList::Seg grip = seg("\xE2\x8B\xAE\xE2\x8B\xAE", RichList::Tone::Faint);
			grip.tip = "Drag to reorder (onto another bot: reassign)";
			grip.width = 16.0f;
			if (finished(i.state) || i.state == ItemState::Running) grip.text = " ";
			r.line1.push_back(grip);
			RichList::Seg icon;
			icon.icon = icon_of(i.state);
			icon.tip = std::string(state_key(i.state));
			r.line1.push_back(icon);
			if (i.priority != Priority::Normal)
				r.line1.push_back(chip(std::string(priority_key(i.priority)), i.priority == Priority::Low ? RichList::Tone::Faint : i.priority == Priority::Urgent ? RichList::Tone::Danger : RichList::Tone::Warning));
			if (!i.message.empty()) r.line1.push_back(chip("\xE2\x9C\x89 message", RichList::Tone::Info));
			RichList::Seg task = seg(one_line(i.task, 200));
			task.fill = true;
			r.line1.push_back(task);
			RichList::Seg when = seg(ago(i.state == ItemState::Running ? i.started : finished(i.state) ? i.ended : i.created, now), RichList::Tone::Dim);
			when.right = true;
			when.size = -1.0f;
			r.line1.push_back(when);
			std::string meta = std::format("{} \xC2\xB7 from {} \xC2\xB7 owner {}", i.id, host_->name_of(i.from), host_->name_of(i.owner));
			if (const std::string o = runs_on(i.engine, i.model); !o.empty()) meta += " \xC2\xB7 on " + o;
			if (!i.after.empty()) meta += " \xC2\xB7 after " + i.after;
			RichList::Seg m = seg(meta, RichList::Tone::Dim);
			m.size = -1.0f;
			r.line2.push_back(m);
			std::string detail = !i.note.empty() ? i.note : finished(i.state) ? one_line(i.result, 160) : std::string();
			RichList::Seg d = seg(detail.empty() ? std::string() : "\xE2\x80\x94 " + detail, i.state == ItemState::Failed ? RichList::Tone::DangerDim : RichList::Tone::Faint);
			d.fill = true;
			d.size = -1.0f;
			r.line2.push_back(d);
			// the controls, right to left
			if (finished(i.state)) {
				r.line2.push_back(button("archive", "Archive"));
				if (i.state != ItemState::Done) r.line2.push_back(button("resume", "Retry"));
			} else {
				r.line2.push_back(button("cancel", "Cancel"));
				if (i.state == ItemState::Queued) r.line2.push_back(button("pause", "Pause"));
				if (i.state == ItemState::Paused) r.line2.push_back(button("resume", "Resume"));
				if (i.state != ItemState::Running) r.line2.push_back(button("reassign", "Reassign \xE2\x96\xBE"));
			}
			if (!i.session.empty()) r.line2.push_back(button("open", "Open"));
			rows.push_back(std::move(r));
		}
	}
	list_->set_rows(std::move(rows));
	const std::string who = filter_.empty() ? std::string("Every bot \xE2\x96\xBE") : host_->name_of(filter_) + " \xE2\x96\xBE";
	if (filter_btn_ != R_INVALID_ID) Rbutton_set_text(filter_btn_, who.c_str());
	set_text(summary_, std::format("{} running \xC2\xB7 {} waiting", running, waiting));
	if (pause_btn_ != R_INVALID_ID) {
		set_visible(pause_btn_, !filter_.empty());
		const QueueFile* q = filter_.empty() ? nullptr : router_->store().find_queue(filter_);
		Rbutton_set_text(pause_btn_, q && q->paused ? "Resume queue" : "Pause queue");
	}
}

void AgentMessages::act(const std::string& id, const std::string& action) {
	std::string error;
	if (action.starts_with("qpause:")) {
		const std::string who = action.substr(7);
		const QueueFile* q = router_->store().find_queue(who);
		router_->pause_queue(who, !(q && q->paused));
		return;
	}
	if (action.starts_with("qadd:")) {
		const std::string who = action.substr(5);
		const auto task = prompt_text(app_.window(), "Queue a task for " + host_->name_of(who), "The task", "");
		if (!task || task->empty()) return;
		const std::string cwd = files::generic(app_.workspace().current_root());
		if (router_->queue_task({}, "user", who, *task, Priority::Normal, {}, cwd, "default", error).empty()) app_.toast().show(Toast::Kind::Error, error);
		return;
	}
	const QueueItem* item = router_->store().find(id);
	if (!item) return;
	bool ok = true;
	if (action == "pause") ok = router_->pause(id, error);
	else if (action == "resume") ok = router_->resume(id, error);
	else if (action == "cancel") ok = router_->cancel(id, error);
	else if (action == "archive") ok = router_->archive(id, error);
	else if (action == "reassign") {
		reassign_menu(id);
		return;
	} else if (action == "open") {
		if (item->session.empty()) return;
		if (session::AgentView* v = app_.sessions().session_view(item->session)) {
			app_.board().close();
			app_.sessions().open_session(item->session);
			v->show();
		}
		return;
	}
	if (!ok) app_.toast().show(Toast::Kind::Error, error);
}

void AgentMessages::reassign_menu(const std::string& id) {
	const QueueItem* item = router_->store().find(id);
	if (!item) return;
	if (menu_ != R_INVALID_ID && Rwidget_is_valid(menu_)) Rwidget_destroy(menu_);
	menu_ = Rwidget_create(R_WIDGET_MENU);
	menu_actions_.clear();
	const std::string owner = item->owner;
	for (const auto& m : app_.team().members()) {
		if (!m.enabled || m.id == owner) continue;
		const std::string on = runs_on(m.engine, m.model);
		const std::string label = std::format("Reassign to {}{}", m.name, on.empty() ? "" : "  (" + on + ")");
		const Rid it = Rmenu_add_item(menu_, label.c_str());
		menu_actions_.push_back([this, id, to = m.id] {
			std::string error;
			if (!router_->reassign(id, to, error)) app_.toast().show(Toast::Kind::Error, error);
		});
		Rwidget_set_user_handle(it, reinterpret_cast<void*>(static_cast<uintptr_t>(menu_actions_.size())));
		Rmenu_item_set_clicked_callback(it, [](Rid w, void* ud) {
			auto* self = static_cast<AgentMessages*>(ud);
			const size_t i = reinterpret_cast<uintptr_t>(Rwidget_get_user_handle(w));
			if (i == 0 || i > self->menu_actions_.size()) return;
			auto fn = self->menu_actions_[i - 1];
			post_ui([fn] { fn(); });
		}, this);
	}
	float x = 0, y = 0, w = 0, h = 0;
	int row = -1;
	for (size_t r = 0; r < list_->rows().size(); ++r) {
		if (list_->rows()[r].key == id) row = static_cast<int>(r);
	}
	if (row < 0 || !list_->action_rect(row, "reassign", x, y, w, h)) {
		int ww = 0, wh = 0;
		Rwindow_get_size(app_.window(), &ww, &wh);
		x = ww * 0.5f;
		y = wh * 0.4f;
		h = 0;
	}
	Rmenu_open(menu_, app_.window(), x, y + h);
}

void AgentMessages::filter_menu() {
	if (menu_ != R_INVALID_ID && Rwidget_is_valid(menu_)) Rwidget_destroy(menu_);
	menu_ = Rwidget_create(R_WIDGET_MENU);
	menu_actions_.clear();
	auto add = [this](const std::string& label, std::function<void()> fn) {
		const Rid it = Rmenu_add_item(menu_, label.c_str());
		menu_actions_.push_back(std::move(fn));
		Rwidget_set_user_handle(it, reinterpret_cast<void*>(static_cast<uintptr_t>(menu_actions_.size())));
		Rmenu_item_set_clicked_callback(it, [](Rid w, void* ud) {
			auto* self = static_cast<AgentMessages*>(ud);
			const size_t i = reinterpret_cast<uintptr_t>(Rwidget_get_user_handle(w));
			if (i == 0 || i > self->menu_actions_.size()) return;
			auto fn = self->menu_actions_[i - 1];
			post_ui([fn] { fn(); });
		}, this);
	};
	add("Every bot", [this] {
		filter_.clear();
		fill();
	});
	for (const auto& m : app_.team().members()) {
		if (!m.enabled) continue;
		const size_t n = pending(m.id);
		add(std::format("{}{}", m.name, n ? std::format("  \xC2\xB7 {}", n) : std::string()), [this, id = m.id] {
			filter_ = id;
			fill();
		});
	}
	float x = 0, y = 0, w = 0, h = 0;
	if (filter_btn_ != R_INVALID_ID) Rwidget_get_rect(filter_btn_, &x, &y, &w, &h);
	Rmenu_open(menu_, app_.window(), x, y + h);
}

void AgentMessages::add_task() {
	if (!filter_.empty()) {
		act({}, "qadd:" + filter_);
		return;
	}
	if (menu_ != R_INVALID_ID && Rwidget_is_valid(menu_)) Rwidget_destroy(menu_);
	menu_ = Rwidget_create(R_WIDGET_MENU);
	menu_actions_.clear();
	for (const auto& m : app_.team().members()) {
		if (!m.enabled) continue;
		const Rid it = Rmenu_add_item(menu_, ("Queue a task for " + m.name + "\xE2\x80\xA6").c_str());
		menu_actions_.push_back([this, id = m.id] { act({}, "qadd:" + id); });
		Rwidget_set_user_handle(it, reinterpret_cast<void*>(static_cast<uintptr_t>(menu_actions_.size())));
		Rmenu_item_set_clicked_callback(it, [](Rid w, void* ud) {
			auto* self = static_cast<AgentMessages*>(ud);
			const size_t i = reinterpret_cast<uintptr_t>(Rwidget_get_user_handle(w));
			if (i == 0 || i > self->menu_actions_.size()) return;
			auto fn = self->menu_actions_[i - 1];
			post_ui([fn] { fn(); });
		}, this);
	}
	int ww = 0, wh = 0;
	Rwindow_get_size(app_.window(), &ww, &wh);
	Rmenu_open(menu_, app_.window(), ww * 0.4f, wh * 0.3f);
}

void AgentMessages::on_reorder(int from, int to) {
	const auto& rows = list_->rows();
	if (from < 0 || static_cast<size_t>(from) >= rows.size()) return;
	const std::string id = rows[static_cast<size_t>(from)].key;
	const QueueItem* moving = router_->store().find(id);
	if (!moving) return;
	// whose queue it lands in: the group of the row above the drop line
	std::string group;
	for (int r = std::min<int>(to, static_cast<int>(rows.size())) - 1; r >= 0; --r) {
		const std::string& k = rows[static_cast<size_t>(r)].key;
		if (k.starts_with("h:")) {
			group = k.substr(2);
			break;
		}
	}
	if (group.empty()) return;
	std::string error;
	if (group != moving->owner && !router_->reassign(id, group, error)) {
		app_.toast().show(Toast::Kind::Error, error);
		return;
	}
	// the place: before the row it was dropped on when that row is of this queue, else its end
	const QueueFile* q = router_->store().find_queue(group);
	if (!q) return;
	std::string before;
	if (static_cast<size_t>(to) < rows.size()) {
		const QueueItem* b = router_->store().find(rows[static_cast<size_t>(to)].key);
		if (b && b->owner == group && b->id != id) before = b->id;
	}
	std::vector<std::string> others;
	for (const QueueItem& i : q->items) {
		if (i.id != id) others.push_back(i.id);
	}
	size_t index = others.size();
	for (size_t k = 0; k < others.size(); ++k) {
		if (others[k] == before) index = k;
	}
	router_->reorder(id, index, error);
}

void AgentMessages::open_queue(const std::string& teammate) {
	filter_ = teammate;
	app_.board().show_queue();
	fill();
}

// ---------------------------------------------------------------------------
//  Tests and screenshots
// ---------------------------------------------------------------------------

void AgentMessages::test(const std::string& what) {
	if (what == "demo") {
		// queues and a thread as they are after a while (nothing is launched: dry)
		host_->dry = true;
		if (const team::Teammate* r = app_.team().find("revi"); !r || !r->enabled) app_.team().set_starter_pack(true);
		std::string error;
		const std::string cwd = files::generic(app_.workspace().current_root());
		std::string session;
		if (session::AgentView* v = app_.sessions().focus_view()) session = v->key();
		const std::string me = session.empty() ? std::string("maestro") : host_->teammate_of(session);
		const auto sent = router_->send(session, me, "revi", "Can you check that the CSV export quotes fields with commas and newlines? The writer is in src/export/csv.go.",
			{ "src/export/csv.go" }, true, cwd, "default", error);
		if (!sent) std::fprintf(stderr, "amsg demo: %s\n", error.c_str());
		if (sent && !sent->item.empty()) {
			const QueueItem* i = router_->store().find(sent->item);
			if (i && !i->run.empty())
				router_->finished(i->run,
					"Checked it: fields with `,` `\"` or a newline are quoted and inner quotes doubled (RFC 4180). One gap: a leading `=` is not "
					"escaped, so a cell can become a spreadsheet formula. Suggest prefixing `'`.\nSTATUS: READY",
					false, false, {});
		}
		auto add = [&](const std::string& owner, const std::string& from, const std::string& task, Priority p, ItemState st, const std::string& engine,
					   const std::string& model, int64_t age, const std::string& result = {}) {
			QueueItem i;
			i.owner = owner;
			i.from = from;
			i.task = task;
			i.priority = p;
			i.engine = engine;
			i.model = model;
			i.cwd = cwd;
			i.created = epoch() - age;
			QueueItem& in = router_->store().enqueue(std::move(i));
			in.state = st;
			if (st == ItemState::Running) {
				in.started = epoch() - age / 2;
				in.run = "demo-run";
			}
			if (finished(st)) {
				in.ended = epoch() - age / 3;
				in.result = result;
			}
			router_->store().save(owner);
		};
		add("revi", "maestro", "Review PR #42: the orders API pagination", Priority::High, ItemState::Running, "codex", "astra", 900);
		add("revi", "fixo", "Re-check the migration after the fix (0042_orders_index.sql)", Priority::Normal, ItemState::Queued, "codex", "astra", 600);
		add("revi", "maestro", "Look at the flaky test in orders_test.go", Priority::Low, ItemState::Queued, "", "", 300);
		add("fixo", "revi", "Escape a leading = in CSV cells (formula injection)", Priority::Urgent, ItemState::Queued, "claude", "", 120);
		add("fixo", "user", "Bump the Go toolchain to 1.24", Priority::Normal, ItemState::Paused, "", "", 4000);
		add("testa", "maestro", "Add a CSV export test with quotes and newlines", Priority::Normal, ItemState::Done, "gemini", "", 2400,
			"Added TestExportQuotes (5 cases); all pass.\nSTATUS: READY");
		add("testa", "fixo", "Run the integration suite on the staging DB", Priority::Normal, ItemState::Failed, "gemini", "", 3000, "the staging DB refused the connection");
		changed();
		return;
	}
	if (what == "queue" || what.starts_with("queue:")) {
		open_queue(what.size() > 6 ? what.substr(6) : std::string());
		return;
	}
	if (what.starts_with("select:")) {
		if (list_) list_->select_key(what.substr(7));
		return;
	}
	if (what.starts_with("act:")) {
		const std::string rest = what.substr(4);
		const size_t c = rest.find(':');
		if (c != std::string::npos) act(rest.substr(0, c), rest.substr(c + 1));
		return;
	}
	if (what == "dump") {
		std::fprintf(stderr, "agentmsg: %zu messages\n%s\n", router_->messages().size(), router_->status_text({}).c_str());
		for (const auto& [id, m] : router_->messages())
			std::fprintf(stderr, "msg %s %s->%s %s thread=%s depth=%d\n", id.c_str(), m.from.c_str(), m.to.c_str(), std::string(msg_state_key(m.state)).c_str(), m.thread.c_str(), m.depth);
	}
}

} // namespace ed
