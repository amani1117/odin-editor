#include "remote/remote_routines.hpp"

#include "app/editor_app.hpp"
#include "core/files.hpp"
#include "core/raven.hpp"
#include "core/signals.hpp"
#include "core/toast.hpp"
#include "editor/document_manager.hpp"
#include "inbox/inbox.hpp"
#include "inbox/inbox_model.hpp"
#include "remote/host.hpp"
#include "remote/remote_ui.hpp"
#include "workspace/workspace.hpp"

#include <format>

namespace ed {

namespace fs = std::filesystem;

namespace {

fs::path state_file(const std::string& key) {
	std::string name = key;
	for (char& c : name)
		if (!std::isalnum(static_cast<unsigned char>(c)) && c != '.' && c != '-' && c != '_') c = '-';
	return files::config_dir() / "remote" / "routines" / (name + ".json");
}

// a routine file of a folder, new: what it can say (all off)
constexpr const char* kTemplate = R"(# Routines of this folder, run by the routines service of this host (Remote: Run Routines on This Host).
# They go on while your computer is off; their results wait in the editor's inbox.
#
# [[routine]]
# name = "Nightly notes"
# teammate = "maestro"
# trigger = "schedule"        # schedule, build_failed, file_saved, container_unhealthy, container_exited,
#                             # pipeline_failed / pipeline_passed (forwarded while the editor is connected)
# when = "weekdays 07:30"
# prompt = "Summarize what changed in this repository yesterday."
# mode = "draft"
# enabled = false
)";

} // namespace

RemoteRoutines::RemoteRoutines(EditorApp& app, RemoteUi& ui) : app_(app), ui_(ui) {}
RemoteRoutines::~RemoteRoutines() { *alive_ = false; }

bool RemoteRoutines::on_for(const std::string& key) {
	if (key.empty()) return false;
	std::string text;
	if (!files::read(state_file(key), text)) return false;
	const auto j = Json::parse(text);
	return j && (*j)["on"].as_bool();
}

void RemoteRoutines::set_on(const std::string& key, bool on) {
	std::error_code ec;
	fs::create_directories(state_file(key).parent_path(), ec);
	files::write(state_file(key), Json::object({ { "target", key }, { "on", on } }).dump());
}

void RemoteRoutines::init() {
	auto& c = app_.commands();
	auto remote = [this] { return !ui_.target().local() && ui_.connection() && ui_.connection()->connected(); };
	c.add("remote.routines.on", "Remote: Run Routines on This Host (they go on with this computer off)", "", [this] { command("on"); }, remote);
	c.add("remote.routines.off", "Remote: Stop Running Routines on This Host", "", [this] { command("off"); }, remote);
	c.add("remote.routines.status", "Remote: Routines on This Host: Status", "", [this] { command("status"); }, remote);
	c.add("remote.routines.pause", "Remote: Pause / Resume the Routines on This Host", "", [this] { command("pause"); }, remote);
	c.add("remote.routines.run", "Remote: Run a Routine on This Host Now...", "", [this] { command("run"); }, remote);
	c.add("remote.routines.edit", "Remote: Edit This Folder's Routines (.odin/routines.toml on the host)", "", [this] { command("edit"); },
		[this] { return app_.workspace().remote(); });
	// what only the editor sees, for the host's routines (pipelines it watches, builds, saves)
	signal_id_ = signals::subscribe([this, alive = std::weak_ptr<bool>(alive_)](const signals::Signal& s) {
		const auto a = alive.lock();
		if (!a || !*a) return;
		if (s.kind != "pipeline_failed" && s.kind != "pipeline_passed" && s.kind != "build_failed" && s.kind != "file_saved") return;
		const auto split = remote::split(s.dir);
		if (!split || split->target.key() != ui_.target().key() || !on_for(ui_.target().key())) return;
		Json vars = Json::object();
		for (const auto& [k, v] : s.vars) vars.set(k, v);
		call("daemon/call", Json::object({ { "method", "signal" }, { "params", Json::object({ { "kind", s.kind }, { "dir", split->path }, { "vars", std::move(vars) } }) } }),
			{});
	});
}

void RemoteRoutines::shutdown() {
	*alive_ = false;
	signals::unsubscribe(signal_id_);
}

void RemoteRoutines::call(const std::string& method, Json params, std::function<void(bool, const Json&, const std::string&)> done) {
	const std::shared_ptr<remote::Host> host = remote::host_by_key(ui_.target().key());
	if (!host || ui_.target().local()) {
		if (done) done(false, Json(), "not connected to a host");
		return;
	}
	std::weak_ptr<bool> alive = alive_;
	host->request(method, std::move(params), [alive, done](remote::Result<Json> r) {
		auto shared = std::make_shared<remote::Result<Json>>(std::move(r));
		post_ui([alive, done, shared] {
			const auto a = alive.lock();
			if (!a || !*a || !done) return;
			done(shared->ok(), shared->value, shared->ok() ? std::string() : shared->error->message);
		});
	});
}

