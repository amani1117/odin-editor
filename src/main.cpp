// Odin - a code editor on the Raven GUI library.
#include "app/editor_app.hpp"
#include "core/brand.hpp"
#include "core/crash.hpp"
#include "core/files.hpp"
#include "core/crash_upload.hpp"
#include "core/profile.hpp"
#include "daemon/daemon.hpp"
#include "daemon/daemon_client.hpp"
#include "daemon/daemon_model.hpp"
#include "mcp/mcp_server.hpp"
#include "remote/protocol.hpp"
#include "remote/host_routines.hpp"
#include "remote/server.hpp"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

int main(int argc, char** argv) {
	ed::files::utf8_process(); // Windows: paths with accents (core/files)
	ed::profile::process_start(); // the clock of EDITOR_PROFILE's startup marks
	// `odin-editor --mcp`: the MCP server Claude Code starts (no window, no Raven)
	// `odin-editor --daemon`: the routines' background service (no window); --daemon-status /
	// --daemon-stop / --daemon-install / --daemon-uninstall control it
	// `odin-editor --remote-server`: the server of remote development, next to the files of a
	// remote machine (docs/remote.md); frames on stdin / stdout, no window, no Raven
	std::string open_inbox;
	std::vector<char*> rest = { argv[0] };
	for (int i = 1; i < argc; ++i) {
		if (std::strcmp(argv[i], "--mcp") == 0) return ed::mcp::run_stdio();
		if (std::strcmp(argv[i], "--remote-server") == 0) {
			ed::crash_upload::start_process("server", "odin-server"); // crash reports, <config>/logs/odin-server.log
			ed::remote::install_host_routines(); // daemon/*: the routines service of this host
			const int code = ed::remote::run_server_args(argc, argv);
			ed::crash_upload::end_process();
			return code;
		}
		if (std::strcmp(argv[i], "--help") == 0 || std::strcmp(argv[i], "-h") == 0) {
			std::printf(
				"Odin %s - a code editor for working with AI agents\n\n"
				"Usage: odin-editor [folder | file | ssh://host/path ...]\n\n"
				"  --help, -h            this help\n"
				"  --version             the version (and the remote protocol)\n"
				"  --mcp                 the MCP server the AI engine starts (the editor's tools)\n"
				"  --remote-server       the remote development server (on a host; stdin / stdout)\n"
				"  --daemon              the routines' background service\n"
				"  --daemon-status       whether it runs, its routines\n"
				"  --daemon-stop         stops it\n"
				"  --daemon-install      starts it with your session (LaunchAgent, logon task, systemd unit)\n"
				"  --daemon-uninstall    no longer at login\n"
				"  --open-inbox <id>     the editor on an inbox item (odin://inbox/<id> too)\n\n"
				"Settings: editor.toml in ~/.config/odin ($XDG_CONFIG_HOME/odin; %%APPDATA%%\\odin on Windows)\n",
				ed::remote::version());
			return 0;
		}
		if (std::strcmp(argv[i], "--version") == 0) {
			std::printf("odin-editor %s (remote protocol %d)\n", ed::remote::version(), ed::remote::kProtocolVersion);
			return 0;
		}
		if (std::strcmp(argv[i], "--daemon") == 0) {
			ed::crash_upload::start_process("daemon", nullptr); // crash reports; its log stays daemon.log
			const int code = ed::daemon::run();
			ed::crash_upload::end_process();
			return code;
		}
		// hidden: a deliberate crash, to see the crash report end to end (docs/crash-reporting.md)
		if (std::strncmp(argv[i], "--crash-test", 12) == 0 && ed::crash::crash_test_allowed()) {
			ed::crash_upload::start_process("editor", "odin");
			ed::crash::crash_now(argv[i][12] == '=' ? argv[i] + 13 : "segv");
		}
		if (std::strcmp(argv[i], "--daemon-status") == 0) return ed::daemon::print_status();
		if (std::strcmp(argv[i], "--daemon-stop") == 0) return ed::daemon::stop();
		if (std::strcmp(argv[i], "--daemon-install") == 0) return ed::daemon::install();
		if (std::strcmp(argv[i], "--daemon-uninstall") == 0) return ed::daemon::uninstall();
		// a notification of the service was clicked: the editor on that inbox item
		if (std::strcmp(argv[i], "--open-inbox") == 0 && i + 1 < argc) {
			open_inbox = argv[++i];
			continue;
		}
		// odin://auth?... (the browser's way back to a sign-in in progress): handed to the running editor
		if (std::strncmp(argv[i], "odin://auth", 11) == 0) {
			std::string error;
			if (!ed::daemon::editor_call("auth_callback", ed::Json::object({ { "url", std::string(argv[i]) } }), error))
				std::fprintf(stderr, "odin-editor: no editor is signing in (%s)\n", error.c_str());
			return 0;
		}
		if (const std::string id = ed::daemon::inbox_id_of_url(argv[i]); !id.empty()) {
			open_inbox = id;
			continue;
		}
		rest.push_back(argv[i]);
	}
	if (!open_inbox.empty()) {
		std::string error;
		if (ed::daemon::editor_call("open_inbox", ed::Json::object({ { "id", open_inbox } }), error)) return 0;
		// no editor runs: this one opens on it (inbox/inbox.cpp reads it once started)
		ed::brand::set_env("OPEN_INBOX", open_inbox);
	}
	rest.push_back(nullptr);
	// crash reports (<config>/logs/crashes), <config>/logs/odin.log, Sentry with consent
	ed::crash_upload::start_process("editor", "odin");
	int code = 0;
	try {
		ed::EditorApp app;
		code = app.run(static_cast<int>(rest.size()) - 1, rest.data());
	} catch (const std::exception& e) {
		// what reaches here ends the editor: its type and message go into the crash report (the
		// std::terminate handler writes it, Sentry with consent). The editor's boundaries (commands,
		// UI tasks, timers, workers: crash::guarded) report theirs without ending it.
		ed::crash::note_fatal(ed::crash::exception_text(e));
		throw;
	}
	ed::crash_upload::end_process();
	return code;
}
