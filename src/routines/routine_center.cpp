#include "routines/routine_center.hpp"

#include "app/editor_app.hpp"
#include "ci/ci_center.hpp"
#include "ci/ci_model.hpp"
#include "session/sessions.hpp"
#include "core/config.hpp"
#include "core/files.hpp"
#include "core/ipc.hpp"
#include "core/process.hpp"
#include "core/toml_edit.hpp"
#include "core/json.hpp"
#include "core/modal_panel.hpp"
#include "core/rich_list.hpp"
#include "core/toast.hpp"
#include "daemon/autostart.hpp"
#include "daemon/daemon_client.hpp"
#include "daemon/daemon_model.hpp"
#include "core/ui_kit.hpp"
#include "inbox/inbox.hpp"
#include "team/team.hpp"
#include "workspace/workspace.hpp"

#include <algorithm>
#include <chrono>
#include <ctime>
#include <format>
#include <thread>

namespace ed {

using routines::Routine;

namespace {

constexpr size_t kMaxRunning = 2;
constexpr size_t kMaxQueued = 10;

int64_t now_seconds() {
	return std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count();
}

std::tm local(int64_t t) {
	const std::time_t tt = static_cast<std::time_t>(t);
	std::tm out{};
#ifdef _WIN32
	localtime_s(&out, &tt);
#else
	localtime_r(&tt, &out);
#endif
	return out;
}

std::string ago(int64_t t, int64_t now) {
	if (t <= 0) return {};
	const int64_t d = std::max<int64_t>(0, now - t);
	if (d < 60) return "now";
	if (d < 3600) return std::format("{}m ago", d / 60);
	if (d < 86400) return std::format("{}h ago", d / 3600);
	return std::format("{}d ago", d / 86400);
}

std::string when_text(int64_t t, int64_t now) {
	if (t <= 0) return {};
	static const char* days[] = { "Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat" };
	const std::tm a = local(t), b = local(now);
	if (a.tm_yday == b.tm_yday && a.tm_year == b.tm_year) return std::format("today {:02}:{:02}", a.tm_hour, a.tm_min);
	return std::format("{} {:02}:{:02}", days[a.tm_wday], a.tm_hour, a.tm_min);
}

std::string trimmed(std::string s) {
	while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back()))) s.pop_back();
	size_t a = 0;
	while (a < s.size() && std::isspace(static_cast<unsigned char>(s[a]))) ++a;
	return s.substr(a);
}

fs::path user_file() { return files::config_dir() / "routines.toml"; }
fs::path state_file() { return files::config_dir() / "routines-state.json"; }
// <root>/.odin/routines.toml, else the older <root>/.claude/editor-routines.toml while only it exists
fs::path project_file(const fs::path& root) { return routines::project_file(root); }

std::string input_text(Rid input) {
	const char* t = input != R_INVALID_ID ? Rtext_input_get_text(input) : nullptr;
	return t ? t : "";
}

} // namespace

RoutineCenter::RoutineCenter(EditorApp& app) : Module(app) {}
RoutineCenter::~RoutineCenter() { *alive_ = false; }

void RoutineCenter::init() {
	auto& c = app_.commands();
	c.add("routines.show", "Routines... (bots that run by themselves: on a failed pipeline, a comment, a schedule)", "", [this] { open(); });
	// the background service: routines go on with the editor closed (daemon/)
	// TODO(settings): a switch in Settings › Claude for these (the XML is being redesigned)
	c.add("routines.background.keep", "Routines: Keep Running After the Editor Closes (the default: a background service the editor starts)", "",
		[this] { service_command("keep"); });
	c.add("routines.background.install", "Routines: Start at Login (the background service starts with your session, also with no editor)", "",
		[this] { service_command("install"); });
	c.add("routines.background.uninstall", "Routines: Stop Running in the Background (the editor runs them while it is open)", "",
		[this] { service_command("uninstall"); });
	c.add("routines.background.status", "Routines: Background Service Status", "", [this] { service_command("status"); });
	c.add("routines.background.pause", "Routines: Pause / Resume the Background Routines", "", [this] { service_command("pause"); });
	load_state();
	// the service runs: it owns the routines (this editor never runs one too)
	delegated_ = daemon::service_running();
	load();
	// a routine is on and nothing runs it in the background: the service, started now
	ensure_service();
	// the service as Custom Editor installed it to start with the session (before the rename to
	// Odin): installed again under the new names, the old one stopped and removed
	run_async_slow([exe = files::generic(files::executable_path())] {
		std::string error;
		autostart::migrate_legacy(exe, error);
	});
	signal_id_ = signals::subscribe([this](const signals::Signal& s) { on_signal(s); });
	// another workspace: its projects' routines
	app_.workspace().on_changed([this, alive = std::weak_ptr<bool>(alive_)](bool) {
		const auto a = alive.lock();
		if (!a || !*a) return;
		load();
		ensure_service();
		if (modal_ && modal_->visible()) fill_list();
	});
	// a schedule missed while the editor was closed (once, a little after startup)
	post_ui([this, alive = std::weak_ptr<bool>(alive_)] {
		if (const auto a = alive.lock(); a && *a) catch_up();
	});
}

void RoutineCenter::shutdown() {
	*alive_ = false;
	signals::unsubscribe(signal_id_);
	schedule_timer_.cancel();
	mr_timer_.cancel();
	if (!delegated_) save_state(); // the service's state is the service's
}

// ---------------------------------------------------------------------------
//  The background service (daemon/)
// ---------------------------------------------------------------------------

void RoutineCenter::set_delegated(bool delegated) {
	if (delegated == delegated_) return;
	delegated_ = delegated;
	if (delegated_) {
		schedule_timer_.cancel();
		mr_timer_.cancel();
		mr_polling_ = false;
		queue_.clear();
		app_.status("Routines run in the background service now.");
	} else {
		load_state();
		load();
		catch_up();
		app_.status("The background service stopped: the editor runs the routines.");
	}
	if (modal_ && modal_->visible()) fill_list();
}

void RoutineCenter::on_daemon_event(const std::string& what) {
	if (what == "started") set_delegated(true);
	else if (what == "stopped") set_delegated(false);
	else if (what == "routines") {
		load_state();
		if (modal_ && modal_->visible()) fill_list();
	}
	runs_changed();
}

