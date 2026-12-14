#include "daemon/daemon.hpp"
#include "core/log.hpp"
#include "core/brand.hpp"

#include "session/agent_protocol.hpp"
#include "session/approval_rules.hpp"
#include "session/session_model.hpp"
#include "session/usage_limit.hpp"
#include "core/config.hpp"
#include "core/crash.hpp"
#include "core/assets.hpp"
#include "core/environment.hpp"
#include "core/files.hpp"
#include "core/ipc.hpp"
#include "core/json.hpp"
#include "core/power.hpp"
#include "core/process.hpp"
#include "daemon/autostart.hpp"
#include "daemon/ci_fetch.hpp"
#include "daemon/daemon_client.hpp"
#include "daemon/daemon_model.hpp"
#include "engine/engine.hpp"
#include "engine/engine_catalog.hpp"
#include "engine/engine_quick.hpp"
#ifndef EDITOR_HEADLESS
#include "engine/engine_setup.hpp"
#endif
#include "inbox/inbox_model.hpp"
#include "routines/routine_model.hpp"
#ifndef EDITOR_HEADLESS
#include "session/attachments.hpp"
#include "team/mascot_png.hpp"
#include "team/persona.hpp"
#endif
#include "team/teammate.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <deque>
#include <format>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <thread>
#include <vector>

#if defined(__APPLE__)
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/pwr_mgt/IOPMLib.h>
#endif
#ifdef _WIN32
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>
#endif

namespace ed::daemon {

namespace {

using routines::Routine;

constexpr size_t kMaxRunning = 2;
constexpr size_t kMaxQueued = 10;
constexpr double kRunTimeout = 90 * 60.0;      // a run that works longer is stopped
constexpr int kPermissionWait = 3600;           // a permission card waits an hour
constexpr double kHeartbeat = 60.0;             // the longest wait (a sleep, a file edited by hand)

int64_t now_seconds() {
	return std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count();
}

// tests (ODIN_DAEMON_POLL_SCALE=0.02): the polls sooner
double poll_scale() {
	static const double scale = [] {
		const char* s = brand::env("DAEMON_POLL_SCALE");
		const double v = s ? std::atof(s) : 0.0;
		return v > 0.0 ? v : 1.0;
	}();
	return scale;
}

// with no routine on (and none working, nobody waiting on a card) it stops after this long,
// unless it starts with the session (autostart): ODIN_DAEMON_IDLE_GRACE (seconds, tests)
double idle_grace() {
	static const double grace = [] {
		const char* s = brand::env("DAEMON_IDLE_GRACE");
		const double v = s ? std::atof(s) : 0.0;
		return v > 0.0 ? v : 600.0;
	}();
	return grace;
}

double wall() { return std::chrono::duration<double>(std::chrono::system_clock::now().time_since_epoch()).count(); }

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

std::string url_encode(std::string_view s) {
	std::string out;
	for (char c : s) {
		if (std::isalnum(static_cast<unsigned char>(c)) || c == '-' || c == '_' || c == '.' || c == '~') out += c;
		else out += std::format("%{:02X}", static_cast<unsigned char>(c));
	}
	return out;
}

std::string one_line(std::string s, size_t max) {
	for (char& c : s) {
		if (c == '\n' || c == '\r') c = ' ';
	}
	if (s.size() > max) s = s.substr(0, max - 1) + "\xE2\x80\xA6";
	return s;
}

// ---------------------------------------------------------------------------
//  The log: <config>/logs/daemon.log (kept under 1 MB)
// ---------------------------------------------------------------------------

std::mutex g_log_mutex;

void log(const std::string& text) {
	ed::log::info(text); // the in-memory ring a crash report ends with
	std::lock_guard lock(g_log_mutex);
	const fs::path file = log_file();
	std::error_code ec;
	fs::create_directories(file.parent_path(), ec);
	if (fs::exists(file, ec) && fs::file_size(file, ec) > (1u << 20)) fs::rename(file, file.string() + ".old", ec);
	const std::tm t = local(now_seconds());
	files::append(file, std::format("{:04}-{:02}-{:02} {:02}:{:02}:{:02} {}\n", t.tm_year + 1900, t.tm_mon + 1, t.tm_mday, t.tm_hour, t.tm_min,
		t.tm_sec, text));
}

// ---------------------------------------------------------------------------
//  The loop: tasks from any thread, timers on the wall clock, a heartbeat
// ---------------------------------------------------------------------------

class Loop {
public:
	void post(std::function<void()> task) {
		{
			std::lock_guard lock(mutex_);
			tasks_.push_back(std::move(task));
		}
		cv_.notify_one();
	}
	uint64_t after(double seconds, std::function<void()> fn) {
		const uint64_t id = next_id_++;
		timers_.push_back({ wall() + std::max(0.0, seconds), id, std::move(fn) });
		return id;
	}
	void cancel(uint64_t id) {
		if (id) std::erase_if(timers_, [&](const Timer& t) { return t.id == id; });
	}
	void quit() {
		{
			std::lock_guard lock(mutex_);
			quit_ = true;
		}
		cv_.notify_one();
	}
	bool quitting() const { return quit_; }
	// loop thread only
	void run(const std::function<void()>& heartbeat) {
		double last_beat = wall();
		while (true) {
			std::deque<std::function<void()>> ready;
			{
				std::unique_lock lock(mutex_);
				double next = wall() + kHeartbeat;
				for (const Timer& t : timers_) next = std::min(next, t.at);
				const double wait = std::max(0.0, next - wall());
				// steady waits stop while the computer sleeps: a minute at most, then the wall clock decides
				cv_.wait_for(lock, std::chrono::duration<double>(std::min(wait, kHeartbeat)), [&] { return quit_ || !tasks_.empty(); });
				if (quit_) return;
				ready.swap(tasks_);
			}
			for (auto& task : ready) task();
			const double now = wall();
			std::vector<std::function<void()>> due;
			for (auto it = timers_.begin(); it != timers_.end();) {
				if (it->at <= now) {
					due.push_back(std::move(it->fn));
					it = timers_.erase(it);
				} else ++it;
			}
			for (auto& fn : due) fn();
			if (now - last_beat >= kHeartbeat - 1.0) {
				last_beat = now;
				heartbeat();
			}
		}
	}

private:
	struct Timer {
		double at;
		uint64_t id;
		std::function<void()> fn;
	};
	std::mutex mutex_;
	std::condition_variable cv_;
	std::deque<std::function<void()>> tasks_;
	std::vector<Timer> timers_;
	uint64_t next_id_ = 1;
	std::atomic<bool> quit_ = false;
};

// ---------------------------------------------------------------------------
//  Keeping the computer awake while a run works
// ---------------------------------------------------------------------------

class Awake {
public:
	~Awake() { set(false); }
	void set(bool on) {
		if (on == held_) return;
		held_ = on;
#if defined(__APPLE__)
		if (on) {
			CFStringRef why = CFStringCreateWithCString(nullptr, "Odin: a routine is working", kCFStringEncodingUTF8);
			IOPMAssertionCreateWithName(kIOPMAssertPreventUserIdleSystemSleep, kIOPMAssertionLevelOn, why, &assertion_);
			CFRelease(why);
		} else if (assertion_) {
			IOPMAssertionRelease(assertion_);
			assertion_ = 0;
		}
#elif defined(_WIN32)
		// the loop thread asks; its state holds while the thread lives
		SetThreadExecutionState(on ? (ES_CONTINUOUS | ES_SYSTEM_REQUIRED) : ES_CONTINUOUS);
#else
		if (on) {
			child_ = Process::spawn({ "systemd-inhibit", "--what=idle:sleep", "--who=Odin", "--why=A routine is working", "--mode=block", "sleep",
										"infinity" },
				{}, [](std::string_view) {}, [](int) {});
		} else if (child_) {
			child_->terminate();
			child_.reset();
		}
#endif
	}

private:
	bool held_ = false;
#if defined(__APPLE__)
	IOPMAssertionID assertion_ = 0;
#elif !defined(_WIN32)
	std::unique_ptr<Process> child_;
#endif
};

// ---------------------------------------------------------------------------
//  One service per user
// ---------------------------------------------------------------------------

class Lock {
public:
	bool acquire() {
		std::error_code ec;
		fs::create_directories(lock_file().parent_path(), ec);
#ifdef _WIN32
		handle_ = CreateFileW(lock_file().wstring().c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
		return handle_ != INVALID_HANDLE_VALUE;
#else
		fd_ = ::open(lock_file().string().c_str(), O_RDWR | O_CREAT, 0600);
		if (fd_ < 0) return false;
		if (::flock(fd_, LOCK_EX | LOCK_NB) != 0) {
			::close(fd_);
			fd_ = -1;
			return false;
		}
		return true;
#endif
	}
	~Lock() {
#ifdef _WIN32
		if (handle_ != INVALID_HANDLE_VALUE) CloseHandle(handle_);
#else
		if (fd_ >= 0) ::close(fd_);
#endif
	}

private:
#ifdef _WIN32
	HANDLE handle_ = INVALID_HANDLE_VALUE;
#else
	int fd_ = -1;
#endif
};

// ---------------------------------------------------------------------------
//  The teammates' faces (no window: their files, the embedded mascots)
// ---------------------------------------------------------------------------

struct Face {
	std::string id, name, emoji, mascot, color;
	fs::path png;
};

std::vector<team::Teammate> load_team() {
	std::vector<team::Teammate> list = team::builtin_team();
	const fs::path dir = files::config_dir() / "teammates";
	std::error_code ec;
	if (fs::is_directory(dir, ec)) {
		for (const auto& e : fs::directory_iterator(dir, ec)) {
			if (e.path().extension() != ".md") continue;
			std::string text;
			if (!files::read(e.path(), text)) continue;
			auto t = team::parse_markdown(text);
			if (!t) continue;
			const auto it = std::find_if(list.begin(), list.end(), [&](const team::Teammate& b) { return b.id == t->id; });
			if (it != list.end()) *it = std::move(*t);
			else list.push_back(std::move(*t));
		}
	}
	return list;
}

fs::path mascot_png(const team::Teammate& t) {
#ifdef EDITOR_HEADLESS
	// the remote server's routines service (docs/remote.md, "Routines on the host"): no faces
	// (the editor shows its own when the items come back), no embedded assets in the slim binary
	(void)t;
	return {};
#else
	const std::string color = t.color.starts_with("#") ? t.color.substr(1) : t.color;
	const fs::path file = files::config_dir() / "cache" / "mascots" / std::format("{}-{}.png", t.mascot, color);
	std::error_code ec;
	if (fs::exists(file, ec)) return file;
	const std::string want = "icons/mascots/" + t.mascot + ".svg";
	for (size_t i = 0; i < assets::generated::kFileCount; ++i) {
		const assets::EmbeddedFile& f = assets::generated::kFiles[i];
		if (want != f.path) continue;
		const std::string svg(reinterpret_cast<const char*>(f.data), f.size);
		const std::string png = team::mascot_png(team::recolor_svg(svg, t.mascot, t.color), 128);
		if (png.empty()) return {};
		fs::create_directories(file.parent_path(), ec);
		return files::write(file, png) ? file : fs::path();
	}
	return {};
#endif
}

Face face_of(const std::string& id) {
	Face f;
	for (const team::Teammate& t : load_team()) {
		if (t.id != id) continue;
		f = { t.id, t.name, t.emoji, t.mascot, t.color, mascot_png(t) };
		return f;
	}
	f.id = id;
	f.name = id.empty() ? std::string("Agent") : id;
	return f;
}

// the agents the editor hands its sessions (<config>/teammates/agents.json): their names
fs::path agents_file() { return files::config_dir() / "teammates" / "agents.json"; }

std::set<std::string> agent_names() {
	std::set<std::string> out;
	std::string text;
	if (!files::read(agents_file(), text)) return out;
	if (const auto j = Json::parse(text); j && j->is_object()) {
		for (const auto& [name, v] : j->members()) out.insert(name);
	}
	return out;
}

// ---------------------------------------------------------------------------
//  The service
// ---------------------------------------------------------------------------

fs::path routines_file() { return files::config_dir() / "routines.toml"; }
fs::path state_file() { return files::config_dir() / "routines-state.json"; }
fs::path inbox_file() { return files::config_dir() / "inbox.json"; }
fs::path cap_file() { return dir() / "runs.json"; }

class Service {
public:
	int main();

private:
	struct Pending {
		std::string key, trigger, dir, dedupe;
		std::map<std::string, std::string> vars;
		// a run a usage limit stopped, going on: its session resumed on its engine, told this
		std::string resume_id, resume_text, engine;
		int limit_attempt = 0;
	};
	struct State {
		std::string result;
		int64_t time = 0;
		std::string session;
	};
	struct Run {
		std::string id;          // "d<time>-<n>": also ODIN_SESSION of its session
		std::string engine = "claude"; // the engine that runs it
		std::string engine_name;       // "Codex": in its messages
		bool one_shot = false;   // odin-server, not Claude Code: the engine's one-shot mode (no session, no cards)
		Pending p;
		std::string routine_name, agent, note;
		bool draft = true;
		std::unique_ptr<Process> process; // odin-server: Claude Code's own process (claude -p)
#ifndef EDITOR_HEADLESS
		std::unique_ptr<engine::EngineSession> session; // the engine's session (engine/), its events on the loop
#endif
		RunReader reader; // its session id, its answer, its result
		std::string said, tail;
		bool failed = false, finished = false;
		uint64_t timeout = 0;
		session::LimitWatch limits;               // a usage limit that ended it (session/usage_limit)
		std::optional<session::UsageLimit> limit;
		std::set<std::string> cards; // its permission cards still open
	};
	struct Card {
		std::string run;          // a permission prompt of this run ("" an MCP request_approval)
		std::string request_id;   // the prompt's
		std::string input_json;
		std::string allow_label;
		ipc::Server::Reply reply; // request_approval: its answer
		uint64_t timer = 0;
	};

