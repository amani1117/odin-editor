#include "app/crash_sheet.hpp"

#include <chrono>
#include <thread>

#include "app/editor_app.hpp"
#include "app/layout.hpp"
#include "app/settings_modal.hpp"
#include "core/crash_upload.hpp"
#include "core/files.hpp"
#include "core/log.hpp"
#include "core/modal_panel.hpp"
#include "core/privacy.hpp"
#include "core/raven.hpp"
#include "core/scrub.hpp"
#include "core/toast.hpp"
#include "editor/document_manager.hpp"

#include <cstdio>
#include <ctime>
#include <format>

namespace ed {

namespace {

enum Button { kView, kCopy, kFolder, kSend };

std::string bundle_name() {
	const std::time_t now = std::time(nullptr);
	std::tm t{};
#ifdef _WIN32
	localtime_s(&t, &now);
#else
	localtime_r(&now, &t);
#endif
	return std::format("odin-problem-report-{:04}{:02}{:02}-{:02}{:02}{:02}.zip", t.tm_year + 1900, t.tm_mon + 1, t.tm_mday, t.tm_hour, t.tm_min,
		t.tm_sec);
}

} // namespace

CrashSheet::CrashSheet(EditorApp& app) : Module(app) {}
CrashSheet::~CrashSheet() { *alive_ = false; }

void CrashSheet::init() {
	CommandRegistry& c = app_.commands();
	c.add("help.report_problem", "Help: Report a Problem\xE2\x80\xA6 (logs and crash reports in a zip)", "", [this] { report_problem(); });
	c.add("help.crash_reports", "Help: Open the Crash Reports Folder", "", [] {
		std::error_code error;
		fs::create_directories(crash::crashes_dir(), error);
		Ropen_url(files::generic(crash::crashes_dir()).c_str());
	});
	c.add("help.last_crash", "Help: Show the Last Crash Report", "", [this] {
		for (const crash::Report& r : crash::reports())
			if (r.kind == "editor") return show(r);
		app_.toast().show(Toast::Kind::Info, "No crash report: Odin has not crashed here.");
	});
	// hidden (no title), and only with ODIN_ALLOW_CRASH_TEST=1: a deliberate crash to see the report
	// end to end (EDITOR_RUN="debug:crash")
	if (crash::crash_test_allowed()) {
		c.add("debug:crash", "", "", [] { crash::crash_now("segv"); });
		c.add("debug:crash-abort", "", "", [] { crash::crash_now("abort"); });
		c.add("debug:crash-terminate", "", "", [] { crash::crash_now("terminate"); });
		// the UI thread held for 14 s: the hang watchdog writes a report (and goes on)
		c.add("debug:hang", "", "", [] { std::this_thread::sleep_for(std::chrono::seconds(14)); });
	}
	c.add("debug:crash-sheet-send", "", "", [this] { // the sheet's Send Report (tests)
		if (!report_.path.empty()) send();
	});
	c.add("debug:worker-exception", "", "", [] { run_async([] { throw std::runtime_error("a deliberate exception on a worker thread"); }); });
}

void CrashSheet::after_start() {
	if (const auto report = crash::take_unseen("editor")) show(*report);
	// builds with Sentry: once, the notice (crash reports are sent unless turned off in Settings › Privacy)
	if (crash_upload::available()) {
		privacy::Settings settings = privacy::load();
		if (!settings.asked) {
			settings.asked = true;
			privacy::save(settings);
			app_.toast().show(Toast::Kind::Info, "Odin sends crash reports (scrubbed: no file contents, paths or names) so crashes get fixed. Turn it off in Settings \xE2\x80\xBA Privacy.", "Privacy Settings\xE2\x80\xA6",
				[this] { app_.layout().open_settings(SettingsModal::kPrivacySection); }, 15.0);
		}
	}
}

bool CrashSheet::build() {
	if (modal_) return root_ != R_INVALID_ID;
	const Rid find_bar = app_.widget("findwidget");
	const Rid overlay = find_bar != R_INVALID_ID ? Rwidget_get_parent(find_bar) : R_INVALID_ID;
	if (overlay == R_INVALID_ID) return false;
	modal_ = std::make_unique<ModalPanel>(overlay, files::generic(app_.ui_dir()), "Crash report", "bug", "crash.content");
	modal_->set_size_policy("crash", 0.46f, 0.34f);
	root_ = Rwidget_create_from_xml_file(files::generic(app_.ui_dir() / "panels" / "crash_sheet.xml").c_str());
	if (root_ == R_INVALID_ID) return false;
	Rwidget_add_child(modal_->content(), root_);
	Rslot_set_fill(root_, 1.0f);
	const char* names[] = { "crash.view", "crash.copy", "crash.folder", "crash.send" };
	for (int i = 0; i < 4; ++i) {
		const Rid b = find_widget(root_, names[i]);
		if (b == R_INVALID_ID) continue;
		Rwidget_set_user_handle(b, reinterpret_cast<void*>(static_cast<uintptr_t>(i)));
		Rbutton_set_clicked_callback(b, &CrashSheet::on_button, this);
	}
	return true;
}

void CrashSheet::show(const crash::Report& report) {
	if (!build()) return;
	report_ = report;
	text_ = crash::read_report(report.path);
	// the names demangled once, so the file opened in a tab reads the same
	{
		std::string raw;
		if (files::read(report.path, raw) && raw != text_) files::write(report.path, text_);
	}
	const std::string what = crash::summary(text_);
	set_text(find_widget(root_, "crash.what"), what.empty() ? "The report says what happened." : what);
	set_text(find_widget(root_, "crash.when"), std::format("{} · {}", report.when, scrub::paths(report.path.string())));
	const Rid send = find_widget(root_, "crash.send");
	if (crash_upload::available()) {
		set_text(send, "Send Report");
		Rwidget_set_tooltip(send, "Send this report to the Odin developers (Sentry), once");
	} else {
		set_text(send, "Save for Sending\xE2\x80\xA6");
		Rwidget_set_tooltip(send, "This build sends nothing: a zip of the report and the logs goes to Downloads, to send by hand");
	}
	modal_->open();
	log::info("crash sheet shown for " + report.path.filename().string());
	std::fprintf(stderr, "crash-sheet: shown %s\n", report.path.filename().string().c_str());
}

void CrashSheet::on_button(Rid button, void* user_data) {
	auto* self = static_cast<CrashSheet*>(user_data);
	switch (static_cast<int>(reinterpret_cast<uintptr_t>(Rwidget_get_user_handle(button)))) {
	case kView:
		self->modal_->close();
		self->app_.docs().open(self->report_.path);
		break;
	case kCopy:
		Rclipboard_set_text(self->text_.c_str());
		self->app_.toast().show(Toast::Kind::Info, "The crash report was copied.");
		break;
	case kFolder: Ropen_url(files::generic(crash::crashes_dir()).c_str()); break;
	case kSend: self->send(); break;
	default: break;
	}
}

void CrashSheet::send() {
	if (!crash_upload::available()) {
		modal_->close();
		report_problem();
		return;
	}
	const fs::path path = report_.path;
	app_.toast().show(Toast::Kind::Info, "Sending the crash report\xE2\x80\xA6");
	modal_->close();
	run_async_slow([this, path, alive = std::weak_ptr<bool>(alive_)] {
		std::string error;
		const bool ok = crash_upload::send_report(path, error);
		post_ui([this, ok, error, alive] {
			if (const auto a = alive.lock(); !a || !*a) return;
			if (ok) app_.toast().show(Toast::Kind::Info, "The crash report was sent. Thank you.");
			else app_.toast().show(Toast::Kind::Error, "The crash report could not be sent: " + error);
		});
	});
}

void CrashSheet::report_problem() {
	const fs::path zip = crash::downloads_dir() / bundle_name();
	std::string error;
	if (!crash::make_bundle(zip, error)) {
		app_.toast().show(Toast::Kind::Error, "Report a Problem: " + error);
		return;
	}
	log::info("problem report saved: " + zip.filename().string());
	std::fprintf(stderr, "report-problem: %s\n", zip.string().c_str());
	const fs::path folder = zip.parent_path();
	app_.toast().show(Toast::Kind::Info,
		std::format("Saved {} — the logs and latest crash reports. Home paths, e-mails and tokens are removed; no prompt or file content is in it. "
					"Read it, then send it to the Odin developers.",
			scrub::paths(zip.string())),
		"Show in Folder", [folder] { Ropen_url(files::generic(folder).c_str()); }, 20.0);
}

} // namespace ed