std::vector<std::pair<std::string, std::string>> RoutineCenter::running_runs() const {
	std::vector<std::pair<std::string, std::string>> out;
	for (const auto& [key, session] : running_) {
		std::string name = key;
		for (const routines::Routine& r : routines_) {
			if (r.key() == key) name = r.name;
		}
		out.emplace_back(name, session);
	}
	return out;
}

void RoutineCenter::remember_repo(const std::string& dir) {
	if (dir.empty()) return;
	std::string text;
	Json repos = Json::array();
	if (files::read(daemon::repos_file(), text)) {
		if (const auto j = Json::parse(text)) {
			for (const Json& d : (*j)["repos"].items()) {
				if (d.as_string() == dir) return; // known
				repos.push(d);
			}
		}
	}
	repos.push(Json(dir));
	while (repos.size() > 20) {
		Json kept = Json::array();
		for (size_t i = 1; i < repos.size(); ++i) kept.push(repos[i]);
		repos = std::move(kept);
	}
	std::error_code ec;
	fs::create_directories(daemon::repos_file().parent_path(), ec);
	files::write(daemon::repos_file(), Json::object({ { "repos", std::move(repos) } }).dump());
}

void RoutineCenter::service_command(const std::string& what) {
	std::weak_ptr<bool> alive = alive_;
	const std::string exe = files::generic(files::executable_path());
	if (what == "keep" || what == "install") write_background(true);
	else if (what == "uninstall") write_background(false);
	const bool background = app_.config().routines_background;
	run_async_slow([this, alive, what, exe, background] {
		std::string message, error;
		bool ok = true;
		if (what == "keep") {
			message = "Routines keep running after the editor closes (a background service; it stops by itself when no routine is on).";
		} else if (what == "install") {
			ok = autostart::install(exe, error);
			if (ok && !autostart::dry_run()) {
				// the system starts it; a moment for it to answer
				for (int i = 0; i < 20 && !daemon::service_running(); ++i) std::this_thread::sleep_for(std::chrono::milliseconds(250));
			}
			message = ok ? std::format("The background service starts with your session now ({}).", files::generic(autostart::file_path()))
						 : "The background service was not installed: " + error;
		} else if (what == "uninstall") {
			daemon::service_call("stop", Json::object(), error);
			error.clear();
			ok = autostart::uninstall(error);
			// it stopped: the editor's own (they stop when it closes) until turned on again
			for (int i = 0; i < 20 && daemon::service_running(); ++i) std::this_thread::sleep_for(std::chrono::milliseconds(100));
			message = ok ? std::string("Routines no longer run in the background: the editor runs them while it is open (\"Routines: Keep Running After "
									   "the Editor Closes\" turns it on again).")
						 : "The background service was not removed: " + error;
		} else if (what == "pause") {
			const auto state = daemon::service_call("state", Json::object(), error);
			if (!state) {
				ok = false;
				message = "The background service does not run.";
			} else {
				const bool paused = (*state)["paused"].as_bool();
				ok = daemon::service_call(paused ? "resume" : "pause", Json::object(), error).has_value();
				message = ok ? (paused ? std::string("Background routines resumed.") : std::string("Background routines paused (nothing starts until resumed)."))
							 : "The background service did not answer: " + error;
			}
		} else {
			const autostart::Status a = autostart::status();
			const auto state = daemon::service_call("state", Json::object(), error);
			const std::string mode = !background ? "Mode: in the editor (routines stop when it closes)."
								   : a.installed ? "Mode: background service, started at login (keeps running after the editor closes)."
												 : "Mode: background service (keeps running after the editor closes; stops by itself when no routine is on).";
			if (state)
				message = std::format("{} The service runs (pid {}): {}, {} running, {} run(s) in 24 h (cap {}). Starts at login: {}.", mode,
					static_cast<long long>((*state)["pid"].as_number(0)), (*state)["paused"].as_bool() ? "paused" : "active",
					static_cast<long long>((*state)["running"].as_number(0)), static_cast<long long>((*state)["runs_today"].as_number(0)),
					static_cast<long long>((*state)["daily_cap"].as_number(0)), a.installed ? "yes" : "no");
			else message = std::format("{} The service does not run now. Starts at login: {}.", mode, a.installed ? "yes" : "no");
		}
		post_ui([this, alive, ok, message, what] {
			const auto a = alive.lock();
			if (!a || !*a) return;
			app_.toast().show(ok ? Toast::Kind::Info : Toast::Kind::Error, message);
			const bool runs = daemon::service_running();
			set_delegated(runs);
			if (what == "keep" || what == "install") ensure_service();
		});
	});
}

void RoutineCenter::write_background(bool on) {
	app_.config().routines_background = on;
	const fs::path path = Config::user_file();
	Config::write_default(app_.config()); // the file exists from here on (never overwritten)
	std::string text;
	files::read(path, text);
	files::write(path, toml_edit::set(std::move(text), "routines", "background", toml_edit::boolean(on)));
}

void RoutineCenter::ensure_service() {
	if (delegated_ || starting_service_ || !app_.config().routines_background) return;
	bool any = false;
	for (const Routine& r : routines_) any = any || r.enabled;
	if (!any) return;
	starting_service_ = true;
	schedule_timer_.cancel(); // the service takes today's schedules (no run here and there too)
	std::weak_ptr<bool> alive = alive_;
	const fs::path exe = files::executable_path();
	run_async_slow([this, alive, exe] {
		bool runs = daemon::service_running();
		long long pid = -1;
		if (!runs) {
			// detached: its own session / process group (Windows: out of the editor's job), nothing
			// inherited, not the editor's IPC (it would talk to this editor as if it were its session)
			std::error_code ec;
			fs::create_directories(daemon::log_file().parent_path(), ec);
			pid = Process::spawn_detached({ files::generic(exe), "--daemon" }, files::home(), daemon::log_file(), ipc::session_env_names());
			// a moment for it to answer (another editor may have started one first: the lock lets one live)
			for (int i = 0; i < 40 && pid != 0 && !runs; ++i) {
				std::this_thread::sleep_for(std::chrono::milliseconds(150));
				runs = daemon::service_running();
			}
		}
		post_ui([this, alive, runs, pid] {
			const auto a = alive.lock();
			if (!a || !*a) return;
			starting_service_ = false;
			if (runs) {
				set_delegated(true);
				return;
			}
			// it did not start: the editor runs them while it is open
			app_.status(pid == 0 ? "Routines: the background service could not be started; the editor runs them while it is open"
								 : "Routines: the background service did not answer; the editor runs them while it is open (see logs/daemon.log)");
			schedule_timer();
			catch_up();
		});
	});
}