void RemoteRoutines::tell_folder() {
	if (!app_.workspace().remote()) return;
	Json roots = Json::array();
	for (const WorkspaceRoot& r : app_.workspace().roots().list())
		if (const auto s = remote::split_path(r.path); s && s->target.key() == ui_.target().key()) roots.push(Json(s->path));
	call("daemon/projects", Json::object({ { "roots", std::move(roots) } }), {});
}

void RemoteRoutines::connected(const remote::Target& target) {
	if (!on_for(target.key())) return;
	tell_folder();
	// it keeps running on the host; started again if it stopped (a reboot, idle)
	call("daemon/start", Json::object(), [this](bool ok, const Json&, const std::string& error) {
		if (!ok) app_.status("Routines on {}: {}", ui_.target().label(), error);
		take_items();
	});
}

void RemoteRoutines::workspace_changed() {
	if (!ui_.target().local() && on_for(ui_.target().key())) tell_folder();
}

void RemoteRoutines::take_items() {
	const std::string key = ui_.target().key();
	call("daemon/inbox.take", Json::object(), [this, key](bool ok, const Json& result, const std::string&) {
		if (!ok) return;
		const remote::Target target = ui_.target();
		size_t n = 0;
		for (const Json& j : result["items"].items()) {
			Json params = Json::object({ { "item", j } });
			if (!accept(target, "inbox_add", params)) continue;
			inbox::Item it;
			if (!inbox::from_json(params["item"], it)) continue;
			app_.inbox().add(std::move(it), true);
			++n;
		}
		if (n) app_.status("{} routine result{} from {} (while you were away)", n, n == 1 ? "" : "s", target.label());
	});
}

bool RemoteRoutines::accept(const remote::Target& target, const std::string& method, Json& params) {
	if (method != "inbox_add" && method != "inbox_remove" && method != "daemon_event") return false;
	if (!on_for(target.key())) return false;
	if (method == "inbox_add") {
		Json item = params["item"];
		// one id per host: the same routine on two hosts is two items
		const std::string id = item["id"].as_string();
		if (id.empty()) return false;
		if (id.find('@') == std::string::npos) item.set("id", id + "@" + target.key());
		if (const std::string dir = item["dir"].as_string(); !dir.empty() && dir.front() == '/') item.set("dir", remote::join(target, dir));
		Json data = item["data"].is_object() ? item["data"] : Json::object();
		data.set("host", target.key());
		data.set("host_id", id);
		item.set("data", std::move(data));
		item.set("title", item["title"].as_string() + "  ·  " + target.label());
		params.set("item", std::move(item));
	} else if (method == "inbox_remove") {
		const std::string id = params["id"].as_string();
		if (id.find('@') == std::string::npos) params.set("id", id + "@" + target.key());
	}
	return true;
}

void RemoteRoutines::answer(const std::string& key, const std::string& id, const std::string& choice, bool declined) {
	const std::shared_ptr<remote::Host> host = remote::host_by_key(key);
	if (!host) return;
	host->request("daemon/call",
		Json::object({ { "method", "answer" }, { "params", Json::object({ { "id", id }, { "choice", choice }, { "declined", declined } }) } }),
		[](remote::Result<Json>) {});
}

void RemoteRoutines::pick_and_run() {
	call("daemon/call", Json::object({ { "method", "state" } }), [this](bool ok, const Json& state, const std::string& error) {
		if (!ok) {
			app_.toast().show(Toast::Kind::Error, "The routines service does not run on " + ui_.target().label() + ": " + error);
			return;
		}
		static Rid menu = R_INVALID_ID;
		static std::vector<std::string> names;
		if (menu != R_INVALID_ID) Rwidget_destroy(menu);
		menu = Rwidget_create(R_WIDGET_MENU);
		names.clear();
		for (const Json& r : state["routines"].items()) {
			names.push_back(r["name"].as_string());
			const Rid item = Rmenu_add_item(menu, (r["name"].as_string() + (r["enabled"].as_bool(true) ? "" : "  (off)")).c_str());
			Rwidget_set_user_handle(item, reinterpret_cast<void*>(names.size()));
			Rmenu_item_set_clicked_callback(item, [](Rid item, void* user_data) {
				auto* self = static_cast<RemoteRoutines*>(user_data);
				const size_t i = reinterpret_cast<size_t>(Rwidget_get_user_handle(item)) - 1;
				if (i >= names.size()) return;
				const std::string name = names[i];
				self->call("daemon/call", Json::object({ { "method", "run_now" }, { "params", Json::object({ { "name", name } }) } }),
					[self, name](bool ok, const Json&, const std::string& error) {
						self->app_.status("Routine \"{}\" {} {}{}", name, ok ? "runs on" : "on", self->ui_.target().label(), ok ? std::string() : ": " + error);
					});
			}, this);
		}
		if (names.empty()) {
			app_.toast().show(Toast::Kind::Info, "No routine on " + ui_.target().label() + ": Remote: Edit This Folder's Routines adds one.");
			return;
		}
		float x = 0, y = 0, w = 0, h = 0;
		const Rid button = app_.widget("header.target");
		if (button != R_INVALID_ID) Rwidget_get_rect(button, &x, &y, &w, &h);
		Rmenu_open(menu, app_.window(), x, y + h + 4.0f);
	});
}

