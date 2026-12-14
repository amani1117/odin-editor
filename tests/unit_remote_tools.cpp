// Remote development, phase 2 (docs/remote.md): the tools of a workspace run on its target. A
// local "transport" (`env HOME=<remote-home> sh -c`) stands in for ssh and the slim server is
// installed through the bootstrap, as in unit_remote; fake `claude` and `glab`
// (tests/fakes) are on the remote login shell's PATH. Exercised: Process::run / spawn and
// files::read / write routed to the Host (git init / commit / status / rev-parse, a 3 MiB output
// streamed, a missing program, the UI thread refused), the server's push watch of .git, glab on
// the remote, a Claude Code session over stream-json with stderr apart, the editor's MCP tool
// called by that remote Claude and forwarded back to the editor (ipc/call), AI CHANGES read from
// the remote transcript. No network, no real host, nothing outside a temporary folder.
#include "session/ai_changes.hpp"
#include "session/session_index.hpp"
#include "core/files.hpp"
#include "core/json.hpp"
#include "core/process.hpp"
#include "remote/connection.hpp"
#include "remote/host.hpp"
#include "remote/protocol.hpp"
#include "remote/routing.hpp"
#include "remote/target.hpp"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <random>
#include <string>
#include <thread>
#include <vector>

// session_index's only use of agent_protocol (which pulls the hub and the chat): the time of a
// transcript's last line, not checked here
namespace ed::session {
int64_t parse_iso_time(std::string_view) { return 0; }
} // namespace ed::session