// ---------------------------------------------------------------------------
//  Files
// ---------------------------------------------------------------------------

void RoutineCenter::load() {
	routines_.clear();
	project_roots_.clear();
	where_sources_.clear();
	std::string text;
	const std::string user = files::generic(user_file());
	where_sources_.push_back(user);
	if (files::read(user_file(), text)) routines_ = routines::parse(text, user, false);
	for (const WorkspaceRoot& root : app_.workspace().roots().list()) {
		const fs::path f = project_file(root.path);
		project_roots_.push_back(root.path);
		where_sources_.push_back(files::generic(f));
		std::string t;
		if (!files::read(f, t)) continue;
		for (Routine& r : routines::parse(t, files::generic(f), true)) routines_.push_back(std::move(r));
	}
	// the background service reads the same projects' routines
	{
		Json roots = Json::array();
		for (const fs::path& p : project_roots_) roots.push(Json(files::generic(p)));
		const std::string text_now = Json::object({ { "roots", std::move(roots) } }).dump();
		std::string before;
		files::read(daemon::projects_file(), before);
		if (before != text_now) {
			std::error_code ec;
			fs::create_directories(daemon::projects_file().parent_path(), ec);
			files::write(daemon::projects_file(), text_now);
		}
	}
	schedule_timer();
	update_mr_poll();
}

void RoutineCenter::save_file(const std::string& source) {
	std::vector<Routine> mine;
	for (const Routine& r : routines_) {
		if (r.source == source) mine.push_back(r);
	}
	const fs::path path(source);
	std::error_code ec;
	fs::create_directories(path.parent_path(), ec);
	if (!files::write(path, routines::serialize(mine))) app_.status("Cannot write {}", source);
	schedule_timer();
	update_mr_poll();
	ensure_service(); // a routine turned on: the service, if it does not run
	if (delegated_) {
		// the service reads them again
		run_async_slow([] {
			std::string error;
			daemon::service_call("reload", Json::object(), error);
		});
	}
}

void RoutineCenter::load_state() {
	std::string text;
	if (!files::read(state_file(), text)) return;
	const auto j = Json::parse(text);
	if (!j) return;
	for (const auto& [key, v] : (*j)["routines"].members()) {
		State s;
		s.last_result = v["result"].as_string();
		s.last_time = static_cast<int64_t>(v["time"].as_number(0));
		s.session = v["session"].as_string();
		state_[key] = s;
	}
	for (const Json& t : (*j)["seen_threads"].items()) seen_threads_.insert(t.as_string());
	for (const Json& t : (*j)["seen_reviews"].items()) seen_reviews_.insert(t.as_string());
	mr_baseline_ = (*j)["mr_baseline"].as_bool();
}

void RoutineCenter::save_state() const {
	Json routines = Json::object();
	for (const auto& [key, s] : state_) routines.set(key, Json::object({ { "result", s.last_result }, { "time", s.last_time }, { "session", s.session } }));
	Json threads = Json::array(), reviews = Json::array();
	size_t n = 0;
	for (auto it = seen_threads_.rbegin(); it != seen_threads_.rend() && n < 3000; ++it, ++n) threads.push(Json(*it));
	for (const std::string& r : seen_reviews_) reviews.push(Json(r));
	std::error_code ec;
	fs::create_directories(state_file().parent_path(), ec);
	files::write(state_file(), Json::object({ { "routines", std::move(routines) }, { "seen_threads", std::move(threads) }, { "seen_reviews", std::move(reviews) },
								   { "mr_baseline", mr_baseline_ } })
								   .dump());
}

Routine* RoutineCenter::find(const std::string& key) {
	for (Routine& r : routines_) {
		if (r.key() == key) return &r;
	}
	return nullptr;
}

void RoutineCenter::set_result(const std::string& key, const std::string& result, const std::string& session) {
	State& s = state_[key];
	s.last_result = result;
	s.last_time = now_seconds();
	if (!session.empty()) s.session = session;
	save_state();
	if (modal_ && modal_->visible()) fill_list();
}

// ---------------------------------------------------------------------------
//  Triggers
// ---------------------------------------------------------------------------

void RoutineCenter::on_signal(const signals::Signal& s) {
	const bool pipeline = s.kind == "pipeline_failed" || s.kind == "pipeline_passed";
	if (pipeline) {
		bool wanted = false;
		for (const Routine& r : routines_) wanted = wanted || (r.enabled && r.trigger == s.kind);
		if (wanted) remember_repo(s.dir); // the service follows it while the editor is closed
	}
	if (delegated_) {
		// what only the editor sees goes to the service (containers, schedules and merge requests it reads itself)
		if (!pipeline && s.kind != "build_failed" && s.kind != "file_saved") return;
		Json vars = Json::object();
		for (const auto& [k, v] : s.vars) vars.set(k, v);
		Json params = Json::object({ { "kind", s.kind }, { "dir", s.dir }, { "vars", std::move(vars) } });
		std::weak_ptr<bool> alive = alive_;
		run_async_slow([this, alive, params, s] {
			std::string error;
			if (daemon::service_call("signal", params, error)) return;
			// it stopped without saying: the editor takes the routines back, and this event
			post_ui([this, alive, s] {
				const auto a = alive.lock();
				if (!a || !*a) return;
				set_delegated(false);
				on_signal(s);
			});
		});
		return;
	}
	for (const Routine& r : routines_) {
		if (!routines::wants(r, s.kind, s.vars)) continue;
		auto vars = s.vars;
		if (!s.dir.empty()) vars["repo.dir"] = s.dir;
		consider(r, s.kind, s.dir, std::move(vars), false);
	}
}

void RoutineCenter::test_signal(const std::string& spec) {
	// "<kind>:<k=v;k=v>"
	signals::Signal s;
	const size_t colon = spec.find(':');
	s.kind = spec.substr(0, colon);
	if (colon != std::string::npos) {
		std::string rest = spec.substr(colon + 1);
		size_t i = 0;
		while (i < rest.size()) {
			size_t e = rest.find(';', i);
			if (e == std::string::npos) e = rest.size();
			const std::string kv = rest.substr(i, e - i);
			i = e + 1;
			const size_t eq = kv.find('=');
			if (eq == std::string::npos) continue;
			if (kv.substr(0, eq) == "dir") s.dir = kv.substr(eq + 1);
			else s.vars[kv.substr(0, eq)] = kv.substr(eq + 1);
		}
	}
	signals::emit(s);
}