void RemoteRoutines::command(const std::string& what) {
	const std::string key = ui_.target().key();
	const std::string label = ui_.target().label();
	if (key.empty()) return;
	if (what == "on") {
		set_on(key, true);
		tell_folder();
		call("daemon/start", Json::object(), [this, key, label](bool ok, const Json& result, const std::string& error) {
			if (!ok) {
				set_on(key, false);
				app_.toast().show(Toast::Kind::Error, "Routines on " + label + ": " + error);
				return;
			}
			const size_t n = result["state"]["routines"].size();
			app_.toast().show(Toast::Kind::Info,
				std::format("Routines run on {} now ({} routine{}): they go on with this computer off; their results come back to the inbox when "
							"you connect.",
					label, n, n == 1 ? "" : "s"));
			take_items();
		});
	} else if (what == "off") {
		set_on(key, false);
		call("daemon/stop", Json::object(), [this, label](bool ok, const Json&, const std::string& error) {
			app_.toast().show(ok ? Toast::Kind::Info : Toast::Kind::Error, ok ? "Routines no longer run on " + label + "." : label + ": " + error);
		});
	} else if (what == "pause") {
		call("daemon/call", Json::object({ { "method", "state" } }), [this, label](bool ok, const Json& state, const std::string& error) {
			if (!ok) {
				app_.toast().show(Toast::Kind::Error, "The routines service does not run on " + label + ": " + error);
				return;
			}
			const bool paused = state["paused"].as_bool();
			call("daemon/call", Json::object({ { "method", paused ? "resume" : "pause" } }), [this, label, paused](bool ok2, const Json&, const std::string&) {
				if (ok2) app_.toast().show(Toast::Kind::Info, std::format("Routines on {} {}.", label, paused ? "resumed" : "paused"));
			});
		});
	} else if (what == "run") {
		pick_and_run();
	} else if (what == "edit") {
		const fs::path root = app_.workspace().folder();
		if (root.empty()) return;
		const fs::path folder = fs::path(files::generic(root));
		std::weak_ptr<bool> alive = alive_;
		auto open = [this, alive](fs::path file) {
			post_ui([this, alive, file] {
				if (const auto a = alive.lock(); a && *a) app_.docs().open_at(file, { 0, 0 });
			});
		};
		run_async_slow([this, alive, folder, open] {
			// .odin/routines.toml; the older .claude/editor-routines.toml while only it is there (never moved)
			const fs::path now = fs::path(files::generic(folder) + "/.odin/routines.toml");
			const fs::path before = fs::path(files::generic(folder) + "/.claude/editor-routines.toml");
			std::string text;
			if (files::read(now, text)) return open(now);
			if (files::read(before, text)) return open(before);
			// neither: created in .odin (made on the host first), all off
			post_ui([this, alive, folder, now, open] {
				const auto a = alive.lock();
				if (!a || !*a) return;
				const auto split = remote::split(files::generic(folder));
				call("fs/mkdir", Json::object({ { "path", (split ? split->path : files::generic(folder)) + "/.odin" }, { "parents", true } }),
					[now, open](bool, const Json&, const std::string&) {
						run_async_slow([now, open] {
							files::write(now, kTemplate);
							open(now);
						});
					});
			});
		});
	} else {
		const bool on = on_for(key);
		call("daemon/status", Json::object(), [this, label, on](bool ok, const Json& r, const std::string& error) {
			std::string text;
			if (!ok) text = label + ": " + error;
			else if (!r["running"].as_bool()) text = std::format("Routines on {}: {}; the service does not run.", label, on ? "on" : "off");
			else {
				const Json& s = r["state"];
				text = std::format("Routines on {}: {} — the service runs (pid {}), {}, {} routine(s), {} running, {} run(s) in 24 h (cap {}). "
								   "Notifications show here while connected.",
					label, on ? "on" : "off (it runs anyway)", static_cast<long long>(s["pid"].as_number()), s["paused"].as_bool() ? "paused" : "active",
					s["routines"].size(), static_cast<long long>(s["running"].as_number()), static_cast<long long>(s["runs_today"].as_number()),
					static_cast<long long>(s["daily_cap"].as_number()));
			}
			app_.toast().show(ok ? Toast::Kind::Info : Toast::Kind::Error, text, {}, {}, 10.0);
		});
	}
}

} // namespace ed
