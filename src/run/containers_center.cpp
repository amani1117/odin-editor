#include "run/containers_center.hpp"
#include "core/signals.hpp"

#include "app/editor_app.hpp"
#include "session/builds.hpp"
#include "core/config.hpp"
#include "core/files.hpp"
#include "core/modal_panel.hpp"
#include "core/process.hpp"
#include "core/toast.hpp"
#include "core/ui_kit.hpp"
#include "editor/document.hpp"
#include "editor/document_manager.hpp"
#include "terminal/terminal_panel.hpp"
#include "workspace/workspace.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <format>
#include <fstream>

namespace ed {

namespace {

constexpr const char* kStopped = "\x01stopped";
constexpr const char* kWhale = "\xF0\x9F\x90\xB3"; // 🐳

constexpr bool kWindows() {
#ifdef _WIN32
	return true;
#else
	return false;
#endif
}

double now_seconds() {
	using namespace std::chrono;
	return duration<double>(steady_clock::now().time_since_epoch()).count();
}

std::string lower(std::string_view s) {
	std::string out(s);
	std::transform(out.begin(), out.end(), out.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
	return out;
}

const char* glyph_of(const run::Container& c) {
	if (c.health == "unhealthy" || c.state == "dead" || (c.state == "exited" && c.exit_code > 0)) return "\xE2\x9C\x97"; // ✗
	if (c.state == "restarting") return "\xE2\x86\xBB";                                                              // ↻
	if (c.health == "starting") return "\xE2\x97\x90";                                                               // ◐
	if (c.state == "running") return "\xE2\x97\x8F";                                                                 // ●
	if (c.state == "paused") return "\xE2\x80\x96";                                                                  // ‖
	if (c.state == "exited") return "\xE2\x97\xBC";                                                                  // ◼
	return "\xE2\x97\x8B";                                                                                           // ○
}

// "healthy", "running", "exited (1)", "restarting"
std::string state_word(const run::Container& c) {
	if (c.state == "running" && !c.health.empty()) return c.health == "starting" ? "starting" : c.health;
	if (c.state == "exited" && c.exit_code >= 0) return std::format("exited ({})", c.exit_code);
	return c.state.empty() ? "unknown" : c.state;
}

// the image without its registry and digest: "ghcr.io/acme/api:1.2" -> "acme/api:1.2"
std::string short_image(std::string image) {
	if (const size_t at = image.find('@'); at != std::string::npos) image.resize(at);
	if (const size_t slash = image.find('/'); slash != std::string::npos) {
		const std::string first = image.substr(0, slash);
		if (first.find('.') != std::string::npos || first.find(':') != std::string::npos) image.erase(0, slash + 1);
	}
	if (image.size() > 40) image = image.substr(0, 39) + "\xE2\x80\xA6";
	return image;
}


std::string generic_dir(std::string dir) {
	std::replace(dir.begin(), dir.end(), '\\', '/');
	while (dir.size() > 1 && dir.back() == '/') dir.pop_back();
#ifdef _WIN32
	dir = lower(dir);
#endif
	return dir;
}

bool same_or_under(const std::string& dir, const std::string& root) {
	if (dir.empty() || root.empty()) return false;
	return dir == root || (dir.size() > root.size() && dir.starts_with(root) && dir[root.size()] == '/');
}

// the home folder written as ~
std::string shown_dir(const std::string& dir) {
	const char* home = std::getenv(
#ifdef _WIN32
		"USERPROFILE"
#else
		"HOME"
#endif
	);
	std::string d = dir;
	std::replace(d.begin(), d.end(), '\\', '/');
	if (home && *home) {
		std::string h = home;
		std::replace(h.begin(), h.end(), '\\', '/');
		if (d.starts_with(h)) d = "~" + d.substr(h.size());
	}
	return d;
}

std::vector<std::string> docker_argv(std::initializer_list<std::string> args) {
	std::vector<std::string> argv{ "docker" };
	argv.insert(argv.end(), args.begin(), args.end());
	return argv;
}

// docker's own words when it cannot reach its daemon
bool daemon_down(std::string_view error) {
	for (std::string_view s : { "Cannot connect to the Docker daemon", "error during connect", "Is the docker daemon running", "docker_engine",
			 "dockerDesktopLinuxEngine", "The system cannot find the file specified", "connection refused" }) {
		if (error.find(s) != std::string_view::npos) return true;
	}
	return false;
}

} // namespace

ContainersCenter::ContainersCenter(EditorApp& app) : Module(app) { folded_.insert(kStopped); }

ContainersCenter::~ContainersCenter() {
	*alive_ = false;
	ps_timer_.cancel();
	stats_timer_.cancel();
	surface_timer_.cancel();
	view_timer_.cancel();
}

void ContainersCenter::init() {
	auto& c = app_.commands();
	c.add("containers.show", "Containers... (Docker: every container, its log, a shell)", "Mod+Alt+D", [this] { open(); });
	c.add("containers.refresh", "Containers: Read Again (docker ps)", "", [this] { check_docker(); });
	check_docker();
}

void ContainersCenter::shutdown() {
	// containers keep running: only what the editor started to watch them stops
	*alive_ = false;
	if (events_) events_->terminate();
	if (follower_) follower_->terminate();
	events_.reset();
	follower_.reset();
	ps_timer_.cancel();
	stats_timer_.cancel();
	surface_timer_.cancel();
}

// ---------------------------------------------------------------------------
//  docker ps, events, stats
// ---------------------------------------------------------------------------

// where docker runs: the remote workspace's host (docs/remote.md, phase 3: its docker CLI and
// daemon, through the routing), else this computer
fs::path ContainersCenter::docker_cwd() const {
	return app_.workspace().remote() ? app_.workspace().current_root() : fs::path();
}

// the workspace moved to another target (or back): what was known is another docker's
void ContainersCenter::follow_target() {
	const std::string key = files::remote_base(files::generic(docker_cwd()));
	if (key == target_key_) return;
	target_key_ = key;
	docker_ = Docker::Unknown;
	docker_error_.clear();
	containers_.clear();
	mounts_.clear();
	loaded_ = false;
	stop_following();
	if (events_) {
		events_->terminate();
		std::shared_ptr<Process> gone(std::move(events_));
		post_ui([gone] {});
	}
}

void ContainersCenter::check_docker() {
	follow_target();
	std::weak_ptr<bool> alive = alive_;
	run_async([this, alive, where = docker_cwd()] {
		// a remote: its login shell's PATH (as a terminal there)
		const bool found = where.empty() ? !Process::which("docker").empty()
										 : [&] {
											   const ProcessResult r = Process::run({ "sh", "-c", "command -v docker" }, where);
											   return r.started && r.exit_code == 0 && !r.out.empty();
										   }();
		post_ui([this, alive, found] {
			const auto a = alive.lock();
			if (!a || !*a) return;
			if (!found) {
				docker_ = Docker::Missing;
				docker_error_.clear();
				for (auto& f : after_ps_) f();
				after_ps_.clear();
				refresh_list();
				update_status();
				return;
			}
			refresh_ps();
		});
	});
}

void ContainersCenter::schedule_ps(double seconds) {
	// a burst of events: one docker ps when it calms down, at most every `seconds`
	if (ps_timer_.active()) return;
	ps_timer_.start(seconds, false, [this] { refresh_ps(); });
}

void ContainersCenter::refresh_ps() {
	if (!files::remote_base(files::generic(docker_cwd())).empty() || !target_key_.empty()) {
		const std::string before = target_key_;
		follow_target();
		if (before != target_key_) return check_docker();
	}
	if (docker_ == Docker::Missing) {
		for (auto& f : after_ps_) f();
		after_ps_.clear();
		return;
	}
	if (ps_running_) {
		ps_again_ = true;
		return;
	}
	ps_running_ = true;
	std::weak_ptr<bool> alive = alive_;
	run_async([where = docker_cwd(), this, alive] {
		const ProcessResult r = Process::run(docker_argv({ "ps", "-a", "--format", "{{json .}}" }), where);
		auto list = std::make_shared<std::vector<run::Container>>(run::parse_docker_ps(r.out));
		const bool ok = r.started && r.exit_code == 0;
		std::string error = r.started ? r.err : std::string("docker could not be started");
		post_ui([this, alive, list, ok, error = std::move(error)] {
			const auto a = alive.lock();
			if (!a || !*a) return;
			ps_running_ = false;
			applied(std::move(*list), ok, error);
			if (ps_again_) {
				ps_again_ = false;
				schedule_ps(0.3);
			}
		});
	});
}

void ContainersCenter::applied(std::vector<run::Container> list, bool ok, const std::string& error) {
	if (!ok) {
		docker_ = Docker::Down;
		docker_error_ = error;
		while (!docker_error_.empty() && (docker_error_.back() == '\n' || docker_error_.back() == '\r')) docker_error_.pop_back();
		containers_.clear();
		if (events_) events_->terminate();
	} else {
		docker_ = Docker::Up;
		docker_error_.clear();
		// what went down on its own while the editor watched: once per refresh, grouped
		std::map<std::string, std::vector<const run::Container*>> crashed_by_project;
		std::map<std::string, const run::Container*> before;
		for (const run::Container& c : containers_) before[c.id] = &c;
		// routines (container_unhealthy / container_exited): what changed since the last docker ps
		if (signals::wanted() && loaded_) {
			for (const run::Container& c : list) {
				const auto old = before.find(c.id);
				if (old == before.end()) continue;
				const bool unhealthy = c.health == "unhealthy" && old->second->health != "unhealthy";
				const bool exited = old->second->live() && !c.live() && c.exit_code > 0 && !user_stopped(c.id);
				if (!unhealthy && !exited) continue;
				signals::Signal sig;
				sig.kind = unhealthy ? "container_unhealthy" : "container_exited";
				sig.dir = c.project_dir;
				sig.vars = { { "container.name", c.name }, { "container.image", c.image }, { "container.project", c.project },
					{ "container.service", c.service }, { "container.status", c.status }, { "container.exit_code", std::to_string(c.exit_code) } };
				signals::emit(sig);
			}
		}
		for (const run::Container& c : list) {
			if (c.live()) {
				crashed_.erase(c.id);
				continue;
			}
			const auto old = before.find(c.id);
			if (old == before.end() || !old->second->live()) continue;
			if (c.exit_code > 0 && !user_stopped(c.id)) {
				crashed_.insert(c.id);
				if (started_by_.count(c.id)) crashed_by_project[c.project].push_back(&c);
			}
		}
		for (const auto& [project, gone] : crashed_by_project) {
			std::string text;
			if (gone.size() == 1) text = std::format("{} {} exited (code {})", kWhale, gone.front()->name, gone.front()->exit_code);
			else {
				text = std::format("{} {}: {} exited (", kWhale, project.empty() ? std::string("containers") : project, gone.size());
				for (size_t i = 0; i < gone.size() && i < 3; ++i) text += (i ? ", " : "") + gone[i]->name;
				text += gone.size() > 3 ? ", \xE2\x80\xA6)" : ")";
			}
			const std::string target = gone.size() == 1 ? gone.front()->name : project;
			app_.toast().show(Toast::Kind::Error, text, "Logs", [this, target] { open(target); }, 10.0);
		}
		containers_ = std::move(list);
		// what is gone: its stats, mounts, who started it
		std::set<std::string> ids;
		for (const run::Container& c : containers_) ids.insert(c.id);
		std::erase_if(stats_, [&](const auto& kv) { return !ids.count(kv.first); });
		std::erase_if(mounts_, [&](const auto& kv) { return !ids.count(kv.first); });
		std::erase_if(started_by_, [&](const auto& kv) { return !ids.count(kv.first); });
		std::erase_if(crashed_, [&](const std::string& id) { return !ids.count(id); });
		std::erase_if(user_stopped_, [&](const std::string& id) { return !ids.count(id); });
	}
	loaded_ = true;
	check_surfaces(false);
	refresh_list();
	update_status();
	watch_events();
	auto waiting = std::move(after_ps_);
	after_ps_.clear();
	for (auto& f : waiting) f();
}

void ContainersCenter::watch_events() {
	if (docker_ != Docker::Up) return;
	if (events_ && events_->running()) return;
	if (events_) {
		std::shared_ptr<Process> gone(std::move(events_));
		post_ui([gone] {});
	}
	std::weak_ptr<bool> alive = alive_;
	auto partial = std::make_shared<std::string>();
	auto pending = std::make_shared<std::atomic<bool>>(false);
	events_ = Process::spawn_tree(
		docker_argv({ "events", "--format", "{{json .}}", "--filter", "type=container" }), docker_cwd(),
		[this, alive, partial, pending](std::string_view chunk) {
			// the reader's thread: lines parsed here, the UI told once per burst
			partial->append(chunk);
			bool relevant = false;
			size_t start = 0;
			for (;;) {
				const size_t nl = partial->find('\n', start);
				if (nl == std::string::npos) break;
				if (const auto e = run::parse_docker_event(std::string_view(*partial).substr(start, nl - start)); e && run::changes_list(*e)) relevant = true;
				start = nl + 1;
			}
			partial->erase(0, start);
			if (partial->size() > 1u << 20) partial->clear();
			if (!relevant || pending->exchange(true)) return;
			post_ui([this, alive, pending] {
				pending->store(false);
				const auto a = alive.lock();
				if (a && *a) schedule_ps(0.3);
			});
		},
		[this, alive](int) {
			post_ui([this, alive] {
				const auto a = alive.lock();
				if (!a || !*a) return;
				// the daemon went away (or docker events ended): docker ps tells which
				schedule_ps(1.0);
			});
		});
}

void ContainersCenter::schedule_stats() {
	if (!modal_ || !modal_->visible() || docker_ != Docker::Up) {
		stats_timer_.cancel();
		return;
	}
	if (!stats_timer_.active()) stats_timer_.start(5.0, true, [this] { refresh_stats(); });
}

void ContainersCenter::refresh_stats() {
	if (!modal_ || !modal_->visible() || docker_ != Docker::Up) {
		stats_timer_.cancel();
		return;
	}
	if (stats_running_) return; // the last one has not come back: skipped
	std::vector<std::string> argv = docker_argv({ "stats", "--no-stream", "--format", "{{json .}}" });
	if (stats_slow_) {
		// a slow docker (Windows, many containers): only the rows in view, around the selection
		// the rows on screen (and a few around them)
		const int from = list_view_ ? std::max(0, list_view_->first_visible() - 3) : 0;
		size_t added = 0;
		for (size_t i = static_cast<size_t>(from); i < rows_.size() && added < 30; ++i) {
			if (rows_[i].kind != Row::Kind::Container) continue;
			const run::Container* c = container(rows_[i].key);
			if (!c || c->state != "running") continue;
			argv.push_back(c->id);
			++added;
		}
		if (added == 0) return;
	}
	stats_running_ = true;
	std::weak_ptr<bool> alive = alive_;
	const bool partial = stats_slow_;
	run_async([where = docker_cwd(), this, alive, argv, partial] {
		const double t0 = now_seconds();
		const ProcessResult r = Process::run(argv, where);
		const double took = now_seconds() - t0;
		auto stats = std::make_shared<std::vector<run::ContainerStats>>(run::parse_docker_stats(r.out));
		post_ui([this, alive, stats, took, partial] {
			const auto a = alive.lock();
			if (!a || !*a) return;
			stats_running_ = false;
			if (!partial) stats_.clear();
			for (run::ContainerStats& s : *stats) {
				// docker stats prints the id it was given (or the short one)
				std::string key = s.id;
				for (const run::Container& c : containers_) {
					if (!key.empty() && (c.id.starts_with(key) || key.starts_with(c.id))) key = c.id;
				}
				stats_[key] = std::move(s);
			}
			stats_slow_ = took > 1.0;
			refresh_list();
		});
	});
}

// ---------------------------------------------------------------------------
//  Auto-surface: what a session's Bash started
// ---------------------------------------------------------------------------

void ContainersCenter::surface(const std::string& command, const std::string& cwd, const std::string& who, const std::string& emoji, Rid avatar) {
	run::DockerLaunch launch = run::docker_launch(command, cwd);
	if (launch.kind == run::DockerCommand::None || launch.kind == run::DockerCommand::Build) return;
	if (launch.kind == run::DockerCommand::Run && launch.name.empty() && !launch.compose) return; // nothing to know it by
	Surface s;
	s.launch = std::move(launch);
	s.who = who;
	s.emoji = emoji;
	s.avatar = avatar;
	s.started = now_seconds();
	surfaces_.push_back(std::move(s));
	if (surfaces_.size() > 20) surfaces_.erase(surfaces_.begin());
	if (docker_ == Docker::Up) schedule_ps(0.5);
	else check_docker();
	// for the ones that never settle: a look every 5 s while one waits
	if (!surface_timer_.active()) {
		surface_timer_.start(5.0, true, [this] {
			check_surfaces(true);
			if (surfaces_.empty()) surface_timer_.cancel();
		});
	}
}

bool ContainersCenter::matches(const Surface& s, const run::Container& c) const {
	const run::DockerLaunch& l = s.launch;
	auto in_services = [&](const std::string& word) {
		return l.services.empty() || std::find(l.services.begin(), l.services.end(), word) != l.services.end();
	};
	if (l.compose) {
		const std::string project = l.project.empty() ? run::compose_project_name(l.cwd) : l.project;
		const bool same_project = (!c.project.empty() && c.project == project) ||
			(!c.project_dir.empty() && !l.cwd.empty() && generic_dir(c.project_dir) == generic_dir(l.cwd) && l.project.empty());
		return same_project && in_services(c.service);
	}
	if (l.kind == run::DockerCommand::Run) return c.name == l.name;
	// docker start a b: by name or id
	for (const std::string& w : l.services) {
		if (c.name == w || (w.size() >= 4 && (c.id.starts_with(w) || w.starts_with(c.id)))) return true;
	}
	return false;
}

void ContainersCenter::check_surfaces(bool timeout) {
	const double now = now_seconds();
	for (auto it = surfaces_.begin(); it != surfaces_.end();) {
		Surface& s = *it;
		std::vector<const run::Container*> matched;
		for (const run::Container& c : containers_) {
			if (!matches(s, c)) continue;
			matched.push_back(&c);
			started_by_[c.id] = s.emoji.empty() ? s.who : s.emoji + " " + s.who;
			s.seen.insert(c.id);
		}
		const double age = now - s.started;
		// settled: every one running (its health check done) or gone down; the command had a
		// moment to run (the tool call comes before the command runs)
		bool settled = !matched.empty() && age > 2.0;
		bool any_live = false;
		for (const run::Container* c : matched) {
			if (c->live()) any_live = true;
			if (c->state == "restarting" || c->state == "created" || c->health == "starting") settled = false;
		}
		if (!any_live && age < 30.0) settled = false; // still the old, stopped ones
		if (!settled && !(timeout && age > 120.0)) {
			++it;
			continue;
		}
		if (!matched.empty()) {
			std::vector<const run::Container*> bad;
			size_t up = 0;
			for (const run::Container* c : matched) {
				if (c->problem() || !c->live()) bad.push_back(c);
				else ++up;
			}
			std::string text = s.emoji.empty() ? std::string(kWhale) : s.emoji;
			text += " ";
			std::string target;
			if (matched.size() == 1) {
				const run::Container& c = *matched.front();
				target = c.name;
				text += std::format("{} {}", c.service.empty() ? c.name : c.service, state_word(c));
				if (!c.host_ports.empty()) text += std::format(" \xC2\xB7 :{}", c.host_ports.front());
			} else {
				const std::string project = matched.front()->project.empty() ? std::string("containers") : matched.front()->project;
				target = matched.front()->project.empty() ? matched.front()->name : project;
				text += std::format("{}: {} up", project, up);
				if (!bad.empty()) {
					size_t unhealthy = 0;
					for (const run::Container* c : bad) unhealthy += c->health == "unhealthy";
					const size_t down = bad.size() - unhealthy;
					if (unhealthy) text += std::format(" \xC2\xB7 {} unhealthy", unhealthy);
					if (down) text += std::format(" \xC2\xB7 {} down", down);
					text += " (";
					for (size_t i = 0; i < bad.size() && i < 3; ++i) text += (i ? ", " : "") + (bad[i]->service.empty() ? bad[i]->name : bad[i]->service);
					text += bad.size() > 3 ? ", \xE2\x80\xA6)" : ")";
				}
			}
			text += " \xC2\xB7 started by " + s.who;
			const Toast::Kind kind = bad.empty() ? Toast::Kind::Info : Toast::Kind::Error;
			auto go = [this, target] { open(target); };
			if (s.avatar != R_INVALID_ID) app_.toast().show_as(s.avatar, kind, text, "Containers", go, bad.empty() ? 6.0 : 10.0);
			else app_.toast().show(kind, text, "Containers", go, bad.empty() ? 6.0 : 10.0);
		}
		it = surfaces_.erase(it);
	}
}

// ---------------------------------------------------------------------------
//  Claude's tools
// ---------------------------------------------------------------------------

void ContainersCenter::containers_json(bool all, const std::string& project, std::function<void(Json)> done) {
	after_ps_.push_back([this, all, project, done = std::move(done)] {
		Json out = Json::object();
		out.set("docker", docker_ == Docker::Up ? "running" : docker_ == Docker::Missing ? "not installed (docker is not on the PATH)" : "not running");
		if (!docker_error_.empty()) out.set("error", docker_error_);
		Json list = Json::array();
		size_t running = 0;
		for (const run::Container& c : containers_) {
			if (c.live()) ++running;
			if (!all && !c.live()) continue;
			if (!project.empty() && c.project != project) continue;
			Json j = Json::object();
			j.set("name", c.name);
			j.set("id", c.id);
			j.set("image", c.image);
			j.set("state", c.state);
			if (!c.health.empty()) j.set("health", c.health);
			j.set("status", c.status);
			if (c.exit_code >= 0 && !c.live()) j.set("exit_code", c.exit_code);
			if (!c.project.empty()) {
				j.set("project", c.project);
				j.set("service", c.service);
				if (!c.project_dir.empty()) j.set("project_dir", c.project_dir);
			}
			if (!c.ports.empty()) {
				Json ports = Json::array();
				for (const std::string& p : c.ports) ports.push(p);
				j.set("ports", std::move(ports));
				Json urls = Json::array();
				for (int p : c.host_ports) urls.push(std::format("http://localhost:{}", p));
				j.set("urls", std::move(urls));
			}
			if (const auto it = started_by_.find(c.id); it != started_by_.end()) j.set("started_by", it->second);
			if (const auto it = stats_.find(c.id); it != stats_.end()) {
				j.set("cpu", it->second.cpu);
				j.set("memory", it->second.memory);
			}
			if (crashed_.count(c.id)) j.set("crashed", true);
			list.push(std::move(j));
		}
		out.set("running", static_cast<long long>(running));
		out.set("total", static_cast<long long>(containers_.size()));
		out.set("containers", std::move(list));
		out.set("hint", "Read a container's log with run_logs target \"container:<name>\".");
		done(std::move(out));
	});
	if (docker_ == Docker::Unknown || docker_ == Docker::Missing) check_docker();
	else refresh_ps();
}

void ContainersCenter::logs(const std::string& name, int tail, int since_seconds, const std::string& grep, std::function<void(std::string)> done) {
	if (docker_ == Docker::Missing) {
		done("docker is not on the PATH.\n");
		return;
	}
	tail = std::clamp(tail <= 0 ? 200 : tail, 1, 2000);
	const std::string needle = lower(grep);
	std::vector<std::string> argv = docker_argv({ "logs", "--timestamps", "--tail", std::to_string(needle.empty() ? tail : 5000) });
	if (since_seconds > 0) {
		argv.push_back("--since");
		argv.push_back(std::to_string(since_seconds) + "s");
	}
	argv.push_back(name);
	std::weak_ptr<bool> alive = alive_;
	run_async([where = docker_cwd(), alive, argv, tail, needle, done = std::move(done)] {
		const ProcessResult r = Process::run(argv, where);
		std::string out;
		if (!r.started) out = "docker could not be started.\n";
		else if (r.exit_code != 0 && r.out.empty()) out = r.err.empty() ? std::string("docker logs failed.\n") : r.err;
		else {
			const std::string text = session::strip_ansi(r.out + r.err);
			std::vector<std::string> kept;
			size_t start = 0;
			while (start < text.size()) {
				size_t end = text.find('\n', start);
				if (end == std::string::npos) end = text.size();
				std::string line = run::without_timestamp(std::string_view(text).substr(start, end - start));
				start = end + 1;
				if (!needle.empty() && lower(line).find(needle) == std::string::npos) continue;
				kept.push_back(std::move(line));
			}
			if (kept.size() > static_cast<size_t>(tail)) kept.erase(kept.begin(), kept.end() - tail);
			for (const std::string& l : kept) {
				out += l;
				out += '\n';
			}
			if (out.size() > 60000) out = "\xE2\x80\xA6\n" + out.substr(out.size() - 60000);
			if (out.empty()) out = "(no log lines)\n";
		}
		post_ui([alive, done, out = std::move(out)] {
			const auto a = alive.lock();
			if (a && *a) done(out);
		});
	});
}

// ---------------------------------------------------------------------------
//  The log of the selected container
// ---------------------------------------------------------------------------

void ContainersCenter::stop_following() {
	if (follower_) {
		follower_->terminate();
		std::shared_ptr<Process> gone(std::move(follower_));
		post_ui([gone] {});
	}
	follow_id_.clear();
	lines_.clear();
	log_bytes_ = 0;
	partial_.clear();
	++revision_;
}

void ContainersCenter::follow(const run::Container& c) {
	if (follow_id_ == c.id && follower_ && follower_->running()) return;
	stop_following();
	follow_id_ = c.id;
	const std::string id = c.id;
	std::weak_ptr<bool> alive = alive_;
	follower_ = Process::spawn_tree(
		docker_argv({ "logs", "-f", "--tail", "500", "--timestamps", c.id }), docker_cwd(),
		[this, alive, id](std::string_view chunk) {
			std::string text(chunk);
			post_ui([this, alive, id, text = std::move(text)] {
				const auto a = alive.lock();
				if (a && *a && follow_id_ == id) append(text);
			});
		},
		{});
	if (!mounts_.count(c.id)) inspect_mounts(c.id);
}

void ContainersCenter::append(std::string_view chunk) {
	partial_.append(chunk);
	size_t start = 0;
	const double t = now_seconds();
	for (;;) {
		const size_t nl = partial_.find('\n', start);
		if (nl == std::string::npos) break;
		std::string line = partial_.substr(start, nl - start);
		if (!line.empty() && line.back() == '\r') line.pop_back();
		line = run::without_timestamp(session::strip_ansi(line));
		log_bytes_ += line.size() + 1;
		lines_.push_back({ t, std::move(line) });
		start = nl + 1;
	}
	partial_.erase(0, start);
	if (partial_.size() > 64 * 1024) {
		lines_.push_back({ t, session::strip_ansi(partial_) });
		log_bytes_ += partial_.size();
		partial_.clear();
	}
	while ((log_bytes_ > kMaxLogBytes || lines_.size() > kMaxLogLines) && !lines_.empty()) {
		log_bytes_ -= lines_.front().text.size() + 1;
		lines_.pop_front();
	}
	++revision_;
	schedule_view();
}

void ContainersCenter::inspect_mounts(const std::string& id) {
	mounts_[id] = {}; // asked once
	std::weak_ptr<bool> alive = alive_;
	run_async([where = docker_cwd(), this, alive, id] {
		const ProcessResult r = Process::run(docker_argv({ "inspect", id }), where);
		auto mounts = std::make_shared<std::vector<run::Volume>>(run::parse_inspect_mounts(r.out));
		post_ui([this, alive, id, mounts] {
			const auto a = alive.lock();
			if (a && *a) mounts_[id] = std::move(*mounts);
		});
	});
}

// ---------------------------------------------------------------------------
//  The modal
// ---------------------------------------------------------------------------

bool ContainersCenter::build_modal() {
	if (modal_) return root_ != R_INVALID_ID;
	const Rid find_bar = app_.widget("findwidget");
	const Rid overlay = find_bar != R_INVALID_ID ? Rwidget_get_parent(find_bar) : R_INVALID_ID;
	if (overlay == R_INVALID_ID) return false;
	modal_ = std::make_unique<ModalPanel>(overlay, files::generic(app_.ui_dir()), "Containers", "package", "containers.content");
	const std::string path = files::generic(app_.ui_dir() / "panels" / "containers.xml");
	root_ = Rwidget_create_from_xml_file(path.c_str());
	if (root_ == R_INVALID_ID) return false;
	Rwidget_add_child(modal_->content(), root_);
	Rslot_set_fill(root_, 1.0f);
	list_view_ = std::make_unique<RichList>();
	list_ = list_view_->widget();
	Rwidget_add_child(find_widget(root_, "containers.list.box"), list_);
	Rslot_set_fill(list_, 1.0f);
	list_view_->set_empty_text("No container");
	list_view_->on_select = [this](int) { post_ui([this] { on_selected(); }); };
	list_view_->on_activate = [this](int index) { post_ui([this, index] { on_activated(index); }); };
	errors_ = find_widget(root_, "containers.errors");
	title_ = find_widget(root_, "containers.title");
	stop_ = find_widget(root_, "containers.stop");
	start_ = find_widget(root_, "containers.start");
	restart_ = find_widget(root_, "containers.restart");
	remove_ = find_widget(root_, "containers.remove");
	shell_ = find_widget(root_, "containers.shell");
	inspect_ = find_widget(root_, "containers.inspect");
	copy_ = find_widget(root_, "containers.copy");
	follow_ = find_widget(root_, "containers.follow");
	problems_ = find_widget(root_, "containers.problems");
	hint_ = find_widget(root_, "containers.hint");
	filter_input_ = find_widget(root_, "containers.filter");
	log_filter_input_ = find_widget(root_, "containers.log_filter");
	count_ = find_widget(root_, "containers.count");
	empty_ = find_widget(root_, "containers.empty");
	empty_title_ = find_widget(root_, "containers.empty.title");
	empty_text_ = find_widget(root_, "containers.empty.text");
	retry_ = find_widget(root_, "containers.retry");
	get_ = find_widget(root_, "containers.get");
	for (int i = 0; i < 4; ++i) ports_[i] = find_widget(root_, std::format("containers.port{}", i).c_str());
	log_ = Rtext_editor_create(nullptr);
	Rtext_editor_set_read_only(log_, R_TRUE);
	Rtext_editor_set_line_numbers(log_, R_FALSE);
	Rtext_editor_set_completion(log_, R_FALSE);
	if (app_.code_font() != R_INVALID_ID) Rtext_editor_set_font(log_, app_.code_font(), std::max(10.0f, app_.config().font_size - 1.0f));
	const Rid box = find_widget(root_, "containers.log.box");
	Rwidget_add_child(box, log_);
	Rslot_set_fill(log_, 1.0f);
	Rlist_view_set_activated_callback(errors_, &ContainersCenter::on_error_activated, this);
	for (const Rid b : { stop_, start_, restart_, remove_, shell_, inspect_, copy_, follow_, problems_, retry_, get_, ports_[0], ports_[1], ports_[2], ports_[3] }) {
		Rbutton_set_clicked_callback(b, &ContainersCenter::on_button, this);
	}
	Rtext_input_set_changed_callback(filter_input_, &ContainersCenter::on_filter, this);
	Rtext_input_set_changed_callback(log_filter_input_, &ContainersCenter::on_log_filter, this);
	modal_->on_open = [this] {
		Rwidget_focus(list_);
		schedule_stats();
	};
	modal_->on_close = [this] {
		stats_timer_.cancel();
		// the log is followed only while it shows
		stop_following();
		shown_id_.clear();
	};
	return true;
}

void ContainersCenter::open(const std::string& name_or_project) {
	if (!build_modal()) return;
	if (!name_or_project.empty()) {
		std::string key;
		for (const run::Container& c : containers_) {
			if (c.name == name_or_project || (name_or_project.size() >= 4 && c.id.starts_with(name_or_project))) {
				key = c.id;
				folded_.erase(c.live() ? c.project : std::string(kStopped));
				break;
			}
		}
		if (key.empty()) {
			for (const run::Container& c : containers_) {
				if (c.project == name_or_project) {
					key = "g:" + c.project;
					folded_.erase(c.project);
					break;
				}
			}
		}
		if (!key.empty()) {
			selected_key_ = key;
			rows_.clear(); // the selection goes to it
		}
	}
	modal_->open();
	refresh_list();
	show_selected(true);
	if (docker_ != Docker::Up) check_docker();
	else refresh_ps();
	refresh_stats();
	schedule_stats();
}

const run::Container* ContainersCenter::container(const std::string& id) const {
	for (const run::Container& c : containers_) {
		if (c.id == id) return &c;
	}
	return nullptr;
}

const ContainersCenter::Row* ContainersCenter::selected_row() const {
	if (!list_view_) return nullptr;
	const int index = list_view_->selected();
	if (index < 0 || static_cast<size_t>(index) >= rows_.size()) return nullptr;
	return &rows_[static_cast<size_t>(index)];
}

const run::Container* ContainersCenter::selected() const {
	const Row* row = selected_row();
	return row && row->kind == Row::Kind::Container ? container(row->key) : nullptr;
}

bool ContainersCenter::ours(const std::string& dir) const {
	if (dir.empty()) return false;
	const std::string d = generic_dir(dir);
	const Workspace& ws = app_.workspace();
	for (const WorkspaceRoot& r : ws.roots().list()) {
		if (same_or_under(d, generic_dir(files::generic(r.path)))) return true;
	}
	for (const fs::path& p : ws.claude_roots()) {
		if (same_or_under(d, generic_dir(files::generic(p)))) return true;
	}
	return false;
}


namespace {

// a container's state as a color: healthy green, up without a healthcheck a quieter green,
// starting / restarting amber, unhealthy / failed red, stopped a quieter red
RichList::Tone tone_of(const run::Container& c) {
	using T = RichList::Tone;
	if (c.state == "restarting" || c.health == "starting") return T::Warning;
	if (c.health == "unhealthy" || c.state == "dead" || (c.state == "exited" && c.exit_code > 0)) return T::Danger;
	if (c.state == "running") return c.health == "healthy" ? T::Success : T::SuccessDim;
	if (c.state == "paused") return T::Dim;
	if (c.state == "exited" || c.state == "created") return T::DangerDim;
	return T::Dim;
}

bool same_rows(const std::vector<RichList::Row>& a, const std::vector<RichList::Row>& b) {
	if (a.size() != b.size()) return false;
	auto same_line = [](const std::vector<RichList::Seg>& x, const std::vector<RichList::Seg>& y) {
		if (x.size() != y.size()) return false;
		for (size_t i = 0; i < x.size(); ++i) {
			if (x[i].text != y[i].text || x[i].tone != y[i].tone) return false;
		}
		return true;
	};
	for (size_t i = 0; i < a.size(); ++i) {
		if (a[i].key != b[i].key || !same_line(a[i].line1, b[i].line1) || !same_line(a[i].line2, b[i].line2)) return false;
	}
	return true;
}

} // namespace

RichList::Row ContainersCenter::rich_row(const Row& row) const {
	using T = RichList::Tone;
	RichList::Row out;
	out.key = row.key;
	if (row.kind == Row::Kind::Group) {
		const std::string key = row.key.substr(2);
		out.header = true;
		for (const Group& g : groups_) {
			if (g.key != key) continue;
			const bool folded = folded_.count(g.key) && filter_.empty() && !only_problems_;
			out.line1.push_back({ .text = folded ? "\xE2\x96\xB8" : "\xE2\x96\xBE", .tone = T::Dim, .width = 12.0f });
			out.line1.push_back({ .text = std::format("{} ({})", g.title, g.containers.size()), .tone = T::Text, .bold = true });
			int healthy = 0, up = 0, starting = 0, unhealthy = 0, restarting = 0, failed = 0, stopped = 0;
			for (const run::Container* c : g.containers) {
				if (c->state == "restarting") ++restarting;
				else if (c->state == "running" || c->state == "paused") {
					if (c->health == "healthy") ++healthy;
					else if (c->health == "unhealthy") ++unhealthy;
					else if (c->health == "starting") ++starting;
					else ++up;
				} else if (c->state == "dead" || (c->state == "exited" && c->exit_code > 0)) ++failed;
				else ++stopped;
			}
			auto add = [&](int n, const char* what, T tone) {
				if (n > 0) out.line1.push_back({ .text = std::format("{} {}", n, what), .tone = tone });
			};
			add(healthy, "healthy", T::Success);
			add(up, "up", T::SuccessDim);
			add(starting, "starting", T::Warning);
			add(unhealthy, "unhealthy", T::Danger);
			add(restarting, "restarting", T::Warning);
			add(failed, "failed", T::Danger);
			add(stopped, "stopped", T::DangerDim);
			if (g.ours) out.line1.push_back({ .text = "\xE2\x97\x86 this workspace", .tone = T::Accent, .right = true });
			else if (!g.dir.empty()) out.line1.push_back({ .text = shown_dir(g.dir), .tone = T::Faint, .width = 160.0f, .right = true });
			return out;
		}
		return out;
	}
	const run::Container* c = container(row.key);
	if (!c) return out;
	out.indent = 14.0f;
	const T tone = tone_of(*c);
	out.line1.push_back({ .text = glyph_of(*c), .tone = tone, .width = 14.0f });
	// in its compose project's group the project's prefix says nothing ("shop-api-1": "api-1")
	std::string name = c->name;
	if (!c->project.empty() && c->live() && name.size() > c->project.size() + 1 && name.starts_with(c->project) &&
		(name[c->project.size()] == '-' || name[c->project.size()] == '_'))
		name = name.substr(c->project.size() + 1);
	out.line1.push_back({ .text = name, .tone = c->live() ? T::Text : T::Dim, .fill = true });
	if (const auto it = started_by_.find(c->id); it != started_by_.end()) out.line1.push_back({ .text = it->second, .tone = T::Faint, .right = true, .size = -1.0f });
	out.line1.push_back({ .text = state_word(*c), .tone = tone, .width = 74.0f, .right = true });
	std::string ports;
	if (!c->host_ports.empty()) {
		ports = std::format(":{}", c->host_ports[0]);
		if (c->host_ports.size() > 1) ports += std::format(" +{}", c->host_ports.size() - 1);
	}
	out.line1.push_back({ .text = ports, .tone = T::Dim, .width = 56.0f, .right = true });
	std::string cpu, memory;
	if (const auto it = stats_.find(c->id); it != stats_.end() && c->state == "running") {
		cpu = it->second.cpu;
		memory = it->second.memory.substr(0, it->second.memory.find(" /"));
	}
	out.line1.push_back({ .text = cpu, .tone = T::Faint, .width = 46.0f, .right = true, .size = -1.0f });
	out.line1.push_back({ .text = memory, .tone = T::Dim, .width = 58.0f, .right = true, .size = -1.0f });
	return out;
}

void ContainersCenter::refresh_list() {
	update_status();
	if (root_ == R_INVALID_ID) return;
	const std::string needle = lower(filter_);
	// the groups: compose projects (running ones), standalone, then the stopped ones
	std::map<std::string, Group> by_key;
	size_t running = 0, problems = 0;
	for (const run::Container& c : containers_) {
		if (c.live()) ++running;
		const bool problem = c.problem() || crashed_.count(c.id) > 0;
		if ((c.live() && c.problem()) || crashed_.count(c.id)) ++problems;
		if (only_problems_ && !problem) continue;
		if (!needle.empty()) {
			std::string hay = lower(c.name + " " + c.image + " " + c.project + " " + c.service + " " + state_word(c));
			for (const std::string& p : c.ports) hay += " " + p;
			if (hay.find(needle) == std::string::npos) continue;
		}
		const std::string key = c.live() ? c.project : std::string(kStopped);
		Group& g = by_key[key];
		if (g.key.empty() && g.containers.empty()) {
			g.key = key;
			g.title = key == kStopped ? std::string("Stopped") : key.empty() ? std::string("Standalone") : key;
		}
		if (g.dir.empty() && key != kStopped) g.dir = c.project_dir;
		g.containers.push_back(&c);
	}
	groups_.clear();
	for (auto& [key, g] : by_key) {
		g.ours = g.key != kStopped && ours(g.dir);
		for (const run::Container* c : g.containers) {
			if (g.key != kStopped && started_by_.count(c->id)) g.ours = true;
		}
		std::stable_sort(g.containers.begin(), g.containers.end(), [](const run::Container* a, const run::Container* b) {
			if (a->rank() != b->rank()) return a->rank() < b->rank();
			return a->name < b->name;
		});
		groups_.push_back(std::move(g));
	}
	auto order = [](const Group& g) {
		if (g.key == kStopped) return 4;
		if (g.key.empty()) return 3;
		if (g.ours) return 0;
		const bool problem = std::any_of(g.containers.begin(), g.containers.end(), [](const run::Container* c) { return c->problem(); });
		return problem ? 1 : 2;
	};
	std::stable_sort(groups_.begin(), groups_.end(), [&](const Group& a, const Group& b) {
		if (order(a) != order(b)) return order(a) < order(b);
		return a.title < b.title;
	});
	std::vector<Row> rows;
	for (const Group& g : groups_) {
		rows.push_back({ Row::Kind::Group, "g:" + g.key });
		const bool folded = folded_.count(g.key) && needle.empty() && !only_problems_;
		if (folded) continue;
		for (const run::Container* c : g.containers) rows.push_back({ Row::Kind::Container, c->id });
	}
	// the rows painted; the list itself only when they changed (it keeps its selection and scroll)
	std::vector<RichList::Row> shown;
	shown.reserve(rows.size());
	for (const Row& r : rows) shown.push_back(rich_row(r));
	bool same = rows.size() == rows_.size();
	for (size_t i = 0; same && i < rows.size(); ++i) same = rows[i].key == rows_[i].key;
	const bool changed = !same_rows(shown, shown_rows_);
	if (!same) {
		// the selection follows its row
		const Row* was = selected_row();
		std::string keep = was ? was->key : selected_key_;
		if (keep.empty()) keep = selected_key_;
		rows_ = std::move(rows);
		int select = -1;
		for (size_t i = 0; i < rows_.size(); ++i) {
			if (rows_[i].key == keep) select = static_cast<int>(i);
		}
		if (select < 0) {
			for (size_t i = 0; i < rows_.size() && select < 0; ++i) {
				if (rows_[i].kind == Row::Kind::Container) select = static_cast<int>(i);
			}
		}
		if (select < 0 && !rows_.empty()) select = 0;
		shown_rows_ = shown;
		list_view_->set_rows(std::move(shown));
		list_view_->select(select, false);
		if (select >= 0) selected_key_ = rows_[static_cast<size_t>(select)].key;
	} else if (changed) {
		shown_rows_ = shown;
		list_view_->set_rows(std::move(shown));
	}
	Rbutton_set_text(problems_, only_problems_ ? "All" : "Problems");
	set_class(problems_, "active", only_problems_);
	std::string count;
	if (docker_ == Docker::Up) {
		count = std::format("{} container{} \xC2\xB7 {} running", containers_.size(), containers_.size() == 1 ? "" : "s", running);
		if (problems) count += std::format(" \xC2\xB7 {} with a problem", problems);
		if (modal_ && modal_->visible()) count += stats_slow_ ? " \xC2\xB7 CPU / memory of the rows in view, every 5 s" : " \xC2\xB7 CPU / memory every 5 s";
	}
	set_text(count_, count);
	show_selected(false);
}

void ContainersCenter::schedule_view() {
	if (!modal_ || !modal_->visible() || view_timer_.active()) return;
	view_timer_.start(0.15, false, [this] { show_selected(false); });
}

void ContainersCenter::show_selected(bool force) {
	if (root_ == R_INVALID_ID) return;
	const Row* row = selected_row();
	const run::Container* c = selected();
	const bool up = docker_ == Docker::Up;
	const Rid log_box = Rwidget_get_parent(log_);
	for (const Rid b : { stop_, start_, restart_, remove_, shell_, inspect_, copy_ }) set_visible(b, c != nullptr && up);
	set_visible(follow_, c != nullptr && up);
	set_visible(log_filter_input_, c != nullptr && up);
	set_visible(log_box, c != nullptr && up);
	set_visible(retry_, !up);
	set_visible(get_, docker_ == Docker::Missing);
	if (!c) {
		for (int i = 0; i < 4; ++i) set_visible(ports_[i], false);
		set_visible(errors_, false);
		set_class(title_, "t-red", false);
		set_class(title_, "t-emerald", false);
		set_visible(empty_, true);
		if (docker_ == Docker::Missing) {
			set_text(title_, "Docker");
			set_text(hint_, "");
			set_text(empty_title_, "Docker isn't installed here");
			set_text(empty_text_, "The docker command is not on the PATH. Install Docker Desktop (Windows, macOS) or Docker Engine (Linux), "
								  "then Try again: every container shows here, with its log, a shell and its ports.");
		} else if (docker_ == Docker::Down) {
			set_text(title_, "Docker");
			set_text(hint_, "");
			set_text(empty_title_, docker_error_.empty() || daemon_down(docker_error_) ? "Docker isn't running" : "Docker didn't answer");
			set_text(empty_text_, (kWindows() ? std::string("Start Docker Desktop, then Try again.") : std::string("Start Docker (Docker Desktop, or the docker service), then Try again.")) +
									  (docker_error_.empty() ? std::string() : "\n\n" + docker_error_));
		} else if (docker_ == Docker::Unknown || !loaded_) {
			set_text(title_, "Docker");
			set_text(hint_, "");
			set_text(empty_title_, "Reading the containers\xE2\x80\xA6");
			set_text(empty_text_, "");
		} else if (containers_.empty()) {
			set_text(title_, "Docker");
			set_text(hint_, "");
			set_text(empty_title_, "No container");
			set_text(empty_text_, "docker ps -a lists none. What docker compose up, docker run or a session's agent starts shows here.");
		} else {
			const Group* g = nullptr;
			if (row && row->kind == Row::Kind::Group) {
				for (const Group& x : groups_) {
					if ("g:" + x.key == row->key) g = &x;
				}
			}
			set_text(title_, g ? g->title : std::string("Containers"));
			set_text(hint_, g && !g->dir.empty() ? shown_dir(g->dir) : std::string());
			set_text(empty_title_, g ? run::group_summary(g->title, g->containers) : std::string());
			std::string text;
			if (g) {
				std::vector<std::string> problems;
				for (const run::Container* x : g->containers) {
					if (x->problem()) problems.push_back(std::format("{} {}", x->name, state_word(*x)));
				}
				text = problems.empty() ? std::string("Select a container for its log. Enter folds the group.") : "Problems: ";
				for (size_t i = 0; i < problems.size() && i < 12; ++i) text += (i ? ", " : "") + problems[i];
			}
			set_text(empty_text_, text);
		}
		if (!shown_id_.empty() && modal_ && modal_->visible()) {
			stop_following();
			shown_id_.clear();
		}
		return;
	}
	set_visible(empty_, false);
	selected_key_ = c->id;
	// its state
	std::string title = std::format("{} \xC2\xB7 {}", c->name, state_word(*c));
	set_text(title_, title);
	set_class(title_, "t-red", c->problem() || crashed_.count(c->id) > 0);
	set_class(title_, "t-emerald", !c->problem() && c->state == "running" && c->health != "starting");
	std::string hint = short_image(c->image) + "  \xC2\xB7  " + c->status;
	if (!c->project.empty()) hint += std::format("  \xC2\xB7  {} / {}", c->project, c->service);
	if (const auto it = stats_.find(c->id); it != stats_.end() && c->state == "running") hint += std::format("  \xC2\xB7  CPU {}  mem {}", it->second.cpu, it->second.memory);
	if (const auto it = started_by_.find(c->id); it != started_by_.end()) hint += "  \xC2\xB7  started by " + it->second;
	set_text(hint_, hint);
	port_numbers_ = c->host_ports;
	for (int i = 0; i < 4; ++i) {
		const bool on = static_cast<size_t>(i) < port_numbers_.size() && c->state == "running";
		if (on) Rbutton_set_text(ports_[i], std::format("localhost:{}", port_numbers_[static_cast<size_t>(i)]).c_str());
		set_visible(ports_[i], on);
	}
	set_visible(stop_, c->live());
	set_visible(start_, !c->live());
	set_visible(restart_, c->live());
	set_visible(shell_, c->state == "running");
	Rbutton_set_text(follow_, follow_tail_ ? "Following" : "Follow");
	set_class(follow_, "active", follow_tail_);
	// its log: followed while it shows
	if (modal_ && modal_->visible() && follow_id_ != c->id) {
		follow(*c);
		force = true;
	}
	if (!force && c->id == shown_id_ && revision_ == shown_revision_) return;
	shown_id_ = c->id;
	shown_revision_ = revision_;
	std::vector<const std::string*> lines;
	const std::string needle = lower(log_filter_);
	for (auto it = lines_.rbegin(); it != lines_.rend() && lines.size() < 4000; ++it) {
		if (!needle.empty() && lower(it->text).find(needle) == std::string::npos) continue;
		lines.push_back(&it->text);
	}
	std::reverse(lines.begin(), lines.end());
	std::string text;
	for (const std::string* l : lines) {
		text += *l;
		text += '\n';
	}
	if (text.empty()) text = lines_.empty() ? "Waiting for its log\xE2\x80\xA6\n" : "No line holds the filter.\n";
	Rtext_editor_set_text(log_, text.c_str());
	if (follow_tail_) {
		const int last = std::max(0, Rtext_editor_get_line_count(log_) - 1);
		Rtext_editor_set_cursor(log_, last, 0);
		Rtext_editor_scroll_to_line(log_, last);
	}
	// stack frames and errors, newest first, then in the log's order
	errors_shown_.clear();
	std::set<std::string> seen;
	for (auto it = lines.rbegin(); it != lines.rend() && errors_shown_.size() < 60; ++it) {
		for (run::LogLocation& loc : run::log_locations(**it)) {
			const std::string key = std::format("{}:{}", loc.java_class.empty() ? loc.path : loc.java_class + "/" + loc.path, loc.line);
			if (!seen.insert(key).second) continue;
			std::string shown_line(**it);
			if (shown_line.size() > 160) shown_line = shown_line.substr(0, 157) + "\xE2\x80\xA6";
			errors_shown_.push_back({ std::move(loc), std::move(shown_line) });
		}
	}
	std::reverse(errors_shown_.begin(), errors_shown_.end());
	Rlist_view_clear_items(errors_);
	for (const Shown& s : errors_shown_) {
		std::string where = s.location.path;
		if (const size_t slash = where.find_last_of("/\\"); slash != std::string::npos) where = where.substr(slash + 1);
		where += std::format(":{}", s.location.line);
		std::string line = s.line;
		while (!line.empty() && (line.front() == ' ' || line.front() == '\t')) line.erase(0, 1);
		Rlist_view_add_item(errors_, std::format("\xE2\x86\xB3 {}   {}", where, line).c_str());
	}
	set_visible(errors_, !errors_shown_.empty());
}

void ContainersCenter::open_location(size_t index) {
	if (index >= errors_shown_.size()) return;
	const run::LogLocation& loc = errors_shown_[index].location;
	const run::Container* c = container(shown_id_);
	std::error_code error;
	fs::path path;
	std::string written = loc.path;
	std::replace(written.begin(), written.end(), '\\', '/');
	// docker on a remote: the host's paths are that machine's (no look from here)
	const std::string remote_base = files::remote_base(files::generic(docker_cwd()));
	// the container's path: the host's, through its bind mounts
	if (c && written.starts_with("/")) {
		if (const auto it = mounts_.find(c->id); it != mounts_.end()) {
			const std::string host = run::host_path(written, it->second);
			if (!host.empty() && !remote_base.empty()) path = fs::path(remote_base + host);
			else if (!host.empty() && fs::exists(host, error)) path = host;
		}
	}
	if (path.empty() && remote_base.empty() && fs::path(written).is_absolute() && fs::exists(written, error)) path = written;
	if (path.empty()) {
		// the workspace's file that ends with it (a Java frame's package path first, else its
		// name); one under the container's compose folder wins
		std::string tail = loc.java_class.empty() ? written : run::java_source_path(loc);
		while (tail.starts_with("./")) tail.erase(0, 2);
		while (tail.starts_with("/")) tail.erase(0, 1);
		const std::string dir = c ? generic_dir(c->project_dir) : std::string();
		const Workspace& ws = app_.workspace();
		for (int attempt = 0; attempt < 3 && path.empty() && !tail.empty(); ++attempt) {
			fs::path best;
			for (const IndexEntry& entry : ws.entries()) {
				if (entry.is_dir) continue;
				const std::string& p = entry.path;
				if (p.size() < tail.size() || p.compare(p.size() - tail.size(), tail.size(), tail) != 0) continue;
				if (p.size() > tail.size() && p[p.size() - tail.size() - 1] != '/') continue;
				const fs::path abs = ws.absolute(p);
				const bool under = !dir.empty() && generic_dir(files::generic(abs)).starts_with(dir);
				if (best.empty() || under) best = abs;
				if (under) break;
			}
			path = best;
			if (!path.empty()) break;
			// "/app/internal/x.go" in the container: drop its first folder ("internal/x.go"), then the file's name
			const size_t slash = tail.find('/');
			if (!loc.java_class.empty() && tail != loc.path) tail = loc.path;
			else if (slash != std::string::npos) tail = tail.substr(slash + 1);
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

void ContainersCenter::update_status() {
	if (status_ == R_INVALID_ID) status_ = app_.widget("status.docker");
	if (status_ == R_INVALID_ID) return;
	size_t running = 0, problems = 0;
	for (const run::Container& c : containers_) {
		if (c.live()) ++running;
		if ((c.live() && c.problem()) || crashed_.count(c.id)) ++problems;
	}
	std::string text;
	if (docker_ == Docker::Up && (running > 0 || problems > 0)) {
		text = std::format("{} {}", kWhale, running);
		if (problems) text += std::format(" \xC2\xB7 {} \xE2\x9C\x95", problems);
	}
	Rbutton_set_text(status_, text.c_str());
	set_class(status_, "t-red", problems > 0);
	set_visible(status_, !text.empty());
}

bool ContainersCenter::user_stopped(const std::string& id) const { return user_stopped_.count(id) > 0; }

void ContainersCenter::action(const std::string& verb) {
	const run::Container* c = selected();
	if (!c) return;
	const std::string id = c->id, name = c->name;
	if (verb == "rm") {
		if (!confirm(app_.window(), "Remove the container", std::format("docker rm -f {}\n\nIt stops if it runs; its own files go with it (volumes stay).", name))) return;
	}
	if (verb == "stop" || verb == "rm") user_stopped_.insert(id);
	if (verb == "start" || verb == "restart") {
		user_stopped_.erase(id);
		crashed_.erase(id);
	}
	std::vector<std::string> argv = verb == "rm" ? docker_argv({ "rm", "-f", id }) : docker_argv({ verb, id });
	app_.status("docker {} {}\xE2\x80\xA6", verb, name);
	std::weak_ptr<bool> alive = alive_;
	run_async([where = docker_cwd(), this, alive, argv, verb, name] {
		const ProcessResult r = Process::run(argv, where);
		const bool ok = r.started && r.exit_code == 0;
		std::string error = r.err;
		post_ui([this, alive, ok, verb, name, error] {
			const auto a = alive.lock();
			if (!a || !*a) return;
			if (ok) app_.status("docker {} {}: done.", verb, name);
			else app_.status("docker {} {} failed: {}", verb, name, error.substr(0, error.find('\n')));
			refresh_ps();
		});
	});
}

void ContainersCenter::on_button(Rid button, void* user_data) {
	auto* self = static_cast<ContainersCenter*>(user_data);
	post_ui([self, button] {
		if (button == self->follow_) {
			self->follow_tail_ = !self->follow_tail_;
			self->show_selected(true);
			return;
		}
		if (button == self->problems_) {
			self->only_problems_ = !self->only_problems_;
			self->refresh_list();
			return;
		}
		if (button == self->retry_) {
			self->docker_ = Docker::Unknown;
			self->loaded_ = false;
			self->show_selected(true);
			self->check_docker();
			return;
		}
		if (button == self->get_) {
			Ropen_url("https://docs.docker.com/get-docker/");
			return;
		}
		for (int i = 0; i < 4; ++i) {
			if (button == self->ports_[i] && static_cast<size_t>(i) < self->port_numbers_.size()) {
				Ropen_url(std::format("http://localhost:{}", self->port_numbers_[static_cast<size_t>(i)]).c_str());
				return;
			}
		}
		const run::Container* c = self->selected();
		if (!c) return;
		if (button == self->stop_) self->action("stop");
		else if (button == self->start_) self->action("start");
		else if (button == self->restart_) self->action("restart");
		else if (button == self->remove_) self->action("rm");
		else if (button == self->copy_) {
			Rclipboard_set_text(c->id.c_str());
			self->app_.status("Copied the id of {}: {}", c->name, c->id);
		} else if (button == self->shell_) {
			const fs::path remote = self->docker_cwd();
			if (!remote.empty()) {
				// a container of the remote's docker: the terminal runs there (a pty of its server),
				// docker through its login shell
				self->app_.terminal().open(c->name, { "sh", "-lc", "exec docker exec -it \"$0\" sh -c 'command -v bash >/dev/null && exec bash || exec sh'", c->id }, remote);
			} else {
				const fs::path cwd = c->project_dir.empty() || !fs::is_directory(c->project_dir) ? fs::path() : fs::path(c->project_dir);
				self->app_.terminal().open(c->name, { "docker", "exec", "-it", c->id, "sh", "-c", "command -v bash >/dev/null && exec bash || exec sh" }, cwd);
			}
			if (self->modal_ && !self->modal_->pinned()) self->modal_->close();
		} else if (button == self->inspect_) {
			const std::string id = c->id, name = c->name;
			std::weak_ptr<bool> alive = self->alive_;
			run_async([where = self->docker_cwd(), self, alive, id, name] {
				const ProcessResult r = Process::run(docker_argv({ "inspect", id }), where);
				std::string text = r.out.empty() ? r.err : r.out;
				post_ui([self, alive, name, text = std::move(text)] {
					const auto a = alive.lock();
					if (!a || !*a) return;
					std::error_code error;
					const fs::path dir = fs::temp_directory_path(error) / "odin-inspect";
					fs::create_directories(dir, error);
					std::string file_name = name;
					for (char& ch : file_name) {
						if (!std::isalnum(static_cast<unsigned char>(ch)) && ch != '-' && ch != '_' && ch != '.') ch = '_';
					}
					const fs::path file = dir / (file_name + ".inspect.json");
					{
						std::ofstream out(file, std::ios::binary | std::ios::trunc);
						out << text;
					}
					if (Document* doc = self->app_.docs().open(file)) Rtext_editor_set_read_only(doc->editor(), R_TRUE);
					if (self->modal_ && !self->modal_->pinned()) self->modal_->close();
				});
			});
		}
	});
}

void ContainersCenter::on_selected() {
	if (const Row* row = selected_row()) selected_key_ = row->key;
	show_selected(true);
}

void ContainersCenter::on_activated(int index) {
	if (index < 0 || static_cast<size_t>(index) >= rows_.size()) return;
	const Row& row = rows_[static_cast<size_t>(index)];
	if (row.kind != Row::Kind::Group) return;
	const std::string key = row.key.substr(2);
	selected_key_ = row.key;
	if (!folded_.erase(key)) folded_.insert(key);
	refresh_list();
}

void ContainersCenter::on_error_activated(Rid, int index, void* user_data) {
	auto* self = static_cast<ContainersCenter*>(user_data);
	if (index < 0) return;
	const size_t i = static_cast<size_t>(index);
	post_ui([self, i] { self->open_location(i); });
}

void ContainersCenter::on_filter(Rid, const char* text, void* user_data) {
	auto* self = static_cast<ContainersCenter*>(user_data);
	self->filter_ = text ? text : "";
	self->refresh_list();
}

void ContainersCenter::on_log_filter(Rid, const char* text, void* user_data) {
	auto* self = static_cast<ContainersCenter*>(user_data);
	self->log_filter_ = text ? text : "";
	self->show_selected(true);
}

} // namespace ed