std::string RoutineCenter::agent_for(const Routine& r, std::string& note) const {
	const std::string id = r.teammate.empty() ? std::string("maestro") : r.teammate;
	const team::Teammate* t = app_.team().find(id);
	if (t && (t->enabled || t->orchestrator)) return t->id;
	note = std::format("bot {} is off: Maestro ran it", id);
	return "maestro";
}

fs::path RoutineCenter::run_dir(const Routine& r, const std::string& event_dir) const {
	if (!r.scope.empty()) {
		std::string s = r.scope;
		if (s.size() > 1 && s[0] == '~' && (s[1] == '/' || s[1] == '\\')) s = files::generic(files::home()) + s.substr(1);
		fs::path p(s);
		if (p.is_relative() && !project_roots_.empty()) p = project_roots_.front() / p;
		return p.lexically_normal();
	}
	if (!event_dir.empty() && fs::is_directory(fs::path(event_dir))) return fs::path(event_dir);
	return app_.workspace().current_root();
}

void RoutineCenter::consider(const Routine& r, const std::string& trigger, const std::string& dir, std::map<std::string, std::string> vars, bool manual) {
	if (delegated_) return; // the background service runs them
	const int64_t now = now_seconds();
	const std::tm t = local(now);
	vars["now"] = std::format("{:04}-{:02}-{:02} {:02}:{:02}", t.tm_year + 1900, t.tm_mon + 1, t.tm_mday, t.tm_hour, t.tm_min);
	vars["date"] = std::format("{:04}-{:02}-{:02}", t.tm_year + 1900, t.tm_mon + 1, t.tm_mday);
	vars["workspace"] = app_.workspace().display_name();
	vars["routine.name"] = r.name;
	std::string dedupe = manual ? std::string() : routines::expand(r.dedupe, vars);
	const std::string reason = log_.check(r, dedupe, now, running_.count(r.key()) > 0);
	if (!reason.empty() && (!manual || reason == "running")) {
		set_result(r.key(), "skipped: " + reason);
		return;
	}
	Pending p;
	p.key = r.key();
	p.trigger = trigger;
	p.dir = files::generic(run_dir(r, dir));
	p.vars = std::move(vars);
	p.dedupe = dedupe;
	// the reserved slot: limits count from now, not when it gets to start
	log_.started(r, dedupe, now);
	// a failed job's errors, when the prompt wants them (read once, off the UI thread)
	if (r.prompt.find("{{pipeline.errors") != std::string::npos && !p.vars["failed.job_id"].empty()) {
		const long long job = std::atoll(p.vars["failed.job_id"].c_str());
		const long long project = std::atoll(p.vars["failed.project"].c_str());
		std::weak_ptr<bool> alive = alive_;
		const fs::path repo = p.vars["repo.dir"].empty() ? fs::path(p.dir) : fs::path(p.vars["repo.dir"]);
		app_.ci().job_log(repo, job, project, 60, "", [this, alive, p](std::string text, bool error) mutable {
			const auto a = alive.lock();
			if (!a || !*a) return;
			if (!error) p.vars["pipeline.errors"] = text.size() > 4000 ? text.substr(text.size() - 4000) : text;
			start(std::move(p));
		});
		return;
	}
	start(std::move(p));
}

void RoutineCenter::start(Pending p) {
	if (running_.size() >= kMaxRunning) {
		if (queue_.size() < kMaxQueued) {
			queue_.push_back(std::move(p));
			set_result(queue_.back().key, "queued");
		}
		return;
	}
	const Routine* r = find(p.key);
	if (!r) return;
	std::string note;
	Sessions::Background how;
	how.agent = agent_for(*r, note);
	how.title = std::format("\xE2\x9A\x99 {} \xC2\xB7 {}", r->name, p.trigger);
	how.draft = r->mode != "run";
	how.mode = "default";
	how.origin = "routine";
	std::string prompt = routines::expand(r->prompt, p.vars);
	if (how.draft)
		prompt += "\n\n(Routine in draft mode: do not edit files, do not commit, push or post anything. Your last message is the draft the user "
				  "approves in the editor's inbox: write only what should be posted / applied, ready to use.)";
	const std::string key = p.key;
	p.vars["\x01" "agent"] = how.agent; // who runs it (its face on the result)
	std::weak_ptr<bool> alive = alive_;
	const std::string session = app_.sessions().start_background(fs::path(p.dir), prompt, how,
		[this, alive, key, p](const std::string& session_key, const std::string& said, bool failed) {
			const auto a = alive.lock();
			if (!a || !*a) return;
			finished(key, session_key, said, failed, p);
		});
	if (session.empty()) {
		set_result(key, "failed to start (no folder?)");
		return;
	}
	running_[key] = session;
	set_result(key, note.empty() ? std::string("running") : "running (" + note + ")", session);
	runs_changed();
}

void RoutineCenter::pump() {
	while (!queue_.empty() && running_.size() < kMaxRunning) {
		Pending p = std::move(queue_.front());
		queue_.pop_front();
		if (running_.count(p.key)) {
			set_result(p.key, "skipped: running");
			continue;
		}
		start(std::move(p));
	}
}

