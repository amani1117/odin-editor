// Crash reports and logs (docs/crash-reporting.md): the scrubber (core/scrub), the log's lines and
// rotation (core/log), the crash report's text, its name and the "unseen" marker (core/crash), the
// zip of "Help: Report a Problem…" and the consent file (core/privacy). The deliberate crash
// itself is checked end to end by the `crash_end_to_end` test (a child process).
#include "core/crash.hpp"
#include "core/crash_upload.hpp"
#include "core/files.hpp"
#include "core/log.hpp"
#include "core/privacy.hpp"
#include "core/scrub.hpp"

#include <functional>
#include <stdexcept>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <string>

namespace fs = std::filesystem;

namespace {

int g_failures = 0;
int g_checks = 0;

#define CHECK(condition)                                                    \
	do {                                                                    \
		++g_checks;                                                         \
		if (!(condition)) {                                                 \
			++g_failures;                                                   \
			std::printf("FAILED %s:%d: %s\n", __FILE__, __LINE__, #condition); \
		}                                                                   \
	} while (0)

#define CHECK_EQ(a, b)                                                                                        \
	do {                                                                                                      \
		++g_checks;                                                                                           \
		const std::string va = (a), vb = (b);                                                                 \
		if (va != vb) {                                                                                       \
			++g_failures;                                                                                     \
			std::printf("FAILED %s:%d: %s\n  got:      %s\n  expected: %s\n", __FILE__, __LINE__, #a, va.c_str(), vb.c_str()); \
		}                                                                                                     \
	} while (0)

bool contains(const std::string& text, const std::string& part) { return text.find(part) != std::string::npos; }

void set_env(const char* name, const std::string& value) {
#ifdef _WIN32
	_putenv_s(name, value.c_str());
#else
	setenv(name, value.c_str(), 1);
#endif
}

void test_scrub_paths() {
	using ed::scrub::paths;
	CHECK_EQ(paths("/Users/alice/dev/app/main.cpp", "/Users/alice"), "~/dev/app/main.cpp");
	CHECK_EQ(paths("open /Users/alice", "/Users/alice"), "open ~");
	// another user's home, or no home given: the generic forms
	CHECK_EQ(paths("at /Users/bob/x.txt and /home/carol/y", ""), "at ~/x.txt and ~/y");
	CHECK_EQ(paths("C:\\Users\\Dave\\AppData\\odin", ""), "~\\AppData\\odin");
	CHECK_EQ(paths("c:/users/dave/AppData", ""), "~/AppData");
	// a longer name is not the home's prefix
	CHECK_EQ(paths("/Users/alicex/f", "/Users/alice"), "~/f"); // generic form still applies
	CHECK_EQ(paths("/opt/home/x", ""), "/opt/home/x");
	CHECK_EQ(paths("/Users/Shared/x", ""), "/Users/Shared/x");
	CHECK_EQ(paths("file:///Users/alice/a b", "/Users/alice"), "file://~/a b");
	CHECK_EQ(paths("nothing here", "/Users/alice"), "nothing here");
}

void test_scrub_secrets() {
	using ed::scrub::secrets;
	CHECK_EQ(secrets("token glpat-AbCdEfGhIjKlMnOpQrSt here"), "token glpat-[redacted] here");
	CHECK_EQ(secrets("ghp_0123456789abcdefABCDEF0123456789abcd"), "ghp_[redacted]");
	CHECK_EQ(secrets("github_pat_11ABCDEFG0123456789_abcdefghijklmnop"), "github_pat_[redacted]");
	CHECK_EQ(secrets("key=sk-ant-api03-AbCdEf0123456789-xyz_ABC"), "key=sk-ant-[redacted]");
	CHECK_EQ(secrets("OPENAI sk-proj0123456789abcdefghijklmnop"), "OPENAI sk-[redacted]");
	CHECK_EQ(secrets("aws AKIAIOSFODNN7EXAMPLE1 end"), "aws AKIA[redacted] end");
	CHECK_EQ(secrets("jwt eyJhbGciOiJIUzI1NiJ9.eyJzdWIiOiIxMjM0In0.abc123def456"), "jwt eyJ[redacted]");
	CHECK_EQ(secrets("Authorization: Bearer abcdef0123456789"), "Authorization: [redacted]");
	CHECK_EQ(secrets("curl -H 'X: Bearer abcdef0123456789'"), "curl -H 'X: Bearer [redacted]'");
	CHECK_EQ(secrets("GITLAB_TOKEN=abc123secret other=1"), "GITLAB_TOKEN=[redacted] other=1");
	CHECK_EQ(secrets("{\"password\": \"hunter2\", \"user\": 1}"), "{\"password\": \"[redacted]\", \"user\": 1}");
	CHECK_EQ(secrets("https://x.io/cb?access_token=zzz&page=2"), "https://x.io/cb?access_token=[redacted]&page=2");
	// e-mails
	CHECK_EQ(secrets("by alice.smith+odin@example.co.uk."), "by <email>.");
	CHECK_EQ(secrets("git@github.com:org/repo.git"), "<email>:org/repo.git");
	// what is not a secret stays
	CHECK_EQ(secrets("odin-editor@v0.9.0-12-gabc1234"), "odin-editor@v0.9.0-12-gabc1234");
	CHECK_EQ(secrets("tokens=1200 max_tokens: 100"), "tokens=1200 max_tokens: 100");
	CHECK_EQ(secrets("sk-short"), "sk-short");
	CHECK_EQ(secrets("a task-ghp_x"), "a task-ghp_x");
	CHECK_EQ(secrets("auth: true"), "auth: true");
	// both
	CHECK_EQ(ed::scrub::all("/Users/alice/.config with ghp_0123456789abcdefABCDEF01 by a@b.io", "/Users/alice"),
		"~/.config with ghp_[redacted] by <email>");
}

void test_log_lines_and_rotation(const fs::path& dir) {
	const std::string line = ed::log::format_line(ed::log::Level::Warn, 1765102272345, 3, "two\nlines ");
	CHECK(contains(line, ".345 WARN  t3 two lines"));
	CHECK(line.back() == 's');
	// rotation: odin.log -> .1 -> .2, the oldest dropped
	const fs::path f = dir / "rot.log";
	ed::files::write(f, "A");
	ed::files::write(fs::path(f.string() + ".1"), "B");
	ed::files::write(fs::path(f.string() + ".2"), "C");
	ed::log::rotate(f, 2);
	std::string t;
	CHECK(!fs::exists(f));
	CHECK(ed::files::read(fs::path(f.string() + ".1"), t) && t == "A");
	CHECK(ed::files::read(fs::path(f.string() + ".2"), t) && t == "B");
	CHECK(!fs::exists(fs::path(f.string() + ".3")));
	// a small cap: the file rotates as lines are written, never far past the cap
	ed::log::init(dir, "capped", 600, 2);
	for (int i = 0; i < 40; ++i) ed::log::info("line number " + std::to_string(i) + " with ghp_0123456789abcdefABCDEF01 at " + ed::scrub::home() + "/x");
	ed::log::shutdown();
	std::error_code error;
	CHECK(fs::file_size(dir / "capped.log", error) <= 600);
	CHECK(fs::exists(dir / "capped.log.1"));
	CHECK(fs::exists(dir / "capped.log.2"));
	CHECK(!fs::exists(dir / "capped.log.3"));
	std::string text;
	ed::files::read(dir / "capped.log", text);
	CHECK(contains(text, "line number 39"));
	CHECK(contains(text, "ghp_[redacted]"));
	CHECK(!contains(text, "ghp_0123"));
	CHECK(contains(text, "at ~/x"));
	// the ring keeps the last lines in memory
	const auto tail = ed::log::tail(3);
	CHECK(tail.size() == 3 && contains(tail.back(), "line number 39"));
}

struct Text {
	std::string s;
};
void sink(const char* t, size_t n, void* c) { static_cast<Text*>(c)->s.append(t, n); }

void test_report_format() {
	ed::crash::StaticInfo info;
	info.kind = "editor";
	info.version = "v1.2.3-4-gabc";
	info.commit = "abc1234def56";
	info.os = "macOS 26.1 (Darwin 27.0.0)";
	info.arch = "arm64";
	info.gpu = "Apple M2 Pro";
	info.executable = "~/Applications/Odin.app/Contents/MacOS/odin-editor";
	info.started = 1765102000;
	ed::crash::set_static(info);
	ed::log::breadcrumb("command", "palette.commands");
	ed::log::breadcrumb("panel", "Settings");
	ed::log::info("before the crash");
	Text out;
	{
		ed::crash::Writer w(sink, &out);
		ed::crash::Fault fault;
		fault.reason = "SIGSEGV (segmentation fault)";
		fault.address = 0x10;
		fault.has_address = true;
		fault.unix_seconds = 1765102272; // 2025-12-07 10:11:12 UTC
		fault.pid = 4242;
		fault.thread = 1;
		ed::crash::write_header(w, fault);
		ed::crash::Frame f;
		f.pc = 0x100001234;
		f.module = "/Users/alice/bin/odin-editor";
		f.module_base = 0x100000000;
		f.symbol = "_ZN2ed5crash9crash_nowESt17basic_string_viewIcSt11char_traitsIcEE";
		f.symbol_offset = 12;
		ed::crash::write_frame(w, 0, f);
		ed::crash::write_tail(w);
	}
	const std::string& r = out.s;
	CHECK(contains(r, "What:        SIGSEGV (segmentation fault) at 0x10\n"));
	CHECK(contains(r, "Process:     editor (pid 4242, thread t1)"));
	CHECK(contains(r, "Time:        2025-12-07 10:11:12 UTC (up 0h 4m 32s)"));
	CHECK(contains(r, "Version:     odin-editor v1.2.3-4-gabc (commit abc1234def56)"));
	CHECK(contains(r, "OS:          macOS 26.1"));
	CHECK(contains(r, "GPU:         Apple M2 Pro"));
	CHECK(contains(r, "#0   0x0000000100001234  odin-editor + 0x1234  _ZN2ed5crash9crash_now"));
	CHECK(!contains(r, "/Users/alice")); // module named by its file name only
	CHECK(contains(r, "command: palette.commands"));
	CHECK(contains(r, "panel: Settings"));
	CHECK(contains(r, "before the crash"));
	CHECK(contains(r, "(end of report)"));
	CHECK_EQ(ed::crash::summary(r), "SIGSEGV (segmentation fault) at 0x10");
	// names demangled when read
	const std::string d = ed::crash::demangle_text(r);
#if __has_include(<cxxabi.h>)
	CHECK(contains(d, "ed::crash::crash_now("));
#endif
	char name[128];
	ed::crash::report_name(name, sizeof(name), 1765102272, "server", 77);
	CHECK_EQ(name, "2025-12-07_10-11-12_server_77.txt");
	char when[32];
	ed::crash::utc_text(when, sizeof(when), 0);
	CHECK_EQ(when, "1970-01-01 00:00:00");
	ed::crash::utc_text(when, sizeof(when), 951782400); // a leap day
	CHECK_EQ(when, "2000-02-29 00:00:00");
}

void test_unseen_and_bundle() {
	const fs::path dir = ed::crash::crashes_dir();
	std::error_code error;
	fs::create_directories(dir, error);
	CHECK(!ed::crash::take_unseen("editor"));
	ed::files::write(dir / "2025-12-07_10-11-12_editor_1.txt", "Odin crash report\nWhat:        SIGSEGV (segmentation fault)\n");
	ed::files::write(dir / "2025-12-07_10-11-13_daemon_2.txt", "Odin crash report\nWhat:        SIGABRT (abort)\n");
	const auto first = ed::crash::take_unseen("editor");
	CHECK(first && first->path.filename() == "2025-12-07_10-11-12_editor_1.txt");
	CHECK(first && first->when == "2025-12-07 10:11:12 UTC");
	CHECK(!ed::crash::take_unseen("editor")); // shown once
	ed::files::write(dir / "2025-12-08_09-00-00_editor_3.txt", "What:        EXCEPTION_ACCESS_VIOLATION\n");
	const auto second = ed::crash::take_unseen("editor");
	CHECK(second && second->path.filename() == "2025-12-08_09-00-00_editor_3.txt");
	CHECK(ed::crash::reports().size() == 3);
	CHECK(ed::crash::reports().front().kind == "editor"); // newest first
	// the bundle: README, the logs scrubbed, the reports; a valid zip (stored entries)
	const fs::path logs = ed::files::config_dir() / "logs";
	ed::files::write(logs / "odin.log", "x glpat-AbCdEfGhIjKlMnOpQrSt at /home/someone/p by me@corp.example\n");
	ed::files::write(logs / "activity.log", "prompt text must not travel\n");
	const auto entries = ed::crash::bundle_entries();
	bool readme = false, log = false, activity = false, report = false;
	for (const auto& [name, data] : entries) {
		if (name == "README.txt") readme = contains(data, "No prompt");
		if (name == "logs/odin.log") log = data == "x glpat-[redacted] at ~/p by <email>\n";
		if (name.find("activity") != std::string::npos) activity = true;
		if (name == "crashes/2025-12-08_09-00-00_editor_3.txt") report = true;
	}
	CHECK(readme);
	CHECK(log);
	CHECK(!activity);
	CHECK(report);
	const fs::path zip = ed::files::config_dir() / "bundle.zip";
	std::string zerror;
	CHECK(ed::crash::make_bundle(zip, zerror));
	std::string bytes;
	CHECK(ed::files::read(zip, bytes) && bytes.size() > 22);
	CHECK(bytes.substr(0, 4) == std::string("PK\x03\x04", 4));
	CHECK(bytes.substr(bytes.size() - 22, 4) == std::string("PK\x05\x06", 4));
	CHECK(ed::crash::crc32("123456789") == 0xCBF43926u); // the standard check value
}

void test_privacy() {
	ed::privacy::Settings s = ed::privacy::load();
	CHECK(s.send_crash_reports); // on by default
	CHECK(!s.chosen);
	CHECK(!s.asked);
	// an older file (the opt-in days): its false was the default, not a choice, so on
	CHECK(ed::files::write(ed::privacy::file(), "{\"send_crash_reports\": false, \"asked\": true}\n"));
	CHECK(ed::privacy::load().send_crash_reports);
	// the user turned it off in Settings: off
	s.send_crash_reports = false;
	s.chosen = true;
	CHECK(ed::privacy::save(s));
	CHECK(!ed::privacy::load().send_crash_reports);
	s.chosen = false;
	CHECK(ed::files::write(ed::privacy::file(), "{}\n"));
	const std::string id = ed::privacy::install_id();
	CHECK(id.size() == 36 && id[14] == '4' && id[8] == '-');
	CHECK(ed::privacy::install_id() == id); // kept
	CHECK(ed::privacy::new_uuid() != id);
	s = ed::privacy::load();
	s.send_crash_reports = true;
	CHECK(ed::privacy::save(s));
	CHECK(ed::privacy::load().send_crash_reports);
	// a test build has no DSN: nothing can start or be sent
	CHECK(!ed::crash_upload::available());
	CHECK(!ed::crash_upload::start("editor"));
	std::string error;
	CHECK(!ed::crash_upload::send_report("x.txt", error) && !error.empty());
}

} // namespace

// an exception at one of the editor's boundaries: reported with its type and where, the caller goes on
static std::string g_hook_where, g_hook_what;
static void test_guarded() {
	ed::crash::set_error_hook([](const char* where, const char* what) {
		g_hook_where = where;
		g_hook_what = what;
	});
	bool after = false;
	ed::crash::guarded("command test.cmd", [] { throw std::length_error("basic_string"); });
	after = true;
	CHECK(after);
	CHECK(g_hook_where == "command test.cmd");
	CHECK(g_hook_what.find("length_error") != std::string::npos && g_hook_what.find("basic_string") != std::string::npos);
	ed::crash::guarded("timer", [] { throw 42; });
	CHECK(g_hook_where == "timer" && g_hook_what == "an exception of an unknown type");
	ed::crash::guarded("UI task", std::function<void()>{}); // empty: nothing
	ed::crash::set_error_hook(nullptr);
}

int main() {
	// a home of its own: nothing here touches the real configuration
	const fs::path root = fs::temp_directory_path() / ("odin-crash-test-" + std::to_string(std::rand() % 100000));
	std::error_code error;
	fs::remove_all(root, error);
	fs::create_directories(root / "home", error);
	set_env("HOME", (root / "home").string());
	set_env("XDG_CONFIG_HOME", (root / "home" / ".config").string());
	set_env("APPDATA", (root / "home" / "AppData").string());
	ed::scrub::set_home((root / "home").string());

	test_scrub_paths();
	test_guarded();
	test_scrub_secrets();
	test_log_lines_and_rotation(root);
	test_report_format();
	test_unseen_and_bundle();
	test_privacy();

	fs::remove_all(root, error);
	std::printf("%d checks, %d failures\n", g_checks, g_failures);
	return g_failures == 0 ? 0 : 1;
}
