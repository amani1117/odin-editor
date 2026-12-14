// Local crash reports, always on, nothing sent: when the editor, the remote server or the daemon
// dies (a signal on macOS / Linux, an unhandled SEH exception on Windows, std::terminate, a fatal
// Raven / Vulkan error) a text report goes to <config>/logs/crashes/<time>_<kind>_<pid>.txt: what
// happened, the stack (symbols when the binary has them; module + offset always, for atos /
// addr2line), the version and commit, OS / arch / GPU, the breadcrumbs and the last log lines
// (core/log: already scrubbed). Windows also writes a minidump beside it (<same name>.dmp).
//
// The next editor launch shows the newest unseen editor report (app/crash_sheet); "Help: Report a
// Problem…" zips the logs and the latest reports into Downloads (make_bundle). Sending to Sentry is
// separate and opt-in (core/crash_upload).
//
// The handler writes with write() / WriteFile into a buffer prepared at install: no allocation
// for the report's text; symbol lookup (dladdr, DbgHelp) is best effort, guarded by an alarm on
// POSIX so a stuck lookup still ends the process. C++ names are demangled when the report is
// read (read_report), not in the handler.
#pragma once

#include "core/log.hpp"

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace ed::crash {

// first thing in main(): `kind` is "editor", "server" or "daemon"
void install(const char* kind);
bool installed();
// the Vulkan device (after Rinit), for the reports
void set_gpu(std::string_view gpu);
// a fatal Raven / Vulkan error the process may not survive: logged and reported (no crash here)
void note_fatal(std::string_view what);

const char* version(); // "v0.9.0-12-gabc1234-dirty" (git describe at configure time) or "dev"
const char* commit();  // "abc1234" or "unknown"
const char* arch();    // "arm64", "x86_64"
std::string os_description(); // "macOS 26.1 (Darwin 27.0.0)", "Ubuntu 24.04.1 LTS (Linux 6.8.0)", "Windows 10.0.26100"
std::filesystem::path crashes_dir(); // <config>/logs/crashes

// --- the report's text (no allocation: the handler uses it; the tests too) -----------------
class Writer {
public:
	Writer(log::Sink sink, void* context) : sink_(sink), context_(context) {}
	~Writer() { flush(); }
	Writer(const Writer&) = delete;
	Writer& operator=(const Writer&) = delete;
	Writer& str(const char* text);
	Writer& str(const char* text, size_t size);
	Writer& ch(char c);
	Writer& dec(int64_t value);
	Writer& hex(uint64_t value, int min_digits = 1); // "0x" + digits
	Writer& pad(size_t column);                       // spaces up to the column of the current line
	void flush();

private:
	log::Sink sink_;
	void* context_;
	char buffer_[1024];
	size_t size_ = 0;
	size_t column_ = 0;
};

struct Fault {
	const char* reason = "";  // "SIGSEGV (segmentation fault)", "EXCEPTION_ACCESS_VIOLATION", "std::terminate"
	const char* detail = "";  // "write at 0x10", "uncaught std::runtime_error: ..."
	uint64_t address = 0;     // the faulting address (has_address)
	bool has_address = false;
	int64_t unix_seconds = 0;
	long pid = 0;
	unsigned thread = 0;      // log::thread_number() of the thread that died
};

struct Frame {
	uint64_t pc = 0;
	const char* module = nullptr;  // its file ("~/..." when under the home folder)
	uint64_t module_base = 0;
	const char* symbol = nullptr;  // as the binary names it (mangled)
	uint64_t symbol_offset = 0;
};

// what the process is (set by install; the tests set it with set_static)
struct StaticInfo {
	const char* kind = "";
	const char* version = "";
	const char* commit = "";
	const char* os = "";
	const char* arch = "";
	const char* gpu = "";
	const char* executable = "";
	int64_t started = 0; // unix seconds
};
void set_static(const StaticInfo& info);

void write_header(Writer& out, const Fault& fault);
void write_frame(Writer& out, int index, const Frame& frame);
void write_tail(Writer& out, int log_lines = 80); // breadcrumbs, then the log's last lines
// "2026-12-07_10-11-12_editor_1234.txt" (UTC), into `out` (terminated)
void report_name(char* out, size_t size, int64_t unix_seconds, const char* kind, long pid);
// "2026-12-07 10:11:12" (UTC)
void utc_text(char* out, size_t size, int64_t unix_seconds);

// --- after the crash ---------------------------------------------------------------------
struct Report {
	std::filesystem::path path;
	std::string kind; // "editor", "server", "daemon"
	std::string when; // "2026-12-07 10:11:12 UTC"
};
// newest first
std::vector<Report> reports();
// the newest report of `kind` not shown yet (then marked as shown)
std::optional<Report> take_unseen(const char* kind = "editor");
// the report's text, C++ names demangled
std::string read_report(const std::filesystem::path& path);
std::string demangle_text(std::string_view text);
// the first line naming what happened ("SIGSEGV (segmentation fault) at 0x0")
std::string summary(std::string_view report_text);

// --- Help: Report a Problem… ---------------------------------------------------------------
// a zip of the logs (scrubbed) and the latest crash reports, with a README of what is in it
bool make_bundle(const std::filesystem::path& zip, std::string& error);
std::filesystem::path downloads_dir();
// the files make_bundle puts in, as (name in the zip, contents)
std::vector<std::pair<std::string, std::string>> bundle_entries();
// a zip of stored (uncompressed) entries
std::string zip_store(const std::vector<std::pair<std::string, std::string>>& entries);
uint32_t crc32(std::string_view data);

// --- not fatal ----------------------------------------------------------------------------
// an exception caught where it would have ended a background thread: logged, and given to the
// hook (Sentry, with consent); at most a few per process
void report_exception(std::string_view where, std::string_view what);
// runs fn; an exception it throws is reported as above ("<type>: <what>", where it happened) and
// the editor goes on instead of ending: the boundaries of the editor's code (commands, posted UI
// tasks, timers, workers, main)
void guarded(std::string_view where, const std::function<void()>& fn);
// "std::length_error: basic_string" (the type demangled where the platform can)
std::string exception_text(const std::exception& e);
using ErrorHook = void (*)(const char* where, const char* what);
void set_error_hook(ErrorHook hook);

// the deliberate crash of `--crash-test[=how]` / EDITOR_RUN "debug:crash": "segv", "abort",
// "terminate" (an uncaught exception). Only with ODIN_ALLOW_CRASH_TEST=1 (else it exits with 2,
// no crash); ODIN_CRASH_TEST_QUIET=1 ends the process with _exit() once the report is written, so
// the system's crash reporter stays out of it (tests)
bool crash_test_allowed();
[[noreturn]] void crash_now(std::string_view how = "segv");

// --- the UI thread not answering ---------------------------------------------------------
// watch_ui(): called once on the UI thread. The UI thread calls ui_beat() (a repeating timer); a
// watchdog thread that sees no beat for `seconds` captures the UI thread's stack, writes it to
// <crashes>/<time>_hang_<pid>.txt (once per stall) and hands the file to `on_hang` (on the
// watchdog thread). A native modal (file dialog, message box) holds the thread on purpose: a
// UiWait around it pauses the watch. The machine's sleep is not a stall.
void watch_ui(double seconds, std::function<void(const std::filesystem::path&)> on_hang);
void ui_beat();
void stop_watch_ui();
struct UiWait {
	UiWait();
	~UiWait();
	UiWait(const UiWait&) = delete;
	UiWait& operator=(const UiWait&) = delete;
};

} // namespace ed::crash