void RoutineCenter::finished(const std::string& routine_key, const std::string& session, const std::string& said, bool failed, const Pending& p) {
	// a later turn of the same session (the user went on in it) is not the routine's
	const auto it = running_.find(routine_key);
	if (it == running_.end() || it->second != session) return;
	running_.erase(it);
	runs_changed();
	const Routine* r = find(routine_key);
	const std::string name = r ? r->name : routine_key;
	const bool draft = r && r->mode != "run" && !failed;
	inbox::Item item;
	item.id = std::format("routine:{}:{}", routine_key, session);
	item.kind = draft ? "draft" : "result";
	std::string about;
	if (p.trigger == "mr_comment" || p.trigger == "review_requested") about = std::format("!{} {}", p.vars.count("mr.iid") ? p.vars.at("mr.iid") : "", p.vars.count("mr.title") ? p.vars.at("mr.title") : "");
	else if (p.trigger.starts_with("pipeline_")) about = std::format("pipeline #{}", p.vars.count("pipeline.id") ? p.vars.at("pipeline.id") : "");
	else if (p.trigger.starts_with("container_")) about = p.vars.count("container.name") ? p.vars.at("container.name") : "";
	item.title = failed ? std::format("{} failed", name) : about.empty() ? name : std::format("{} \xC2\xB7 {}", name, about);
	item.body = said.empty() ? std::string("(it said nothing: open its session)") : said;
	item.session = session;
	item.dir = p.dir;
	const auto ran = p.vars.find("\x01" "agent");
	const team::Teammate& who = app_.team().who(ran != p.vars.end() ? ran->second : std::string("maestro"));
	item.who = who.name;
	item.emoji = who.emoji;
	item.mascot = who.mascot;
	item.color = who.color;
	if (draft && p.trigger == "mr_comment") {
		auto v = [&](const char* k) { return p.vars.count(k) ? p.vars.at(k) : std::string(); };
		item.data = Json::object({ { "type", "mr_reply" }, { "dir", v("repo.dir").empty() ? p.dir : v("repo.dir") }, { "project_path", v("mr.project_path") },
			{ "iid", std::atof(v("mr.iid").c_str()) }, { "thread", v("thread.id") }, { "mr_title", v("mr.title") } });
	}
	app_.inbox().add(std::move(item), true);
	set_result(routine_key, failed ? "failed" : draft ? "draft ready" : "done", session);
	pump();
}

// ---------------------------------------------------------------------------
//  Schedules
// ---------------------------------------------------------------------------

void RoutineCenter::schedule_timer() {
	schedule_timer_.cancel();
	if (delegated_ || starting_service_) return;
	const int64_t now = now_seconds();
	int64_t next = 0;
	for (const Routine& r : routines_) {
		if (!r.enabled || r.trigger != "schedule") continue;
		const auto s = routines::parse_schedule(r.when);
		if (!s) continue;
		const int64_t t = routines::next_due(*s, now);
		if (next == 0 || t < next) next = t;
	}
	if (next == 0) return; // nothing scheduled: no timer
	schedule_timer_.start(static_cast<double>(std::max<int64_t>(1, next - now)), false, [this] { on_timer(); });
}

void RoutineCenter::on_timer() {
	const int64_t now = now_seconds();
	for (const Routine& r : routines_) {
		if (!r.enabled || r.trigger != "schedule") continue;
		const auto s = routines::parse_schedule(r.when);
		if (!s) continue;
		// due in the last two minutes, and not run since
		const int64_t due = s->kind == routines::Schedule::Kind::Every ? routines::next_due(*s, now - 120) : routines::last_due(*s, now);
		if (due <= 0 || due > now || now - due > 120) continue;
		if (state_[r.key()].last_time >= due && state_[r.key()].last_result != "queued") continue;
		consider(r, "schedule", {}, {}, false);
	}
	schedule_timer();
}

void RoutineCenter::catch_up() {
	if (delegated_ || starting_service_) return;
	const int64_t now = now_seconds();
	const std::tm today = local(now);
	for (const Routine& r : routines_) {
		if (!r.enabled || r.trigger != "schedule" || !r.catch_up) continue;
		const auto s = routines::parse_schedule(r.when);
		if (!s || s->kind != routines::Schedule::Kind::At) continue;
		const int64_t due = routines::last_due(*s, now);
		if (due <= 0 || now - due < 60) continue; // the timer takes the ones due now
		const std::tm d = local(due);
		if (d.tm_yday != today.tm_yday || d.tm_year != today.tm_year) continue; // only today's
		const auto st = state_.find(r.key());
		if (st != state_.end() && st->second.last_time >= due) continue;
		consider(r, "schedule", {}, { { "catch_up", "missed at " + when_text(due, now) } }, false);
	}
}

// ---------------------------------------------------------------------------
//  Merge requests (only while a routine wants them)
// ---------------------------------------------------------------------------

void RoutineCenter::update_mr_poll() {
	if (delegated_) {
		mr_timer_.cancel();
		mr_polling_ = false;
		return;
	}
	bool needed = false;
	for (const Routine& r : routines_) needed = needed || (r.enabled && (r.trigger == "mr_comment" || r.trigger == "review_requested"));
	if (!needed) {
		mr_timer_.cancel();
		mr_polling_ = false;
		return;
	}
	if (mr_polling_) return;
	mr_polling_ = true;
	mr_interval_ = 300.0;
	mr_timer_.start(10.0, false, [this] { poll_mrs(); });
}

