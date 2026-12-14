#include "board/background.hpp"
#include "engine/engine.hpp"
#include "core/brand.hpp"

#include "app/editor_app.hpp"
#include "board/board.hpp"
#include "board/jobs.hpp"
#include "agentmsg/agentmsg_center.hpp"
#include "ci/ci_center.hpp"
#include "session/activity.hpp"
#include "session/agent_protocol.hpp"
#include "session/agent_view.hpp"
#include "session/builds.hpp"
#include "session/session_model.hpp"
#include "session/sessions.hpp"
#include "session/usage_limit.hpp"
#include "core/files.hpp"
#include "core/modal_panel.hpp"
#include "core/process.hpp"
#include "core/rich_list.hpp"
#include "core/toast.hpp"
#include "daemon/daemon_client.hpp"
#include "editor/document_manager.hpp"
#include "flow/flow_center.hpp"
#include "remote/target.hpp"
#include "routines/routine_center.hpp"
#include "run/run_center.hpp"
#include "team/team.hpp"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdlib>
#include <format>
#include <set>

namespace ed {

using board::BgItem;

namespace {

int64_t now_seconds() {
	return std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count();
}

double epoch_now() { return std::chrono::duration<double>(std::chrono::system_clock::now().time_since_epoch()).count(); }

RichList::Seg seg(std::string text, RichList::Tone tone = RichList::Tone::Text) {
	RichList::Seg s;
	s.text = std::move(text);
	s.tone = tone;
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

enum Do : uintptr_t { kBoard = 1, kFull, kCloseOut, kQueue };

// "#a78bfa" -> 0xa78bfa (false: not a color)
bool hex_rgb(std::string_view hex, uint32_t& out) {
	if (hex.size() != 7 || hex[0] != '#') return false;
	uint32_t v = 0;
	for (size_t i = 1; i < 7; ++i) {
		const char c = static_cast<char>(std::tolower(static_cast<unsigned char>(hex[i])));
		if (c >= '0' && c <= '9') v = v * 16 + static_cast<uint32_t>(c - '0');
		else if (c >= 'a' && c <= 'f') v = v * 16 + static_cast<uint32_t>(c - 'a' + 10);
		else return false;
	}
	out = v;
	return true;
}

std::string tokens_label(int64_t n) {
	return n >= 1000000 ? std::format("{:.1f}M", static_cast<double>(n) / 1e6) : n >= 1000 ? std::format("{:.1f}k", static_cast<double>(n) / 1e3) : std::to_string(n);
}

// where the "Other jobs" fold is remembered
fs::path prefs_path() { return files::config_dir() / "background.json"; }

// the rows under an expanded card: "<agent id>|<what>"
std::string sub_key(const std::string& id, const std::string& what) { return id + "|" + what; }
std::string owner_of(const std::string& key) {
	const size_t bar = key.find('|');
	return bar == std::string::npos ? key : key.substr(0, bar);
}

} // namespace

Background::Background(EditorApp& app) : Module(app) {}
Background::~Background() { *alive_ = false; }

void Background::init() {
	app_.commands().add("background.show", "Background... (the bots working out of sight, and other jobs)", "Mod+Alt+G", [this] { open(); });
	std::string text;
	if (files::read(prefs_path(), text)) {
		if (const auto j = Json::parse(text)) jobs_open_ = (*j)["jobs_open"].as_bool();
	}
	auto alive = std::weak_ptr<bool>(alive_);
	app_.sessions().on_activity([this, alive] {
		if (const auto a = alive.lock(); a && *a) schedule();
	});
	app_.ci().on_cards([this, alive] {
		const auto a = alive.lock();
		if (!a || !*a) return false;
		schedule();
		return true;
	});
	app_.run_center().on_change([this, alive] {
		if (const auto a = alive.lock(); a && *a) schedule();
	});
	app_.routines().on_runs_changed([this, alive] {
		const auto a = alive.lock();
		if (!a || !*a) return;
		query_service();
		schedule();
	});
	jobs::on_change([this, alive] {
		if (const auto a = alive.lock(); a && *a) schedule();
	});
	query_service();
	schedule();
}

void Background::shutdown() {
	*alive_ = false;
	timer_.cancel();
	tick_.cancel();
}

bool Background::is_open() const { return modal_ && modal_->visible(); }

void Background::schedule() {
	if (timer_.active()) return;
	timer_.start(0.3, false, [this] {
		collect();
		update_status();
		if (is_open()) fill();
	});
}

// the background service's routines that run now (it tells when they change)
void Background::query_service() {
	if (!app_.routines().delegated()) {
		if (!service_runs_.empty()) {
			service_runs_.clear();
			schedule();
		}
		return;
	}
	if (asking_service_) return;
	asking_service_ = true;
	auto alive = std::weak_ptr<bool>(alive_);
	run_async_slow([this, alive] {
		std::string error;
		auto runs = std::make_shared<std::vector<std::pair<std::string, std::string>>>();
		if (const auto state = daemon::service_call("state", Json::object(), error)) {
			for (const Json& r : (*state)["routines"].items()) {
				if (r["running"].as_bool()) runs->emplace_back(r["name"].as_string(), r["key"].as_string());
			}
		}
		post_ui([this, alive, runs] {
			const auto a = alive.lock();
			if (!a || !*a) return;
			asking_service_ = false;
			service_runs_ = std::move(*runs);
			schedule();
		});
	});
}

void Background::collect() {
	std::vector<BgItem> items;
	std::vector<board::EndWatchSeen> seen;
	Sessions& sessions = app_.sessions();
	const double now = session::Activity::now();
	auto face_of = [this](const std::string& type) {
		board::Face f;
		const team::Teammate& who = app_.team().who(type);
		if (app_.team().find(type)) f.who = who.name;
		f.emoji = who.emoji;
		f.mascot = who.mascot;
		f.color = who.color;
		return f;
	};
	session::AgentView* front = sessions.focus_view();
	for (session::AgentView* v : sessions.open_views()) {
		session::AgentSession& s = v->session();
		const session::Conversation& conv = s.conversation();
		const session::SessionRecord* rec = sessions.find_record(v->key());
		board::SessionInfo info;
		info.key = v->key();
		info.title = rec && !rec->title.empty() ? rec->title : conv.title();
		if (const auto at = remote::split_path(s.cwd())) {
			info.badge = at->target.label();
			info.project = fs::path(at->path).filename().string();
		} else {
			info.project = s.cwd().filename().string();
			// its engine and model: an engine other than the default one, or a delegated session's (flow/): "Codex · astra"
			// (a session without an engine id is Claude Code's)
			const std::string eng = engine::record_engine(s.engine_id());
			const bool other = eng != engine::Registry::get().default_id();
			if (other || (sessions.is_background(v->key()) && !s.model().empty()))
				info.badge = engine::Registry::get().short_name(eng) + (s.model().empty() ? "" : " \xC2\xB7 " + s.model());
		}
		const team::Teammate& face = app_.team().who(s.agent());
		info.who = s.agent().empty() ? std::string("Agent") : face.name;
		info.emoji = face.emoji;
		info.mascot = face.mascot;
		info.color = face.color;
		info.focused = v == front;
		info.routine = sessions.is_background(v->key());
		info.mirrored = info.routine && app_.flows().shown_in_caller(v->key());
		info.stalled = !v->stalled().empty();
		info.paused = v->paused();
		if (info.paused) {
			info.resume_at = v->resume_at();
			info.paused_for = std::max<int64_t>(0, now_seconds() - v->paused_since());
			info.resume_label = v->resume_at() > 0 ? "resumes by itself at " + session::clock_label(v->resume_at(), now_seconds()) : std::string("does not resume by itself");
		}
		// the agents that wait for a permission (a prompt of a background agent carries its id)
		for (const session::Block& b : conv.blocks()) {
			if (b.kind == session::Block::Kind::Approval && b.answer == session::Block::Answer::Pending && !b.agent_id.empty()) info.asking.insert(b.agent_id);
		}
		const size_t first = items.size();
		board::session_items(conv.activity(), info, face_of, now, items, &seen);
		std::set<std::string> sides;
		for (size_t k = first; k < items.size(); ++k) sides.insert(items[k].tool_use_id);
		// the builds and tests it runs (not those already listed as its background shells): jobs
		for (const session::Build& b : conv.builds().builds()) {
			if (b.state != session::Build::State::Running || sides.count(b.tool_use_id)) continue;
			BgItem i;
			i.group = "builds";
			i.group_title = "Builds & tests";
			i.project = info.project;
			i.session_key = v->key();
			i.who = info.who;
			i.emoji = info.emoji;
			i.id = v->key() + ":" + b.tool_use_id;
			i.kind = BgItem::Kind::Build;
			i.name = b.label.empty() ? session::short_command(b.command, 80) : b.label;
			i.tool_use_id = b.tool_use_id;
			i.output_file = b.output_file;
			i.since = b.started > 0.0 ? b.started : now;
			i.last_line = board::last_line(b.output);
			if (i.last_line.empty() && !b.output_file.empty() && !files::is_remote(b.output_file)) i.last_line = board::last_line(board::file_tail(b.output_file, 8192));
			if (info.stalled) i.state = BgItem::State::Stalled;
			items.push_back(std::move(i));
		}
	}
	// pipelines watched
	const double wall = epoch_now();
	for (const CiCenter::WatchInfo& w : app_.ci().active_watches()) {
		BgItem i;
		i.group = "ci";
		i.group_title = "Pipelines watched";
		i.id = std::format("ci:{}:{}:{}", w.dir, w.ref, w.pipeline);
		i.kind = BgItem::Kind::Pipeline;
		i.name = w.repo + (w.ref.empty() ? std::string() : " \xC2\xB7 " + w.ref);
		i.project = w.repo;
		i.who = w.who.empty() ? std::string("You") : w.who;
		i.emoji = w.emoji;
		i.target = w.dir;
		i.since = w.since > 0.0 ? now - std::max(0.0, wall - w.since) : now;
		i.last_line = w.verdict.empty() ? std::string("waiting for the pipeline\xE2\x80\xA6") : w.verdict;
		items.push_back(std::move(i));
	}
	// Run targets
	for (const RunCenter::RunningInfo& r : app_.run_center().running_info()) {
		BgItem i;
		i.group = "run";
		i.group_title = "Run";
		i.id = "run:" + r.id;
		i.kind = BgItem::Kind::Run;
		i.name = r.name;
		i.project = r.place;
		i.badge = r.remote ? "remote" : "";
		i.who = r.state;
		i.target = r.id;
		i.last_line = board::last_line(r.last_line);
		items.push_back(std::move(i));
	}
	// the editor's own jobs (a clone, …)
	for (const jobs::Job& j : jobs::list(board::kKeepEnded)) {
		BgItem i;
		i.group = "jobs";
		i.group_title = j.group_title.empty() ? std::string("Jobs") : j.group_title;
		i.id = "job:" + j.id;
		i.kind = BgItem::Kind::Job;
		i.name = j.name;
		i.project = j.project;
		i.badge = j.badge;
		i.who = "You";
		i.target = j.id;
		i.since = j.since > 0.0 ? now - std::max(0.0, wall - j.since) : now;
		if (j.ended > 0.0) {
			i.ended = now - std::max(0.0, wall - j.ended);
			i.state = j.stopped ? BgItem::State::Stopped : j.failed ? BgItem::State::Failed : BgItem::State::Done;
		}
		i.last_line = j.last_line;
		items.push_back(std::move(i));
	}
	// the background service's routine runs (an agent each: a routine's session)
	for (const auto& [name, key] : service_runs_) {
		BgItem i;
		i.group = "routines";
		i.group_title = "Routines (background service)";
		i.id = "routine:" + key;
		i.kind = BgItem::Kind::Routine;
		i.name = name;
		const team::Teammate& m = app_.team().maestro();
		i.who = m.name;
		i.emoji = m.emoji;
		i.mascot = m.mascot;
		i.color = m.color;
		i.target = key;
		i.last_line = "running in the background service";
		items.push_back(std::move(i));
	}
	items_ = std::move(items);
	layout_ = board::arrange(items_);
	for (auto it = expanded_.begin(); it != expanded_.end();) it = item(*it) ? std::next(it) : expanded_.erase(it);
	// the background agents that ended since the last look
	for (const board::EndWatch::Ending& e : ends_.update(seen)) {
		const board::EndWatchSeen t = e.task;
		session::AgentView* v = app_.sessions().session_view(t.session_key);
		// the session in front sees it in its chat already
		if (v && app_.sessions().focus_view() == v && Rwindow_is_active(app_.window())) continue;
		std::string report;
		if (const BgItem* i = item(t.id); i && !i->report.empty()) report = one_line(i->report.substr(0, i->report.find('\n')), 90);
		const std::string text = std::format("{} {} \xE2\x80\x9C{}\xE2\x80\x9D in {}{}", t.who, e.failed ? "failed" : "finished", one_line(t.name, 60),
			one_line(t.group_title, 40), report.empty() ? std::string() : ": " + report);
		const std::string key = t.session_key, id = t.id;
		auto go = [this, id] {
			open();
			expanded_.insert(id);
			selected_ = id;
			fill();
		};
		const Rid face = t.mascot.empty() ? R_INVALID_ID : app_.team().texture(t.mascot, t.color);
		if (face != R_INVALID_ID) app_.toast().show_as(face, e.failed ? Toast::Kind::Error : Toast::Kind::Info, text, "Show", go, 8.0);
		else app_.toast().show(e.failed ? Toast::Kind::Error : Toast::Kind::Info, text, "Show", go, 8.0);
		if (!Rwindow_is_active(app_.window())) {
			const char* quiet = brand::env("NO_NOTIFY");
			if (!quiet || !*quiet) {
				const team::Teammate* who = nullptr;
				for (const team::Teammate& m : app_.team().members()) {
					if (m.name == t.who) who = &m;
				}
				const auto argv = session::notify_argv(std::format("{} {}", t.emoji, t.who),
					std::format("{}: {}{}", e.failed ? "Failed" : "Finished", t.name, report.empty() ? std::string() : " \xE2\x80\x94 " + report),
					who ? app_.team().mascot_png(*who) : fs::path());
				run_async([argv] { Process::run(argv, {}); });
			}
		}
	}
}

void Background::update_status() {
	if (status_ == R_INVALID_ID || !Rwidget_is_valid(status_)) status_ = app_.widget("status.background");
	if (status_ == R_INVALID_ID) return;
	const std::string label = board::status_label(layout_);
	const bool needs = layout_.waiting > 0;
	Rbutton_set_text(status_, label.c_str());
	Rwidget_set_tooltip(status_, board::status_tooltip(layout_).c_str());
	set_class(status_, "t-amber", needs);
	set_class(status_, "t-cyan", !needs);
	set_visible(status_, !label.empty());
}

bool Background::build() {
	if (modal_) return root_ != R_INVALID_ID;
	const Rid find = app_.widget("findwidget");
	const Rid overlay = find != R_INVALID_ID ? Rwidget_get_parent(find) : R_INVALID_ID;
	if (overlay == R_INVALID_ID) return false;
	modal_ = std::make_unique<ModalPanel>(overlay, files::generic(app_.ui_dir()), "Background bots", "grid", "bg.content");
	modal_->set_drawer(true);
	modal_->set_size_policy("background", 0.36f, 1.0f);
	root_ = Rwidget_create_from_xml_file(files::generic(app_.ui_dir() / "panels" / "background.xml").c_str());
	if (root_ == R_INVALID_ID) return false;
	Rwidget_add_child(modal_->content(), root_);
	Rslot_set_fill(root_, 1.0f);
	count_ = find_widget(root_, "bg.count");
	follow_ = find_widget(root_, "bg.follow");
	out_title_ = find_widget(root_, "bg.out.title");
	out_box_ = find_widget(root_, "bg.outbox");
	board_button_ = find_widget(root_, "bg.board");
	full_button_ = find_widget(root_, "bg.full");
	close_out_ = find_widget(root_, "bg.out.close");
	if (follow_ != R_INVALID_ID) Rcheckbox_set_checked(follow_, R_TRUE);
	queue_button_ = find_widget(root_, "bg.queue");
	app_.agentmsg().listen([this, alive = std::weak_ptr<bool>(alive_)] {
		if (const auto a = alive.lock(); a && *a) update_queue_button();
	});
	for (const auto& [b, what] : { std::pair{ board_button_, kBoard }, std::pair{ full_button_, kFull }, std::pair{ close_out_, kCloseOut }, std::pair{ queue_button_, kQueue } }) {
		if (b == R_INVALID_ID) continue;
		Rwidget_set_user_handle(b, reinterpret_cast<void*>(what));
		Rbutton_set_clicked_callback(b, &Background::on_button, this);
	}
	list_ = std::make_unique<RichList>();
	list_->set_grouped(true);
	list_->set_empty_text("No bot works in the background.");
	if (const Rid box = find_widget(root_, "bg.list"); box != R_INVALID_ID) {
		Rwidget_add_child(box, list_->widget());
		Rslot_set_fill(list_->widget(), 1.0f);
	}
	list_->on_select = [this](int) {
		const RichList::Row* r = list_->selected_row();
		if (!r || r->header) return;
		selected_ = r->key;
	};
	list_->on_click = [this](int index) {
		if (index < 0 || static_cast<size_t>(index) >= list_->rows().size()) return;
		const RichList::Row& r = list_->rows()[static_cast<size_t>(index)];
		const std::string key = r.key;
		// a card opens / folds on its trail; a header of "Other jobs" folds them
		if (key == "hdr:jobs") post_ui([this] { set_jobs_open(!jobs_open_); });
		else if (const BgItem* i = item(key); i && board::is_agent(*i)) post_ui([this, key] { toggle(key); });
	};
	list_->on_activate = [this](int) {
		if (const RichList::Row* r = list_->selected_row(); r && !r->header) act(owner_of(r->key), "open");
	};
	list_->on_action = [this](int index, const std::string& action) {
		if (index < 0 || static_cast<size_t>(index) >= list_->rows().size()) return;
		const std::string key = list_->rows()[static_cast<size_t>(index)].key;
		post_ui([this, key, action] {
			if (action == "jobs") set_jobs_open(!jobs_open_);
			else act(owner_of(key), action);
		});
	};
	list_->on_key = [this](const REvent& e) {
		// Space / → / ← open and fold the selected card
		const RichList::Row* r = list_->selected_row();
		if (!r) return false;
		const std::string id = owner_of(r->key);
		const BgItem* i = item(id);
		if (!i || !board::is_agent(*i)) return false;
		const bool open = expanded_.count(id) > 0;
		if (e.key == R_KEY_SPACE || (e.key == R_KEY_RIGHT && !open) || (e.key == R_KEY_LEFT && open)) {
			post_ui([this, id] { toggle(id); });
			return true;
		}
		return false;
	};
	out_ = Rtext_editor_create(nullptr);
	Rtext_editor_set_line_numbers(out_, R_FALSE);
	Rtext_editor_set_completion(out_, R_FALSE);
	Rtext_editor_set_read_only(out_, R_TRUE);
	if (const Rid box = find_widget(root_, "bg.out"); box != R_INVALID_ID) {
		Rwidget_add_child(box, out_);
		Rslot_set_fill(out_, 1.0f);
	}
	modal_->on_close = [this] { tick_.cancel(); };
	return true;
}

void Background::open() {
	if (!build()) return;
	collect();
	update_status();
	modal_->open();
	fill();
	if (list_) list_->focus();
	tick();
}

void Background::tick() {
	// the elapsed times and the output followed: only while the drawer shows something that runs
	auto busy = [this] { return layout_.working + layout_.paused + layout_.jobs_running > 0 || !log_.empty(); };
	if (!is_open() || !busy()) {
		tick_.cancel();
		return;
	}
	if (tick_.active()) return;
	tick_.start(1.0, true, [this, busy] {
		if (!is_open() || !busy()) {
			tick_.cancel();
			return;
		}
		collect();
		update_status();
		fill();
	});
}

const BgItem* Background::item(const std::string& id) const {
	for (const BgItem& i : items_) {
		if (i.id == id) return &i;
	}
	return nullptr;
}

void Background::toggle(const std::string& id) {
	if (!expanded_.erase(id)) expanded_.insert(id);
	selected_ = id;
	fill();
	if (list_) list_->select_key(id);
}

void Background::set_jobs_open(bool open) {
	jobs_open_ = open;
	files::write(prefs_path(), Json::object({ { "jobs_open", Json(open) } }).dump());
	fill();
}

namespace {

// the state a card or a shell says, and its tone
std::pair<std::string, RichList::Tone> state_chip(const BgItem& i) {
	switch (i.state) {
	case BgItem::State::Running: return { board::is_agent(i) ? "working" : "running", RichList::Tone::Info };
	case BgItem::State::Permission: return { "waiting for you", RichList::Tone::Warning };
	case BgItem::State::Stalled: return { "stalled", RichList::Tone::Danger };
	case BgItem::State::Paused:
		return { i.paused_until > 0 ? "paused until " + session::clock_label(i.paused_until, now_seconds()) : std::string("paused"), RichList::Tone::Warning };
	case BgItem::State::Done: return { "\xE2\x9C\x93 done", RichList::Tone::Success };
	case BgItem::State::Failed: return { "\xE2\x9C\x95 failed", RichList::Tone::Danger };
	case BgItem::State::Stopped: return { "\xE2\x96\xA0 stopped", RichList::Tone::Dim };
	}
	return {};
}

std::string time_of(const BgItem& i, double now) {
	if (i.ended > 0.0)
		return std::format("took {} \xC2\xB7 {} ago", session::Activity::elapsed(std::max(0.0, i.ended - i.since)), session::Activity::elapsed(std::max(0.0, now - i.ended)));
	return i.since > 0.0 ? session::Activity::elapsed(std::max(0.0, now - i.since)) : std::string();
}

RichList::Seg right(std::string text, RichList::Tone tone, bool chip = false) {
	RichList::Seg s = seg(std::move(text), tone);
	s.right = true;
	s.chip = chip;
	s.size = -1.0f;
	return s;
}

RichList::Seg button(const std::string& action, std::string text, bool main = false, std::string tip = {}) {
	RichList::Seg b = seg(std::move(text), main ? RichList::Tone::Accent : RichList::Tone::Dim);
	b.action = action;
	b.chip = true;
	b.right = true;
	b.size = -1.0f;
	b.tip = std::move(tip);
	return b;
}

// a file as its last two components
std::string short_path(const std::string& path) {
	const fs::path p(path);
	const std::string parent = p.parent_path().filename().string();
	return parent.empty() ? p.filename().string() : parent + "/" + p.filename().string();
}

} // namespace

void Background::add_card(std::vector<RichList::Row>& rows, const board::AgentCard& card, double now) const {
	const BgItem& a = card.agent;
	const bool open = expanded_.count(a.id) > 0;
	// its session above it (the plate's caption)
	RichList::Row cap;
	cap.key = "cap:" + a.id;
	cap.header = true;
	cap.line1.push_back(seg(one_line(a.group_title, 60), RichList::Tone::Dim));
	if (!a.project.empty() && a.project != a.group_title) {
		RichList::Seg p = seg(a.project, RichList::Tone::Faint);
		p.size = -1.0f;
		cap.line1.push_back(p);
	}
	if (!a.badge.empty()) {
		RichList::Seg b = seg(a.badge, RichList::Tone::Info);
		b.chip = true;
		b.size = -1.0f;
		cap.line1.push_back(b);
	}
	rows.push_back(std::move(cap));
	// the card: the face, the name in its color, the task; its state and time; the current step
	RichList::Row r;
	r.key = a.id;
	RichList::Seg face;
	const Rid tex = a.mascot.empty() ? R_INVALID_ID : app_.team().texture(a.mascot, a.color);
	if (tex != R_INVALID_ID) {
		face.image = tex;
		face.image_lines = 2.0f;
	} else {
		face = seg(a.who);
		face.avatar = true;
	}
	face.tip = board::kind_word(a.kind);
	r.line1.push_back(face);
	RichList::Seg name = seg(a.who.empty() ? std::string("Agent") : a.who, RichList::Tone::Accent);
	name.bold = true;
	if (uint32_t rgb = 0; hex_rgb(a.color, rgb)) {
		name.rgb = rgb;
		name.has_rgb = true;
	}
	r.line1.push_back(name);
	RichList::Seg task = seg(one_line(a.kind == BgItem::Kind::Session ? std::string("working on this session") : a.kind == BgItem::Kind::Pause ? std::string("waiting for the usage limit") : a.name, 140));
	task.fill = true;
	if (a.kind == BgItem::Kind::Agent || a.kind == BgItem::Kind::Cloud) task.tip = a.name;
	r.line1.push_back(task);
	const auto [chip, tone] = state_chip(a);
	r.line1.push_back(right(time_of(a, now), RichList::Tone::Dim));
	r.line1.push_back(right(chip, tone, true));
	RichList::Seg space;
	space.image_space = tex != R_INVALID_ID;
	space.image_lines = 2.0f;
	if (!space.image_space) space.width = 1.0f;
	r.line2.push_back(space);
	RichList::Seg now_line = seg(one_line(board::current_line(a), 160), a.state == BgItem::State::Permission ? RichList::Tone::Warning : RichList::Tone::Dim);
	now_line.fill = true;
	now_line.size = -1.0f;
	r.line2.push_back(now_line);
	RichList::Seg chevron = right(open ? "\xE2\x96\xBE" : "\xE2\x96\xB8", RichList::Tone::Dim);
	chevron.action = "toggle";
	chevron.tip = open ? "Fold" : "Its steps, its shells, its actions";
	r.line2.push_back(chevron);
	std::string meta;
	if (a.tokens > 0) meta = tokens_label(a.tokens) + " tok";
	if (a.tool_uses > 0) meta += std::format("{}{} tool{}", meta.empty() ? "" : " \xC2\xB7 ", a.tool_uses, a.tool_uses == 1 ? "" : "s");
	if (!card.shells.empty()) meta += std::format("{}\xE2\x8C\xA8 {}", meta.empty() ? "" : " \xC2\xB7 ", card.shells.size());
	// a bot's report (flow_center's report_card_text): its chips, "2 files · 1 risk", on its second line
	if (!board::active(a) && !a.report.empty()) {
		const size_t nl = a.report.find('\n');
		const std::string second = nl == std::string::npos ? std::string() : a.report.substr(nl + 1, a.report.find('\n', nl + 1) - nl - 1);
		if (!second.empty() && std::isdigit(static_cast<unsigned char>(second[0])) &&
			(second.find(" file") != std::string::npos || second.find(" risk") != std::string::npos || second.find(" question") != std::string::npos))
			meta = second + (meta.empty() ? "" : " \xC2\xB7 " + meta);
	}
	if (!meta.empty()) r.line2.push_back(right(meta, RichList::Tone::Faint));
	rows.push_back(std::move(r));
	if (!open) return;
	// its trail
	const float indent = 44.0f;
	auto line = [&](const std::string& what, std::vector<RichList::Seg> l1, std::vector<RichList::Seg> l2 = {}) {
		RichList::Row x;
		x.key = sub_key(a.id, what);
		x.indent = indent;
		x.line1 = std::move(l1);
		x.line2 = std::move(l2);
		rows.push_back(std::move(x));
	};
	auto text = [&](std::string t, RichList::Tone tone, bool fill = true) {
		RichList::Seg s = seg(std::move(t), tone);
		s.fill = fill;
		s.size = -1.0f;
		return s;
	};
	auto label = [&](const char* t) {
		RichList::Seg s = text(t, RichList::Tone::Faint, false);
		s.width = 58.0f;
		return s;
	};
	// the task in full when the card's line cuts it
	if (a.name.size() > 60 && (a.kind == BgItem::Kind::Agent || a.kind == BgItem::Kind::Cloud)) line("task", { label("Task"), text(one_line(a.name, 300), RichList::Tone::Text) });
	if (!board::active(a) && !a.report.empty()) {
		size_t at = 0, n = 0;
		while (at < a.report.size() && n < 6) {
			size_t nl = a.report.find('\n', at);
			if (nl == std::string::npos) nl = a.report.size();
			line(std::format("report{}", n), { label(n == 0 ? "Report" : ""), text(one_line(a.report.substr(at, nl - at), 200), RichList::Tone::Text) });
			at = nl + 1;
			++n;
		}
	} else if (!a.message.empty()) {
		const std::string first = a.message.substr(0, a.message.find('\n'));
		line("message", { label("Said"), text("\xE2\x80\x9C" + one_line(first, 200) + "\xE2\x80\x9D", RichList::Tone::Text) });
	}
	if (!a.steps.empty()) {
		// a finished one: its last few steps (its report says the rest)
		const size_t shown = std::min<size_t>(a.steps.size(), board::active(a) ? 10 : 3);
		const size_t from = a.steps.size() - shown;
		if (from > 0 || static_cast<int64_t>(a.steps.size()) < a.tool_uses)
			line("earlier", { text(std::format("\xE2\x80\xA6 {} earlier step{}", std::max<int64_t>(static_cast<int64_t>(from), a.tool_uses - static_cast<int64_t>(shown)),
									   a.tool_uses - static_cast<int64_t>(shown) == 1 ? "" : "s"),
								  RichList::Tone::Faint) });
		for (size_t k = from; k < a.steps.size(); ++k) {
			const session::TaskStep& st = a.steps[k];
			const bool current = k + 1 == a.steps.size() && board::active(a);
			std::vector<RichList::Seg> l1;
			l1.push_back(text(current ? "\xE2\x96\xB6" : "\xE2\x9C\x93", current ? RichList::Tone::Info : RichList::Tone::SuccessDim, false));
			l1.push_back(text(one_line(st.label, 140), current ? RichList::Tone::Text : RichList::Tone::Dim));
			if (st.at > 0.0) l1.push_back(right(session::Activity::elapsed(std::max(0.0, now - st.at)) + " ago", RichList::Tone::Faint));
			line(std::format("step{}", k), std::move(l1));
		}
	}
	if (!a.files.empty()) {
		std::string list;
		for (size_t k = 0; k < a.files.size() && k < 4; ++k) list += (k ? ", " : "") + short_path(a.files[k]);
		if (a.files.size() > 4) list += std::format(" +{}", a.files.size() - 4);
		line("files", { label("Changed"), text(std::format("{} \xC2\xB7 {} file{}", list, a.files.size(), a.files.size() == 1 ? "" : "s"), RichList::Tone::Accent) });
	}
	// the background shells it started
	for (const BgItem& s : card.shells) {
		RichList::Row x;
		x.key = s.id;
		x.indent = indent;
		RichList::Seg icon = seg(board::kind_icon(s.kind), RichList::Tone::Dim);
		icon.width = 18.0f;
		x.line1.push_back(icon);
		RichList::Seg cmd = seg(one_line(!s.target.empty() ? session::short_command(s.target, 120) : s.name, 140));
		cmd.fill = true;
		cmd.tip = s.name;
		x.line1.push_back(cmd);
		x.line1.push_back(right(time_of(s, now), RichList::Tone::Dim));
		auto [st, tone] = state_chip(s);
		if (s.exit_code >= 0) st += std::format(" \xC2\xB7 exit {}", s.exit_code);
		x.line1.push_back(right(st, tone, true));
		RichList::Seg pad;
		pad.width = 18.0f;
		x.line2.push_back(pad);
		RichList::Seg out = seg(s.last_line.empty() ? std::string("(no output yet)") : s.last_line, RichList::Tone::Faint);
		out.fill = true;
		out.size = -1.0f;
		x.line2.push_back(out);
		if (board::active(s)) x.line2.push_back(button("stop", "Stop"));
		x.line2.push_back(button("log", "Log", true, "Its output below, followed"));
		rows.push_back(std::move(x));
	}
	// what can be done
	std::vector<RichList::Seg> acts;
	acts.push_back(text("", RichList::Tone::Faint));
	if (!a.task_id.empty() || !a.tool_use_id.empty() || !a.agent_id.empty()) acts.push_back(button("copy", "Copy id", false, "Copy its task id"));
	if (board::active(a) && a.kind != BgItem::Kind::Cloud) {
		if (a.kind == BgItem::Kind::Pause) acts.push_back(button("stop", "Don't resume"));
		else if (a.kind == BgItem::Kind::Agent) acts.push_back(button("stop", "Stop bot", false, "Stop the subagent (asks first)"));
		else if (!a.session_key.empty()) acts.push_back(button("stop", "Interrupt", false, "Interrupt the session's turn"));
	}
	if (a.state == BgItem::State::Permission) acts.push_back(button("answer", "Answer\xE2\x80\xA6", true, "It waits for your permission: its card in the chat"));
	acts.push_back(button("open", a.kind == BgItem::Kind::Agent ? "Open" : "Open session", a.state != BgItem::State::Permission,
		a.kind == BgItem::Kind::Agent ? "Its own conversation (the subagent viewer)" : "The session"));
	line("actions", std::move(acts));
}

void Background::fill() {
	if (!list_) return;
	const double now = session::Activity::now();
	std::vector<RichList::Row> rows;
	const board::Layout& l = layout_;
	{
		RichList::Row h;
		h.key = "hdr:agents";
		h.header = true;
		RichList::Seg t = seg("BOTS", RichList::Tone::Dim);
		t.bold = true;
		t.size = -1.0f;
		h.line1.push_back(t);
		if (l.agents.empty()) h.line1.push_back(seg("none works in the background right now", RichList::Tone::Faint));
		rows.push_back(std::move(h));
	}
	for (const board::AgentCard& c : l.agents) add_card(rows, c, now);
	if (!l.jobs.empty()) {
		RichList::Row h;
		h.key = "hdr:jobs";
		h.header = true;
		RichList::Seg t = seg(std::format("{} OTHER JOBS \xC2\xB7 {}", jobs_open_ ? "\xE2\x96\xBE" : "\xE2\x96\xB8", l.jobs.size()), RichList::Tone::Dim);
		t.bold = true;
		t.size = -1.0f;
		t.action = "jobs";
		t.tip = "Builds, pipelines, Run targets, shells of the session in front";
		h.line1.push_back(t);
		rows.push_back(std::move(h));
	}
	if (jobs_open_) {
		for (const BgItem& i : l.jobs) {
			RichList::Row r;
			r.key = i.id;
			RichList::Seg icon = seg(board::kind_icon(i.kind), RichList::Tone::Dim);
			icon.width = 20.0f;
			icon.tip = board::kind_word(i.kind);
			r.line1.push_back(icon);
			RichList::Seg name = seg(one_line(i.kind == BgItem::Kind::Shell && !i.target.empty() ? session::short_command(i.target, 120) : i.name, 120));
			name.fill = true;
			r.line1.push_back(name);
			r.line1.push_back(right(time_of(i, now), RichList::Tone::Dim));
			if (i.state != BgItem::State::Running) {
				auto [st, tone] = state_chip(i);
				if (i.exit_code >= 0) st += std::format(" \xC2\xB7 exit {}", i.exit_code);
				r.line1.push_back(right(st, tone, true));
			}
			RichList::Seg where = seg(one_line(i.group_title, 40), RichList::Tone::Accent);
			where.size = -1.0f;
			r.line2.push_back(where);
			RichList::Seg out = seg(i.last_line, RichList::Tone::Faint);
			out.fill = true;
			out.size = -1.0f;
			r.line2.push_back(out);
			const jobs::Job* job = i.kind == BgItem::Kind::Job ? jobs::find(i.target) : nullptr;
			if ((!i.session_key.empty() && board::active(i)) || i.kind == BgItem::Kind::Run || (job && job->stop && board::active(i)))
				r.line2.push_back(button("stop", "Stop"));
			r.line2.push_back(button("open", "Open"));
			r.line2.push_back(button("log", "Log", true));
			rows.push_back(std::move(r));
		}
	}
	list_->set_rows(std::move(rows));
	if (!selected_.empty() && item(owner_of(selected_))) list_->select_key(selected_);
	else {
		selected_ = l.agents.empty() ? std::string() : l.agents.front().agent.id;
		if (!selected_.empty()) list_->select_key(selected_);
	}
	std::string count = l.working == 0 ? std::string("No bot works in the background.") : std::format("{} bot{} working", l.working, l.working == 1 ? "" : "s");
	if (l.waiting) count += std::format(" \xC2\xB7 {} wait{} for you", l.waiting, l.waiting == 1 ? "s" : "");
	if (l.paused) count += std::format(" \xC2\xB7 {} paused", l.paused);
	if (l.finished) count += std::format(" \xC2\xB7 {} finished in the last {} min", l.finished, static_cast<int>(board::kKeepEnded / 60));
	set_text(count_, count);
	modal_->set_badge(l.working ? std::to_string(l.working) : std::string());
	update_queue_button();
	if (!log_.empty() && !item(log_)) log_.clear();
	set_visible(out_box_, !log_.empty());
	show_output(false);
	tick();
}

void Background::update_queue_button() {
	if (queue_button_ == R_INVALID_ID || !Rwidget_is_valid(queue_button_)) return;
	const size_t n = app_.agentmsg().pending_total();
	Rbutton_set_text(queue_button_, n ? std::format("Queue \xC2\xB7 {} \xE2\x80\xBA", n).c_str() : "Queue \xE2\x80\xBA");
}

void Background::show_output(bool force) {
	if (out_ == R_INVALID_ID || log_.empty()) return;
	const BgItem* i = item(log_);
	std::string text, title = "OUTPUT";
	if (i) {
		title = std::format("OUTPUT \xC2\xB7 {}", one_line(i->name, 50));
		session::AgentView* v = i->session_key.empty() ? nullptr : app_.sessions().session_view(i->session_key);
		switch (i->kind) {
		case BgItem::Kind::Shell:
		case BgItem::Kind::Build:
			if (!i->output_file.empty() && !files::is_remote(i->output_file)) text = board::file_tail(i->output_file, 64 * 1024);
			if (text.empty() && v) {
				for (const session::Build& b : v->session().conversation().builds().builds()) {
					if (b.tool_use_id == i->tool_use_id) text = b.output;
				}
			}
			if (text.empty()) text = "(no output yet)";
			text = session::strip_ansi(text);
			break;
		default:
			text = i->last_line;
			if (i->kind == BgItem::Kind::Run) text += "\n\n(Open shows its whole log, followed.)";
			if (i->kind == BgItem::Kind::Pipeline) text += "\n\n(Open shows the pipeline.)";
			break;
		}
	}
	set_text(out_title_, title);
	if (!force && text == shown_out_) return;
	shown_out_ = text;
	Rtext_editor_set_text(out_, text.c_str());
	if (follow_ == R_INVALID_ID || Rcheckbox_is_checked(follow_)) {
		const int last = std::max(0, Rtext_editor_get_line_count(out_) - 1);
		Rtext_editor_scroll_to_line(out_, last);
	}
}

void Background::act(const std::string& id, const std::string& action) {
	const BgItem* found = item(id);
	if (!found) return;
	const BgItem i = *found;
	Sessions& sessions = app_.sessions();
	session::AgentView* v = i.session_key.empty() ? nullptr : sessions.session_view(i.session_key);
	if (action == "toggle") {
		toggle(id);
		return;
	}
	if (action == "log") {
		log_ = id;
		fill();
		show_output(true);
		return;
	}
	if (action == "answer") {
		// its prompt's card: in the caller's chat for a delegated teammate (inside its bubble), else in its session
		modal_->close();
		if (!app_.flows().jump_to_prompt(i.session_key, i.kind == BgItem::Kind::Agent ? (i.agent_id.empty() ? i.task_id : i.agent_id) : std::string()))
			act(id, "open");
		return;
	}
	if (action == "copy") {
		const std::string what = !i.task_id.empty() ? i.task_id : !i.agent_id.empty() ? i.agent_id : !i.tool_use_id.empty() ? i.tool_use_id : i.id;
		Rclipboard_set_text(what.c_str());
		app_.status("Copied {}", what);
		return;
	}
	if (action == "open") {
		if (i.kind == BgItem::Kind::Pipeline) {
			modal_->close();
			app_.ci().open("pipelines");
			return;
		}
		if (i.kind == BgItem::Kind::Run) {
			modal_->close();
			app_.run_center().open(i.target);
			return;
		}
		if (i.kind == BgItem::Kind::Job) {
			if (const jobs::Job* j = jobs::find(i.target); j && j->open) {
				auto open_it = j->open;
				modal_->close();
				open_it();
			}
			return;
		}
		if (i.group == "routines") {
			modal_->close();
			app_.routines().open();
			return;
		}
		if (!v) return;
		modal_->close();
		sessions.open_session(i.session_key);
		v->show();
		// an agent: its own conversation (the subagent viewer); else the chat at the call that started it
		if (i.kind == BgItem::Kind::Agent && !i.tool_use_id.empty() && !v->transcript_path().empty()) {
			v->open_task(i.tool_use_id);
			return;
		}
		const auto& blocks = v->session().conversation().blocks();
		for (size_t b = blocks.size(); b-- > 0;) {
			if (!i.tool_use_id.empty() && blocks[b].tool_id == i.tool_use_id) {
				v->jump_to_block(static_cast<int>(b), {});
				break;
			}
		}
		return;
	}
	if (action == "stop") {
		if (i.kind == BgItem::Kind::Job) {
			if (const jobs::Job* j = jobs::find(i.target); j && j->stop) {
				auto stop_it = j->stop;
				stop_it();
			}
		} else if (i.kind == BgItem::Kind::Run) {
			std::string error;
			if (const run::Target* t = app_.run_center().resolve(i.target, error)) app_.status("{}", app_.run_center().stop(*t));
		} else if (i.kind == BgItem::Kind::Pause) {
			if (v) v->cancel_auto_resume();
		} else if (i.kind == BgItem::Kind::Routine || i.kind == BgItem::Kind::Session) {
			if (v) v->session().interrupt();
		} else if (v) {
			// the existing paths: Claude Code's stop_task, else the command killed (an agent asks first)
			v->stop_task(!i.tool_use_id.empty() ? i.tool_use_id : i.task_id);
		}
		schedule();
	}
}

void Background::on_button(Rid button, void* user_data) {
	auto* self = static_cast<Background*>(user_data);
	const uintptr_t what = reinterpret_cast<uintptr_t>(Rwidget_get_user_handle(button));
	post_ui([self, what] {
		if (what == kQueue) {
			self->modal_->close();
			self->app_.agentmsg().open_queue({});
			return;
		}
		if (what == kBoard) {
			self->modal_->close();
			self->app_.board().open();
			return;
		}
		if (what == kCloseOut) {
			self->log_.clear();
			self->fill();
			return;
		}
		const BgItem* i = self->item(self->log_);
		if (!i) return;
		if ((i->kind == BgItem::Kind::Shell || i->kind == BgItem::Kind::Build) && !i->output_file.empty()) {
			self->modal_->close();
			self->app_.docs().open(fs::path(i->output_file));
		} else {
			self->act(i->id, "open");
		}
	});
}

void Background::test(const std::string& what) {
	if (what == "open") open();
	else if (what == "jobs") {
		if (!is_open()) open();
		set_jobs_open(!jobs_open_);
	} else if (what.starts_with("expand:")) {
		if (!is_open()) open();
		const size_t n = static_cast<size_t>(std::atoi(what.c_str() + 7));
		if (n < layout_.agents.size()) toggle(layout_.agents[n].agent.id);
	} else if (what.starts_with("log:")) {
		if (!is_open()) open();
		const size_t n = static_cast<size_t>(std::atoi(what.c_str() + 4));
		if (n < items_.size()) act(items_[n].id, "log");
	} else if (what == "dump") {
		std::fprintf(stderr, "background: %zu agents, %zu jobs, status \"%s\"\n", layout_.agents.size(), layout_.jobs.size(), board::status_label(layout_).c_str());
		for (const board::AgentCard& c : layout_.agents) {
			const BgItem& i = c.agent;
			std::fprintf(stderr, "agent %s %s state=%d who=%s | %s | %s | steps=%zu shells=%zu\n", board::kind_word(i.kind), i.group_title.c_str(), static_cast<int>(i.state),
				i.who.c_str(), i.name.c_str(), board::current_line(i).c_str(), i.steps.size(), c.shells.size());
			for (const BgItem& s : c.shells) std::fprintf(stderr, "  shell %s | %s\n", s.name.c_str(), s.last_line.c_str());
		}
		for (const BgItem& i : layout_.jobs) std::fprintf(stderr, "job %s %s | %s\n", board::kind_word(i.kind), i.name.c_str(), i.last_line.c_str());
	}
}

} // namespace ed
