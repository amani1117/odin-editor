#include "core/crash_upload.hpp"

#include "core/crash.hpp"
#include "core/files.hpp"
#include "core/json.hpp"
#include "core/log.hpp"
#include "core/privacy.hpp"
#include "core/scrub.hpp"

#if defined(ODIN_WITH_SENTRY)
#include <sentry.h>
#endif

#include <atomic>
#include <cstdlib>
#include <format>
#include <mutex>

#ifdef _WIN32
#include <windows.h>
#else
#include <unistd.h>
#endif

namespace ed::crash_upload {

namespace {
long current_pid() {
#ifdef _WIN32
	return static_cast<long>(GetCurrentProcessId());
#else
	return static_cast<long>(::getpid());
#endif
}
} // namespace

#if defined(ODIN_WITH_SENTRY) && defined(ODIN_SENTRY_DSN)

namespace {

std::mutex g_mutex;
std::atomic<bool> g_active{ false };
std::string g_kind = "editor";

// --- scrubbing an event: to JSON, every string scrubbed, back to a value -------------------------
sentry_value_t to_value(const Json& j) {
	switch (j.type()) {
	case Json::Type::Null: return sentry_value_new_null();
	case Json::Type::Bool: return sentry_value_new_bool(j.as_bool() ? 1 : 0);
	case Json::Type::Number: {
		const double d = j.as_number();
		if (d == static_cast<double>(static_cast<int64_t>(d)) && d > -9.0e15 && d < 9.0e15) return sentry_value_new_int64(static_cast<int64_t>(d));
		return sentry_value_new_double(d);
	}
	case Json::Type::String: return sentry_value_new_string(scrub::all(j.as_string()).c_str());
	case Json::Type::Array: {
		sentry_value_t list = sentry_value_new_list();
		for (const Json& item : j.items()) sentry_value_append(list, to_value(item));
		return list;
	}
	case Json::Type::Object: {
		sentry_value_t object = sentry_value_new_object();
		for (const auto& [key, value] : j.members()) {
			// who / where the machine is: never sent
			if (key == "server_name" || key == "ip_address" || key == "email" || key == "username" || key == "environ" || key == "env") continue;
			sentry_value_set_by_key(object, key.c_str(), to_value(value));
		}
		return object;
	}
	}
	return sentry_value_new_null();
}

sentry_value_t scrub_event(sentry_value_t event) {
	char* json = sentry_value_to_json(event);
	if (!json) return event;
	const auto parsed = Json::parse(json);
	sentry_free(json);
	if (!parsed || !parsed->is_object()) return event;
	sentry_value_t clean = to_value(*parsed);
	sentry_value_decref(event);
	return clean;
}

sentry_value_t before_send(sentry_value_t event, sentry_hint_t*, void*) { return scrub_event(event); }

void breadcrumb_hook(const char* category, const char* message) {
	if (!g_active.load()) return;
	sentry_value_t crumb = sentry_value_new_breadcrumb("default", message);
	sentry_value_set_by_key(crumb, "category", sentry_value_new_string(category));
	sentry_add_breadcrumb(crumb);
}

void error_hook(const char* where, const char* what) {
	if (!g_active.load()) return;
	sentry_value_t event = sentry_value_new_event();
	sentry_value_set_by_key(event, "level", sentry_value_new_string("error"));
	sentry_value_t exception = sentry_value_new_exception("caught exception", what);
	sentry_value_set_by_key(exception, "stacktrace", sentry_value_new_stacktrace(nullptr, 0));
	sentry_event_add_exception(event, exception);
	sentry_value_t tags = sentry_value_new_object();
	sentry_value_set_by_key(tags, "where", sentry_value_new_string(where));
	sentry_value_set_by_key(event, "tags", tags);
	sentry_capture_event(event);
}

std::string environment() {
	if (const char* e = std::getenv("ODIN_SENTRY_ENVIRONMENT"); e && *e) return e;
	const std::string v = crash::version();
	return v == "dev" || v.find("dirty") != std::string::npos ? "development" : "production";
}

bool init_locked() {
	if (g_active.load()) return true;
	sentry_options_t* options = sentry_options_new();
	sentry_options_set_dsn(options, ODIN_SENTRY_DSN);
	sentry_options_set_release(options, (std::string("odin-editor@") + crash::version()).c_str());
	sentry_options_set_environment(options, environment().c_str());
	const fs::path db = files::config_dir() / "sentry";
	sentry_options_set_database_path(options, db.string().c_str());
#if defined(ODIN_SENTRY_CRASHPAD)
#ifdef _WIN32
	const fs::path handler = files::executable_dir() / "crashpad_handler.exe";
	sentry_options_set_handler_pathw(options, handler.wstring().c_str());
#else
	const fs::path handler = files::executable_dir() / "crashpad_handler";
	sentry_options_set_handler_path(options, handler.string().c_str());
#endif
#endif
	sentry_options_set_before_send(options, &before_send, nullptr);
	// no on_crash hook: without one, inproc runs before_send on the crash event too, after the SDK
	// added the modules list (their paths scrubbed as well); it runs on sentry's handler thread
	// send_default_pii stays at its default (off)
	sentry_options_set_auto_session_tracking(options, 0);
	sentry_options_set_max_breadcrumbs(options, 100);
	sentry_options_set_debug(options, std::getenv("ODIN_SENTRY_DEBUG") ? 1 : 0);
	// the log is scrubbed as it is written (core/log)
	const fs::path log_file = log::file();
	if (!log_file.empty()) sentry_options_add_attachment(options, log_file.string().c_str());
	if (sentry_init(options) != 0) {
		log::warn("Sentry: cannot start");
		return false;
	}
	sentry_value_t user = sentry_value_new_object();
	sentry_value_set_by_key(user, "id", sentry_value_new_string(privacy::install_id().c_str()));
	sentry_set_user(user);
	sentry_set_tag("process", g_kind.c_str());
	sentry_set_tag("arch", crash::arch());
	sentry_set_tag("commit", crash::commit());
	// what happened before, from the same ring the local report uses
	for (const std::string& line : log::breadcrumbs()) {
		sentry_value_t crumb = sentry_value_new_breadcrumb("default", line.c_str());
		sentry_value_set_by_key(crumb, "category", sentry_value_new_string("earlier"));
		sentry_add_breadcrumb(crumb);
	}
	g_active.store(true);
	log::set_breadcrumb_hook(&breadcrumb_hook);
	crash::set_error_hook(&error_hook);
	log::info(std::format("Sentry: on ({} backend, {})", backend(), environment()));
	return true;
}

void close_locked() {
	if (!g_active.exchange(false)) return;
	log::set_breadcrumb_hook(nullptr);
	crash::set_error_hook(nullptr);
	sentry_close();
}

} // namespace

bool available() { return std::string_view(ODIN_SENTRY_DSN).size() > 0; }

const char* backend() {
#if defined(ODIN_SENTRY_BACKEND_NAME)
	return ODIN_SENTRY_BACKEND_NAME;
#else
	return "inproc";
#endif
}

// ODIN_NO_CRASH_UPLOAD=1: nothing leaves this process (CI and test runs of a build with a DSN: their
// deliberate crashes are not the users')
static bool upload_blocked() {
	const char* v = std::getenv("ODIN_NO_CRASH_UPLOAD");
	return v && *v && std::string_view(v) != "0";
}

bool start(const char* kind) {
	if (!available()) return false;
	g_kind = kind ? kind : "editor";
	if (upload_blocked() || !privacy::load().send_crash_reports) return false;
	std::lock_guard lock(g_mutex);
	return init_locked();
}

bool active() { return g_active.load(); }

void stop() {
	std::lock_guard lock(g_mutex);
	close_locked();
}

void consent_changed(bool on) {
	std::lock_guard lock(g_mutex);
	if (on && !upload_blocked()) init_locked();
	else close_locked();
}

bool send_report(const fs::path& report, std::string& error) {
	if (!available()) {
		error = "this build of Odin has no crash-report server";
		return false;
	}
	if (upload_blocked()) {
		error = "crash reports are not sent from this run (ODIN_NO_CRASH_UPLOAD)";
		return false;
	}
	const std::string text = scrub::all(crash::read_report(report));
	if (text.empty()) {
		error = "the report cannot be read";
		return false;
	}
	std::lock_guard lock(g_mutex);
	const bool was_active = g_active.load();
	if (!init_locked()) {
		error = "Sentry cannot start";
		return false;
	}
	const std::string what = crash::summary(text);
	sentry_value_t event = sentry_value_new_message_event(SENTRY_LEVEL_FATAL, "crash", ("Odin closed unexpectedly: " + what).c_str());
	sentry_value_t tags = sentry_value_new_object();
	sentry_value_set_by_key(tags, "source", sentry_value_new_string("local-report"));
	sentry_value_set_by_key(event, "tags", tags);
	sentry_scope_t* scope = sentry_local_scope_new();
	sentry_scope_attach_bytes(scope, text.data(), text.size(), report.filename().string().c_str());
	sentry_scope_capture_event(scope, event, nullptr);
	sentry_flush(5000);
	if (!was_active) close_locked();
	return true;
}

bool send_hang(const fs::path& report) {
	if (!g_active.load()) return false;
	const std::string text = scrub::all(crash::read_report(report));
	if (text.empty()) return false;
	// the first frame of the editor's own code with a symbol names the issue (the waits under it are
	// the system's): "#3 0x... odin-editor + 0x1234 ed::Team::save() + 52"
	std::string where;
	const size_t stack = text.find("UI thread stack");
	size_t at = stack == std::string::npos ? std::string::npos : text.find('\n', stack);
	while (at != std::string::npos && where.empty()) {
		const size_t nl = text.find('\n', at + 1);
		const std::string line = text.substr(at + 1, nl == std::string::npos ? std::string::npos : nl - at - 1);
		at = nl;
		if (line.empty() || line[0] == '-') continue;
		if (line[0] != '#') break;
		const size_t module = line.find("odin-editor");
		const size_t offset = module == std::string::npos ? std::string::npos : line.find(" + 0x", module);
		if (offset == std::string::npos) continue;
		const size_t space = line.find(' ', offset + 5);
		if (space != std::string::npos && space + 1 < line.size()) where = line.substr(space + 1);
	}
	std::lock_guard lock(g_mutex);
	if (!g_active.load()) return false;
	sentry_value_t event = sentry_value_new_message_event(SENTRY_LEVEL_ERROR, "hang",
		("Odin not responding" + (where.empty() ? std::string() : ": " + where.substr(0, 160))).c_str());
	sentry_value_t tags = sentry_value_new_object();
	sentry_value_set_by_key(tags, "source", sentry_value_new_string("hang-watchdog"));
	sentry_value_set_by_key(event, "tags", tags);
	sentry_scope_t* scope = sentry_local_scope_new();
	sentry_scope_attach_bytes(scope, text.data(), text.size(), report.filename().string().c_str());
	sentry_scope_capture_event(scope, event, nullptr);
	sentry_flush(5000);
	return true;
}

#else // no Sentry in this build: nothing is ever sent

bool available() { return false; }
const char* backend() { return "none"; }
bool start(const char*) { return false; }
bool active() { return false; }
bool send_hang(const std::filesystem::path&) { return false; }
void stop() {}
void consent_changed(bool) {}
bool send_report(const std::filesystem::path&, std::string& error) {
	error = "this build of Odin has no crash-report server (no Sentry DSN was given when it was built)";
	return false;
}

#endif

void start_process(const char* kind, const char* log_name) {
	crash::install(kind);
	log::init(log_name ? files::config_dir() / "logs" : fs::path(), log_name ? log_name : "");
	log::info(std::format("{} started: odin-editor {} (commit {}), {}, {}, pid {}", kind, crash::version(), crash::commit(),
		crash::os_description(), crash::arch(), current_pid()));
	start(kind);
}

void end_process() {
	log::info("exiting");
	stop();
	log::shutdown();
}

} // namespace ed::crash_upload