void RoutineCenter::poll_mrs() {
	if (!mr_polling_) return;
	// the repository the CLI asks from: a routine's scope, else the workspace's current root
	fs::path dir;
	bool comments = false, reviews = false;
	for (const Routine& r : routines_) {
		if (!r.enabled) continue;
		if (r.trigger == "mr_comment") comments = true;
		else if (r.trigger == "review_requested") reviews = true;
		else continue;
		if (dir.empty() && !r.scope.empty()) dir = run_dir(r, {});
	}
	if (dir.empty()) dir = app_.workspace().current_root();
	std::weak_ptr<bool> alive = alive_;
	auto pending = std::make_shared<int>((comments ? 1 : 0) + (reviews ? 1 : 0));
	auto fresh = std::make_shared<bool>(false);
	auto after = [this, alive, pending, fresh] {
		if (--*pending > 0) return;
		const auto a = alive.lock();
		if (!a || !*a || !mr_polling_) return;
		mr_baseline_ = true;
		save_state();
		// nothing new: slower, up to 20 minutes
		mr_interval_ = *fresh ? 300.0 : std::min(1200.0, mr_interval_ * 1.5);
		mr_timer_.start(mr_interval_, false, [this] { poll_mrs(); });
	};
	const bool baseline = !mr_baseline_; // the first look: what is there now is not news
	const std::string dir_text = files::generic(dir);
	if (comments) {
		app_.ci().mr_snapshot(dir, "mine", 15, [this, alive, after, fresh, baseline, dir_text](std::vector<ci::MergeRequest> mrs, std::string error) {
			const auto a = alive.lock();
			if (!a || !*a) return;
			if (!error.empty() && mrs.empty()) {
				for (const Routine& r : routines_) {
					if (r.enabled && r.trigger == "mr_comment") set_result(r.key(), "cannot read merge requests: " + error.substr(0, 120));
				}
			}
			for (const ci::MergeRequest& mr : mrs) {
				for (const ci::Thread& t : mr.threads) {
					if (!t.resolvable || t.resolved || t.notes.empty()) continue;
					const ci::Note& last = t.notes.back();
					if (last.author == mr.author) continue; // my own reply: nothing to answer
					const std::string id = std::format("{}#{}:{}", mr.url, t.id, t.notes.size());
					if (!seen_threads_.insert(id).second || baseline) continue;
					*fresh = true;
					std::map<std::string, std::string> vars = { { "mr.iid", std::to_string(mr.iid) }, { "mr.title", mr.title }, { "mr.url", mr.url },
						{ "mr.source", mr.source }, { "mr.target", mr.target }, { "mr.author", mr.author }, { "mr.project_path", mr.project_path },
						{ "thread.id", t.id }, { "thread.author", last.author }, { "thread.body", last.body }, { "thread.path", t.path },
						{ "thread.line", t.line ? std::to_string(t.line) : std::string() }, { "thread.notes", std::to_string(t.notes.size()) },
						{ "thread.where", t.path.empty() ? std::string() : std::format(" on `{}:{}`", t.path, t.line) }, { "repo.dir", dir_text },
						{ "repo.name", fs::path(dir_text).filename().string() } };
					for (const Routine& r : routines_) {
						if (routines::wants(r, "mr_comment", vars)) consider(r, "mr_comment", dir_text, vars, false);
					}
				}
			}
			after();
		});
	}
	if (reviews) {
		app_.ci().mr_snapshot(dir, "review", 0, [this, alive, after, fresh, baseline, dir_text](std::vector<ci::MergeRequest> mrs, std::string) {
			const auto a = alive.lock();
			if (!a || !*a) return;
			for (const ci::MergeRequest& mr : mrs) {
				if (!seen_reviews_.insert(mr.url).second || baseline) continue;
				*fresh = true;
				std::map<std::string, std::string> vars = { { "mr.iid", std::to_string(mr.iid) }, { "mr.title", mr.title }, { "mr.url", mr.url },
					{ "mr.author", mr.author }, { "mr.source", mr.source }, { "mr.target", mr.target }, { "mr.project_path", mr.project_path },
					{ "repo.dir", dir_text }, { "repo.name", fs::path(dir_text).filename().string() } };
				for (const Routine& r : routines_) {
					if (routines::wants(r, "review_requested", vars)) consider(r, "review_requested", dir_text, vars, false);
				}
			}
			after();
		});
	}
}

void RoutineCenter::run_now(const std::string& name) {
	if (delegated_) {
		std::weak_ptr<bool> alive = alive_;
		run_async_slow([this, alive, name] {
			std::string error;
			const bool ok = daemon::service_call("run_now", Json::object({ { "name", name } }), error).has_value();
			post_ui([this, alive, ok, error, name] {
				const auto a = alive.lock();
				if (!a || !*a) return;
				if (ok) app_.status("{}: started by the background service", name);
				else app_.status("The background service did not run {}: {}", name, error);
			});
		});
		return;
	}
	for (const Routine& r : routines_) {
		if (r.name == name || r.key() == name) {
			consider(r, r.trigger == "schedule" ? "schedule" : "manual", {}, {}, true);
			return;
		}
	}
	app_.status("No routine named {}", name);
}

// ---------------------------------------------------------------------------
//  The modal
// ---------------------------------------------------------------------------

void RoutineCenter::open() {
	if (!build_modal()) return;
	load();
	modal_->open();
	fill_list();
	if (list_) {
		if (selected_.empty() && !routines_.empty()) list_->select(0, true);
		else show_form();
		list_->focus();
	}
}

bool RoutineCenter::build_modal() {
	if (modal_) return root_ != R_INVALID_ID;
	const Rid find_bar = app_.widget("findwidget");
	const Rid overlay = find_bar != R_INVALID_ID ? Rwidget_get_parent(find_bar) : R_INVALID_ID;
	if (overlay == R_INVALID_ID) return false;
	modal_ = std::make_unique<ModalPanel>(overlay, files::generic(app_.ui_dir()), "Routines", "play_circle", "routines.content");
	modal_->set_size_policy("routines", 0.82f, 0.85f);
	const std::string path = files::generic(app_.ui_dir() / "panels" / "routines.xml");
	root_ = Rwidget_create_from_xml_file(path.c_str());
	if (root_ == R_INVALID_ID) return false;
	Rwidget_add_child(modal_->content(), root_);
	Rslot_set_fill(root_, 1.0f);
	auto w = [this](const char* name) { return find_widget(root_, name); };
	name_ = w("rt.name");
	enabled_ = w("rt.enabled");
	trigger_ = w("rt.trigger");
	when_ = w("rt.when");
	catchup_ = w("rt.catchup");
	filter_ = w("rt.filter");
	teammate_ = w("rt.teammate");
	mode_ = w("rt.mode");
	scope_ = w("rt.scope");
	vars_ = w("rt.vars");
	max_ = w("rt.max");
	cooldown_ = w("rt.cooldown");
	dedupe_ = w("rt.dedupe");
	where_ = w("rt.where");
	problem_ = w("rt.problem");
	count_ = w("rt.count");
	template_ = w("rt.template");
	prompt_ = Rtext_editor_create(nullptr);
	Rtext_editor_set_line_numbers(prompt_, R_FALSE);
	Rtext_editor_set_completion(prompt_, R_FALSE);
	Rtext_editor_set_word_wrap(prompt_, R_TRUE);
	Rwidget_add_child(w("rt.prompt.box"), prompt_);
	Rslot_set_fill(prompt_, 1.0f);
	for (const routines::TriggerInfo& t : routines::triggers()) Rcombo_box_add_item(trigger_, t.label);
	Rcombo_box_set_changed_callback(trigger_, &RoutineCenter::on_trigger, this);
	Rcombo_box_add_item(mode_, "Draft: proposes, waits in the inbox");
	Rcombo_box_add_item(mode_, "Run: works, the result in the inbox");
	Rspin_box_set_range(max_, 0, 60);
	Rspin_box_set_range(cooldown_, 0, 24 * 60);
	for (const Rid spin : { max_, cooldown_ }) {
		Rspin_box_set_decimals(spin, 0);
		Rspin_box_set_step(spin, 1);
	}
	Rcombo_box_add_item(template_, "Add from a template\xE2\x80\xA6");
	for (const Routine& t : routines::templates()) Rcombo_box_add_item(template_, t.name.c_str());
	Rcombo_box_set_selected(template_, 0);
	Rcombo_box_set_changed_callback(template_, &RoutineCenter::on_template, this);
	for (const char* b : { "rt.new", "rt.delete", "rt.run", "rt.save" }) {
		const Rid button = w(b);
		Rwidget_set_user_handle(button, const_cast<char*>(b));
		Rbutton_set_clicked_callback(button, &RoutineCenter::on_button, this);
	}
	list_ = std::make_unique<RichList>();
	Rwidget_add_child(w("rt.list.box"), list_->widget());
	Rslot_set_fill(list_->widget(), 1.0f);
	list_->set_empty_text("No routine yet: New routine, or one from a template.");
	list_->on_select = [this](int) {
		const auto* row = list_->selected_row();
		selected_ = row ? row->key : std::string();
		show_form();
	};
	list_->on_action = [this](int index, const std::string& action) {
		if (index < 0 || static_cast<size_t>(index) >= list_->rows().size()) return;
		const std::string key = list_->rows()[static_cast<size_t>(index)].key;
		post_ui([this, key, action] {
			Routine* r = find(key);
			if (!r) return;
			if (action == "toggle") {
				r->enabled = !r->enabled;
				save_file(r->source);
				fill_list();
				show_form();
			} else if (action == "run") {
				consider(*r, r->trigger == "schedule" ? "schedule" : "manual", {}, {}, true);
			}
		});
	};
	return true;
}

