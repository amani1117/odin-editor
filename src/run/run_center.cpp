#include "run/run_center.hpp"

#include "remote/net.hpp"
#include "remote/ports_ui.hpp"
#include "remote/remote_ui.hpp"

#include "app/editor_app.hpp"
#include "browser/browser.hpp"
#include "session/builds.hpp"
#include "core/config.hpp"
#include "core/files.hpp"
#include "core/modal_panel.hpp"
#include "core/process.hpp"
#include "core/toast.hpp"
#include "editor/document.hpp"
#include "editor/document_manager.hpp"
#include "workspace/workspace.hpp"

#include <algorithm>
#include <chrono>
#include <format>
#include <fstream>

namespace ed {

namespace {

double now_seconds() {
	using namespace std::chrono;
	return duration<double>(steady_clock::now().time_since_epoch()).count();
}

#ifdef _WIN32
constexpr bool kWindows = true;
#else
constexpr bool kWindows = false;
#endif

std::string lower(std::string_view s) {
	std::string out(s);
	std::transform(out.begin(), out.end(), out.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
	return out;
}

const char* dot_of(const std::string& state) {
	if (state == "running" || state == "healthy") return "\xE2\x97\x8F";   // ●
	if (state == "starting") return "\xE2\x97\x90";                        // ◐
	if (state == "unhealthy" || state == "failed") return "\xE2\x9C\x97";  // ✗
	if (state == "exited") return "\xE2\x97\xBC";                          // ◼
	return "\xE2\x97\x8B";                                                 // ○
}

bool live(const std::string& state) { return state == "running" || state == "healthy" || state == "starting" || state == "unhealthy"; }

std::string join(const std::vector<std::string>& items, std::string_view sep) {
	std::string out;
	for (const std::string& i : items) out += (out.empty() ? "" : std::string(sep)) + i;
	return out;
}

std::string command_line(const std::vector<std::string>& argv) {
	std::string out;
	for (const std::string& a : argv) {
		const bool quote = a.find(' ') != std::string::npos;
		out += (out.empty() ? "" : " ") + (quote ? "\"" + a + "\"" : a);
	}
	return out;
}

std::string kind_word(run::Target::Kind k) {
	switch (k) {
	case run::Target::Kind::Compose: return "compose service";
	case run::Target::Kind::ComposeAll: return "compose project";
	case run::Target::Kind::Go: return "go";
	case run::Target::Kind::Maven: return "maven";
	case run::Target::Kind::Gradle: return "gradle";
	case run::Target::Kind::User: return "editor.toml [[run]]";
	}
	return "";
}

} // namespace

RunCenter::RunCenter(EditorApp& app) : Module(app) {}

RunCenter::~RunCenter() {
	*alive_ = false;
	view_timer_.cancel();
}

void RunCenter::init() {
	auto& c = app_.commands();
	c.add("run.show", "Run... (services, programs and their logs)", "Mod+Alt+R", [this] { open(); });
	c.add("run.start", "Run: Start the Last Target", "Mod+F5", [this] {
		const run::Target* t = find(last_id_);
		if (!t) {
			open();
			return;
		}
		app_.status("{}", start(*t));
	});
	c.add("run.stop", "Run: Stop the Last Target", "", [this] {
		if (const run::Target* t = find(last_id_)) app_.status("{}", stop(*t));
	});
	c.add("run.restart", "Run: Restart the Last Target", "", [this] {
		if (const run::Target* t = find(last_id_)) app_.status("{}", restart(*t));
	});
	c.add("run.stop_all", "Run: Stop Every Program Started Here", "", [this] {
		size_t n = 0;
		for (auto& [id, p] : processes_) {
			if (p && p->running()) {
				states_[id].user_stopped = true;
				p->terminate();
				++n;
			}
		}
		app_.status("Run: {} program{} stopped.", n, n == 1 ? "" : "s");
	});
	c.add("run.refresh", "Run: Find Targets Again", "", [this] { detect(); });
	// the places change: their targets with them (an index rescan follows file changes)
	app_.workspace().on_changed([this](bool) { detect(); });
	app_.workspace().on_indexed([this] { detect(); });
	std::weak_ptr<bool> alive = alive_;
	run_async([this, alive] {
		const bool docker = !Process::which("docker").empty();
		post_ui([this, alive, docker] {
			const auto a = alive.lock();
			if (!a || !*a) return;
			docker_ = docker;
			detect();
		});
	});
}

void RunCenter::shutdown() {
	// programs started here stop with the editor (their whole tree); Compose services run on
	*alive_ = false;
	for (auto& [id, p] : processes_) {
		if (p) p->terminate();
	}
	for (auto& [id, p] : followers_) {
		if (p) p->terminate();
	}
	for (auto& [id, p] : events_) {
		if (p) p->terminate();
	}
	processes_.clear();
	followers_.clear();
	events_.clear();
	ps_timers_.clear();
}

// ---------------------------------------------------------------------------
//  Targets
// ---------------------------------------------------------------------------

bool RunCenter::docker_on(const fs::path& path) const {
	const std::string key = files::remote_base(files::generic(path));
	if (key.empty()) return docker_;
	const auto it = docker_remote_.find(key);
	return it != docker_remote_.end() && it->second;
}

void RunCenter::detect() {
	if (detecting_) {
		detect_again_ = true;
		return;
	}
	detecting_ = true;
	std::vector<fs::path> places;
	// a remote folder (docs/remote.md, phase 3): its targets are found and run on that host
	for (const WorkspaceRoot& r : app_.workspace().roots().list()) places.push_back(r.path);
	for (const fs::path& p : app_.workspace().claude_roots()) {
		if (std::none_of(places.begin(), places.end(), [&](const fs::path& x) { return files::same_path(x, p); })) places.push_back(p);
	}
	const fs::path user_file = Config::user_file();
	const bool local_docker = docker_;
	const std::map<std::string, bool> remote_docker = docker_remote_;
	const int generation = ++detect_generation_;
	std::weak_ptr<bool> alive = alive_;
	run_async([this, alive, places, user_file, local_docker, remote_docker, generation] {
		// docker on each remote target, asked once (its login shell's PATH)
		auto docker_there = std::make_shared<std::map<std::string, bool>>(remote_docker);
		for (const fs::path& place : places) {
			const std::string key = files::remote_base(files::generic(place));
			if (key.empty() || docker_there->contains(key)) continue;
			const ProcessResult r = Process::run({ "sh", "-c", "command -v docker" }, place);
			if (r.started) (*docker_there)[key] = r.exit_code == 0 && !r.out.empty();
		}
		auto list = [](const fs::path& dir) {
			std::vector<std::pair<std::string, bool>> out;
			if (files::is_remote(dir)) { // listed by the remote's server
				std::vector<files::RemoteEntry> entries;
				files::remote_entries(dir, entries);
				for (const files::RemoteEntry& e : entries) {
					out.emplace_back(e.name, e.is_dir);
					if (out.size() > 4000) break;
				}
				return out;
			}
			std::error_code error;
			for (fs::directory_iterator it(dir, error), end; !error && it != end; it.increment(error)) {
				std::error_code e2;
				out.emplace_back(it->path().filename().string(), it->is_directory(e2));
				if (out.size() > 4000) break;
			}
			return out;
		};
		auto read = [](const fs::path& file) -> std::optional<std::string> {
			std::string text;
			std::error_code error;
			if (files::is_remote(file)) { // a remote file: read there (a missing one fails at once)
				if (!files::read(file, text) || text.size() > (2u << 20)) return std::nullopt;
				return text;
			}
			if (fs::file_size(file, error) > (2u << 20) || error) return std::nullopt;
			if (!files::read(file, text)) return std::nullopt;
			return text;
		};
		auto docker_for = [&](const fs::path& place) {
			const std::string key = files::remote_base(files::generic(place));
			if (key.empty()) return local_docker;
			const auto it = docker_there->find(key);
			return it != docker_there->end() && it->second;
		};
		auto found = std::make_shared<std::vector<run::Target>>();
		for (const fs::path& place : places) {
			run::ComposeConfig config;
			if (docker_for(place)) config = [](const std::vector<fs::path>& compose_files) -> std::optional<Json> {
				std::vector<std::string> argv = { "docker", "compose" };
				for (const fs::path& f : compose_files) {
					argv.push_back("-f");
					argv.push_back(files::generic(f));
				}
				argv.insert(argv.end(), { "config", "--format", "json" });
				const ProcessResult r = Process::run(argv, compose_files.front().parent_path());
				if (!r.started || r.exit_code != 0) return std::nullopt;
				auto json = Json::parse(r.out);
				if (!json || !json->is_object()) return std::nullopt;
				return json;
			};
			const bool remote = files::is_remote(place);
			for (run::Target& t : run::detect(place, list, read, config, kWindows && !remote)) found->push_back(std::move(t));
			if (auto text = read(place / "editor.toml")) {
				for (run::Target& t : run::user_targets(*text, place)) found->push_back(std::move(t));
			}
		}
		// [[run]] of the user's own editor.toml: this computer's commands, not a remote's
		if (!places.empty() && !files::is_remote(places.front())) {
			if (auto text = read(user_file)) {
				for (run::Target& t : run::user_targets(*text, places.front())) found->push_back(std::move(t));
			}
		}
		post_ui([this, alive, found, generation, docker_there] {
			const auto a = alive.lock();
			if (!a || !*a) return;
			detecting_ = false;
			for (const auto& [key, has] : *docker_there) docker_remote_[key] = has;
			if (generation == detect_generation_) {
				// what runs keeps running even when its target is gone from the places
				std::vector<run::Target> next = std::move(*found);
				for (const run::Target& old : targets_) {
					const bool kept = std::any_of(next.begin(), next.end(), [&](const run::Target& t) { return t.id == old.id; });
					const auto p = processes_.find(old.id);
					if (!kept && p != processes_.end() && p->second && p->second->running()) next.push_back(old);
				}
				targets_ = std::move(next);
				std::set<std::string> files_seen;
				for (const run::Target& t : targets_) {
					if (t.docker() && files_seen.insert(files::generic(t.compose_files.front())).second) refresh_ps(t.compose_files.front());
				}
				refresh_list();
				update_status();
			}
			if (detect_again_) {
				detect_again_ = false;
				detect();
			}
		});
	});
}

const run::Target* RunCenter::find(const std::string& id) const {
	if (id.empty()) return nullptr;
	for (const run::Target& t : targets_) {
		if (t.id == id) return &t;
	}
	return nullptr;
}

const run::Target* RunCenter::resolve(const std::string& query, std::string& error) const {
	if (const run::Target* t = find(query)) return t;
	const std::string q = lower(query);
	std::vector<const run::Target*> exact, partial;
	for (const run::Target& t : targets_) {
		const std::string name = lower(t.name), service = lower(t.service);
		if (name == q || (!service.empty() && service == q)) exact.push_back(&t);
		else if (!q.empty() && (name.find(q) != std::string::npos || lower(t.id).find(q) != std::string::npos)) partial.push_back(&t);
	}
	if (exact.size() == 1) return exact.front();
	if (exact.empty() && partial.size() == 1) return partial.front();
	const auto& candidates = exact.empty() ? partial : exact;
	if (candidates.empty()) error = "No run target matches \"" + query + "\". run_targets lists them.";
	else {
		error = "\"" + query + "\" matches several targets:";
		for (const run::Target* t : candidates) error += "\n- " + t->id + " (" + t->name + ")";
	}
	return nullptr;
}

std::string RunCenter::state_of(const run::Target& t) const {
	if (t.kind == run::Target::Kind::ComposeAll) {
		size_t up = 0, n = 0;
		for (const run::Target& s : targets_) {
			if (s.kind != run::Target::Kind::Compose || s.compose_files != t.compose_files) continue;
			++n;
			if (const auto it = states_.find(s.id); it != states_.end() && live(it->second.state)) ++up;
		}
		return up == 0 ? "stopped" : std::format("{}/{} running", up, n);
	}
	const auto it = states_.find(t.id);
	return it == states_.end() ? std::string("stopped") : it->second.state;
}

Json RunCenter::targets_json() const {
	Json list = Json::array();
	for (const run::Target& t : targets_) {
		Json ports = Json::array();
		const auto it = states_.find(t.id);
		const std::vector<std::string>& shown = it != states_.end() && !it->second.live_ports.empty() ? it->second.live_ports : t.ports;
		for (const std::string& p : shown) ports.push(p);
		Json item = Json::object({ { "id", t.id }, { "name", t.name }, { "kind", kind_word(t.kind) }, { "place", t.place },
			{ "state", state_of(t) }, { "ports", std::move(ports) }, { "cwd", files::generic(t.cwd) } });
		if (it != states_.end() && it->second.exit_code != 0) item.set("exit_code", it->second.exit_code);
		if (!t.argv.empty()) item.set("command", command_line(t.argv));
		if (t.docker()) item.set("compose_file", files::generic(t.compose_files.front()));
		list.push(std::move(item));
	}
	return list;
}

// ---------------------------------------------------------------------------
//  Actions
// ---------------------------------------------------------------------------

std::vector<std::string> RunCenter::compose_argv(const run::Target& t, std::initializer_list<std::string> verbs) const {
	std::vector<std::string> argv = { "docker", "compose" };
	for (const fs::path& f : t.compose_files) {
		argv.push_back("-f");
		argv.push_back(files::generic(f));
	}
	argv.insert(argv.end(), verbs.begin(), verbs.end());
	return argv;
}

void RunCenter::compose_action(const run::Target& t, std::vector<std::string> argv, const std::string& what) {
	const std::string id = t.id;
	const fs::path cwd = t.cwd, file = t.compose_files.front();
	note(id, "$ " + command_line(argv));
	if (t.kind == run::Target::Kind::Compose) states_[id].state = what == "stop" ? states_[id].state : "starting";
	std::weak_ptr<bool> alive = alive_;
	run_async([this, alive, id, cwd, file, argv, what] {
		const ProcessResult r = Process::run(argv, cwd);
		post_ui([this, alive, id, file, r, what, argv] {
			const auto a = alive.lock();
			if (!a || !*a) return;
			std::string out = session::strip_ansi(r.out + r.err);
			if (!r.started) out = "docker could not be started: is Docker installed and in the PATH?\n";
			if (!out.empty()) append(id, out.back() == '\n' ? out : out + "\n");
			if (r.exit_code != 0 && r.started) note(id, std::format("({} failed: exit {})", what, r.exit_code));
			refresh_ps(file);
			if (what != "stop") {
				if (const run::Target* t = find(id)) follow(*t);
			}
		});
	});
}

std::string RunCenter::start(const run::Target& t, bool rebuild) {
	last_id_ = t.id;
	State& st = states_[t.id];
	st.user_stopped = false;
	st.told = false;
	if (t.docker()) {
		if (!docker_on(t.cwd)) return "Docker is not installed (or not in the PATH): docker compose cannot run.";
		std::vector<std::string> argv = compose_argv(t, { "up", "-d" });
		if (rebuild) argv.push_back("--build");
		if (!t.service.empty()) argv.push_back(t.service);
		compose_action(t, std::move(argv), rebuild ? "rebuild" : "start");
		watch_events();
		if (files::is_remote(t.cwd)) app_.remote().ports().poke();
		return std::format("Starting {} (docker compose up -d{}).", t.name, rebuild ? " --build" : "");
	}
	if (const auto it = processes_.find(t.id); it != processes_.end() && it->second && it->second->running()) return t.name + " already runs.";
	const std::string id = t.id;
	std::weak_ptr<bool> alive = alive_;
	note(id, "$ " + command_line(t.argv) + "   (in " + files::generic(t.cwd) + ")");
	auto process = Process::spawn_tree(
		t.argv, t.cwd,
		[this, alive, id](std::string_view chunk) {
			std::string text(chunk);
			post_ui([this, alive, id, text = std::move(text)] {
				const auto a = alive.lock();
				if (a && *a) append(id, text);
			});
		},
		[this, alive, id](int code) {
			post_ui([this, alive, id, code] {
				const auto a = alive.lock();
				if (a && *a) exited(id, code);
			});
		},
		t.env);
	if (!process) {
		st.state = "failed";
		note(id, "Could not start " + t.argv.front() + ": is it installed and in the PATH?");
		update_status();
		refresh_list();
		return "Could not start " + t.name + ".";
	}
	processes_[id] = std::move(process);
	if (files::is_remote(t.cwd)) app_.remote().ports().poke(); // its ports looked for while it runs
	st.state = "running";
	st.exit_code = 0;
	update_status();
	refresh_list();
	schedule_view();
	return "Started " + t.name + ".";
}

std::string RunCenter::stop(const run::Target& t) {
	State& st = states_[t.id];
	st.user_stopped = true;
	st.restart_after_exit = false;
	if (t.docker()) {
		if (!docker_on(t.cwd)) return "Docker is not installed (or not in the PATH).";
		std::vector<std::string> argv = compose_argv(t, { "stop" });
		if (!t.service.empty()) argv.push_back(t.service);
		compose_action(t, std::move(argv), "stop");
		return "Stopping " + t.name + " (docker compose stop).";
	}
	const auto it = processes_.find(t.id);
	if (it == processes_.end() || !it->second || !it->second->running()) return t.name + " does not run.";
	it->second->terminate();
	note(t.id, "(stopping)");
	return "Stopping " + t.name + ".";
}

std::string RunCenter::restart(const run::Target& t, bool rebuild) {
	if (t.docker()) {
		if (!docker_on(t.cwd)) return "Docker is not installed (or not in the PATH).";
		states_[t.id].user_stopped = false;
		if (rebuild) return start(t, true);
		std::vector<std::string> argv = compose_argv(t, { "restart" });
		if (!t.service.empty()) argv.push_back(t.service);
		compose_action(t, std::move(argv), "restart");
		return "Restarting " + t.name + ".";
	}
	const auto it = processes_.find(t.id);
	if (it != processes_.end() && it->second && it->second->running()) {
		State& st = states_[t.id];
		st.restart_after_exit = true;
		st.user_stopped = true;
		it->second->terminate();
		note(t.id, "(restarting)");
		return "Restarting " + t.name + ".";
	}
	return start(t);
}

void RunCenter::exited(const std::string& id, int code) {
	State& st = states_[id];
	const bool asked = st.user_stopped;
	st.exit_code = code;
	st.state = code == 0 || asked ? "exited" : "failed";
	note(id, asked ? std::string("(stopped)") : std::format("(exited with code {})", code));
	if (const auto it = processes_.find(id); it != processes_.end()) {
		// the process object goes after this callback has returned
		std::shared_ptr<Process> gone(std::move(it->second));
		processes_.erase(it);
		post_ui([gone] {});
	}
	if (st.restart_after_exit) {
		st.restart_after_exit = false;
		if (const run::Target* t = find(id)) start(*t);
		return;
	}
	if (code != 0 && !asked && !st.told) {
		st.told = true;
		const run::Target* t = find(id);
		const std::string name = t ? t->name : id;
		app_.toast().show(Toast::Kind::Error, std::format("{} exited (code {})", name, code), "Open logs", [this, id] { open(id); }, 10.0);
	}
	update_status();
	refresh_list();
	schedule_view();
}

// ---------------------------------------------------------------------------
//  Logs
// ---------------------------------------------------------------------------

void RunCenter::append(const std::string& id, std::string_view chunk) {
	Log& log = logs_[id];
	log.partial.append(chunk);
	size_t start = 0;
	const double t = now_seconds();
	for (;;) {
		const size_t nl = log.partial.find('\n', start);
		if (nl == std::string::npos) break;
		std::string line = log.partial.substr(start, nl - start);
		if (!line.empty() && line.back() == '\r') line.pop_back();
		line = run::without_timestamp(session::strip_ansi(line));
		// a program on a remote saying which port it serves: the Ports sheet forwards it
		if (const run::Target* t = find(id); t && files::is_remote(t->cwd)) {
			for (const int port : net::ports_in_output(line)) app_.remote().ports().announce(port, "Run: " + t->name);
		}
		// a dev server saying where it serves ("Local: http://localhost:4200"): offered in the embedded browser
		if (const run::Target* target = find(id)) app_.browser().run_output(target->name, line, files::is_remote(target->cwd));
		log.bytes += line.size() + 1;
		log.lines.push_back({ t, std::move(line) });
		start = nl + 1;
	}
	log.partial.erase(0, start);
	// a line that never ends (a progress bar): kept in parts
	if (log.partial.size() > 64 * 1024) {
		log.lines.push_back({ t, session::strip_ansi(log.partial) });
		log.bytes += log.partial.size();
		log.partial.clear();
	}
	while (log.bytes > kMaxLogBytes && !log.lines.empty()) {
		log.bytes -= log.lines.front().text.size() + 1;
		log.lines.pop_front();
	}
	++log.revision;
	schedule_view();
}

size_t RunCenter::remote_running() const {
	size_t n = 0;
	for (const run::Target& t : targets_) {
		if (!files::is_remote(t.cwd)) continue;
		if (t.docker()) {
			const auto it = states_.find(t.id);
			if (it != states_.end() && live(it->second.state)) ++n;
		} else if (const auto it = processes_.find(t.id); it != processes_.end() && it->second && it->second->running()) {
			++n;
		}
	}
	return n;
}

void RunCenter::note(const std::string& id, const std::string& line) { append(id, "\xE2\x80\xA2 " + line + "\n"); }

void RunCenter::follow(const run::Target& t) {
	if (!t.docker() || !docker_on(t.cwd)) return;
	if (const auto it = followers_.find(t.id); it != followers_.end() && it->second && it->second->running()) return;
	std::vector<std::string> argv = compose_argv(t, { "logs", "-f", "--no-color", "--timestamps", "--tail", "300" });
	if (!t.service.empty()) argv.push_back(t.service);
	const std::string id = t.id;
	std::weak_ptr<bool> alive = alive_;
	auto process = Process::spawn_tree(
		argv, t.cwd,
		[this, alive, id](std::string_view chunk) {
			std::string text(chunk);
			post_ui([this, alive, id, text = std::move(text)] {
				const auto a = alive.lock();
				if (a && *a) append(id, text);
			});
		},
		[this, alive, id](int) {
			post_ui([this, alive, id] {
				const auto a = alive.lock();
				if (!a || !*a) return;
				if (const auto it = followers_.find(id); it != followers_.end()) {
					std::shared_ptr<Process> gone(std::move(it->second));
					followers_.erase(it);
					post_ui([gone] {});
				}
			});
		});
	if (process) {
		// what was shown before: the follower starts with the last 300 lines again
		Log fresh;
		fresh.revision = logs_[id].revision + 1;
		logs_[id] = std::move(fresh);
		followers_[id] = std::move(process);
	}
}

void RunCenter::logs(const run::Target& t, int tail, int since_seconds, const std::string& grep, std::function<void(std::string)> done) {
	tail = std::clamp(tail <= 0 ? 200 : tail, 1, 2000);
	const std::string needle = lower(grep);
	auto pick = [tail, needle](std::vector<std::string> lines) {
		std::vector<std::string> kept;
		for (std::string& l : lines) {
			if (!needle.empty() && lower(l).find(needle) == std::string::npos) continue;
			kept.push_back(std::move(l));
		}
		if (kept.size() > static_cast<size_t>(tail)) kept.erase(kept.begin(), kept.end() - tail);
		std::string out;
		for (const std::string& l : kept) {
			out += l;
			out += '\n';
		}
		// at most 60 KB to Claude: the end
		if (out.size() > 60000) out = "…\n" + out.substr(out.size() - 60000);
		return out;
	};
	if (t.docker() && docker_on(t.cwd)) {
		std::vector<std::string> argv = compose_argv(t, { "logs", "--no-color", "--timestamps", "--tail", std::to_string(needle.empty() ? tail : 5000) });
		if (since_seconds > 0) {
			argv.push_back("--since");
			argv.push_back(std::to_string(since_seconds) + "s");
		}
		if (!t.service.empty()) argv.push_back(t.service);
		const fs::path cwd = t.cwd;
		std::weak_ptr<bool> alive = alive_;
		run_async([alive, argv, cwd, pick, done = std::move(done)] {
			const ProcessResult r = Process::run(argv, cwd);
			std::vector<std::string> lines;
			const std::string text = session::strip_ansi(r.out + r.err);
			size_t start = 0;
			while (start < text.size()) {
				size_t end = text.find('\n', start);
				if (end == std::string::npos) end = text.size();
				lines.push_back(run::without_timestamp(std::string_view(text).substr(start, end - start)));
				start = end + 1;
			}
			std::string out = r.started ? pick(std::move(lines)) : std::string("docker could not be started.\n");
			post_ui([alive, done, out = std::move(out)] {
				const auto a = alive.lock();
				if (a && *a) done(out);
			});
		});
		return;
	}
	std::vector<std::string> lines;
	const double from = since_seconds > 0 ? now_seconds() - since_seconds : 0.0;
	if (const auto it = logs_.find(t.id); it != logs_.end()) {
		for (const Line& l : it->second.lines) {
			if (l.time >= from) lines.push_back(l.text);
		}
	}
	done(pick(std::move(lines)));
}

// ---------------------------------------------------------------------------
//  Compose states
// ---------------------------------------------------------------------------

void RunCenter::schedule_ps(const fs::path& compose_file) {
	const std::string key = files::generic(compose_file);
	auto& timer = ps_timers_[key];
	if (!timer) timer = std::make_unique<Timer>();
	timer->start(0.4, false, [this, compose_file] { refresh_ps(compose_file); });
}

void RunCenter::refresh_ps(const fs::path& compose_file) {
	if (!docker_on(compose_file)) return;
	const std::string key = files::generic(compose_file);
	if (!ps_running_.insert(key).second) return;
	const run::Target* any = nullptr;
	for (const run::Target& t : targets_) {
		if (t.docker() && t.compose_files.front() == compose_file) any = &t;
	}
	if (!any) {
		ps_running_.erase(key);
		return;
	}
	const std::vector<std::string> argv = compose_argv(*any, { "ps", "-a", "--format", "json" });
	const fs::path cwd = any->cwd;
	std::weak_ptr<bool> alive = alive_;
	run_async([this, alive, key, argv, cwd, compose_file] {
		const ProcessResult r = Process::run(argv, cwd);
		auto states = std::make_shared<std::vector<run::ServiceState>>(run::parse_compose_ps(r.out));
		post_ui([this, alive, key, states, compose_file] {
			const auto a = alive.lock();
			if (!a || !*a) return;
			ps_running_.erase(key);
			for (const run::Target& t : targets_) {
				if (t.kind != run::Target::Kind::Compose || t.compose_files.front() != compose_file) continue;
				State& st = states_[t.id];
				const std::string before = st.state;
				const auto s = std::find_if(states->begin(), states->end(), [&](const run::ServiceState& x) { return x.service == t.service; });
				if (s == states->end()) {
					st.state = "stopped";
					st.live_ports.clear();
					continue;
				}
				st.live_ports = s->ports;
				st.exit_code = s->exit_code;
				if (s->state == "running") st.state = s->health.empty() ? "running" : s->health == "healthy" ? "healthy" : s->health == "unhealthy" ? "unhealthy" : "starting";
				else if (s->state == "restarting" || s->state == "created") st.state = "starting";
				else if (s->state == "exited" || s->state == "dead") st.state = s->exit_code == 0 || st.user_stopped ? "exited" : "failed";
				else st.state = s->state;
				// a service that went down on its own: once
				if (live(before) && (st.state == "failed" || st.state == "unhealthy") && !st.user_stopped && !st.told) {
					st.told = true;
					const std::string id = t.id, name = t.name;
					app_.toast().show(Toast::Kind::Error, std::format("{} {}{}", name, st.state == "failed" ? "exited" : "is unhealthy",
						st.state == "failed" ? std::format(" (code {})", st.exit_code) : std::string()), "Open logs", [this, id] { open(id); }, 10.0);
				}
				if (live(st.state)) st.told = st.state == "unhealthy" ? st.told : false;
			}
			refresh_list();
			update_status();
			watch_events();
		});
	});
}

// `docker compose events` while the modal shows or a project's service runs: states follow
void RunCenter::watch_events() {
	std::set<std::string> wanted;
	const bool shown = modal_ && modal_->visible();
	for (const run::Target& t : targets_) {
		if (!t.docker() || !docker_on(t.cwd)) continue;
		const std::string key = files::generic(t.compose_files.front());
		const auto it = states_.find(t.id);
		if (shown || (it != states_.end() && live(it->second.state))) wanted.insert(key);
	}
	for (auto it = events_.begin(); it != events_.end();) {
		if (!wanted.count(it->first) || !it->second || !it->second->running()) {
			if (it->second) it->second->terminate();
			std::shared_ptr<Process> gone(std::move(it->second));
			post_ui([gone] {});
			it = events_.erase(it);
		} else {
			++it;
		}
	}
	for (const std::string& key : wanted) {
		if (events_.count(key)) continue;
		const run::Target* any = nullptr;
		for (const run::Target& t : targets_) {
			if (t.docker() && files::generic(t.compose_files.front()) == key) any = &t;
		}
		if (!any) continue;
		const fs::path file = any->compose_files.front();
		std::weak_ptr<bool> alive = alive_;
		auto process = Process::spawn_tree(compose_argv(*any, { "events", "--json" }), any->cwd,
			[this, alive, file](std::string_view) {
				post_ui([this, alive, file] {
					const auto a = alive.lock();
					if (a && *a) schedule_ps(file);
				});
			},
			{});
		if (process) events_[key] = std::move(process);
	}
}

// ---------------------------------------------------------------------------
//  The modal
// ---------------------------------------------------------------------------

bool RunCenter::build_modal() {
	if (modal_) return root_ != R_INVALID_ID;
	const Rid find_bar = app_.widget("findwidget");
	const Rid overlay = find_bar != R_INVALID_ID ? Rwidget_get_parent(find_bar) : R_INVALID_ID;
	if (overlay == R_INVALID_ID) return false;
	modal_ = std::make_unique<ModalPanel>(overlay, files::generic(app_.ui_dir()), "Run", "play", "run.content");
	const std::string path = files::generic(app_.ui_dir() / "panels" / "run.xml");
	root_ = Rwidget_create_from_xml_file(path.c_str());
	if (root_ == R_INVALID_ID) return false;
	Rwidget_add_child(modal_->content(), root_);
	Rslot_set_fill(root_, 1.0f);
	list_ = find_widget(root_, "run.targets");
	errors_ = find_widget(root_, "run.errors");
	title_ = find_widget(root_, "run.title");
	start_ = find_widget(root_, "run.start");
	stop_ = find_widget(root_, "run.stop");
	restart_ = find_widget(root_, "run.restart");
	rebuild_ = find_widget(root_, "run.rebuild");
	follow_ = find_widget(root_, "run.follow");
	clear_ = find_widget(root_, "run.clear");
	filter_input_ = find_widget(root_, "run.filter");
	hint_ = find_widget(root_, "run.hint");
	count_ = find_widget(root_, "run.count");
	log_ = Rtext_editor_create(nullptr);
	Rtext_editor_set_read_only(log_, R_TRUE);
	Rtext_editor_set_line_numbers(log_, R_FALSE);
	Rtext_editor_set_completion(log_, R_FALSE);
	if (app_.code_font() != R_INVALID_ID) Rtext_editor_set_font(log_, app_.code_font(), std::max(10.0f, app_.config().font_size - 1.0f));
	const Rid box = find_widget(root_, "run.log.box");
	Rwidget_add_child(box, log_);
	Rslot_set_fill(log_, 1.0f);
	Rlist_view_set_selection_changed_callback(list_, &RunCenter::on_target_selected, this);
	Rlist_view_set_activated_callback(errors_, &RunCenter::on_error_activated, this);
	for (const Rid b : { start_, stop_, restart_, rebuild_, follow_, clear_ }) Rbutton_set_clicked_callback(b, &RunCenter::on_button, this);
	Rtext_input_set_changed_callback(filter_input_, &RunCenter::on_filter, this);
	modal_->on_open = [this] {
		Rwidget_focus(list_);
		watch_events();
	};
	modal_->on_close = [this] { watch_events(); };
	return true;
}

void RunCenter::open(const std::string& target_id) {
	if (!build_modal()) return;
	if (!target_id.empty()) last_id_ = target_id;
	refresh_list();
	modal_->open();
	if (const run::Target* t = selected(); t && t->docker()) {
		refresh_ps(t->compose_files.front());
		follow(*t);
	}
	show_selected(true);
}

const run::Target* RunCenter::selected() const {
	if (list_ == R_INVALID_ID) return find(last_id_);
	const int index = Rlist_view_get_selected(list_);
	if (index < 0 || static_cast<size_t>(index) >= rows_.size()) return nullptr;
	return find(rows_[static_cast<size_t>(index)]);
}

void RunCenter::refresh_list() {
	if (root_ == R_INVALID_ID) return;
	std::vector<std::string> ids;
	std::vector<std::string> texts;
	std::set<std::string> places;
	for (const run::Target& t : targets_) places.insert(t.place);
	// grouped by place, in the order found
	std::vector<std::string> order;
	for (const run::Target& t : targets_) {
		if (std::find(order.begin(), order.end(), t.place) == order.end()) order.push_back(t.place);
	}
	for (const std::string& place : order) {
		for (const run::Target& t : targets_) {
			if (t.place != place) continue;
			const std::string state = state_of(t);
			std::string text = std::format("{}  {}", dot_of(state.find("running") != std::string::npos ? "running" : state), t.name);
			if (places.size() > 1) text += "   \xC2\xB7 " + t.place;
			const auto it = states_.find(t.id);
			const std::vector<std::string>& ports = it != states_.end() && !it->second.live_ports.empty() ? it->second.live_ports : t.ports;
			if (!ports.empty()) text += "   \xC2\xB7 " + join(ports, ", ");
			if (state != "stopped") text += "   \xC2\xB7 " + state;
			ids.push_back(t.id);
			texts.push_back(std::move(text));
		}
	}
	if (ids == rows_) {
		for (size_t i = 0; i < texts.size(); ++i) {
			const char* old = Rlist_view_get_item_text(list_, static_cast<int>(i));
			if (!old || texts[i] != old) Rlist_view_set_item_text(list_, static_cast<int>(i), texts[i].c_str());
		}
	} else {
		const run::Target* was = selected();
		const std::string keep = was ? was->id : last_id_;
		rows_ = ids;
		Rlist_view_clear_items(list_);
		for (const std::string& text : texts) Rlist_view_add_item(list_, text.c_str());
		int select = rows_.empty() ? -1 : 0;
		for (size_t i = 0; i < rows_.size(); ++i) {
			if (rows_[i] == keep) select = static_cast<int>(i);
		}
		Rlist_view_set_selected(list_, select);
		if (select >= 0) Rlist_view_scroll_to_item(list_, select);
	}
	size_t running = 0;
	for (const run::Target& t : targets_) {
		if (t.kind != run::Target::Kind::ComposeAll && live(state_of(t))) ++running;
	}
	set_text(count_, targets_.empty() ? std::string("Nothing to run found: docker-compose.yml, a Go main, Spring Boot (Maven / Gradle) or [[run]] in editor.toml")
									  : std::format("{} target{}{}", targets_.size(), targets_.size() == 1 ? "" : "s",
											running ? std::format(" \xC2\xB7 {} running", running) : std::string()));
	show_selected(false);
}

void RunCenter::schedule_view() {
	if (!modal_ || !modal_->visible() || view_timer_.active()) return;
	view_timer_.start(0.15, false, [this] { show_selected(false); });
}

void RunCenter::show_selected(bool force) {
	if (root_ == R_INVALID_ID) return;
	const run::Target* t = selected();
	set_visible(Rwidget_get_parent(log_), t != nullptr);
	for (const Rid b : { start_, stop_, restart_, follow_, clear_ }) set_visible(b, t != nullptr);
	set_visible(rebuild_, t && t->docker());
	if (!t) {
		set_text(title_, "");
		set_text(hint_, "");
		set_visible(errors_, false);
		shown_id_.clear();
		return;
	}
	last_id_ = t->id;
	const std::string state = state_of(*t);
	std::string title = std::format("{} \xC2\xB7 {}", t->name, state);
	if (const auto it = states_.find(t->id); it != states_.end() && it->second.exit_code != 0 && !live(state)) title += std::format(" \xC2\xB7 exit {}", it->second.exit_code);
	set_text(title_, title);
	set_class(title_, "t-red", state == "failed" || state == "unhealthy");
	set_class(title_, "t-emerald", state == "running" || state == "healthy");
	const bool running = live(state) || state.find("running") != std::string::npos;
	Rbutton_set_text(start_, t->docker() ? "Up" : "Run");
	set_visible(start_, !running || t->kind == run::Target::Kind::ComposeAll);
	set_visible(stop_, running);
	std::string hint;
	if (t->docker()) {
		hint = docker_on(t->cwd) ? "docker compose: the services keep running after the editor closes. " : "Docker is not in the PATH: this cannot run here. ";
		if (!t->volumes.empty()) hint += "Paths in the logs map to the host through the volumes.";
	} else {
		hint = command_line(t->argv) + "  \xC2\xB7  in " + files::generic(t->cwd) + "  \xC2\xB7  stops when the editor closes";
		if (!t->env.empty()) hint += std::format("  \xC2\xB7  {} variable{} from .env / env", t->env.size(), t->env.size() == 1 ? "" : "s");
	}
	set_text(hint_, hint);
	Rbutton_set_text(follow_, follow_tail_ ? "Following" : "Follow");
	set_class(follow_, "active", follow_tail_);
	// the log: its last lines (filtered), only when it changed
	const auto log_it = logs_.find(t->id);
	const uint64_t revision = log_it == logs_.end() ? 0 : log_it->second.revision;
	if (!force && t->id == shown_id_ && revision == shown_revision_) return;
	shown_id_ = t->id;
	shown_revision_ = revision;
	std::vector<const std::string*> lines;
	if (log_it != logs_.end()) {
		const std::string needle = lower(filter_);
		for (auto it = log_it->second.lines.rbegin(); it != log_it->second.lines.rend() && lines.size() < 4000; ++it) {
			if (!needle.empty() && lower(it->text).find(needle) == std::string::npos) continue;
			lines.push_back(&it->text);
		}
		std::reverse(lines.begin(), lines.end());
	}
	std::string text;
	for (const std::string* l : lines) {
		text += *l;
		text += '\n';
	}
	if (text.empty()) {
		text = running ? (t->docker() ? "Waiting for the service's logs…\n" : "Running: its output shows here.\n")
					   : (t->docker() ? "Up starts the service (docker compose up -d); its logs follow here.\n"
									  : "Run starts it; its output shows here.\n");
	}
	Rtext_editor_set_text(log_, text.c_str());
	if (follow_tail_) {
		const int last = std::max(0, Rtext_editor_get_line_count(log_) - 1);
		Rtext_editor_set_cursor(log_, last, 0);
		Rtext_editor_scroll_to_line(log_, last);
	}
	// errors and stack frames, the newest first
	errors_shown_.clear();
	std::set<std::string> seen;
	for (auto it = lines.rbegin(); it != lines.rend() && errors_shown_.size() < 60; ++it) {
		for (run::LogLocation& loc : run::log_locations(**it)) {
			const std::string key = std::format("{}:{}", loc.java_class.empty() ? loc.path : loc.java_class + "/" + loc.path, loc.line);
			if (!seen.insert(key).second) continue;
			std::string shown_line(**it);
			if (shown_line.size() > 160) shown_line = shown_line.substr(0, 157) + "…";
			errors_shown_.push_back({ std::move(loc), std::move(shown_line) });
		}
	}
	// in the log's order: a stack trace's first frame (where it happened) first
	std::reverse(errors_shown_.begin(), errors_shown_.end());
	Rlist_view_clear_items(errors_);
	for (const Shown& s : errors_shown_) {
		std::string where = s.location.path;
		if (const size_t slash = where.find_last_of("/\\"); slash != std::string::npos) where = where.substr(slash + 1);
		where += std::format(":{}", s.location.line);
		std::string line = s.line;
		while (!line.empty() && (line.front() == ' ' || line.front() == '\t')) line.erase(0, 1);
		const std::string item = std::format("\xE2\x86\xB3 {}   {}", where, line);
		Rlist_view_add_item(errors_, item.c_str());
	}
	set_visible(errors_, !errors_shown_.empty());
}

void RunCenter::open_location(size_t index) {
	if (index >= errors_shown_.size()) return;
	const run::LogLocation& loc = errors_shown_[index].location;
	const run::Target* t = find(shown_id_);
	std::error_code error;
	fs::path path;
	std::string written = loc.path;
	std::replace(written.begin(), written.end(), '\\', '/');
	// a container's path: the host's, through the compose volumes
	if (t && t->docker() && written.starts_with("/")) {
		if (const std::string host = run::host_path(written, t->volumes); !host.empty()) path = host;
	}
	const std::string remote_base = t ? files::remote_base(files::generic(t->cwd)) : std::string();
	if (!remote_base.empty() && !path.empty() && !files::is_remote(path)) path = fs::path(remote_base + files::generic(path)); // a volume of the remote
	if (!remote_base.empty()) {
		// a program on a remote: an absolute path it prints is that host's (no look from here)
		// (a relative one is found in the workspace below)
		if (path.empty() && written.starts_with("/")) path = fs::path(remote_base + written);
	} else if (path.empty() && fs::path(written).is_absolute() && fs::exists(written, error)) {
		path = written;
	}
	if (path.empty() && t && remote_base.empty() && !fs::path(written).is_absolute() && loc.java_class.empty()) {
		const fs::path candidate = (t->cwd / written).lexically_normal();
		if (fs::exists(candidate, error)) path = candidate;
	}
	if (path.empty()) {
		// the workspace's file that ends with it: a Java frame's package path first, else its
		// name; one under the target's folder wins
		std::string tail = loc.java_class.empty() ? written : run::java_source_path(loc);
		while (tail.starts_with("./")) tail.erase(0, 2);
		while (tail.starts_with("/")) tail.erase(0, 1);
		const std::string cwd = t ? files::generic(t->cwd) : std::string();
		const Workspace& ws = app_.workspace();
		for (int attempt = 0; attempt < 2 && path.empty(); ++attempt) {
			fs::path best;
			for (const IndexEntry& entry : ws.entries()) {
				if (entry.is_dir) continue;
				const std::string& p = entry.path;
				if (p.size() < tail.size() || p.compare(p.size() - tail.size(), tail.size(), tail) != 0) continue;
				if (p.size() > tail.size() && p[p.size() - tail.size() - 1] != '/') continue;
				const fs::path abs = ws.absolute(p);
				const bool under = !cwd.empty() && files::generic(abs).starts_with(cwd);
				if (best.empty() || under) best = abs;
				if (under) break;
			}
			path = best;
			// a frame of a class in another folder layout: its file name alone
			if (path.empty() && !loc.java_class.empty() && tail != loc.path) tail = loc.path;
			else break;
		}
	}
	if (path.empty()) {
		app_.status("Not found in the workspace: {}", loc.path);
		return;
	}
	TextPos pos;
	pos.line = std::max(0, loc.line - 1);
	pos.column = std::max(0, loc.column - 1);
	app_.docs().open_at(path, pos);
	if (modal_ && !modal_->pinned()) modal_->close();
}

void RunCenter::update_status() {
	if (status_ == R_INVALID_ID) status_ = app_.widget("status.run");
	if (status_ == R_INVALID_ID) return;
	std::vector<const run::Target*> running;
	const run::Target* failed = nullptr;
	for (const run::Target& t : targets_) {
		if (t.kind == run::Target::Kind::ComposeAll) continue;
		const std::string s = state_of(t);
		if (live(s)) running.push_back(&t);
		if (s == "failed" || s == "unhealthy") failed = &t;
	}
	std::string text;
	if (failed) text = std::format("\xE2\x9C\x97 {} {}", failed->name, state_of(*failed) == "failed" ? "exited" : "unhealthy");
	else if (running.size() == 1) text = std::format("\xE2\x96\xB6 {} \xC2\xB7 {}", running.front()->name, state_of(*running.front()));
	else if (running.size() > 1) text = std::format("\xE2\x96\xB6 {} running", running.size());
	Rbutton_set_text(status_, text.c_str());
	set_class(status_, "t-red", failed != nullptr);
	set_class(status_, "t-emerald", failed == nullptr);
	set_visible(status_, !text.empty());
	for (const auto& fn : change_listeners_) fn();
}

std::vector<RunCenter::RunningInfo> RunCenter::running_info() const {
	std::vector<RunningInfo> out;
	for (const run::Target& t : targets_) {
		if (t.kind == run::Target::Kind::ComposeAll) continue;
		const std::string s = state_of(t);
		if (!live(s)) continue;
		RunningInfo r;
		r.id = t.id;
		r.name = t.name;
		r.place = t.place;
		r.state = s;
		r.remote = files::is_remote(t.cwd);
		if (const auto log = logs_.find(t.id); log != logs_.end()) {
			for (auto it = log->second.lines.rbegin(); it != log->second.lines.rend() && r.last_line.empty(); ++it) {
				if (it->text.find_first_not_of(" \t\r") != std::string::npos) r.last_line = it->text;
			}
		}
		out.push_back(std::move(r));
	}
	return out;
}

void RunCenter::on_target_selected(Rid, int, void* user_data) {
	auto* self = static_cast<RunCenter*>(user_data);
	post_ui([self] {
		if (const run::Target* t = self->selected(); t && t->docker()) {
			self->follow(*t);
			self->refresh_ps(t->compose_files.front());
		}
		self->show_selected(true);
	});
}

void RunCenter::on_error_activated(Rid, int index, void* user_data) {
	auto* self = static_cast<RunCenter*>(user_data);
	if (index < 0) return;
	const size_t i = static_cast<size_t>(index);
	post_ui([self, i] { self->open_location(i); });
}

void RunCenter::on_filter(Rid, const char* text, void* user_data) {
	auto* self = static_cast<RunCenter*>(user_data);
	self->filter_ = text ? text : "";
	self->show_selected(true);
}

void RunCenter::on_button(Rid button, void* user_data) {
	auto* self = static_cast<RunCenter*>(user_data);
	post_ui([self, button] {
		const run::Target* t = self->selected();
		if (button == self->follow_) {
			self->follow_tail_ = !self->follow_tail_;
			self->show_selected(true);
			return;
		}
		if (!t) return;
		std::string said;
		if (button == self->start_) said = self->start(*t);
		else if (button == self->stop_) said = self->stop(*t);
		else if (button == self->restart_) said = self->restart(*t);
		else if (button == self->rebuild_) said = self->restart(*t, true);
		else if (button == self->clear_) {
			Log fresh;
			fresh.revision = self->logs_[t->id].revision + 1;
			self->logs_[t->id] = std::move(fresh);
			self->show_selected(true);
			return;
		}
		if (!said.empty()) self->app_.status("{}", said);
		self->refresh_list();
	});
}

} // namespace ed
