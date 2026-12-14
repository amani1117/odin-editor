#include "inbox/inbox.hpp"
#include "core/brand.hpp"
#include "remote/remote_routines.hpp"

#include "app/editor_app.hpp"
#include "ci/ci_center.hpp"
#include "session/agent_protocol.hpp"
#include "session/chat_view.hpp"
#include "session/session_model.hpp"
#include "session/sessions.hpp"
#include "core/files.hpp"
#include "core/modal_panel.hpp"
#include "core/process.hpp"
#include "core/rich_list.hpp"
#include "core/signals.hpp"
#include "core/toast.hpp"
#include "core/ui_kit.hpp"
#include "daemon/daemon_client.hpp"
#include "daemon/daemon_model.hpp"
#include "editor/document_manager.hpp"
#include "engine/engine.hpp"
#include "git/git.hpp"
#include "team/team.hpp"

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <format>
#include <map>
#include <set>

namespace ed {

namespace {

int64_t now_seconds() {
	return std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count();
}

std::string ago(int64_t t, int64_t now) {
	if (t <= 0) return {};
	const int64_t d = std::max<int64_t>(0, now - t);
	if (d < 60) return "now";
	if (d < 3600) return std::format("{}m ago", d / 60);
	if (d < 86400) return std::format("{}h ago", d / 3600);
	return std::format("{}d ago", d / 86400);
}

std::string one_line(std::string s, size_t max = 140) {
	for (char& c : s) {
		if (c == '\n' || c == '\r' || c == '\t') c = ' ';
	}
	if (s.size() > max) s = s.substr(0, max) + "\xE2\x80\xA6";
	return s;
}

fs::path file_of() { return files::config_dir() / "inbox.json"; }

// a run of the background service: the session it ran, on its engine, if it recorded one
bool run_can_open(const inbox::Item& it) { return !daemon::run_session_id(it.data).empty(); }

RichList::Tone tone_of(const std::string& kind) {
	if (kind == "approval" || kind == "permission" || kind == "question" || kind == "paused") return RichList::Tone::Warning;
	if (kind == "stalled" || kind == "conflict" || kind == "pipeline") return RichList::Tone::Danger;
	if (kind == "draft") return RichList::Tone::Accent;
	if (kind == "result") return RichList::Tone::Success;
	return RichList::Tone::Info;
}

} // namespace

Inbox::Inbox(EditorApp& app) : Module(app) {}
Inbox::~Inbox() { *alive_ = false; }

void Inbox::init() {
	store_.load(file_of());
	store_.prune(now_seconds());
	auto& c = app_.commands();
	c.add("inbox.show", "Waiting for You... (prompts, reviews, drafts, failed pipelines)", "Mod+Alt+W", [this] { open(); });
	// every permission / MCP input still asked, of any session and any of its agents: the inbox on
	// the first (they sort first); answered there or in the session's chat
	c.add("claude.pending_permissions", "AI: Pending Permissions", "", [this] {
		refresh();
		std::string first;
		size_t n = 0;
		for (const inbox::Item& it : items_) {
			if (it.kind != "permission" && it.kind != "question" && it.kind != "approval") continue;
			if (first.empty()) first = it.id;
			++n;
		}
		if (first.empty()) {
			app_.status("AI: no permission is pending.");
			return;
		}
		app_.status("AI: {} pending permission{}", n, n == 1 ? "" : "s");
		open_item(first);
	});
	// what the sessions say changed: read again (coalesced)
	app_.sessions().on_activity([this, alive = std::weak_ptr<bool>(alive_)] {
		if (const auto a = alive.lock(); a && *a) schedule_refresh();
	});
	// a watched pipeline failed: kept until dismissed
	signal_id_ = signals::subscribe([this](const signals::Signal& s) {
		if (s.kind != "pipeline_failed") return;
		inbox::Item it;
		it.id = std::format("pipeline:{}:{}", s.dir, s.get("pipeline.id"));
		it.kind = "pipeline";
		it.title = std::format("{} \xC2\xB7 {}", s.get("repo.name"), s.get("pipeline.verdict").empty() ? "pipeline #" + s.get("pipeline.id") + " failed" : s.get("pipeline.verdict"));
		it.body = std::format("Pipeline [#{}]({}) of `{}` failed{}.", s.get("pipeline.id"), s.get("pipeline.url"), s.get("pipeline.ref"),
			s.get("failed.jobs").empty() ? std::string() : " in **" + s.get("failed.jobs") + "**");
		it.dir = s.dir;
		it.who = s.get("who");
		it.emoji = s.get("who.emoji");
		it.time = now_seconds();
		it.data = Json::object({ { "url", s.get("pipeline.url") }, { "ref", s.get("pipeline.ref") }, { "job", s.get("failed.job") },
			{ "job_id", s.get("failed.job_id") }, { "project", s.get("failed.project") } });
		add(std::move(it), false); // the pipeline's own toast told already
	});
	schedule_refresh();
	// started from a notification of the background service: on that item
	if (const char* id = brand::env("OPEN_INBOX"); id && *id) {
		const std::string item_id = id;
		post_ui([this, item_id, alive = std::weak_ptr<bool>(alive_)] {
			if (const auto a = alive.lock(); a && *a) open_item(item_id);
		});
	}
}

void Inbox::remove_kept(const std::string& id) {
	if (!store_.remove(id)) return;
	save();
	refresh();
}

void Inbox::open_item(const std::string& id) {
	store_.load(file_of()); // what the service wrote while no editor ran
	refresh();
	open();
	selected_ = id;
	if (list_) list_->select_key(id, true);
}

void Inbox::shutdown() {
	*alive_ = false;
	signals::unsubscribe(signal_id_);
	refresh_timer_.cancel();
	approval_timers_.clear();
	// tools still waiting get an answer rather than waiting forever
	for (Approval& a : approvals_) a.reply(Json::object({ { "result", Json::object({ { "text", "The editor closed before the user chose." }, { "is_error", true } }) } }));
	approvals_.clear();
	save();
}

void Inbox::save() { store_.save(file_of()); }

void Inbox::schedule_refresh() {
	if (refresh_timer_.active()) return;
	refresh_timer_.start(0.3, false, [this] { refresh(); });
}

const inbox::Item* Inbox::item(const std::string& id) const {
	for (const inbox::Item& it : items_) {
		if (it.id == id) return &it;
	}
	return nullptr;
}

void Inbox::refresh() {
	const int64_t now = now_seconds();
	std::set<std::string> before;
	for (const inbox::Item& it : items_) before.insert(it.id);
	std::vector<inbox::Item> list = store_.items();
	auto face = [this](inbox::Item& it, const std::string& agent) {
		const team::Teammate& t = app_.team().who(agent);
		it.who = t.name;
		it.emoji = t.emoji;
		it.mascot = t.mascot;
		it.color = t.color;
	};
	std::set<std::string> background_prompts; // prompts of routines' sessions: told here (their sessions are quiet)
	for (const Sessions::Waiting& w : app_.sessions().waiting_items()) {
		const std::string place = fs::path(w.folder).filename().string();
		for (const auto& p : w.prompts) {
			inbox::Item it;
			it.id = std::format("prompt:{}:{}", w.key, p.block);
			it.kind = p.question ? "question" : "permission";
			it.title = p.question ? std::format("asks a question \xC2\xB7 {}", one_line(w.title, 60))
				: p.elicitation ? std::format("{} asks for input: {}", p.tool, one_line(p.arg, 80))
								: std::format("wants to {} {}", p.tool == "Bash" ? "run" : "use", one_line(p.tool == "Bash" ? p.arg : p.tool + (p.arg.empty() ? "" : " " + p.arg), 90));
			it.body = p.question ? std::string("Answer it in the session's chat.") : std::format("```\n{}\n```\n{}", p.arg.empty() ? p.tool : p.arg, p.why);
			it.session = w.key;
			it.dir = w.folder;
			it.time = p.when ? p.when : now;
			it.data = Json::object({ { "block", static_cast<double>(p.block) }, { "elicitation", p.elicitation } });
			// who asks: a subagent / background agent as itself (a teammate's face; another agent: its
			// type beside the session's teammate)
			face(it, p.agent.empty() ? w.agent : p.agent);
			if (!p.agent.empty() && !app_.team().find(p.agent)) {
				face(it, w.agent);
				it.who += " (" + p.agent + ")";
			}
			if (!p.agent.empty()) it.body += std::format("\n\nAsked by the {} bot, not the main session.", p.agent);
			if (app_.sessions().is_background(w.key)) background_prompts.insert(it.id);
			list.push_back(std::move(it));
		}
		if (!w.stall.empty()) {
			inbox::Item it;
			it.id = "stalled:" + w.key;
			it.kind = "stalled";
			it.title = std::format("{} \xC2\xB7 {}", one_line(w.title, 60), w.stall);
			it.body = "The session works but nothing came from it for a while (the computer slept, the network, a stuck call). **Resume** interrupts it and asks it to go on.";
			it.session = w.key;
			it.dir = w.folder;
			it.time = now;
			face(it, w.agent);
			list.push_back(std::move(it));
		}
		if (!w.paused.empty()) {
			inbox::Item it;
			it.id = "paused:" + w.key;
			it.kind = "paused";
			it.title = std::format("{} \xC2\xB7 usage limit \xC2\xB7 {}", one_line(w.title, 60), w.paused);
			it.body = w.paused_detail;
			it.session = w.key;
			it.dir = w.folder;
			it.time = w.paused_since;
			face(it, w.agent);
			list.push_back(std::move(it));
		}
		if (!w.status.empty()) {
			inbox::Item it;
			it.id = std::format("waiting:{}:{}", w.key, w.status_time);
			it.kind = "waiting";
			it.title = std::format("waits: {}", one_line(w.status, 100));
			it.body = w.status;
			it.session = w.key;
			it.dir = w.folder;
			it.time = w.status_time;
			face(it, w.agent);
			if (!store_.dismissed(it.id)) list.push_back(std::move(it));
		}
		for (const auto& m : w.reviews) {
			inbox::Item it;
			it.id = std::format("review:{}:{}", w.key, m.path);
			it.kind = "review";
			it.title = std::format("review {}", fs::path(m.path).filename().string());
			it.body = std::format("`{}`\n\n{}", m.path, m.note);
			it.session = w.key;
			it.dir = w.folder;
			it.time = m.time;
			it.data = Json::object({ { "path", m.path } });
			face(it, w.agent);
			if (!store_.dismissed(it.id)) list.push_back(std::move(it));
		}
		for (const auto& [root, n] : w.conflicts) {
			inbox::Item it;
			it.id = std::format("conflict:{}:{}", w.key, root);
			it.kind = "conflict";
			it.title = std::format("{} file{} in conflict in {}", n, n == 1 ? "" : "s", fs::path(root).filename().string());
			it.body = "A merge / rebase left conflicts: **Resolve** opens the editor's 3-way resolver.";
			it.session = w.key;
			it.dir = root;
			it.time = now;
			face(it, w.agent);
			if (!store_.dismissed(it.id)) list.push_back(std::move(it));
		}
		(void)place;
	}
	for (const Approval& a : approvals_) {
		inbox::Item it;
		it.id = "approval:" + a.id;
		it.kind = "approval";
		it.title = a.title;
		it.body = a.body;
		it.session = a.session;
		it.time = a.time;
		face(it, std::string());
		if (!a.session.empty()) {
			for (const Sessions::Waiting& w : app_.sessions().waiting_items()) {
				if (w.key == a.session) face(it, w.agent);
			}
		}
		Json acts = Json::array();
		for (const std::string& s : a.actions) acts.push(Json(s));
		it.data = Json::object({ { "actions", std::move(acts) } });
		list.push_back(std::move(it));
	}
	inbox::sort_items(list);
	items_ = std::move(list);
	count_ = items_.size();
	update_badge();
	// a routine's session asks: its face says it (a shown session's prompt is told by its tab)
	for (const inbox::Item& it : items_) {
		if (!before.count(it.id) && background_prompts.count(it.id)) notify(it);
	}
	if (modal_ && modal_->visible()) fill_list();
}

void Inbox::update_badge() {
	const Rid badge = app_.widget("tb.inbox");
	if (badge == R_INVALID_ID) return;
	set_visible(badge, count_ > 0);
	set_text(badge, std::format("\xF0\x9F\x93\xA5 {}", count_));
}

void Inbox::notify(const inbox::Item& it) {
	const std::string text = std::format("{} {} {}", it.emoji, it.who.empty() ? std::string("Agent") : it.who, it.title);
	const std::string id = it.id;
	const Rid face = it.mascot.empty() ? R_INVALID_ID : app_.team().texture(it.mascot, it.color);
	auto go = [this, id] {
		open();
		selected_ = id;
		if (list_) list_->select_key(id, true);
	};
	if (face != R_INVALID_ID) app_.toast().show_as(face, Toast::Kind::Info, text, "Open", go, 8.0);
	else app_.toast().show(Toast::Kind::Info, text, "Open", go, 8.0);
	if (!Rwindow_is_active(app_.window())) {
		fs::path png;
		if (const team::Teammate* t = app_.team().find(it.who)) png = app_.team().mascot_png(*t);
		const auto argv = session::notify_argv(std::format("{} {}", it.emoji, it.who.empty() ? std::string("Agent") : it.who), it.title, png);
		run_async_slow([argv] { Process::run(argv, {}); });
	}
}

void Inbox::add(inbox::Item it, bool notify_user) {
	if (it.time == 0) it.time = now_seconds();
	if (it.who.empty() && !it.mascot.empty()) it.who = "Agent";
	const bool fresh = store_.find(it.id) == nullptr;
	const inbox::Item copy = it;
	if (!store_.add(std::move(it))) return; // dismissed before
	store_.prune(now_seconds());
	save();
	refresh();
	if (notify_user && fresh) notify(copy);
}

void Inbox::request_approval(Approval a) {
	if (a.time == 0) a.time = now_seconds();
	static int counter = 0;
	a.id = std::format("{}-{}", a.time, ++counter);
	if (a.actions.empty()) a.actions = { "Approve" };
	const std::string id = a.id;
	const int timeout = std::clamp(a.timeout_s, 10, 7 * 24 * 3600);
	approvals_.push_back(std::move(a));
	refresh();
	if (const inbox::Item* it = item("approval:" + id)) notify(*it);
	// unanswered in time: the tool goes on without it
	auto& t = approval_timers_[id];
	t = std::make_unique<Timer>();
	t->start(static_cast<double>(timeout), false, [this, id] { finish_approval(id, ""); });
}

void Inbox::finish_approval(const std::string& id, const std::string& choice) {
	for (auto it = approvals_.begin(); it != approvals_.end(); ++it) {
		if (it->id != id) continue;
		const std::string text = choice.empty() ? std::string("The user did not choose in time. Do not go on with what needed the approval.")
			: choice == "\x01" "decline" ? std::string("The user declined. Do not go on with it.")
									  : "The user chose: " + choice;
		it->reply(Json::object({ { "result", Json::object({ { "text", text }, { "is_error", false } }) } }));
		approvals_.erase(it);
		break;
	}
	// its timer goes after this call (it may be the one calling)
	if (auto t = approval_timers_.find(id); t != approval_timers_.end()) {
		std::shared_ptr<Timer> gone(std::move(t->second));
		approval_timers_.erase(t);
		gone->cancel();
		post_ui([gone] {});
	}
	refresh();
}

std::vector<std::pair<std::string, std::string>> Inbox::actions_of(const inbox::Item& it) const {
	std::vector<std::pair<std::string, std::string>> out; // the last one is the primary
	const std::string& k = it.kind;
	if (k == "permission" && it.data["elicitation"].as_bool()) out = { { "open", "Open session" }, { "deny", "Decline" }, { "allow", "Accept" } };
	else if (k == "permission") out = { { "open", "Open session" }, { "rule", "Always allow..." }, { "deny", "Deny" }, { "allow", "Allow once" } };
	else if (k == "question") out = { { "open", "Answer in the chat" } };
	else if (k == "approval") {
		out.push_back({ "decline", "Decline" });
		for (const Json& a : it.data["actions"].items()) out.push_back({ "approve:" + a.as_string(), a.as_string() });
	} else if (k == "review") out = { { "open", "Open session" }, { "reviewed", "Reviewed" }, { "diff", "Open diff" } };
	else if (k == "waiting") out = { { "dismiss", "Dismiss" }, { "open", "Open session" } };
	else if (k == "stalled") out = { { "open", "Open session" }, { "stop", "Stop" }, { "resume", "Resume" } };
	else if (k == "paused") out = { { "open", "Open session" }, { "limit:cancel", "Don't resume" }, { "limit:resume", "Resume now" } };
	else if (k == "conflict") out = { { "dismiss", "Dismiss" }, { "open", "Open session" }, { "resolve", "Resolve" } };
	else if (k == "pipeline") out = { { "dismiss", "Dismiss" }, { "send", "Send to bot" }, { "pipeline", "Open" } };
	else if (k == "draft") {
		if (it.data["type"].as_string() == "mr_reply") out = { { "discard", "Discard" }, { "open", "Open session" }, { "copy", "Copy" }, { "post", "Post reply" } };
		else out = { { "discard", "Discard" }, { "open", "Open session" }, { "copy", "Copy" }, { "send", "Send to bot" } };
	} else out = { { "dismiss", "Dismiss" }, { "open", "Open session" } };
	// a run of the background service: its session resumes here
	if (it.session.empty() && !run_can_open(it)) std::erase_if(out, [](const auto& a) { return a.first == "open"; });
	return out;
}

void Inbox::act(const std::string& id, const std::string& action) {
	const inbox::Item* found = item(id);
	if (!found) return;
	const inbox::Item it = *found; // the list changes under the action
	Sessions& claude = app_.sessions();
	auto edited = [&] {
		if (editor_ == R_INVALID_ID || selected_ != id) return it.body;
		const char* t = Rtext_editor_get_text(editor_);
		return std::string(t ? t : "");
	};
	auto drop = [&] {
		if (it.kind == "approval") return;
		store_.dismiss(it.id, now_seconds());
		save();
	};
	// a card of the background service (a prompt of its run, a request_approval): the service answers
	if (it.data["daemon"].as_bool() && (action == "decline" || action.starts_with("approve:"))) {
		const bool declined = action == "decline";
		const std::string choice = declined ? std::string() : action.substr(8);
		// a card of a host's routines service goes back there (remote/remote_routines)
		if (const std::string host = it.data["host"].as_string(); !host.empty()) {
			RemoteRoutines::answer(host, it.data["host_id"].as_string_or(id), choice, declined);
		} else {
			run_async_slow([id, choice, declined] {
				std::string error;
				daemon::service_call("answer", Json::object({ { "id", id }, { "choice", choice }, { "declined", declined } }), error);
			});
		}
		store_.remove(id);
		save();
		refresh();
		return;
	}
	if (action == "open") {
		if (modal_) modal_->close();
		if (it.session.empty() && run_can_open(it)) {
			claude.resume_session(daemon::run_session_id(it.data), daemon::run_engine(it.data), it.data["cwd"].as_string().empty() ? it.dir : it.data["cwd"].as_string(),
				it.data["title"].as_string().empty() ? it.title : it.data["title"].as_string());
			return;
		}
		claude.open_session(it.session);
		return;
	}
	if (action == "allow" || action == "deny") {
		claude.answer_prompt(it.session, static_cast<size_t>(it.data["block"].as_number(0)), action == "allow");
	} else if (action == "rule") {
		if (modal_) modal_->close();
		claude.always_allow(it.session, static_cast<size_t>(it.data["block"].as_number(0)));
		return;
	} else if (action == "decline") {
		finish_approval(it.id.substr(9), "\x01" "decline");
		return;
	} else if (action.starts_with("approve:")) {
		finish_approval(it.id.substr(9), action.substr(8));
		return;
	} else if (action == "reviewed") {
		claude.review_done(it.session, it.data["path"].as_string());
	} else if (action == "diff") {
		std::string message;
		if (modal_) modal_->close();
		if (!claude.show_session_diff(it.session, fs::path(it.data["path"].as_string()), {}, message)) app_.status(message);
		return;
	} else if (action == "resume" || action == "stop") {
		claude.stalled_action(it.session, action == "stop");
	} else if (action == "limit:resume" || action == "limit:cancel") {
		claude.paused_action(it.session, action.substr(6));
	} else if (action == "resolve") {
		if (modal_) modal_->close();
		app_.git().resolve_in(fs::path(it.dir));
		return;
	} else if (action == "pipeline") {
		if (modal_) modal_->close();
		app_.ci().open("pipelines");
		return;
	} else if (action == "copy") {
		const std::string text = edited();
		Rclipboard_set_text(text.c_str());
		app_.status("Copied.");
		return;
	} else if (action == "send") {
		std::string text = edited();
		if (it.kind == "pipeline")
			text = std::format("The pipeline {} of `{}` failed in `{}`. Read its log (job_log of the editor's tools, job {}), find why, fix it and say what you changed.",
				it.data["url"].as_string(), it.data["ref"].as_string(), it.data["job"].as_string(), it.data["job_id"].as_string());
		if (modal_) modal_->close();
		claude.draft_prompt(text, fs::path(it.dir));
		drop();
	} else if (action == "post") {
		const std::string body = edited();
		if (body.find_first_not_of(" \t\r\n") == std::string::npos) return;
		const std::string where = it.data["mr_title"].as_string();
		if (!confirm(app_.window(), "Post reply", std::format("Post this reply on !{} {}?\n\n{}", static_cast<long long>(it.data["iid"].as_number(0)), where, one_line(body, 400)))) return;
		std::weak_ptr<bool> alive = alive_;
		const std::string dir = it.data["dir"].as_string().empty() ? it.dir : it.data["dir"].as_string();
		app_.ci().post_mr_reply(fs::path(dir),
			it.data["project_path"].as_string(), static_cast<long long>(it.data["iid"].as_number(0)), it.data["thread"].as_string(), body,
			[this, alive, id](bool ok, std::string error) {
				const auto a = alive.lock();
				if (!a || !*a) return;
				if (!ok) {
					app_.toast().show(Toast::Kind::Error, "Reply not posted: " + one_line(error, 120));
					return;
				}
				app_.status("Reply posted.");
				store_.dismiss(id, now_seconds());
				save();
				refresh();
			});
		return;
	} else if (action == "discard" || action == "dismiss") {
		drop();
	}
	refresh();
}

void Inbox::test_action(const std::string& id, const std::string& action) {
	if (!id.empty()) {
		act(id, action);
		return;
	}
	if (!selected_.empty()) act(selected_, action);
	else if (!items_.empty()) act(items_.front().id, action);
}

// ---------------------------------------------------------------------------
//  The modal
// ---------------------------------------------------------------------------

void Inbox::open() {
	if (!build_modal()) return;
	refresh();
	modal_->open();
	fill_list();
	if (list_) {
		if (selected_.empty() && !items_.empty()) list_->select(0, true);
		list_->focus();
	}
}

bool Inbox::build_modal() {
	if (modal_) return root_ != R_INVALID_ID;
	const Rid find_bar = app_.widget("findwidget");
	const Rid overlay = find_bar != R_INVALID_ID ? Rwidget_get_parent(find_bar) : R_INVALID_ID;
	if (overlay == R_INVALID_ID) return false;
	modal_ = std::make_unique<ModalPanel>(overlay, files::generic(app_.ui_dir()), "Waiting for you", "bell", "inbox.content");
	modal_->set_size_policy("inbox", 0.78f, 0.78f);
	const std::string path = files::generic(app_.ui_dir() / "panels" / "inbox.xml");
	root_ = Rwidget_create_from_xml_file(path.c_str());
	if (root_ == R_INVALID_ID) return false;
	Rwidget_add_child(modal_->content(), root_);
	Rslot_set_fill(root_, 1.0f);
	auto w = [this](const char* name) { return find_widget(root_, name); };
	title_ = w("inbox.title");
	meta_ = w("inbox.meta");
	body_box_ = w("inbox.body.box");
	empty_ = w("inbox.empty");
	count_label_ = w("inbox.count");
	for (int i = 0; i < 5; ++i) {
		buttons_[i] = w(std::format("inbox.b{}", i).c_str());
		Rwidget_set_user_handle(buttons_[i], reinterpret_cast<void*>(static_cast<uintptr_t>(i)));
		Rbutton_set_clicked_callback(buttons_[i], &Inbox::on_button, this);
	}
	list_ = std::make_unique<RichList>();
	Rwidget_add_child(w("inbox.list.box"), list_->widget());
	Rslot_set_fill(list_->widget(), 1.0f);
	list_->set_empty_text("Nothing waits for you.");
	list_->on_select = [this](int index) {
		const auto* row = list_->selected_row();
		selected_ = row ? row->key : std::string();
		(void)index;
		show_selected();
	};
	list_->on_activate = [this](int) {
		const inbox::Item* it = item(selected_);
		if (!it) return;
		const auto acts = actions_of(*it);
		if (!acts.empty()) act(it->id, acts.back().first);
	};
	list_->on_action = [this](int index, const std::string& action) {
		if (index < 0 || static_cast<size_t>(index) >= list_->rows().size()) return;
		const std::string id = list_->rows()[static_cast<size_t>(index)].key;
		post_ui([this, id, action] { act(id, action); });
	};
	conv_ = std::make_unique<session::Conversation>();
	view_ = std::make_unique<session::ChatView>(Rfont_get_default(), app_.code_font(), app_.config().font_size);
	Rwidget_add_child(body_box_, view_->widget());
	Rslot_set_fill(view_->widget(), 1.0f);
	view_->set_conversation(conv_.get());
	view_->fold_steps = false;
	view_->document = true;
	view_->on_open_location = [this](const fs::path& p, int line, int column, int, bool) {
		app_.docs().open_at(p, { std::max(0, line - 1), std::max(0, column - 1) });
	};
	editor_ = Rtext_editor_create(nullptr);
	Rtext_editor_set_line_numbers(editor_, R_FALSE);
	Rtext_editor_set_completion(editor_, R_FALSE);
	Rtext_editor_set_word_wrap(editor_, R_TRUE);
	Rwidget_add_child(w("inbox.edit.box"), editor_);
	Rslot_set_fill(editor_, 1.0f);
	modal_->on_open = [this] {
		if (list_) list_->focus();
	};
	return true;
}

void Inbox::fill_list() {
	if (!list_) return;
	const int64_t now = now_seconds();
	std::vector<RichList::Row> rows;
	for (const inbox::Item& it : items_) {
		RichList::Row r;
		r.key = it.id;
		RichList::Seg chip{ inbox::kind_label(it.kind), tone_of(it.kind) };
		chip.chip = true;
		chip.size = -1.0f;
		r.line1.push_back(chip);
		RichList::Seg who{ (it.emoji.empty() ? std::string() : it.emoji + " ") + it.who, RichList::Tone::Accent };
		if (!it.who.empty() || !it.emoji.empty()) r.line1.push_back(who);
		RichList::Seg title{ it.title };
		title.fill = true;
		r.line1.push_back(title);
		// one-click answers, on the right
		auto acts = actions_of(it);
		const size_t shown = it.kind == "permission" ? 2 : std::min<size_t>(acts.size(), 2);
		std::vector<std::pair<std::string, std::string>> quick;
		if (it.kind == "permission") quick = { { "deny", "Deny" }, { "allow", "Allow" } };
		else if (acts.size() >= shown) quick.assign(acts.end() - static_cast<std::ptrdiff_t>(shown), acts.end());
		std::string where = it.dir.empty() ? std::string() : fs::path(it.dir).filename().string();
		RichList::Seg meta{ where.empty() ? ago(it.time, now) : where + " \xC2\xB7 " + ago(it.time, now), RichList::Tone::Dim };
		meta.fill = true;
		meta.size = -1.0f;
		r.line2.push_back(meta);
		for (auto q = quick.rbegin(); q != quick.rend(); ++q) {
			RichList::Seg b{ q->second, q->first == "allow" || q == quick.rbegin() ? RichList::Tone::Accent : RichList::Tone::Dim };
			b.action = q->first;
			b.right = true;
			b.chip = true;
			b.size = -1.0f;
			r.line2.push_back(b);
		}
		rows.push_back(std::move(r));
	}
	list_->set_rows(std::move(rows));
	set_text(count_label_, items_.empty() ? std::string("Nothing waits for you") : std::format("{} waiting", items_.size()));
	set_visible(empty_, items_.empty());
	set_visible(body_box_, !items_.empty());
	set_visible(find_widget(root_, "inbox.card"), !items_.empty());
	if (!selected_.empty()) list_->select_key(selected_);
	if (list_->selected() < 0 && !items_.empty()) list_->select(0, false);
	const auto* row = list_->selected_row();
	selected_ = row ? row->key : std::string();
	show_selected();
}

void Inbox::show_selected() {
	if (!modal_) return;
	const inbox::Item* it = item(selected_);
	const bool draft = it && it->kind == "draft";
	set_visible(find_widget(root_, "inbox.edit.box"), draft);
	set_visible(body_box_, it && !draft);
	button_actions_.clear();
	for (Rid b : buttons_) set_visible(b, false);
	if (!it) {
		set_text(title_, "");
		set_text(meta_, "");
		set_visible(find_widget(root_, "inbox.banner"), false);
		return;
	}
	set_text(title_, std::format("{} {}", it->emoji, it->title));
	std::string meta = it->who.empty() ? std::string() : it->who;
	if (!it->dir.empty()) meta += (meta.empty() ? "" : " \xC2\xB7 ") + files::generic(fs::path(it->dir));
	if (const std::string a = ago(it->time, now_seconds()); !a.empty()) meta += (meta.empty() ? "" : " \xC2\xB7 ") + a;
	if (!it->session.empty()) meta += " \xC2\xB7 session: " + app_.sessions().session_title(it->session);
	set_text(meta_, meta);
	{
		// the banner takes the item's color: red a failure, amber what waits on you, blue the rest
		const Rid banner = find_widget(root_, "inbox.banner");
		const bool bad = it->kind == "pipeline" || it->kind == "conflict" || it->kind == "stalled";
		const bool asks = it->kind == "approval" || it->kind == "waiting" || it->kind == "paused";
		set_class(banner, "chip-red", bad);
		set_class(banner, "chip-amber", asks && !bad);
		set_class(banner, "chip-cyan", !bad && !asks);
		set_text(meta_, (bad ? "\xE2\x9C\x95  " : asks ? "\xE2\x97\x86  " : "") + meta);
		set_visible(banner, !meta.empty());
	}
	if (draft) {
		if (editing_id_ != it->id) {
			editing_id_ = it->id;
			Rtext_editor_set_text(editor_, it->body.c_str());
		}
	} else {
		conv_->clear();
		Json content = Json::array();
		content.push(Json::object({ { "type", "text" }, { "text", it->body.empty() ? it->title : it->body } }));
		conv_->apply(Json::object({ { "type", "assistant" },
			{ "message", Json::object({ { "id", "inbox-" + it->id }, { "role", "assistant" }, { "content", std::move(content) } }) } }));
		conv_->settle();
		for (size_t i = 0; i < conv_->size(); ++i) conv_->block(i).revision = ++revision_;
		if (!it->dir.empty()) view_->set_link_roots({ fs::path(it->dir) });
		view_->refresh();
		view_->scroll_to_top();
	}
	const auto acts = actions_of(*it);
	// the last action is the primary (the last button)
	const size_t n = std::min<size_t>(acts.size(), 5);
	for (size_t i = 0; i < n; ++i) {
		const auto& [action, label] = acts[acts.size() - n + i];
		const Rid b = buttons_[5 - n + i];
		set_text(b, label);
		set_visible(b, true);
	}
	button_actions_.assign(5, "");
	for (size_t i = 0; i < n; ++i) button_actions_[5 - n + i] = acts[acts.size() - n + i].first;
}

void Inbox::on_button(Rid button, void* user_data) {
	auto* self = static_cast<Inbox*>(user_data);
	const size_t i = reinterpret_cast<uintptr_t>(Rwidget_get_user_handle(button));
	if (i >= self->button_actions_.size() || self->button_actions_[i].empty()) return;
	const std::string id = self->selected_, action = self->button_actions_[i];
	post_ui([self, id, action] { self->act(id, action); });
}

} // namespace ed