	// routines and their files
	void load();
	std::vector<fs::path> project_roots() const;
	void load_state();
	void save_state() const;
	void set_result(const std::string& key, const std::string& result, const std::string& session = {});
	const Routine* find(const std::string& key) const;
	int64_t files_stamp() const;

	// triggers
	void on_signal(const std::string& kind, const std::string& dir, std::map<std::string, std::string> vars);
	void consider(const Routine& r, const std::string& trigger, const std::string& dir, std::map<std::string, std::string> vars, bool manual);
	void schedule();
	void on_schedule();
	void catch_up();
	void update_sources();
	void poll_mrs();
	void poll_pipelines();
	void start_docker();
	fs::path run_dir(const Routine& r, const std::string& event_dir) const;

	// runs
	void start(Pending p);
	void pump();
	void on_line(const std::string& run_id, const std::string& line);
	// one conversation line of a run (stream-json: Claude Code's, an ACP engine's mapped onto it)
	void read_line(Run& run, const Json& line);
#ifndef EDITOR_HEADLESS
	void on_events(const std::string& run_id, std::vector<engine::Event> events);
#endif
	// its process / session ended: finished, else failed (a usage limit seen: resumed later)
	void exited(const std::string& run_id, int code);
	void finish(const std::string& run_id);
	void permission(Run& run, const Json& line);
	// a permission prompt answered (by the rules, the user, the timeout)
	void reply_permission(Run& run, const std::string& request_id, bool allow, const std::string& input_json, const std::string& why);
	// its process / session stops (its exit then finishes the run)
	static void stop_run(Run& run);
	static bool live(const Run& run);
	// a run a usage limit stopped: resumed (its session) after the reset; false when it is not
	bool resume_after_limit(const Run& run);

	// the inbox
	void deliver(inbox::Item item, bool notify);
	void remove_item(const std::string& id);
	void notify(const inbox::Item& item, const fs::path& png);
	std::string open_card(inbox::Item item, Card card, int timeout_s, const fs::path& png);
	void answer(const std::string& id, const std::string& choice, bool declined);

	// the IPC
	void handle(const std::string& method, const Json& params, ipc::Server::Reply reply);
	Json state_json() const;
	void tell_editor(const std::string& what);
	// no routine on for idle_grace(): it stops by itself (not when it starts with the session)
	void check_idle();