namespace {

namespace fs = std::filesystem;
using namespace ed;
using namespace ed::remote;
using namespace std::chrono_literals;

int g_failures = 0;
int g_checks = 0;

#define CHECK(condition)                                                                       \
	do {                                                                                       \
		++g_checks;                                                                            \
		if (!(condition)) {                                                                    \
			++g_failures;                                                                      \
			std::fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #condition); \
		}                                                                                      \
	} while (0)

template <class Pred>
bool wait_until(Pred pred, std::chrono::milliseconds limit = 15000ms) {
	const auto end = std::chrono::steady_clock::now() + limit;
	while (std::chrono::steady_clock::now() < end) {
		if (pred()) return true;
		std::this_thread::sleep_for(10ms);
	}
	return pred();
}

void test_pure() {
	// arguments: URIs of the target become its paths; a program by name runs through the login shell
	const std::vector<std::string> git = remote_argv({ "git", "-C", "ssh://acme-dev/srv/acme", "status" }, "ssh://acme-dev");
	CHECK((git == std::vector<std::string>{ "git", "-C", "/srv/acme", "status" }));
	const std::vector<std::string> glab = remote_argv({ "glab", "api", "user" }, "ssh://acme-dev");
	CHECK(glab.size() == 6 && glab[0] == "sh" && glab[1] == "-lc" && glab[3] == "glab" && glab[5] == "user");
	CHECK(remote_argv({ "/usr/bin/env", "ssh://other/x" }, "ssh://acme-dev")[1] == "ssh://other/x"); // another target: as it is
	// what git prints back: absolute paths as URIs
	const Target t = *Target::parse("acme-dev");
	CHECK(editor_paths_in_output({ "git", "rev-parse", "--show-toplevel" }, "/srv/acme\n", t) == "ssh://acme-dev/srv/acme\n");
	CHECK(editor_paths_in_output({ "git", "rev-parse", "--abbrev-ref", "HEAD" }, "main\n", t) == "main\n");
	CHECK(editor_paths_in_output({ "git", "worktree", "list", "--porcelain" }, "worktree /srv/acme\nHEAD abc\n", t) ==
		"worktree ssh://acme-dev/srv/acme\nHEAD abc\n");
	CHECK(editor_paths_in_output({ "git", "status" }, "/srv/acme\n", t) == "/srv/acme\n");
	CHECK(editor_path(fs::path("ssh://acme-dev/srv"), "/srv/acme/a.c") == fs::path("ssh://acme-dev/srv/acme/a.c"));
	CHECK(host_path(fs::path("ssh://acme-dev/srv/acme")) == "/srv/acme");
	// without routing (the server, these tests before install): a remote cwd starts nothing
	CHECK(!Process::run({ "git", "--version" }, fs::path("ssh://acme-dev/srv")).started);
}

#ifndef _WIN32
void copy_executable(const fs::path& from, const fs::path& to) {
	std::string text;
	CHECK(files::read(from, text));
	CHECK(files::write(to, text));
	fs::permissions(to, fs::perms::owner_all | fs::perms::group_read | fs::perms::group_exec, fs::perm_options::replace);
}

std::vector<std::string> lines_of(const std::string& text) {
	std::vector<std::string> out;
	size_t start = 0;
	while (start < text.size()) {
		size_t nl = text.find('\n', start);
		if (nl == std::string::npos) nl = text.size();
		if (nl > start) out.push_back(text.substr(start, nl - start));
		start = nl + 1;
	}
	return out;
}

void test_tools(const fs::path& dir) {
	const fs::path remote_home = dir / "remote-home", bin = dir / "remote-bin", repo = remote_home / "acme";
	fs::create_directories(repo);
	fs::create_directories(bin);
	copy_executable(fs::path(FAKES_DIR) / "fake_claude.py", bin / "claude");
	copy_executable(fs::path(FAKES_DIR) / "fake_glab.py", bin / "glab");
	// the remote login shell's PATH has the fakes (as ~/.local/bin would have the real ones)
	CHECK(files::write(remote_home / ".profile", "export PATH=" + files::generic(bin) + ":$PATH\n"));

	ConnectOptions o;
	o.transport = { "env", "HOME=" + files::generic(remote_home), "sh", "-c" };
	o.find_binary = [](const std::string& platform, std::vector<std::string>& looked) {
		looked.push_back(REMOTE_SERVER_BINARY);
		return platform == local_platform_id() ? fs::path(REMOTE_SERVER_BINARY) : fs::path();
	};
	auto connection = Connection::create(*Target::parse("acme-dev"), o);
	connection->connect();
	CHECK(wait_until([&] { return connection->connected() || connection->state() == Connection::State::Error; }, 30000ms));
	if (!connection->connected()) {
		std::fprintf(stderr, "connection failed: %s\n", connection->detail().c_str());
		CHECK(false);
		return;
	}
	auto host = make_remote_host(connection);
	register_host(host);
	CHECK(!connection->info().ipc.empty());                       // the editor bridge listens there
	CHECK(host->server_executable().ends_with("/odin-server")); // the installed server (also --mcp)

	// routing installed by a thread that stands for the UI thread: it may not wait on the network
	std::atomic<bool> ui_refused{ false }, ui_done{ false };
	std::mutex ui_mutex;
	std::condition_variable ui_cv;
	bool ui_quit = false;
	std::thread ui([&] {
		install_routing();
		ui_refused = !Process::run({ "git", "--version" }, fs::path("ssh://acme-dev" + files::generic(repo))).started && blocking_forbidden();
		ui_done = true;
		std::unique_lock lock(ui_mutex);
		ui_cv.wait(lock, [&] { return ui_quit; });
	});
	CHECK(wait_until([&] { return ui_done.load(); }));
	CHECK(ui_refused);
	CHECK(!blocking_forbidden()); // this thread is a worker

	const std::string uri = "ssh://acme-dev" + files::generic(repo);
	const fs::path where(uri);

	// ---- git on the remote, through Process::run ----
	CHECK(Process::run({ "git", "init", "-q", "-b", "main" }, where).exit_code == 0);
	CHECK(files::write(where / "README.md", "# acme\n\nThe acme service.\n")); // files::write routed to the Host
	std::string back;
	CHECK(files::read(where / "README.md", back) && back == "# acme\n\nThe acme service.\n");
	CHECK(fs::exists(repo / "README.md")); // it is the remote's file (the same disk here)
	const std::vector<std::string> id = { "git", "-c", "user.name=alice", "-c", "user.email=alice@example.com" };
	auto git = [&](std::vector<std::string> args, std::string_view input = {}) {
		std::vector<std::string> argv = id;
		argv.insert(argv.end(), args.begin(), args.end());
		return Process::run(argv, where, input);
	};
	CHECK(git({ "add", "-A" }).exit_code == 0);
	const ProcessResult commit = git({ "commit", "-q", "-F", "-" }, "feat: first version\n"); // the message on stdin
	CHECK(commit.started && commit.exit_code == 0);
	const ProcessResult top = git({ "rev-parse", "--show-toplevel" });
	CHECK(top.exit_code == 0 && top.out == uri + "\n"); // the host's path came back as the editor's URI
	CHECK(git({ "log", "-1", "--format=%s" }).out == "feat: first version\n");

	// the server pushes the git folder's changes (the workspace watch skips .git; this one does not)
	std::atomic<int> git_changes{ 0 };
	const uint64_t watch = host->watch(files::generic(repo / ".git"), false, [&](std::vector<Change>&& changes) {
		for (const Change& c : changes)
			if (fs::path(c.path).filename() == "index" || c.type == Change::Type::Overflow) ++git_changes;
	});
	CHECK(watch != 0);
	std::this_thread::sleep_for(300ms);
	CHECK(files::write(where / "src.c", "int main(void) { return 0; }\n"));
	CHECK(git({ "add", "src.c" }).exit_code == 0);
	CHECK(wait_until([&] { return git_changes > 0; }, 10000ms));
	host->unwatch(watch);
	const ProcessResult status = git({ "--no-optional-locks", "status", "--porcelain=v2", "--branch", "-z" });
	CHECK(status.exit_code == 0 && status.out.find("# branch.head main") != std::string::npos && status.out.find("src.c") != std::string::npos);

	// a big output streams (progress frames of 1 MiB, not one 16 MiB JSON string)
	std::string big;
	for (int i = 0; big.size() < 3u * 1024 * 1024; ++i) big += "line " + std::to_string(i) + " of a big generated file\n";
	CHECK(files::write(where / "big.txt", big));
	CHECK(git({ "add", "big.txt" }).exit_code == 0);
	const ProcessResult shown = git({ "show", ":big.txt" });
	CHECK(shown.exit_code == 0 && shown.out.size() == big.size() && shown.out == big);

	// a program that is not there: not started (as locally), whatever the login shell says
	CHECK(!Process::run({ "no-such-tool-acme" }, where).started);

	// ---- glab / gh on the remote (its PATH, its auth) ----
	const ProcessResult pipelines = Process::run({ "glab", "api", "projects/acme%2Facme/pipelines?per_page=12" }, where);
	CHECK(pipelines.started && pipelines.exit_code == 0);
	const auto list = Json::parse(pipelines.out);
	CHECK(list && list->is_array() && list->size() == 4 && (*list)[0]["status"].as_string() == "running");
	std::string glab_log;
	CHECK(files::read(remote_home / ".fake-glab.log", glab_log) && glab_log.find("api projects/acme%2Facme/pipelines") != std::string::npos);

	// ---- a Claude Code session on the remote: stream-json, the editor's MCP tool forwarded back ----
	std::mutex m;
	std::condition_variable cv;
	std::vector<std::pair<std::string, Json>> calls; // what the "editor" was asked (ipc/call)
	set_ipc_handler([&](const Target& target, const Json& request, std::function<void(Json)> reply) {
		{
			std::lock_guard lock(m);
			calls.emplace_back(target.key() + " " + request["method"].as_string(), request["params"]);
		}
		reply(Json::object({ { "result", Json::object({ { "text", "Marked 1 file for review." }, { "is_error", false } }) } }));
	});
	std::string out, err;
	std::vector<Json> events;
	std::atomic<bool> exited{ false };
	const std::string mcp = Json::object({ { "mcpServers", Json::object({ { "odin",
		Json::object({ { "command", host->server_executable() }, { "args", Json::array({ "--mcp" }) } }) } }) } }).dump();
	std::unique_ptr<Process> claude = Process::spawn({ "claude", "-p", "--input-format", "stream-json", "--output-format", "stream-json", "--verbose",
		"--permission-prompt-tool", "stdio", "--mcp-config", mcp }, where,
		[&](std::string_view chunk) {
			std::lock_guard lock(m);
			out.append(chunk);
			size_t nl;
			while ((nl = out.find('\n')) != std::string::npos) {
				if (auto j = Json::parse(out.substr(0, nl))) events.push_back(std::move(*j));
				else events.push_back(Json(out.substr(0, nl))); // not JSON: wrong (stderr mixed in)
				out.erase(0, nl + 1);
			}
			cv.notify_all();
		},
		[&](int) { exited = true; },
		// the editor's endpoint is this computer's: dropped (the server's bridge is the remote's)
		{ "ODIN_SESSION=chat-7", "ODIN_IPC=/nonexistent/local.sock", "CUSTOM_EDITOR_IPC=/nonexistent/local.sock" },
		[&](std::string_view chunk) {
			std::lock_guard lock(m);
			err.append(chunk);
		});
	CHECK(claude != nullptr);
	if (!claude) return;
	auto wait_event = [&](auto pred) {
		std::unique_lock lock(m);
		return cv.wait_for(lock, 30s, [&] {
			for (const Json& e : events)
				if (pred(e)) return true;
			return false;
		});
	};
	CHECK(claude->write(R"({"type":"control_request","request_id":"ed_1","request":{"subtype":"initialize","hooks":null}})" "\n"));
	CHECK(wait_event([](const Json& e) { return e["type"].as_string() == "control_response" && e["response"]["request_id"].as_string() == "ed_1"; }));
	CHECK(claude->write(R"({"type":"user","message":{"role":"user","content":[{"type":"text","text":"Please edit the README"}]}})" "\n"));
	CHECK(wait_event([](const Json& e) { return e["type"].as_string() == "result"; }));
	std::string session_id, answer;
	bool all_json = true, edited = false;
	{
		std::lock_guard lock(m);
		for (const Json& e : events) {
			all_json = all_json && e.is_object();
			if (e["type"].as_string() == "system") session_id = e["session_id"].as_string();
			if (e["type"].as_string() == "assistant") {
				for (const Json& c : e["message"]["content"].items()) {
					if (c["type"].as_string() == "text") answer = c["text"].as_string();
					if (c["type"].as_string() == "tool_use" && c["name"].as_string() == "Edit") edited = true;
				}
			}
		}
		CHECK(all_json);                                                  // stdout carries the protocol only
		CHECK(err.find("fake claude: started in") != std::string::npos); // stderr apart
		CHECK(edited);
		CHECK(answer.find("mark_for_review: Marked 1 file for review.") != std::string::npos);
		CHECK(calls.size() == 1);
		if (calls.size() != 1) std::fprintf(stderr, "claude's stderr:\n%s\nanswer: %s\n", err.c_str(), answer.c_str());
		if (!calls.empty()) {
			CHECK(calls[0].first == "ssh://acme-dev mark_for_review");
			const Json& p = calls[0].second;
			CHECK(p["session"].as_string() == "chat-7"); // the session's key went through the remote
			CHECK(p["files"][0]["path"].as_string() == files::generic(repo / "README.md")); // the host's path (the bridge maps it)
			CHECK(p["cwd"].as_string() == files::generic(repo));
		}
	}
	claude->terminate();
	CHECK(wait_until([&] { return exited.load(); }));
	claude.reset();
	set_ipc_handler({});

	// ---- AI CHANGES from the remote transcript (~/.claude/projects there) ----
	std::string slug = files::generic(repo);
	for (char& c : slug)
		if (!std::isalnum(static_cast<unsigned char>(c))) c = '-';
	const fs::path transcript("ssh://acme-dev" + files::generic(remote_home) + "/.claude/projects/" + slug + "/" + session_id + ".jsonl");
	session::AiChangeLog log;
	CHECK(log.read_session(transcript));
	CHECK(log.files().size() == 1);
	if (log.files().size() == 1) {
		const session::AiFile& f = log.files()[0];
		CHECK(f.path == uri + "/README.md"); // the editor's path of the remote file
		std::string now;
		CHECK(files::read(fs::path(f.path), now) && now.ends_with("Edited on the remote by Claude.\n"));
		const session::AiBaseline base = session::ai_baseline(f, now);
		CHECK(base.known && base.text == "# acme\n\nThe acme service.\n");
	}
	CHECK(!log.read_session(transcript)); // nothing new since

	// the sessions list's index of the remote's ~/.claude/projects: listed and read (head / tail)
	// through the Host, kept in a file of that host's own
	{
		session::TranscriptIndex index(dir / "session-index");
		size_t reads = 0;
		const std::vector<session::TranscriptMeta> metas = index.scan(transcript.parent_path(), &reads);
		CHECK(metas.size() == 1 && reads == 1);
		if (metas.size() == 1) {
			CHECK(metas[0].id == session_id);
			CHECK(metas[0].title.find("README") != std::string::npos);
			CHECK(metas[0].size > 0 && metas[0].mtime > 1000000000);
		}
		CHECK(index.scan(transcript.parent_path(), &reads).size() == 1 && reads == 0); // unchanged: from the index
		bool own_file = false;
		std::error_code error;
		for (const auto& e : fs::directory_iterator(dir / "session-index", error)) own_file = own_file || e.path().filename().string().starts_with("remote-ssh---acme-dev-");
		CHECK(own_file);
		std::string part;
		CHECK(files::remote_read_range(transcript, 2, 8, part) && part.size() == 8);
	}

	// the plugin's commands run on the remote's claude, with the remote's ~/.claude
	const ProcessResult plugin = Process::run({ "claude", "plugin", "marketplace", "list" }, fs::path("ssh://acme-dev" + files::generic(remote_home)));
	CHECK(plugin.started && plugin.exit_code == 0);
	CHECK(fs::exists(remote_home / ".fake-claude-plugin.log"));

	{
		std::lock_guard lock(ui_mutex);
		ui_quit = true;
	}
	ui_cv.notify_all();
	ui.join();
	unregister_host("ssh://acme-dev");
	host.reset();
	connection->disconnect();
}
#endif

} // namespace

int main() {
	std::error_code error;
	// canonical: a fake on the remote reports its folder as the system does (/private/var on macOS)
	fs::path dir = fs::temp_directory_path() / ("ced_remote_tools_" + std::to_string(std::random_device{}()));
	fs::create_directories(dir, error);
	dir = fs::canonical(dir, error);
	test_pure();
#ifndef _WIN32
	test_tools(dir);
#endif
	fs::remove_all(dir, error);
	std::printf("%d checks, %d failures\n", g_checks, g_failures);
	return g_failures == 0 ? 0 : 1;
}
