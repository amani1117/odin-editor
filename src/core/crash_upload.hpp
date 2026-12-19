// Crash reports sent to Sentry: on by default, opt-out. Compiled in only when the build was given a
// DSN (-DODIN_SENTRY_DSN=... or the environment variable at configure time, docs/crash-reporting.md);
// an open-source build has none and everything here does nothing. With a DSN, every crash is sent
// unless the user turns "Send crash reports automatically" off (core/privacy, Settings › Privacy);
// a report sent by hand from the crash sheet goes either way.
//
// What an event carries: the release (odin-editor@<version>), the environment, an anonymous install
// id (core/privacy), OS / arch / GPU, the breadcrumbs and the log (core/log: scrubbed), the stack.
// before_send scrubs every string of the event again (core/scrub) and drops the host name and IP.
#pragma once

#include <filesystem>
#include <string>

namespace ed::crash_upload {

// a DSN was compiled in (the Sentry SDK is linked)
bool available();
// "crashpad", "breakpad", "inproc", or "none" when not available
const char* backend();
// starts Sentry when available and the user agreed (privacy.json); `kind`: "editor", "server", "daemon"
bool start(const char* kind);
bool active();
// flushes and stops (at exit)
void stop();
// sends one local crash report (crash::read_report text attached) — the user asked for it, so
// with or without the automatic consent; false (and why) when it cannot
bool send_report(const std::filesystem::path& report, std::string& error);
// a hang report (crash::watch_ui): sent only with the automatic consent (Sentry running)
bool send_hang(const std::filesystem::path& report);
// the consent changed in Settings: starts or stops Sentry for this process
void consent_changed(bool on);

// What every process (the editor, the remote server, the daemon) does first: the crash handler
// (core/crash), the log (core/log: <config>/logs/<log_name>.log; nullptr: the in-memory ring only),
// a first line naming the version / OS / arch, then Sentry when available and agreed to.
void start_process(const char* kind, const char* log_name);
// the last line, Sentry flushed, the log closed
void end_process();

} // namespace ed::crash_upload