	Loop loop_;
	ipc::Server server_;
	std::string endpoint_;
	Awake awake_;
	Settings settings_;
	DailyCap cap_;
	std::vector<Routine> routines_;
	routines::RunLog log_;
	std::map<std::string, State> state_;
	std::map<std::string, std::unique_ptr<Run>> runs_; // by run id
	std::map<std::string, std::string> running_;      // routine key -> run id
	std::deque<Pending> queue_;
	std::map<std::string, Card> cards_;                // by inbox item id
	int64_t stamp_ = 0;
	uint64_t schedule_timer_ = 0, mr_timer_ = 0, pipe_timer_ = 0, docker_timer_ = 0, idle_timer_ = 0;
	double idle_since_ = 0.0; // when it last had nothing to do (0: it has)
	double mr_interval_ = 300.0, pipe_interval_ = 180.0, docker_backoff_ = 60.0;
	bool mr_busy_ = false, pipe_busy_ = false;
	bool mr_baseline_ = false;
	std::set<std::string> seen_threads_, seen_reviews_;
	std::map<std::string, Seen> pipelines_; // by repository folder
	std::unique_ptr<Process> docker_;
	power::SleepDetector sleep_;
	int counter_ = 0;
};

// ---------------------------------------------------------------------------
//  Routines and their files
// ---------------------------------------------------------------------------

std::vector<fs::path> Service::project_roots() const {
	std::vector<fs::path> out;
	std::string text;
	if (!files::read(projects_file(), text)) return out;
	if (const auto j = Json::parse(text)) {
		for (const Json& r : (*j)["roots"].items()) {
			if (!r.as_string().empty()) out.emplace_back(r.as_string());
		}
	}
	return out;
}

int64_t Service::files_stamp() const {
	int64_t stamp = 0;
	std::error_code ec;
	auto add = [&](const fs::path& p) {
		const auto t = fs::last_write_time(p, ec);
		if (!ec) stamp ^= static_cast<int64_t>(t.time_since_epoch().count()) + static_cast<int64_t>(p.string().size());
	};
	add(routines_file());
	add(projects_file());
	for (const fs::path& root : project_roots()) {
		add(routines::project_file_new(root));
		add(routines::project_file_legacy(root)); // the older place, read while the new one does not exist
	}
	return stamp;
}

void Service::load() {
	routines_.clear();
	std::string text;
	if (files::read(routines_file(), text)) routines_ = routines::parse(text, files::generic(routines_file()), false);
	for (const fs::path& root : project_roots()) {
		const fs::path f = routines::project_file(root);
		std::string t;
		if (!files::read(f, t)) continue;
		for (Routine& r : routines::parse(t, files::generic(f), true)) routines_.push_back(std::move(r));
	}
	stamp_ = files_stamp();
	size_t on = 0;
	for (const Routine& r : routines_) on += r.enabled ? 1 : 0;
	log(std::format("routines: {} ({} on)", routines_.size(), on));
	schedule();
	update_sources();
}

void Service::load_state() {
	std::string text;
	if (files::read(state_file(), text)) {
		if (const auto j = Json::parse(text)) {
			for (const auto& [key, v] : (*j)["routines"].members()) state_[key] = { v["result"].as_string(), static_cast<int64_t>(v["time"].as_number(0)), v["session"].as_string() };
			for (const Json& t : (*j)["seen_threads"].items()) seen_threads_.insert(t.as_string());
			for (const Json& t : (*j)["seen_reviews"].items()) seen_reviews_.insert(t.as_string());
			mr_baseline_ = (*j)["mr_baseline"].as_bool();
		}
	}
	if (files::read(cap_file(), text)) {
		if (const auto j = Json::parse(text)) cap_.load((*j)["runs"]);
	}
}

void Service::save_state() const {
	// the same file and format as the editor's (routines/routine_center): either can take over
	Json routines = Json::object();
	for (const auto& [key, s] : state_) routines.set(key, Json::object({ { "result", s.result }, { "time", s.time }, { "session", s.session } }));
	Json threads = Json::array(), reviews = Json::array();
	size_t n = 0;
	for (auto it = seen_threads_.rbegin(); it != seen_threads_.rend() && n < 3000; ++it, ++n) threads.push(Json(*it));
	for (const std::string& r : seen_reviews_) reviews.push(Json(r));
	files::write(state_file(), Json::object({ { "routines", std::move(routines) }, { "seen_threads", std::move(threads) }, { "seen_reviews", std::move(reviews) },
								   { "mr_baseline", mr_baseline_ } })
								   .dump());
	std::error_code ec;
	fs::create_directories(dir(), ec);
	files::write(cap_file(), Json::object({ { "runs", cap_.to_json() } }).dump());
}

void Service::set_result(const std::string& key, const std::string& result, const std::string& session) {
	State& s = state_[key];
	s.result = result;
	s.time = now_seconds();
	if (!session.empty()) s.session = session;
	save_state();
	log(std::format("{}: {}", key.substr(key.find('#') + 1), result));
	tell_editor("routines");
}

const Routine* Service::find(const std::string& key) const {
	for (const Routine& r : routines_) {
		if (r.key() == key) return &r;
	}
	return nullptr;
}

fs::path Service::run_dir(const Routine& r, const std::string& event_dir) const {
	const auto roots = project_roots();
	if (!r.scope.empty()) {
		std::string s = r.scope;
		if (s.size() > 1 && s[0] == '~' && (s[1] == '/' || s[1] == '\\')) s = files::generic(files::home()) + s.substr(1);
		fs::path p(s);
		if (p.is_relative() && !roots.empty()) p = roots.front() / p;
		return p.lexically_normal();
	}
	std::error_code ec;
	if (!event_dir.empty() && fs::is_directory(fs::path(event_dir), ec)) return fs::path(event_dir);
	return roots.empty() ? files::home() : roots.front();
}

// ---------------------------------------------------------------------------
//  Triggers
// ---------------------------------------------------------------------------

void Service::on_signal(const std::string& kind, const std::string& dir, std::map<std::string, std::string> vars) {
	if (!dir.empty()) vars["repo.dir"] = vars.count("repo.dir") ? vars["repo.dir"] : dir;
	for (const Routine& r : routines_) {
		if (!routines::wants(r, kind, vars)) continue;
		consider(r, kind, dir, vars, false);
	}
}

void Service::consider(const Routine& r, const std::string& trigger, const std::string& dir, std::map<std::string, std::string> vars, bool manual) {
	const int64_t now = now_seconds();
	const std::tm t = local(now);
	vars["now"] = std::format("{:04}-{:02}-{:02} {:02}:{:02}", t.tm_year + 1900, t.tm_mon + 1, t.tm_mday, t.tm_hour, t.tm_min);
	vars["date"] = std::format("{:04}-{:02}-{:02}", t.tm_year + 1900, t.tm_mon + 1, t.tm_mday);
	if (!vars.count("workspace")) {
		const auto roots = project_roots();
		vars["workspace"] = roots.empty() ? std::string() : roots.front().filename().string();
	}
	vars["routine.name"] = r.name;
	if (settings_.paused && !manual) {
		set_result(r.key(), "skipped: paused");
		return;
	}
	if (!cap_.allows(now)) {
		set_result(r.key(), std::format("skipped: daily cap ({} runs in 24 h)", cap_.cap()));
		return;
	}
	const std::string dedupe = manual ? std::string() : routines::expand(r.dedupe, vars);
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
	log_.started(r, dedupe, now);
	cap_.add(now);
	// a failed job's errors, when the prompt wants them (read on a worker)
	if (r.prompt.find("{{pipeline.errors") != std::string::npos && !p.vars["failed.job_id"].empty()) {
		const long long job = std::atoll(p.vars["failed.job_id"].c_str());
		const long long project = std::atoll(p.vars["failed.project"].c_str());
		const fs::path repo = p.vars["repo.dir"].empty() ? fs::path(p.dir) : fs::path(p.vars["repo.dir"]);
		std::thread([this, p, job, project, repo]() mutable {
			bool ok = false;
			std::string text = ci_fetch::job_log_tail(repo, job, project, 60, ok);
			if (ok) p.vars["pipeline.errors"] = text.size() > 4000 ? text.substr(text.size() - 4000) : text;
			loop_.post([this, p = std::move(p)]() mutable { start(std::move(p)); });
		}).detach();
		return;
	}
	start(std::move(p));
}

void Service::schedule() {
	loop_.cancel(schedule_timer_);
	schedule_timer_ = 0;
	const int64_t now = now_seconds();
	int64_t next = 0;
	for (const Routine& r : routines_) {
		if (!r.enabled || r.trigger != "schedule") continue;
		const auto s = routines::parse_schedule(r.when);
		if (!s) continue;
		const int64_t t = routines::next_due(*s, now);
		if (next == 0 || t < next) next = t;
	}
	if (next == 0) return;
	schedule_timer_ = loop_.after(static_cast<double>(std::max<int64_t>(1, next - now)), [this] { on_schedule(); });
}

void Service::on_schedule() {
	schedule_timer_ = 0;
	const int64_t now = now_seconds();
	for (const Routine& r : routines_) {
		if (!r.enabled || r.trigger != "schedule") continue;
		const auto s = routines::parse_schedule(r.when);
		if (!s) continue;
		const int64_t due = s->kind == routines::Schedule::Kind::Every ? routines::next_due(*s, now - 120) : routines::last_due(*s, now);
		if (due <= 0 || due > now || now - due > 120) continue;
		if (state_[r.key()].time >= due && state_[r.key()].result != "queued") continue;
		consider(r, "schedule", {}, {}, false);
	}
	schedule();
}

void Service::catch_up() {
	const int64_t now = now_seconds();
	const std::tm today = local(now);
	for (const Routine& r : routines_) {
		if (!r.enabled || r.trigger != "schedule" || !r.catch_up) continue;
		const auto s = routines::parse_schedule(r.when);
		if (!s || s->kind != routines::Schedule::Kind::At) continue;
		const int64_t due = routines::last_due(*s, now);
		if (due <= 0 || now - due < 60) continue;
		const std::tm d = local(due);
		if (d.tm_yday != today.tm_yday || d.tm_year != today.tm_year) continue;
		const auto st = state_.find(r.key());
		if (st != state_.end() && st->second.time >= due) continue;
		consider(r, "schedule", {}, { { "catch_up", std::format("missed at {:02}:{:02}", d.tm_hour, d.tm_min) } }, false);
	}
}

// what has to be read for the routines that are on: merge requests, docker events, pipelines
void Service::update_sources() {
	bool mrs = false, docker = false, pipes = false;
	for (const Routine& r : routines_) {
		if (!r.enabled) continue;
		mrs = mrs || r.trigger == "mr_comment" || r.trigger == "review_requested";
		docker = docker || r.trigger == "container_unhealthy" || r.trigger == "container_exited";
		pipes = pipes || r.trigger == "pipeline_failed" || r.trigger == "pipeline_passed";
	}
	if (!mrs) {
		loop_.cancel(mr_timer_);
		mr_timer_ = 0;
	} else if (!mr_timer_ && !mr_busy_) {
		mr_interval_ = 300.0;
		mr_timer_ = loop_.after(10.0, [this] { poll_mrs(); });
	}
	if (!pipes) {
		loop_.cancel(pipe_timer_);
		pipe_timer_ = 0;
	} else if (!pipe_timer_ && !pipe_busy_) {
		pipe_interval_ = 180.0;
		pipe_timer_ = loop_.after(poll_scale() * 15.0, [this] { poll_pipelines(); });
	}
	if (!docker) {
		loop_.cancel(docker_timer_);
		docker_timer_ = 0;
		if (docker_) {
			docker_->terminate();
			docker_.reset();
		}
	} else if (!docker_ && !docker_timer_) start_docker();
}

void Service::poll_mrs() {
	mr_timer_ = 0;
	fs::path where;
	bool comments = false, reviews = false;
	for (const Routine& r : routines_) {
		if (!r.enabled) continue;
		if (r.trigger == "mr_comment") comments = true;
		else if (r.trigger == "review_requested") reviews = true;
		else continue;
		if (where.empty() && !r.scope.empty()) where = run_dir(r, {});
	}
	if (!comments && !reviews) return;
	if (where.empty()) {
		// the first project root that is a repository of a forge
		for (const fs::path& root : project_roots()) {
			if (ci_fetch::repo_info(root).forge) {
				where = root;
				break;
			}
		}
	}
	if (where.empty()) {
		mr_timer_ = loop_.after(1200.0, [this] { poll_mrs(); });
		return;
	}
	mr_busy_ = true;
	const bool baseline = !mr_baseline_;
	std::thread([this, where, comments, reviews, baseline] {
		std::string e1, e2;
		std::vector<ci::MergeRequest> mine, review;
		if (comments) mine = ci_fetch::mr_snapshot(where, "mine", 15, e1);
		if (reviews) review = ci_fetch::mr_snapshot(where, "review", 0, e2);
		loop_.post([this, where, mine = std::move(mine), review = std::move(review), e1, baseline] {
			mr_busy_ = false;
			const std::string dir_text = files::generic(where);
			bool fresh = false;
			if (!e1.empty() && mine.empty()) {
				for (const Routine& r : routines_) {
					if (r.enabled && r.trigger == "mr_comment") set_result(r.key(), "cannot read merge requests: " + one_line(e1, 120));
				}
			}
			for (const ci::MergeRequest& mr : mine) {
				for (const ci::Thread& t : mr.threads) {
					if (!t.resolvable || t.resolved || t.notes.empty()) continue;
					const ci::Note& last = t.notes.back();
					if (last.author == mr.author) continue;
					const std::string id = std::format("{}#{}:{}", mr.url, t.id, t.notes.size());
					if (!seen_threads_.insert(id).second || baseline) continue;
					fresh = true;
					std::map<std::string, std::string> vars = { { "mr.iid", std::to_string(mr.iid) }, { "mr.title", mr.title }, { "mr.url", mr.url },
						{ "mr.source", mr.source }, { "mr.target", mr.target }, { "mr.author", mr.author }, { "mr.project_path", mr.project_path },
						{ "thread.id", t.id }, { "thread.author", last.author }, { "thread.body", last.body }, { "thread.path", t.path },
						{ "thread.line", t.line ? std::to_string(t.line) : std::string() }, { "thread.notes", std::to_string(t.notes.size()) },
						{ "thread.where", t.path.empty() ? std::string() : std::format(" on `{}:{}`", t.path, t.line) }, { "repo.dir", dir_text },
						{ "repo.name", fs::path(dir_text).filename().string() } };
					on_signal("mr_comment", dir_text, std::move(vars));
				}
			}
			for (const ci::MergeRequest& mr : review) {
				if (!seen_reviews_.insert(mr.url).second || baseline) continue;
				fresh = true;
				std::map<std::string, std::string> vars = { { "mr.iid", std::to_string(mr.iid) }, { "mr.title", mr.title }, { "mr.url", mr.url },
					{ "mr.author", mr.author }, { "mr.source", mr.source }, { "mr.target", mr.target }, { "mr.project_path", mr.project_path },
					{ "repo.dir", dir_text }, { "repo.name", fs::path(dir_text).filename().string() } };
				on_signal("review_requested", dir_text, std::move(vars));
			}
			mr_baseline_ = true;
			save_state();
			mr_interval_ = fresh ? 300.0 : std::min(1200.0, mr_interval_ * 1.5);
			loop_.cancel(mr_timer_);
			mr_timer_ = loop_.after(mr_interval_, [this] { poll_mrs(); });
			update_sources(); // a routine turned off meanwhile: stop
		});
	}).detach();
}

void Service::poll_pipelines() {
	pipe_timer_ = 0;
	// the editor watches the pipelines it pushed and tells us: only while it is closed
	std::string error;
	if (editor_call("ping", Json::object(), error)) {
		pipe_timer_ = loop_.after(300.0, [this] { poll_pipelines(); });
		return;
	}
	std::vector<fs::path> dirs;
	auto add = [&](const fs::path& p) {
		if (p.empty() || dirs.size() >= 10) return;
		const std::string g = files::generic(p);
		for (const fs::path& d : dirs) {
			if (files::generic(d) == g) return;
		}
		dirs.push_back(p);
	};
	for (const Routine& r : routines_) {
		if (r.enabled && r.trigger.starts_with("pipeline_") && !r.scope.empty()) add(run_dir(r, {}));
	}
	std::string text;
	if (files::read(repos_file(), text)) {
		if (const auto j = Json::parse(text)) {
			for (const Json& d : (*j)["repos"].items()) add(fs::path(d.as_string()));
		}
	}
	for (const fs::path& root : project_roots()) add(root);
	if (dirs.empty()) {
		pipe_timer_ = loop_.after(900.0, [this] { poll_pipelines(); });
		return;
	}
	pipe_busy_ = true;
	std::thread([this, dirs] {
		struct Found {
			std::string dir, name, branch;
			std::optional<ci::Node> node;
		};
		std::vector<Found> found;
		for (const fs::path& d : dirs) {
			const ci_fetch::RepoInfo info = ci_fetch::repo_info(d);
			if (!info.forge) continue;
			std::string e;
			found.push_back({ info.dir, info.name, info.branch, ci_fetch::latest_pipeline(d, e) });
		}
		loop_.post([this, found = std::move(found)] {
			pipe_busy_ = false;
			bool active = false;
			for (const Found& f : found) {
				if (!f.node) continue;
				const auto it = pipelines_.find(f.dir);
				const std::optional<Seen> before = it == pipelines_.end() ? std::nullopt : std::optional<Seen>(it->second);
				const std::string kind = pipeline_news(before, *f.node);
				pipelines_[f.dir] = { f.node->id, f.node->status };
				active = active || ci::active(f.node->status);
				if (!kind.empty()) on_signal(kind, f.dir, pipeline_vars(*f.node, f.dir, f.name, f.branch));
			}
			pipe_interval_ = active ? 120.0 : std::min(900.0, pipe_interval_ * 1.5);
			loop_.cancel(pipe_timer_);
			pipe_timer_ = loop_.after(poll_scale() * pipe_interval_, [this] { poll_pipelines(); });
			update_sources();
		});
	}).detach();
}

void Service::start_docker() {
	docker_timer_ = 0;
	auto buffer = std::make_shared<std::string>();
	docker_ = Process::spawn({ "docker", "events", "--format", "{{json .}}", "--filter", "type=container" }, {},
		[this, buffer](std::string_view chunk) {
			buffer->append(chunk);
			size_t nl;
			while ((nl = buffer->find('\n')) != std::string::npos) {
				std::string line = buffer->substr(0, nl);
				buffer->erase(0, nl + 1);
				loop_.post([this, line = std::move(line)] {
					const auto j = Json::parse(line);
					if (!j) return;
					std::map<std::string, std::string> vars;
					const std::string kind = container_signal(*j, vars);
					if (kind.empty()) return;
					docker_backoff_ = 60.0;
					on_signal(kind, {}, std::move(vars));
				});
			}
		},
		[this](int code) {
			loop_.post([this, code] {
				if (!docker_) return;
				docker_.reset();
				// Docker stopped (or is not there): again later, slower each time
				log(std::format("docker events ended ({}): again in {}s", code, static_cast<int>(docker_backoff_)));
				docker_timer_ = loop_.after(docker_backoff_, [this] {
					docker_timer_ = 0;
					update_sources();
				});
				docker_backoff_ = std::min(600.0, docker_backoff_ * 2.0);
			});
		});
	if (!docker_) {
		log(std::format("docker events cannot start (is Docker installed?): again in {}s", static_cast<int>(docker_backoff_)));
		docker_timer_ = loop_.after(docker_backoff_, [this] {
			docker_timer_ = 0;
			update_sources();
		});
		docker_backoff_ = std::min(600.0, docker_backoff_ * 2.0);
	}
}

// ---------------------------------------------------------------------------
//  Runs: per routine run, a headless Claude Code session, or another engine's one-shot mode
// ---------------------------------------------------------------------------

void Service::start(Pending p) {
	if (running_.size() >= kMaxRunning) {
		if (queue_.size() < kMaxQueued) {
			queue_.push_back(std::move(p));
			set_result(queue_.back().key, "queued");
		}
		return;
	}
	const Routine* r = find(p.key);
	if (!r) return;
	auto run = std::make_unique<Run>();
	run->id = std::format("d{}-{}", now_seconds(), ++counter_);
	run->routine_name = r->name;
	run->draft = r->mode != "run";
	// its bot: one the editor hands its sessions, else Maestro, else none (the engine as it is)
	const std::set<std::string> agents = agent_names();
	const std::string want = r->teammate.empty() ? std::string("maestro") : r->teammate;
	if (agents.count(want)) run->agent = want;
	else if (agents.count("maestro")) {
		run->agent = "maestro";
		run->note = std::format("bot {} is off: Maestro ran it", want);
	} else if (!agents.empty() || want != "maestro") run->note = "no team file: it ran without its bot";
	// its engine: its bot's own, else the default one (Settings › AI), through engine/ (engine_catalog's names)
	Config config;
	config.load_file(Config::user_file());
	const std::vector<engine::EngineProfile> profiles = engine::resolve_profiles(config.engine_overrides());
	const auto name_of = [&profiles](const std::string& e) {
		const engine::EngineProfile* p = engine::find_profile(profiles, e);
		return p ? engine::short_name(*p) : e;
	};
	std::string bot_engine, instructions;
	std::optional<team::Teammate> bot;
	for (const team::Teammate& t : load_team()) {
		if (t.id != (run->agent.empty() ? want : run->agent)) continue;
		bot_engine = t.engine;
		instructions = t.instructions;
		bot = t;
		break;
	}
	std::string prompt = routines::expand(r->prompt, p.vars);
	if (run->draft)
		prompt += "\n\n(Routine in draft mode: do not edit files, do not commit, push or post anything. Your last message is the draft the user "
				  "approves in the editor's inbox: write only what should be posted / applied, ready to use.)";
	prompt += "\n\n(This runs in Odin's background service: nobody may be at the computer. For a decision only the user can make, use "
			  "the request_approval tool and wait for it.)";
#ifndef EDITOR_HEADLESS
	// any engine's own session (engine/), headless, its events on this loop: tools, MCP, prompts as
	// inbox cards. Its engine: its bot's, else the engine in use (Settings › AI); a run a usage limit
	// stopped goes on in its session on the engine it ran on (resume_id)
	engine::register_engines(profiles);
	engine::Registry& registry = engine::Registry::get();
	registry.set_default(config.ai_engine.empty() ? std::string("claude") : config.ai_engine);
	const auto installed = [&registry](const std::string& e) {
		engine::Engine& found = registry.engine(e);
		return found.id() == e && found.available();
	};
	const bool resumed = !p.resume_id.empty();
	const RoutineEngine how = routine_session_engine(resumed ? engine::record_engine(p.engine) : engine::choice_engine(bot_engine),
		registry.default_id(), !resumed, installed, name_of);
	run->engine = how.engine_id;
	run->engine_name = name_of(how.engine_id);
	if (!how.note.empty()) run->note = run->note.empty() ? how.note : run->note + "; " + how.note;
	std::error_code ec;
	if (!fs::is_directory(fs::path(p.dir), ec)) {
		set_result(p.key, "failed to start: no folder " + p.dir);
		return;
	}
	if (!how.error.empty()) {
		set_result(p.key, "failed to start: " + how.error);
		pump();
		return;
	}
	const std::string id = run->id;
	engine::StartParams params;
	params.cwd = fs::path(p.dir);
	params.resume_id = p.resume_id;
	params.agent = run->agent;
	brand::push_env(params.extra_env, ipc::kEndpointName, endpoint_);
	brand::push_env(params.extra_env, ipc::kSessionName, run->id);
	std::string first = resumed ? p.resume_text : prompt;
	if (how.engine_id == "claude") {
		params.permission_mode = "default"; // never bypass: its prompts are answered here
		if (!agents.empty()) params.agents_file = files::generic(agents_file());
	} else if (bot) {
		// its bot there: one of the engine's own agents, else its definition before the first prompt (team/persona)
		std::vector<team::NativeAgent> natives;
		if (const engine::EngineProfile* prof = registry.engine(how.engine_id).profile_of(); prof && engine::runs_native_agents(*prof)) {
			if (const auto setup = engine::setup_of(how.engine_id))
				natives = team::scan_agents(how.engine_id, setup->agent_dirs(engine::default_context(project_roots(), {})));
		}
		const team::PersonaPlan plan = team::plan_persona(*bot, how.engine_id, natives, bot->instructions);
		if (plan.kind == team::PersonaPlan::Kind::Native) params.native_agent = plan.native;
		else if (plan.kind == team::PersonaPlan::Kind::Carried && !resumed) first = plan.carried + "\n" + first;
	}
	run->session = registry.engine(how.engine_id).new_session();
	run->session->on_events = [this, id](std::vector<engine::Event> events) { on_events(id, std::move(events)); };
	bool started = false;
	crash::guarded("daemon: start a routine's session", [&] { started = run->session->start(params); });
	if (!started) {
		set_result(p.key, std::format("failed to start {} (is it installed?)", run->engine_name));
		pump();
		return;
	}
	run->session->send(first, {});
#else
	// a run a usage limit stopped goes on in its Claude session (resume_id): Claude Code's path
	const RoutineCommand how = routine_command(p.resume_id.empty() ? routine_engine(bot_engine, config.ai_engine) : engine::record_engine(p.engine), prompt,
		instructions, [](const std::string& program) { return Process::which(program); }, name_of);
	run->engine = how.engine_id;
	if (!how.note.empty()) run->note = run->note.empty() ? how.note : run->note + "; " + how.note;
	std::error_code ec;
	if (!fs::is_directory(fs::path(p.dir), ec)) {
		set_result(p.key, "failed to start: no folder " + p.dir);
		return;
	}
	if (!how.error.empty()) {
		set_result(p.key, "failed to start: " + how.error);
		pump();
		return;
	}
	const std::string id = run->id;
	const std::string engine_name = name_of(how.engine_id);
	run->engine_name = engine_name;
	if (!how.claude) {
		// the engine's one-shot mode, on a worker: its answer is the result (no session to open)
		run->one_shot = true;
		std::thread([this, id, command = how.quick, dir = p.dir, engine_name] {
			std::vector<std::string> argv = command.argv;
			fs::path out_file;
			if (command.output_file) {
				std::error_code e;
				out_file = fs::temp_directory_path(e) / std::format("odin-routine-{}.txt", id);
				for (std::string& a : argv)
					if (a == engine::kQuickOutFile) a = files::generic(out_file);
			}
			const ProcessResult r = Process::run(argv, fs::path(dir), command.input);
			std::string answer = r.out;
			if (!out_file.empty()) {
				std::string text;
				if (files::read(out_file, text)) answer = text;
				std::error_code e;
				fs::remove(out_file, e);
			}
			answer = engine::quick_clean_output(command.engine_id, answer);
			const bool ok = r.started && r.exit_code == 0 && !answer.empty();
			std::string said = answer;
			if (!ok) {
				std::string err = engine::quick_clean_output(command.engine_id, r.err.empty() ? r.out : r.err);
				if (err.size() > 2000) err = err.substr(err.size() - 2000);
				said = !r.started ? std::format("{} did not start ({} is not on the PATH?).", engine_name, argv.front())
						: std::format("{} exited ({}) before it finished.{}", engine_name, r.exit_code, err.empty() ? std::string() : "\n\n```\n" + err + "\n```");
			}
			loop_.post([this, id, ok, said = std::move(said)] {
				const auto it = runs_.find(id);
				if (it == runs_.end()) return; // stopped meanwhile (the timeout)
				it->second->finished = true;
				it->second->failed = !ok;
				it->second->said = said;
				finish(id);
			});
		}).detach();
	} else {
		const std::string agents_path = agents.empty() ? std::string() : files::generic(agents_file());
		const std::vector<std::string> argv = session::agent_argv(p.resume_id, {}, "default", agents_path, run->agent);
		std::vector<std::string> env;
		brand::push_env(env, ipc::kEndpointName, endpoint_);
		brand::push_env(env, ipc::kSessionName, run->id);
		run->process = Process::spawn(argv, fs::path(p.dir),
			[this, id, buffer = std::make_shared<std::string>()](std::string_view chunk) {
				buffer->append(chunk);
				size_t nl;
				while ((nl = buffer->find('\n')) != std::string::npos) {
					std::string line = buffer->substr(0, nl);
					buffer->erase(0, nl + 1);
					if (line.empty()) continue;
					loop_.post([this, id, line = std::move(line)] { on_line(id, line); });
				}
			},
			[this, id](int code) { loop_.post([this, id, code] { exited(id, code); }); },
			env);
		if (!run->process) {
			set_result(p.key, std::format("failed to start {} (is `claude` installed?)", engine_name));
			pump();
			return;
		}
		run->process->write(session::user_message_line(p.resume_id.empty() ? prompt : p.resume_text));
	}
#endif
	run->timeout = loop_.after(kRunTimeout, [this, id] {
		const auto it = runs_.find(id);
		if (it == runs_.end()) return;
		it->second->failed = true;
		it->second->said = "Stopped: it worked longer than 90 minutes.";
		if (live(*it->second)) stop_run(*it->second);
		else if (it->second->one_shot) finish(id); // its one-shot command cannot be stopped from here: its answer is dropped
	});
	const std::string key = p.key;
	run->p = std::move(p);
	running_[key] = id;
	runs_[id] = std::move(run);
	awake_.set(true);
	const Run& rr = *runs_[id];
	set_result(key, rr.note.empty() ? std::string("running") : "running (" + rr.note + ")", id);
}

void Service::pump() {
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

void Service::on_line(const std::string& run_id, const std::string& line) {
	const auto it = runs_.find(run_id);
	if (it == runs_.end()) return;
	Run& run = *it->second;
	const auto j = Json::parse(line);
	if (!j || !j->is_object()) {
		run.tail = (run.tail + "\n" + line);
		if (run.tail.size() > 2000) run.tail = run.tail.substr(run.tail.size() - 2000);
		return;
	}
	if ((*j)["type"].as_string() == "control_request") {
		if ((*j)["request"]["subtype"].as_string() == "can_use_tool") permission(run, *j);
		return;
	}
	read_line(run, *j);
}

void Service::read_line(Run& run, const Json& line) {
	if (auto l = run.limits.line(line, now_seconds(), session::system_zone_offset())) run.limit = std::move(l);
	run.reader.line(line);
	if (line["type"].as_string() == "result" && run.reader.finished && !run.finished) {
		run.finished = true;
		run.said = run.reader.said;
		run.failed = run.reader.failed;
		// one turn: done (its transcript stays; the editor resumes it). Its exit finishes the run.
		stop_run(run);
	}
}

#ifndef EDITOR_HEADLESS
void Service::on_events(const std::string& run_id, std::vector<engine::Event> events) {
	for (const engine::Event& e : events) {
		const auto it = runs_.find(run_id);
		if (it == runs_.end()) return;
		Run& run = *it->second;
		switch (e.kind) {
		case engine::Event::Kind::Line: read_line(run, e.json); break;
		case engine::Event::Kind::ApprovalRequest: permission(run, e.json); break;
		case engine::Event::Kind::Notice:
			// an engine without stream-json says a usage limit as an error notice (ACP)
			if (e.error) run.limits.notice(e.text, now_seconds(), session::system_zone_offset());
			break;
		case engine::Event::Kind::Exited: {
			run.tail = e.text.size() > 2000 ? e.text.substr(e.text.size() - 2000) : e.text;
			// not from inside the session's own callback: finishing the run destroys it
			loop_.post([this, run_id, code = e.code] { exited(run_id, code); });
			return;
		}
		default: break;
		}
	}
}
#endif

void Service::exited(const std::string& run_id, int code) {
	const auto it = runs_.find(run_id);
	if (it == runs_.end()) return;
	Run& run = *it->second;
	if (!run.finished && !run.limit) run.limit = run.limits.exited();
	if (!run.finished) {
		run.failed = true;
		if (run.said.empty())
			run.said = std::format("{} exited ({}) before it finished.{}", run.engine_name, code, run.tail.empty() ? std::string() : "\n\n```\n" + run.tail + "\n```");
	}
	finish(run_id);
}

bool Service::live(const Run& run) {
#ifndef EDITOR_HEADLESS
	if (run.session) return true;
#endif
	return run.process != nullptr;
}

void Service::stop_run(Run& run) {
#ifndef EDITOR_HEADLESS
	if (run.session) {
		run.session->stop();
		return;
	}
#endif
	if (run.process) run.process->terminate();
}

void Service::reply_permission(Run& run, const std::string& request_id, bool allow, const std::string& input_json, const std::string& why) {
#ifndef EDITOR_HEADLESS
	if (run.session) {
		run.session->answer_permission(request_id, allow, false, input_json, "", allow ? std::string() : why);
		return;
	}
#endif
	if (run.process) run.process->write(session::permission_response_line(request_id, allow, input_json, "", false, allow ? std::string() : why));
}

void Service::permission(Run& run, const Json& line) {
	const Json& request = line["request"];
	const std::string request_id = line["request_id"].as_string();
#ifndef EDITOR_HEADLESS
	// an MCP server's form: nobody is there to fill it
	if (request["subtype"].as_string() == "elicitation") {
		if (run.session) run.session->answer_elicitation(request_id, false, request["requested_schema"].dump());
		return;
	}
#endif
	HeadlessAsk ask;
	ask.tool = request["tool_name"].as_string();
	ask.input = request["input"];
	ask.cwd = fs::path(run.p.dir);
	ask.teammate = run.agent;
	ask.draft = run.draft;
	std::string why;
	const Verdict v = decide(session::load_rules(files::config_dir() / "approval-rules.json"), ask, why);
	const std::string input_json = request["input"].dump();
	if (v == Verdict::Allow || v == Verdict::Deny) {
		reply_permission(run, request_id, v == Verdict::Allow, input_json, why);
		return;
	}
	// nobody decided: the user, in the inbox
	const Face f = face_of(run.agent.empty() ? std::string("maestro") : run.agent);
	inbox::Item it;
	it.id = std::format("dperm:{}:{}", run.id, request_id);
	it.kind = "approval";
	const std::string arg = session::tool_argument(ask.tool, ask.input);
	it.title = one_line(std::format("{} wants to {} {}", run.routine_name, ask.tool == "Bash" ? "run" : "use", ask.tool == "Bash" ? arg : ask.tool + " " + arg), 140);
	std::string body = std::format("The routine **{}** (in `{}`) asks to use **{}**:\n\n", run.routine_name, run.p.dir, ask.tool);
	if (ask.tool == "Bash") body += "```sh\n" + ask.input["command"].as_string() + "\n```\n";
	else body += "```json\n" + one_line(input_json, 2000) + "\n```\n";
	const std::string reason = request["decision_reason"].as_string();
	if (!reason.empty()) body += "\n" + reason + "\n";
	body += "\nIt waits for your answer (an hour at most), then goes on without it.";
	it.body = std::move(body);
	it.dir = run.p.dir;
	it.who = f.name;
	it.emoji = f.emoji;
	it.mascot = f.mascot;
	it.color = f.color;
	Card card;
	card.run = run.id;
	card.request_id = request_id;
	card.input_json = input_json;
	card.allow_label = "Allow once";
	it.data = Json::object({ { "daemon", true }, { "actions", Json::array({ Json("Allow once") }) }, { "session_id", run.reader.session_id },
		{ "engine", engine::stored_engine(run.engine) }, { "cwd", run.p.dir } });
	const std::string card_id = open_card(std::move(it), std::move(card), kPermissionWait, f.png);
	run.cards.insert(card_id);
}

void Service::finish(const std::string& run_id) {
	const auto it = runs_.find(run_id);
	if (it == runs_.end()) return;
	std::unique_ptr<Run> run = std::move(it->second);
	runs_.erase(it);
	loop_.cancel(run->timeout);
	// its prompts still open: gone with it
	for (const std::string& card : run->cards) {
		if (const auto c = cards_.find(card); c != cards_.end()) {
			loop_.cancel(c->second.timer);
			cards_.erase(c);
			remove_item(card);
		}
	}
	const std::string key = run->p.key;
	if (const auto r = running_.find(key); r != running_.end() && r->second == run_id) running_.erase(r);
	awake_.set(!runs_.empty());
	// a usage limit stopped it: no result yet, it goes on after the reset
	if (run->limit && resume_after_limit(*run)) {
		pump();
		return;
	}
	const Routine* r = find(key);
	const std::string name = r ? r->name : run->routine_name;
	const bool draft = run->draft && !run->failed;
	const Pending& p = run->p;
	auto v = [&](const char* k) { return p.vars.count(k) ? p.vars.at(k) : std::string(); };
	inbox::Item item;
	item.id = std::format("routine:{}:{}", key, run_id);
	item.kind = draft ? "draft" : "result";
	std::string about;
	if (p.trigger == "mr_comment" || p.trigger == "review_requested") about = std::format("!{} {}", v("mr.iid"), v("mr.title"));
	else if (p.trigger.starts_with("pipeline_")) about = std::format("pipeline #{}", v("pipeline.id"));
	else if (p.trigger.starts_with("container_")) about = v("container.name");
	item.title = run->failed ? std::format("{} failed", name) : about.empty() ? name : std::format("{} \xC2\xB7 {}", name, about);
	item.body = run->said.empty() ? std::string(run->one_shot ? "(it said nothing)" : "(it said nothing: open its session)") : run->said;
	item.dir = p.dir;
	const Face f = face_of(run->agent.empty() ? std::string("maestro") : run->agent);
	item.who = f.name;
	item.emoji = f.emoji;
	item.mascot = f.mascot;
	item.color = f.color;
	// the session to open: its id and engine ("" Claude Code); `claude_id` too for Claude Code's, read by older editors
	Json data = Json::object({ { "session_id", run->reader.session_id }, { "engine", engine::stored_engine(run->engine) }, { "cwd", p.dir },
		{ "title", std::format("\xE2\x9A\x99 {} \xC2\xB7 {}", name, p.trigger) }, { "background", true } });
	if (run->engine == "claude" && !run->reader.session_id.empty()) data.set("claude_id", run->reader.session_id);
	if (draft && p.trigger == "mr_comment") {
		data.set("type", "mr_reply");
		data.set("dir", v("repo.dir").empty() ? p.dir : v("repo.dir"));
		data.set("project_path", v("mr.project_path"));
		data.set("iid", std::atof(v("mr.iid").c_str()));
		data.set("thread", v("thread.id"));
		data.set("mr_title", v("mr.title"));
	}
	item.data = std::move(data);
	deliver(std::move(item), true);
	set_result(key, run->failed ? "failed" : draft ? "draft ready" : "done", run_id);
	pump();
}

bool Service::resume_after_limit(const Run& run) {
	constexpr int kMaxAttempts = 8;
	if (!run.limit || run.reader.session_id.empty() || run.p.limit_attempt >= kMaxAttempts) return false;
	Config config;
	config.load_file(Config::user_file());
	if (!config.ai_auto_resume) return false;
	const session::UsageLimit& limit = *run.limit;
	const int64_t now = now_seconds();
	int64_t at = session::resume_time(limit, now, run.p.limit_attempt, static_cast<uint32_t>(std::hash<std::string>{}(run.id)));
	if (const auto quick = session::resume_override()) at = now + *quick;
	Pending next = run.p;
	next.resume_id = run.reader.session_id;
	next.engine = engine::stored_engine(run.engine); // its session goes on on the engine it ran on
	next.limit_attempt = run.p.limit_attempt + 1;
	const Routine* r = find(run.p.key);
	next.resume_text = session::resume_message(config.ai_resume_message, {}, r ? routines::expand(r->prompt, run.p.vars) : run.routine_name);
	const std::string key = run.p.key;
	set_result(key, std::format("paused until {} ({})", session::clock_label(at, now), session::describe_kind(limit.kind)), run.id);
	log(std::format("{}: {} hit; resumes at {}", run.routine_name, session::describe_kind(limit.kind), session::clock_label(at, now)));
	// the loop's timers are on the wall clock: a sleep through the reset resumes on waking
	loop_.after(static_cast<double>(std::max<int64_t>(1, at - now)), [this, next = std::move(next)]() mutable {
		if (running_.count(next.key)) {
			set_result(next.key, "resume skipped: running");
			return;
		}
		if (settings_.paused) {
			set_result(next.key, "resume skipped: paused");
			return;
		}
		start(std::move(next));
	});
	return true;
}

// ---------------------------------------------------------------------------
//  The inbox
// ---------------------------------------------------------------------------

void Service::deliver(inbox::Item item, bool notify_user) {
	if (item.time == 0) item.time = now_seconds();
	// the editor runs: its inbox keeps the file (one writer) and tells the user its way
	std::thread([this, item, notify_user] {
		std::string error;
		Json params = Json::object({ { "item", inbox::to_json(item) }, { "notify", notify_user } });
		if (editor_call("inbox_add", std::move(params), error)) return;
		loop_.post([this, item, notify_user] {
			inbox::Store store;
			store.load(inbox_file());
			if (!store.add(item)) return; // dismissed before
			store.prune(now_seconds());
			store.save(inbox_file());
			if (notify_user) {
				fs::path png;
				for (const team::Teammate& t : load_team()) {
					if (t.name == item.who || t.id == item.who) png = mascot_png(t);
				}
				notify(item, png);
			}
		});
	}).detach();
}

void Service::remove_item(const std::string& id) {
	std::thread([this, id] {
		std::string error;
		if (editor_call("inbox_remove", Json::object({ { "id", id } }), error)) return;
		loop_.post([id] {
			inbox::Store store;
			store.load(inbox_file());
			if (store.remove(id)) store.save(inbox_file());
		});
	}).detach();
}

void Service::notify(const inbox::Item& item, const fs::path& png) {
	const std::string exe = files::generic(files::executable_path());
	const Notification n = notification(std::format("{} {}", item.emoji, item.who.empty() ? std::string("Agent") : item.who), item.title, png,
		{ exe, "--open-inbox", item.id }, std::string(brand::kUrlScheme) + "://inbox/" + url_encode(item.id), !Process::which("terminal-notifier").empty());
	// tests: told in the log, not on the desktop
	if (const char* quiet = brand::env("NO_NOTIFY"); quiet && *quiet) {
		log(std::format("notify: {} | {}", n.argv.front(), item.title));
		return;
	}
	std::thread([n, exe, id = item.id] {
		const ProcessResult r = Process::run(n.argv, {});
		if (n.waits_for_action && r.out.find("open") != std::string::npos) Process::run({ exe, "--open-inbox", id }, {});
	}).detach();
}

std::string Service::open_card(inbox::Item item, Card card, int timeout_s, const fs::path& png) {
	const std::string id = item.id;
	card.timer = loop_.after(static_cast<double>(timeout_s), [this, id] { answer(id, "", true); });
	cards_[id] = std::move(card);
	(void)png;
	deliver(std::move(item), true);
	return id;
}

void Service::answer(const std::string& id, const std::string& choice, bool declined) {
	const auto it = cards_.find(id);
	if (it == cards_.end()) return;
	Card card = std::move(it->second);
	cards_.erase(it);
	loop_.cancel(card.timer);
	const bool timed_out = declined && choice.empty();
	if (!card.run.empty()) {
		const auto r = runs_.find(card.run);
		if (r != runs_.end() && live(*r->second)) {
			r->second->cards.erase(id);
			const bool allow = !declined && choice == card.allow_label;
			reply_permission(*r->second, card.request_id, allow, card.input_json,
				timed_out ? "Nobody answered in time (the background service asked in the inbox). Go on without it, or stop and say why."
						  : "The user denied this in the editor's inbox.");
		}
	} else if (card.reply) {
		const std::string text = timed_out ? std::string("The user did not choose in time. Do not go on with what needed the approval.")
			: declined					 ? std::string("The user declined. Do not go on with it.")
										 : "The user chose: " + choice;
		card.reply(Json::object({ { "result", Json::object({ { "text", text }, { "is_error", false } }) } }));
	}
	remove_item(id);
}

// ---------------------------------------------------------------------------
//  The IPC: the editor, the command line, the Claude sessions it runs (their MCP server)
// ---------------------------------------------------------------------------

Json Service::state_json() const {
	Json list = Json::array();
	for (const Routine& r : routines_) {
		Json j = Json::object({ { "key", r.key() }, { "name", r.name }, { "trigger", r.trigger }, { "enabled", r.enabled }, { "running", running_.count(r.key()) > 0 } });
		if (const auto s = state_.find(r.key()); s != state_.end()) {
			j.set("result", s->second.result);
			j.set("time", static_cast<double>(s->second.time));
		}
		list.push(std::move(j));
	}
	return Json::object({ { "pid", static_cast<double>(
#ifdef _WIN32
									GetCurrentProcessId()
#else
									::getpid()
#endif
										) },
		{ "paused", settings_.paused }, { "daily_cap", settings_.daily_cap }, { "runs_today", static_cast<double>(cap_.used(now_seconds())) },
		{ "running", static_cast<double>(runs_.size()) }, { "queued", static_cast<double>(queue_.size()) }, { "cards", static_cast<double>(cards_.size()) },
		{ "routines", std::move(list) } });
}

void Service::tell_editor(const std::string& what) {
	std::thread([what] {
		std::string error;
		editor_call("daemon_event", Json::object({ { "what", what } }), error);
	}).detach();
}

void Service::handle(const std::string& method, const Json& params, ipc::Server::Reply reply) {
	auto ok = [&](Json result = Json::object()) { reply(Json::object({ { "result", std::move(result) } })); };
	if (method == "ping" || method == "state") return ok(state_json());
	if (method == "signal") {
		std::map<std::string, std::string> vars;
		for (const auto& [k, v] : params["vars"].members()) vars[k] = v.as_string();
		on_signal(params["kind"].as_string(), params["dir"].as_string(), std::move(vars));
		return ok();
	}
	if (method == "run_now") {
		const std::string name = params["name"].as_string();
		for (const Routine& r : routines_) {
			if (r.name == name || r.key() == name) {
				consider(r, r.trigger == "schedule" ? "schedule" : "manual", {}, {}, true);
				return ok();
			}
		}
		reply(Json::object({ { "error", "no routine named " + name } }));
		return;
	}
	if (method == "reload") {
		load();
		return ok(state_json());
	}
	if (method == "pause" || method == "resume") {
		settings_ = load_settings();
		settings_.paused = method == "pause";
		save_settings(settings_);
		log(settings_.paused ? "paused" : "resumed");
		tell_editor("routines");
		return ok(state_json());
	}
	if (method == "answer") {
		answer(params["id"].as_string(), params["choice"].as_string(), params["declined"].as_bool());
		return ok();
	}
	if (method == "stop") {
		ok();
		loop_.quit();
		return;
	}
	// --- the MCP server of a session this service runs ---
	if (method == "request_approval") {
		const std::string title = params["title"].as_string();
		if (title.empty()) {
			reply(Json::object({ { "result", Json::object({ { "text", "request_approval needs a title." }, { "is_error", true } }) } }));
			return;
		}
		std::string run_name, agent;
		if (const auto r = runs_.find(params["session"].as_string()); r != runs_.end()) {
			run_name = r->second->routine_name;
			agent = r->second->agent;
		}
		const Face f = face_of(agent.empty() ? std::string("maestro") : agent);
		inbox::Item it;
		it.id = std::format("dapproval:{}-{}", now_seconds(), ++counter_);
		it.kind = "approval";
		it.title = run_name.empty() ? title : std::format("{}: {}", run_name, title);
		it.body = params["body"].as_string();
		it.dir = params["cwd"].as_string();
		it.who = f.name;
		it.emoji = f.emoji;
		it.mascot = f.mascot;
		it.color = f.color;
		Json acts = Json::array();
		for (const Json& a : params["actions"].items()) {
			if (a.is_string() && !a.as_string().empty()) acts.push(a);
		}
		if (acts.size() == 0) acts.push(Json("Approve"));
		it.data = Json::object({ { "daemon", true }, { "actions", std::move(acts) } });
		Card card;
		card.reply = std::move(reply);
		open_card(std::move(it), std::move(card), std::clamp(params["timeout_s"].as_int(3600), 10, 7 * 24 * 3600), f.png);
		return;
	}
	// anything else the editor does: through it when it runs
	std::thread([method, params, reply] {
		std::string error;
		if (auto result = editor_call(method, params, error)) {
			reply(Json::object({ { "result", std::move(*result) } }));
			return;
		}
		reply(Json::object({ { "result", Json::object({ { "text", std::format("The editor is closed: this routine runs in Odin's background "
																			   "service, and {} needs the editor. Go on without it.",
																	method) },
											   { "is_error", true } }) } }));
	}).detach();
}

void Service::check_idle() {
	idle_timer_ = 0;
	if (files_stamp() != stamp_) load();
	bool needed = !runs_.empty() || !queue_.empty() || !cards_.empty();
	for (const Routine& r : routines_) needed = needed || r.enabled;
	std::error_code ec;
	// started with the session: it stays (the user asked for it)
	needed = needed || fs::exists(autostart::file_path(), ec);
	const double now = wall();
	if (needed) idle_since_ = 0.0;
	else if (idle_since_ == 0.0) {
		idle_since_ = now;
		log(std::format("no routine is on: stopping in {:.0f} s unless one is turned on", idle_grace()));
	} else if (now - idle_since_ >= idle_grace()) {
		log("no routine was on for the grace period: stopping");
		loop_.quit();
		return;
	}
	idle_timer_ = loop_.after(std::clamp(idle_grace() / 4.0, 1.0, kHeartbeat), [this] { check_idle(); });
}

// ---------------------------------------------------------------------------

Loop* g_loop = nullptr;

extern "C" void on_terminate(int) {
	if (g_loop) g_loop->quit();
}

int Service::main() {
	Lock lock;
	if (!lock.acquire()) {
		std::fprintf(stderr, "odin-editor: the background service already runs\n");
		return 0;
	}
	settings_ = load_settings();
	cap_.set_cap(settings_.daily_cap);
	endpoint_ = ipc::endpoint_for_this_process();
	std::string error;
	const bool ok = server_.start(endpoint_, [this](const Json& request, ipc::Server::Reply reply) {
		const std::string method = request["method"].as_string();
		const Json params = request["params"].is_object() ? request["params"] : Json::object();
		loop_.post([this, method, params, reply] { handle(method, params, reply); });
	}, error);
	if (!ok) {
		log("cannot listen: " + error);
		std::fprintf(stderr, "odin-editor: the background service cannot listen (%s)\n", error.c_str());
		return 1;
	}
	std::error_code ec;
	fs::create_directories(dir(), ec);
	files::write(info_file(), Json::object({ { "pid", static_cast<double>(
#ifdef _WIN32
														   GetCurrentProcessId()
#else
														   ::getpid()
#endif
															   ) },
								  { "endpoint", endpoint_ }, { "started", static_cast<double>(now_seconds()) },
								  { "exe", files::generic(files::executable_path()) } })
								  .dump());
	log(std::format("started (pid file {}, endpoint {})", files::generic(info_file()), endpoint_));
	g_loop = &loop_;
#ifndef EDITOR_HEADLESS
	// the engines' sessions (engine/) hand their events to this loop: no window here
	engine::set_event_dispatcher([this](std::function<void()> task) { loop_.post(std::move(task)); });
#endif
	std::signal(SIGINT, on_terminate);
	std::signal(SIGTERM, on_terminate);
#ifndef _WIN32
	// the terminal / session it was started from closing is not a reason to stop
	std::signal(SIGHUP, SIG_IGN);
#endif
	load_state();
	load();
	// cards of an earlier run of the service (a crash, a reboot): nobody waits on them now
	{
		inbox::Store store;
		store.load(inbox_file());
		std::vector<std::string> stale;
		for (const inbox::Item& it : store.items()) {
			if (it.id.starts_with("dperm:") || it.id.starts_with("dapproval:")) stale.push_back(it.id);
		}
		bool changed = false;
		for (const std::string& id : stale) {
			std::string e;
			if (!editor_call("inbox_remove", Json::object({ { "id", id } }), e)) changed = store.remove(id) || changed;
		}
		if (changed) store.save(inbox_file());
	}
	tell_editor("started");
	sleep_.tick(power::wall_now(), power::awake_now());
	loop_.post([this] { catch_up(); });
	loop_.post([this] { check_idle(); });
	loop_.run([this] {
		// a sleep: today's missed schedules; the routine files edited meanwhile: read again
		if (sleep_.tick(power::wall_now(), power::awake_now()) > 0.0) {
			log("the computer slept: catching up");
			schedule();
			catch_up();
		}
		if (files_stamp() != stamp_) load();
		const Settings s = load_settings();
		settings_.paused = s.paused;
		settings_.daily_cap = s.daily_cap;
		cap_.set_cap(s.daily_cap);
	});
	g_loop = nullptr;
	log("stopping");
	for (auto& [id, run] : runs_) stop_run(*run);
	// its cards: answered, and out of the inbox (nobody waits on them any more)
	if (!cards_.empty()) {
		inbox::Store store;
		bool editor = true, changed = false;
		for (auto& [id, card] : cards_) {
			if (card.reply) card.reply(Json::object({ { "result", Json::object({ { "text", "The background service stopped before the user chose." }, { "is_error", true } }) } }));
			std::string e;
			if (editor && editor_call("inbox_remove", Json::object({ { "id", id } }), e)) continue;
			if (editor) {
				editor = false;
				store.load(inbox_file());
			}
			changed = store.remove(id) || changed;
		}
		if (changed) store.save(inbox_file());
		cards_.clear();
	}
	for (auto& [id, run] : runs_) {
		if (!run->finished) set_result(run->p.key, "stopped (the background service stopped)");
	}
	runs_.clear(); // their sessions end here, before the loop they hand events to
#ifndef EDITOR_HEADLESS
	engine::set_event_dispatcher(nullptr);
#endif
	if (docker_) docker_->terminate();
	save_state();
	server_.stop();
	// daemon.json is this instance's
	fs::remove(info_file(), ec);
	{
		std::string e;
		editor_call("daemon_event", Json::object({ { "what", "stopped" } }), e);
	}
	awake_.set(false);
	return 0;
}

} // namespace

// ---------------------------------------------------------------------------

int run() {
	environment::prepare(); // the login shell's PATH: claude, glab, docker
#ifdef _WIN32
	brand::unset_env(ipc::kEndpointName);
	brand::unset_env(ipc::kSessionName);
#else
	// a service started from a Claude session must not talk to that session's editor by mistake
	brand::unset_env(ipc::kEndpointName);
	brand::unset_env(ipc::kSessionName);
#endif
	Service s;
	return s.main();
}

int print_status() {
	std::string error;
	const auto state = service_call("state", Json::object(), error);
	const autostart::Status a = autostart::status();
	if (state) {
		std::printf("The background service runs (pid %lld): %s, %lld run(s) now, %lld today (cap %lld).\n", static_cast<long long>((*state)["pid"].as_number(0)),
			(*state)["paused"].as_bool() ? "paused" : "active", static_cast<long long>((*state)["running"].as_number(0)),
			static_cast<long long>((*state)["runs_today"].as_number(0)), static_cast<long long>((*state)["daily_cap"].as_number(0)));
		for (const Json& r : (*state)["routines"].items()) {
			std::printf("  %s %s [%s]%s%s\n", r["enabled"].as_bool() ? "on " : "off", r["name"].as_string().c_str(), r["trigger"].as_string().c_str(),
				r["result"].as_string().empty() ? "" : ": ", r["result"].as_string().c_str());
		}
	} else std::printf("The background service does not run.\n");
	std::printf("Start with the session: %s%s%s\n", a.installed ? "yes" : "no", a.where.empty() ? "" : (" (" + a.where + ")").c_str(),
		a.detail.empty() ? "" : (", " + a.detail).c_str());
	return 0;
}

int stop() {
	std::string error;
	if (!service_call("stop", Json::object(), error)) {
		std::printf("The background service does not run.\n");
		return 0;
	}
	std::printf("The background service stopped.\n");
	return 0;
}

int install() {
	std::string error;
	if (!autostart::install(files::generic(files::executable_path()), error)) {
		std::fprintf(stderr, "odin-editor: %s\n", error.c_str());
		return 1;
	}
	std::printf("The background service starts with your session (%s).\n", files::generic(autostart::file_path()).c_str());
	return 0;
}

int uninstall() {
	std::string error;
	service_call("stop", Json::object(), error);
	if (!autostart::uninstall(error)) {
		std::fprintf(stderr, "odin-editor: %s\n", error.c_str());
		return 1;
	}
	std::printf("The background service no longer starts with your session.\n");
	return 0;
}

} // namespace ed::daemon