void RoutineCenter::fill_list() {
	if (!list_) return;
	const int64_t now = now_seconds();
	std::vector<RichList::Row> rows;
	for (const Routine& r : routines_) {
		RichList::Row row;
		row.key = r.key();
		RichList::Seg toggle{ r.enabled ? "\xE2\x97\x8F on" : "\xE2\x97\x8B off", r.enabled ? RichList::Tone::Success : RichList::Tone::Faint };
		toggle.chip = true;
		toggle.action = "toggle";
		toggle.size = -1.0f;
		toggle.tip = r.enabled ? "On: click to turn it off" : "Off: click to turn it on";
		row.line1.push_back(toggle);
		RichList::Seg name{ r.name };
		name.bold = true;
		name.fill = true;
		row.line1.push_back(name);
		RichList::Seg trig{ r.trigger == "schedule" ? r.when : r.trigger, RichList::Tone::Info };
		trig.chip = true;
		trig.right = true;
		trig.size = -1.0f;
		row.line1.push_back(trig);
		const team::Teammate& who = app_.team().who(r.teammate.empty() ? std::string("maestro") : r.teammate);
		std::string meta = std::format("{} {} \xC2\xB7 {}", who.emoji, who.name, r.mode == "run" ? "run" : "draft");
		if (!r.filter.empty()) meta += " \xC2\xB7 only " + r.filter;
		if (r.project) meta += " \xC2\xB7 project";
		const auto st = state_.find(r.key());
		if (running_.count(r.key())) meta += " \xC2\xB7 running";
		else if (st != state_.end() && !st->second.last_result.empty()) meta += std::format(" \xC2\xB7 last: {} {}", st->second.last_result, ago(st->second.last_time, now));
		if (r.enabled && r.trigger == "schedule") {
			if (const auto s = routines::parse_schedule(r.when)) meta += " \xC2\xB7 next " + when_text(routines::next_due(*s, now), now);
		}
		RichList::Seg m{ meta, RichList::Tone::Dim };
		m.fill = true;
		m.size = -1.0f;
		row.line2.push_back(m);
		RichList::Seg run{ "Run now", RichList::Tone::Accent };
		run.action = "run";
		run.right = true;
		run.chip = true;
		run.size = -1.0f;
		row.line2.push_back(run);
		rows.push_back(std::move(row));
	}
	list_->set_rows(std::move(rows));
	if (!selected_.empty()) list_->select_key(selected_);
	size_t on = 0;
	for (const Routine& r : routines_) on += r.enabled;
	set_text(count_, std::format("{} routine{} \xC2\xB7 {} on{}", routines_.size(), routines_.size() == 1 ? "" : "s", on,
						 running_.empty() ? std::string() : std::format(" \xC2\xB7 {} running", running_.size())));
}

void RoutineCenter::show_form() {
	if (root_ == R_INVALID_ID) return;
	filling_ = true;
	const Routine* found = find(selected_);
	Routine r = found ? *found : Routine{};
	// the teammates (the enabled ones, Maestro first)
	Rcombo_box_clear_items(teammate_);
	teammate_ids_.clear();
	int pick = 0;
	for (const team::Teammate& t : app_.team().members()) {
		if (!t.enabled && !t.orchestrator && t.id != r.teammate) continue;
		if (t.id == r.teammate) pick = static_cast<int>(teammate_ids_.size());
		Rcombo_box_add_item(teammate_, std::format("{} {}{}", t.emoji, t.name, t.enabled || t.orchestrator ? "" : " (off)").c_str());
		teammate_ids_.push_back(t.id);
	}
	Rcombo_box_set_selected(teammate_, pick);
	Rtext_input_set_text(name_, r.name.c_str());
	Rcheckbox_set_checked(enabled_, r.enabled);
	int trig = 0;
	for (size_t i = 0; i < routines::triggers().size(); ++i) {
		if (r.trigger == routines::triggers()[i].id) trig = static_cast<int>(i);
	}
	Rcombo_box_set_selected(trigger_, trig);
	Rtext_input_set_text(when_, r.when.c_str());
	Rcheckbox_set_checked(catchup_, r.catch_up);
	Rtext_input_set_text(filter_, r.filter.c_str());
	Rcombo_box_set_selected(mode_, r.mode == "run" ? 1 : 0);
	Rtext_input_set_text(scope_, r.scope.c_str());
	Rtext_editor_set_text(prompt_, r.prompt.c_str());
	Rspin_box_set_value(max_, r.max_per_hour);
	Rspin_box_set_value(cooldown_, r.cooldown_min);
	Rtext_input_set_text(dedupe_, r.dedupe.c_str());
	Rcombo_box_clear_items(where_);
	int where = 0;
	for (size_t i = 0; i < where_sources_.size(); ++i) {
		const std::string label = i == 0 ? std::string("Mine (") + where_sources_[i] + ")" : "Project, shared through git (" + where_sources_[i] + ")";
		Rcombo_box_add_item(where_, label.c_str());
		if (found && found->source == where_sources_[i]) where = static_cast<int>(i);
	}
	Rcombo_box_set_selected(where_, where);
	const auto st = found ? state_.find(found->key()) : state_.end();
	set_text(problem_, st != state_.end() && st->second.last_result.starts_with("cannot") ? st->second.last_result : std::string());
	filling_ = false;
	update_vars();
}

void RoutineCenter::update_vars() {
	const int i = Rcombo_box_get_selected(trigger_);
	if (i < 0 || static_cast<size_t>(i) >= routines::triggers().size()) return;
	const routines::TriggerInfo& t = routines::triggers()[static_cast<size_t>(i)];
	set_text(vars_, std::format("Variables: {}, now, date, workspace. {{{{name|fallback}}}} when it may be empty.", t.vars));
	set_visible(Rwidget_get_parent(when_), std::string_view(t.id) == "schedule");
}

void RoutineCenter::form_to(Routine& r) const {
	r.name = trimmed(input_text(name_));
	r.enabled = Rcheckbox_is_checked(enabled_) != 0;
	const int trig = Rcombo_box_get_selected(trigger_);
	if (trig >= 0 && static_cast<size_t>(trig) < routines::triggers().size()) r.trigger = routines::triggers()[static_cast<size_t>(trig)].id;
	r.when = trimmed(input_text(when_));
	r.catch_up = Rcheckbox_is_checked(catchup_) != 0;
	r.filter = trimmed(input_text(filter_));
	const int tm = Rcombo_box_get_selected(teammate_);
	if (tm >= 0 && static_cast<size_t>(tm) < teammate_ids_.size()) r.teammate = teammate_ids_[static_cast<size_t>(tm)];
	r.mode = Rcombo_box_get_selected(mode_) == 1 ? "run" : "draft";
	r.scope = trimmed(input_text(scope_));
	const char* p = Rtext_editor_get_text(prompt_);
	r.prompt = trimmed(p ? p : "");
	r.max_per_hour = static_cast<int>(Rspin_box_get_value(max_));
	r.cooldown_min = static_cast<int>(Rspin_box_get_value(cooldown_));
	r.dedupe = trimmed(input_text(dedupe_));
	const int where = Rcombo_box_get_selected(where_);
	if (where >= 0 && static_cast<size_t>(where) < where_sources_.size()) {
		r.source = where_sources_[static_cast<size_t>(where)];
		r.project = where > 0;
	}
}

void RoutineCenter::save_form() {
	Routine r;
	if (const Routine* old = find(selected_)) r = *old;
	const std::string old_source = r.source, old_key = r.key();
	const bool existed = find(selected_) != nullptr;
	form_to(r);
	std::string problem;
	if (r.name.empty()) problem = "A name, please.";
	else if (r.prompt.empty()) problem = "A prompt, please: what the bot should do.";
	else if (r.trigger == "schedule" && !routines::parse_schedule(r.when)) problem = "The time: \"mon 09:00\", \"weekdays 18:30\", \"daily 08:00\" or \"every 30m\" (5 minutes at least).";
	for (const Routine& o : routines_) {
		if (o.name == r.name && o.source == r.source && o.key() != old_key) problem = "Another routine there has this name.";
	}
	set_text(problem_, problem);
	if (!problem.empty()) return;
	if (existed) {
		std::erase_if(routines_, [&](const Routine& o) { return o.key() == old_key; });
		if (old_source != r.source) save_file(old_source);
		// its state follows its new key
		if (const auto st = state_.find(old_key); st != state_.end() && old_key != r.key()) {
			state_[r.key()] = st->second;
			state_.erase(st);
		}
	}
	routines_.push_back(r);
	save_file(r.source);
	selected_ = r.key();
	fill_list();
	app_.status("Routine saved: {}{}", r.name, r.enabled ? "" : " (off)");
}

void RoutineCenter::delete_selected() {
	const Routine* r = find(selected_);
	if (!r) return;
	if (!confirm(app_.window(), "Delete routine", std::format("Delete the routine \"{}\"?", r->name))) return;
	const std::string source = r->source;
	std::erase_if(routines_, [&](const Routine& o) { return o.key() == selected_; });
	save_file(source);
	selected_.clear();
	fill_list();
	if (!routines_.empty()) list_->select(0, true);
	else show_form();
}

void RoutineCenter::on_button(Rid button, void* user_data) {
	auto* self = static_cast<RoutineCenter*>(user_data);
	const std::string what = static_cast<const char*>(Rwidget_get_user_handle(button));
	post_ui([self, what] {
		if (what == "rt.new") {
			self->selected_.clear();
			if (self->list_) self->list_->select(-1);
			self->show_form();
			Rwidget_focus(self->name_);
		} else if (what == "rt.save") self->save_form();
		else if (what == "rt.delete") self->delete_selected();
		else if (what == "rt.run") {
			if (const Routine* r = self->find(self->selected_)) self->consider(*r, r->trigger == "schedule" ? "schedule" : "manual", {}, {}, true);
			else self->app_.status("Save the routine first.");
		}
	});
}

void RoutineCenter::on_template(Rid combo, int index, void* user_data) {
	auto* self = static_cast<RoutineCenter*>(user_data);
	if (self->filling_ || index <= 0) return;
	const auto list = routines::templates();
	if (static_cast<size_t>(index - 1) >= list.size()) return;
	Routine r = list[static_cast<size_t>(index - 1)];
	r.source = self->where_sources_.empty() ? files::generic(user_file()) : self->where_sources_.front();
	r.project = false;
	// a unique name
	std::string base = r.name;
	for (int n = 2; std::any_of(self->routines_.begin(), self->routines_.end(), [&](const Routine& o) { return o.name == r.name && o.source == r.source; }); ++n)
		r.name = std::format("{} ({})", base, n);
	self->routines_.push_back(r);
	self->save_file(r.source);
	self->selected_ = r.key();
	post_ui([self, combo] {
		self->filling_ = true;
		Rcombo_box_set_selected(combo, 0);
		self->filling_ = false;
		self->fill_list();
		self->show_form();
		self->app_.status("Template added (off): check it, then turn it on.");
	});
}

void RoutineCenter::on_trigger(Rid, int, void* user_data) {
	auto* self = static_cast<RoutineCenter*>(user_data);
	if (!self->filling_) self->update_vars();
}

} // namespace ed
