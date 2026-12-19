#include "app/editor_bridge.hpp"
#include "core/log.hpp"
#include "core/brand.hpp"
#include "remote/remote_routines.hpp"
#include "team/team.hpp"
#include "panels/claude_integration.hpp"

#include "app/editor_app.hpp"
#include "flow/flow_center.hpp"
#include "agentmsg/agentmsg_center.hpp"
#include "browser/browser.hpp"
#include "session/sessions.hpp"
#include "core/files.hpp"
#include "ci/ci_center.hpp"
#include "inbox/inbox.hpp"
#include "routines/routine_center.hpp"
#include "account/account.hpp"
#include "run/containers_center.hpp"
#include "run/run_center.hpp"
#include "editor/document_manager.hpp"
#include "remote/host.hpp"
#include "workspace/workspace.hpp"
#include "app/layout.hpp"
#include "app/settings_modal.hpp"
#include "assistant/assistant.hpp"
#include "assistant/assistant_model.hpp"
#include "assistant/team_store.hpp"
#include "assistant/team_tools.hpp"
#include "engine/engine.hpp"
#include "engine/engine_detect.hpp"
#include "engine/engine_setup.hpp"
#include "engine/engines_window.hpp"
#include "git/git.hpp"
#include "git/status_engine.hpp"
#include "git/repo_files.hpp"
#include "features/index_search.hpp"
#include "features/palette.hpp"
#include "workspace/scope_reach.hpp"

#include <algorithm>
#include <format>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#else
#include <unistd.h>
#endif

namespace ed {

namespace {

long this_pid() {
#ifdef _WIN32
	return static_cast<long>(GetCurrentProcessId());
#else
	return static_cast<long>(::getpid());
#endif
}

Json text(const std::string& message, bool is_error = false) { return Json::object({ { "text", message }, { "is_error", is_error } }); }

std::string escape_xml(std::string_view s) {
	std::string out;
	for (char c : s) {
		if (c == '&') out += "&amp;";
		else if (c == '<') out += "&lt;";
		else if (c == '>') out += "&gt;";
		else if (c == '"') out += "&quot;";
		else out += c;
	}
	return out;
}

// a tool's path: absolute, or relative to the folder Claude runs in
fs::path tool_path(const Json& params, const char* key) {
	std::string p = params[key].as_string();
	if (p.empty()) return {};
	if (p.size() > 1 && p[0] == '~' && (p[1] == '/' || p[1] == '\\')) p = files::generic(files::home()) + p.substr(1);
	fs::path path(p);
	if (files::is_remote(path)) return fs::path(files::remote_canonical(files::generic(path))); // a remote session's file: one spelling
	if (path.is_relative() && params["cwd"].is_string()) path = fs::path(params["cwd"].as_string()) / path;
	if (files::is_remote(path)) return fs::path(files::remote_canonical(files::generic(path)));
	return path.lexically_normal();
}

// A tool call from a remote (its MCP server, through the remote server's bridge): its paths are that
// host's; the editor's are URIs of the target
Json remote_params(const remote::Target& target, const std::string& home, Json params) {
	auto map = [&](const Json& v) -> Json {
		if (!v.is_string()) return v;
		std::string p = v.as_string();
		if (p.size() > 1 && p[0] == '~' && p[1] == '/' && !home.empty()) p = home + p.substr(1);
		if (p.starts_with("/")) return Json(remote::join(target, p));
		return v;
	};
	for (const char* key : { "cwd", "path", "place" }) {
		if (params.has(key)) params.set(key, map(params[key]));
	}
	if (params["files"].is_array()) {
		Json files_json = Json::array();
		for (const Json& f : params["files"].items()) {
			if (f.is_object() && f.has("path")) {
				Json copy = f;
				copy.set("path", map(f["path"]));
				files_json.push(std::move(copy));
			} else {
				files_json.push(map(f));
			}
		}
		params.set("files", std::move(files_json));
	}
	return params;
}

// what a remote may ask: the MCP tools (not the local daemon's inbox / routine methods)
bool remote_allowed(const std::string& method) {
	static const char* const tools[] = { "ping", "request_approval", "editor_state", "open_file", "show_diff", "mark_for_review", "add_place",
		"set_status", "ask_user", "run_targets", "run_logs", "docker_containers", "pipeline_status", "job_log", "mr_list", "mr_detail", "mr_threads",
		"run_start", "run_stop", "run_restart", "remember", "save_clip", "browser_open", "browser_reload", "browser_screenshot", "browser_console",
		"browser_network_errors", "browser_dom_query", "browser_click", "browser_type", "delegate", "delegation_wait", "delegation_status",
		"delegation_cancel", "run_flow", "flow_wait", "message_agent", "reply", "inbox_agent", "queue_task", "queue_status", "search_scope_get",
		"search_scope_set", "editor_commands", "run_editor_command", "open_git", "open_view", "team_list", "engines_list", "workflow_get",
		"teammate_set", "teammate_create", "workflow_set" };
	for (const char* t : tools)
		if (method == t) return true;
	return false;
}

} // namespace

EditorBridge::EditorBridge(EditorApp& app) : Module(app) {}
EditorBridge::~EditorBridge() = default;

void EditorBridge::init() {
	// the MCP server of a Claude running on a remote reaches this editor over the connection
	{
		std::weak_ptr<bool> alive = alive_;
		remote::set_ipc_handler([this, alive](const remote::Target& target, const Json& request, std::function<void(Json)> reply) {
			const std::string method = request["method"].as_string();
			// the host's routines service (remote/remote_routines), when its routines are on
			if (method == "inbox_add" || method == "inbox_remove" || method == "daemon_event") {
				Json params = request["params"].is_object() ? request["params"] : Json::object();
				if (!RemoteRoutines::accept(target, method, params)) {
					reply(Json::object({ { "error", "routines do not run on this host for this editor" } }));
					return;
				}
				if (method == "daemon_event") { // the host's service, not this computer's: nothing to take over
					reply(Json::object({ { "result", Json::object() } }));
					return;
				}
				post_ui([this, alive, method, params, reply = std::move(reply)] {
					const auto a = alive.lock();
					if (!a || !*a) return reply(Json::object({ { "error", "the editor is closing" } }));
					dispatch(method, params, reply);
				});
				return;
			}
			if (!remote_allowed(method)) {
				reply(Json::object({ { "error", "not available from a remote: " + method } }));
				return;
			}
			const std::shared_ptr<remote::Host> host = remote::host_by_key(target.key());
			const Json params = remote_params(target, host ? host->home() : std::string(), request["params"].is_object() ? request["params"] : Json::object());
			post_ui([this, alive, method, params, reply = std::move(reply)] {
				const auto a = alive.lock();
				if (!a || !*a) {
					reply(Json::object({ { "error", "the editor is closing" } }));
					return;
				}
				dispatch(method, params, reply);
			});
		});
	}
	endpoint_ = ipc::endpoint_for_this_process();
	std::weak_ptr<bool> alive = alive_;
	std::string error;
	const bool ok = server_.start(endpoint_, [this, alive](const Json& request, ipc::Server::Reply reply) {
		// an IPC thread: everything happens on the UI thread
		const std::string method = request["method"].as_string();
		const Json params = request["params"].is_object() ? request["params"] : Json::object();
		post_ui([this, alive, method, params, reply] {
			const auto a = alive.lock();
			if (!a || !*a) {
				reply(Json::object({ { "error", "the editor is closing" } }));
				return;
			}
			dispatch(method, params, reply);
		});
	}, error);
	if (!ok) {
		log::error_stderr("the MCP bridge is off (" + error + ")");
		endpoint_.clear();
		return;
	}
	// the newest instance, for a Claude started outside the editor
	const fs::path current = ipc::current_file();
	std::error_code ec;
	fs::create_directories(current.parent_path(), ec);
	files::write(current, Json::object({ { "pid", this_pid() }, { "endpoint", endpoint_ },
								  { "exe", files::generic(files::executable_dir()) } })
								  .dump());
}

void EditorBridge::shutdown() {
	*alive_ = false;
	remote::set_ipc_handler({});
	// questions still open: Claude gets an answer rather than waiting forever
	for (Question& q : questions_) q.reply(Json::object({ { "result", text("The editor closed before an answer.", true) } }));
	questions_.clear();
	server_.stop();
	// current.json is this instance's: removed (another instance may have replaced it)
	std::string text_;
	if (files::read(ipc::current_file(), text_)) {
		if (const auto v = Json::parse(text_); v && (*v)["pid"].as_number(-1) == static_cast<double>(this_pid())) {
			std::error_code ec;
			fs::remove(ipc::current_file(), ec);
		}
	}
}

std::vector<std::string> EditorBridge::claude_env(const std::string& session_key) const {
	if (endpoint_.empty()) return {};
	std::vector<std::string> env;
	brand::push_env(env, ipc::kEndpointName, endpoint_);
	if (!session_key.empty()) brand::push_env(env, ipc::kSessionName, session_key);
	// the plugin's hooks write where this editor reads (an editor with another config folder,
	// a test, does not write into the user's log)
	brand::push_env(env, "EVENTS", files::generic(panels::events_log()));
	return env;
}

void EditorBridge::dispatch(const std::string& method, const Json& params, ipc::Server::Reply reply) {
	// --- the routines' background service (daemon/) and its notifications ---
	if (method == "inbox_add") {
		inbox::Item it;
		if (!inbox::from_json(params["item"], it)) {
			reply(Json::object({ { "error", "no item" } }));
			return;
		}
		app_.inbox().add(std::move(it), params["notify"].as_bool(true));
		reply(Json::object({ { "result", Json::object() } }));
		return;
	}
	if (method == "inbox_remove") {
		app_.inbox().remove_kept(params["id"].as_string());
		reply(Json::object({ { "result", Json::object() } }));
		return;
	}
	// odin://auth?... opened by the system (Windows / Linux start a second odin-editor with it): the sign-in in progress
	if (method == "auth_callback") {
		app_.account().handle_url(params["url"].as_string());
		reply(Json::object({ { "result", Json::object() } }));
		return;
	}
	if (method == "open_inbox") {
		app_.inbox().open_item(params["id"].as_string());
		reply(Json::object({ { "result", Json::object() } }));
		return;
	}
	if (method == "daemon_event") {
		app_.routines().on_daemon_event(params["what"].as_string());
		reply(Json::object({ { "result", Json::object() } }));
		return;
	}
	// the embedded browser's tools (src/browser): they answer when the page did
	if (method.starts_with("browser_")) {
		app_.browser().tool(method, params, [reply = std::move(reply)](Json result) { reply(Json::object({ { "result", std::move(result) } })); });
		return;
	}
	if (method == "ping") {
		reply(Json::object({ { "result", Json::object({ { "pid", this_pid() } }) } }));
		return;
	}
	// multi-engine orchestration (src/flow): delegate, delegation_*, run_flow, flow_wait
	if (app_.flows().dispatch(method, params, reply)) return;
	// agent-to-agent messages and queues (src/agentmsg): message_agent, reply, inbox_agent, queue_task, queue_status
	if (app_.agentmsg().dispatch(method, params, reply)) return;
	if (method == "ask_user") {
		Question q;
		q.session = app_.sessions().resolve_session(params["session"].as_string(), fs::path(params["cwd"].as_string()));
		q.question = params["question"].as_string();
		for (const Json& o : params["options"].items()) {
			if (o.is_string() && !o.as_string().empty()) q.options.push_back(o.as_string());
		}
		q.timeout_s = std::clamp(params["timeout_s"].as_int(600), 5, 24 * 3600);
		q.reply = std::move(reply);
		if (q.question.empty()) {
			q.reply(text("ask_user needs a question.", true));
			return;
		}
		ask(std::move(q));
		return;
	}
	if (method == "request_approval") {
		Inbox::Approval a;
		a.session = app_.sessions().resolve_session(params["session"].as_string(), fs::path(params["cwd"].as_string()));
		a.title = params["title"].as_string();
		a.body = params["body"].as_string();
		for (const Json& o : params["actions"].items()) {
			if (o.is_string() && !o.as_string().empty()) a.actions.push_back(o.as_string());
		}
		a.timeout_s = std::clamp(params["timeout_s"].as_int(3600), 10, 7 * 24 * 3600);
		if (a.title.empty()) {
			reply(Json::object({ { "result", text("request_approval needs a title.", true) } }));
			return;
		}
		a.reply = std::move(reply);
		app_.inbox().request_approval(std::move(a));
		return;
	}
	if (method == "docker_containers") {
		const bool all = params["all"].as_bool(true);
		app_.containers().containers_json(all, params["project"].as_string(), [reply = std::move(reply)](Json list) {
			reply(Json::object({ { "result", text(list.dump()) } }));
		});
		return;
	}
	if (method == "pipeline_status" || method == "job_log" || method == "mr_list" || method == "mr_detail" || method == "mr_threads") {
		fs::path dir = params["path"].is_string() && !params["path"].as_string().empty() ? fs::path(params["path"].as_string()) : fs::path(params["cwd"].as_string());
		if (dir.is_relative() && params["cwd"].is_string()) dir = fs::path(params["cwd"].as_string()) / dir;
		if (dir.empty()) dir = app_.workspace().current_root();
		auto answer = [reply = std::move(reply)](std::string out, bool error) { reply(Json::object({ { "result", text(out, error) } })); };
		auto number = [&](const char* key) { return static_cast<long long>(params[key].as_number(0)); };
		if (method == "pipeline_status") app_.ci().pipeline_status(dir, params["ref"].as_string(), number("pipeline"), std::move(answer));
		else if (method == "job_log") app_.ci().job_log(dir, number("job"), number("project"), params["tail"].as_int(200), params["grep"].as_string(), std::move(answer));
		else if (method == "mr_list") app_.ci().mr_list(dir, params["scope"].as_string(), std::move(answer));
		else if (method == "mr_detail") app_.ci().mr_detail(dir, number("iid"), true, false, std::move(answer));
		else app_.ci().mr_detail(dir, number("iid"), true, !params["all"].as_bool(), std::move(answer));
		return;
	}
	if (method == "run_logs") {
		// container:<name>: any Docker container's log (docker logs)
		if (const std::string& target = params["target"].as_string(); target.starts_with("container:")) {
			const std::string name = target.substr(10);
			if (name.empty()) {
				reply(Json::object({ { "result", text("container: needs a container name (docker_containers lists them).", true) } }));
				return;
			}
			app_.containers().logs(name, params["tail"].as_int(200), params["since_seconds"].as_int(0), params["grep"].as_string(),
				[reply = std::move(reply), name](std::string log) { reply(Json::object({ { "result", text("Log of container " + name + ":\n" + log) } })); });
			return;
		}
		// a Compose service's logs come from docker: the answer comes later
		std::string error;
		const run::Target* t = app_.run_center().resolve(params["target"].as_string(), error);
		if (!t) {
			reply(Json::object({ { "result", text(error, true) } }));
			return;
		}
		const std::string name = t->name;
		app_.run_center().logs(*t, params["tail"].as_int(200), params["since_seconds"].as_int(0), params["grep"].as_string(),
			[reply = std::move(reply), name](std::string log) {
				if (log.empty()) log = "(no output yet)\n";
				reply(Json::object({ { "result", text("Log of " + name + ":\n" + log) } }));
			});
		return;
	}
	if (method == "run_editor_command") {
		run_editor_command(params, std::move(reply));
		return;
	}
	if (method == "search" || method == "find_files") {
		index_tool(method, params, std::move(reply));
		return;
	}
	if (team_tool(method, params, reply)) return;
	if (engine_tool(method, params, reply)) return;
	Json result;
	if (method == "run_targets") result = run_targets();
	else if (method == "search_scope_get") result = search_scope_get();
	else if (method == "search_scope_set") result = search_scope_set(params);
	else if (method == "editor_commands") result = editor_commands(params);
	else if (method == "open_git") result = open_git(params);
	else if (method == "open_view") result = open_view(params);
	else if (method == "open_workspace") result = open_workspace(params);
	else if (method == "run_start" || method == "run_stop" || method == "run_restart") result = run_action(method, params);
	else if (method == "editor_state") result = editor_state(params);
	else if (method == "open_file") result = open_file(params);
	else if (method == "show_diff") result = show_diff(params);
	else if (method == "mark_for_review") result = mark_for_review(params);
	else if (method == "add_place") result = add_place(params);
	else if (method == "set_status") result = set_status(params);
	else if (method == "save_clip") {
		const std::string key = app_.sessions().resolve_session(params["session"].as_string(), fs::path(params["cwd"].as_string()));
		const std::string clip = params["text"].as_string();
		if (key.empty()) result = text("No AI session of the editor matches this one: open it in the editor first.", true);
		else if (clip.find_first_not_of(" \t\r\n") == std::string::npos) result = text("save_clip needs a text.", true);
		else {
			session::ClipList* list = app_.sessions().clips_of(key);
			session::Clip c;
			c.text = clip;
			c.label = params["label"].as_string();
			c.source = "Agent";
			if (list && !list->add(std::move(c)).empty()) {
				list->save();
				app_.sessions().clips_changed(key);
				result = text(std::format("Saved to the session's clips ({} now).", list->items().size()));
			} else {
				result = text("Could not save the clip.", true);
			}
		}
	}
	else if (method == "remember") {
		const std::string id = params["teammate"].as_string();
		const std::string note = params["text"].as_string();
		result = app_.team().remember(id, note) ? text("Noted for " + id + ".") : text("No bot named " + id + ", or an empty note.", true);
	}
	else {
		reply(Json::object({ { "error", "unknown method: " + method } }));
		return;
	}
	reply(Json::object({ { "result", std::move(result) } }));
}

// ---------------------------------------------------------------------------
//  The Odin Assistant's tools (src/assistant, docs/features.md)
// ---------------------------------------------------------------------------

namespace {

// a string or an array of strings
std::vector<std::string> strings_of(const Json& v) {
	std::vector<std::string> out;
	if (v.is_string() && !v.as_string().empty()) out.push_back(v.as_string());
	for (const Json& s : v.items()) {
		if (s.is_string() && !s.as_string().empty()) out.push_back(s.as_string());
	}
	return out;
}

std::string join(const std::vector<std::string>& list, size_t at_most = 12) {
	std::string out;
	for (size_t i = 0; i < list.size() && i < at_most; ++i) out += (i ? ", " : "") + list[i];
	if (list.size() > at_most) out += std::format(" … (+{})", list.size() - at_most);
	return out;
}

} // namespace

// search / find_files (features/index_search): the index of the calling session's workspace, in scope, read on a worker
void EditorBridge::index_tool(const std::string& method, const Json& params, ipc::Server::Reply reply) {
	auto answer = [reply](std::string out, bool error) { reply(Json::object({ { "result", text(out, error) } })); };
	if (app_.workspace().remote()) {
		answer(method + " searches a local workspace's index; on a remote, use your own search tools there.", true);
		return;
	}
	const std::string query = params["query"].as_string();
	if (query.empty()) {
		answer(method + " needs a query.", true);
		return;
	}
	const fs::path cwd(params["cwd"].as_string());
	const fs::path under = tool_path(params, "path");
	index_search::Query q;
	q.text = query;
	q.regex = params["regex"].as_bool();
	q.match_case = params["case_sensitive"].as_bool();
	q.glob = params["glob"].as_string();
	q.max_results = static_cast<size_t>(std::clamp(params["max_results"].as_int(method == "search" ? 50 : 30), 1, 500));
	q.context = std::clamp(params["context"].as_int(1), 0, 10);
	q.max_file_size = static_cast<std::uintmax_t>(std::max(0, app_.config().max_file_size_kb)) * 1024u;
	if (q.max_file_size == 0) q.max_file_size = 2u * 1024u * 1024u;
	app_.sessions().scope_files(params["session"].as_string(), cwd,
		[method, q, cwd, under, answer](std::vector<Sessions::IndexedFile> list, WorkspaceRoots roots) mutable {
			if (list.empty()) {
				answer("The workspace's index has no file yet (no folder open, still indexing, or nothing in the search scope).", true);
				return;
			}
			run_async([method, q, cwd, under, answer, list = std::move(list), roots = std::move(roots)]() mutable {
				std::string result;
				bool error = false;
				if (!under.empty()) {
					if (const auto idx = scope::index_of(roots, files::generic(under))) q.under = *idx;
					else {
						result = std::format("{} is not in the workspace (its folders: {}).", files::generic(under), scope::absolute_of(roots, ""));
						error = true;
					}
				}
				if (!error) {
					// how the output names a file: relative to the session's folder, else absolute
					std::string base = files::generic(cwd.lexically_normal());
					while (base.size() > 1 && base.back() == '/') base.pop_back();
					std::vector<index_search::File> files_list;
					files_list.reserve(list.size());
					for (Sessions::IndexedFile& f : list) {
						index_search::File file;
						file.absolute = roots.absolute(f.index_path);
						const std::string abs = files::generic(file.absolute);
						file.shown = !base.empty() && scope::is_under(abs, base) && abs.size() > base.size() ? abs.substr(base.size() + 1) : abs;
						file.index_path = std::move(f.index_path);
						files_list.push_back(std::move(file));
					}
					const bool any_under = q.under.empty() ||
						std::any_of(files_list.begin(), files_list.end(), [&](const index_search::File& f) { return scope::is_under(f.index_path, q.under); });
					if (!any_under) {
						result = std::format("No indexed file under {}: it is out of the user's search scope (or not indexed). Search the in-scope folders.",
							files::generic(under));
						error = true;
					} else if (method == "search") {
						result = index_search::grep(files_list, q);
						error = result.starts_with("Bad regular expression") || result.starts_with("search needs");
					} else {
						result = index_search::find_files(files_list, q.text, q.max_results,
						[](std::string_view a, std::string_view b) { return Palette::fuzzy_score(a, b); }, q.under);
					}
				}
				post_ui([answer, result = std::move(result), error] { answer(result, error); });
			});
		});
}

Json EditorBridge::search_scope_get() {
	const Workspace& ws = app_.workspace();
	if (!ws.has_folder()) return text("No folder is open.", true);
	const scope::SearchScope& sc = ws.search_scope();
	Json rules = Json::array();
	for (const scope::Rule& r : sc.rules()) rules.push(Json::object({ { "path", r.path.empty() ? std::string("(everything)") : r.path }, { "include", r.include } }));
	Json in = Json::array(), out = Json::array();
	const std::vector<std::string> tops = ws.top_folders();
	for (const std::string& f : tops) (sc.state(f) == scope::State::Out ? out : in).push(f);
	Json result = Json::object({ { "workspace", files::generic(ws.folder()) }, { "active", sc.active() },
		{ "summary", sc.active() ? std::format("{} · {} of {} top folders in scope", sc.chip_text(), sc.count_in(tops), tops.size())
								 : std::format("Every folder is searched ({} top folders)", tops.size()) },
		{ "rules", std::move(rules) }, { "top_in_scope", std::move(in) }, { "top_excluded", std::move(out) } });
	return text(result.dump());
}

Json EditorBridge::search_scope_set(const Json& params) {
	Workspace& ws = app_.workspace();
	if (!ws.has_folder()) return text("No folder is open.", true);
	const std::vector<std::string> folders = ws.index_folders();
	std::vector<std::string> unmatched;
	// a pattern -> the folders it names (index paths)
	auto resolve = [&](const std::vector<std::string>& patterns) {
		std::vector<std::string> out;
		for (std::string p : patterns) {
			if (p.size() > 1 && p[0] == '~' && p[1] == '/') p = files::generic(files::home()) + p.substr(1);
			if (fs::path(p).is_absolute()) {
				const std::string rel = ws.relative(fs::path(p));
				// the workspace's root itself: everything
				if (rel.empty() || files::same_path(fs::path(p), ws.folder())) {
					out.push_back("");
					continue;
				}
				p = rel;
			}
			std::vector<std::string> hits = scope::match_folders(folders, p);
			if (hits.empty()) unmatched.push_back(p);
			out.insert(out.end(), hits.begin(), hits.end());
		}
		return out;
	};
	const std::vector<std::string> only_p = strings_of(params["only"]), include_p = strings_of(params["include"]), exclude_p = strings_of(params["exclude"]);
	const bool reset = params["reset"].as_bool();
	if (!reset && only_p.empty() && include_p.empty() && exclude_p.empty())
		return text("search_scope_set needs include, exclude, only (folder names, paths or globs) or reset: true.", true);
	const std::vector<std::string> only = resolve(only_p), include = resolve(include_p), exclude = resolve(exclude_p);
	if (!unmatched.empty())
		return text(std::format("No folder of the workspace matches {} (nothing changed). search_scope_get lists the top folders.", join(unmatched)), true);
	const scope::SearchScope before = ws.search_scope();
	scope::SearchScope next = before;
	if (reset) next.reset();
	if (!only_p.empty()) next.only(only);
	if (!exclude.empty()) next.exclude(exclude);
	if (!include.empty()) next.include(include);
	ws.set_search_scope(next);
	// the card: what was asked, how many folders it named
	const std::string op = !only_p.empty() ? "only" : !exclude_p.empty() && include_p.empty() ? "exclude" : !include_p.empty() ? "include" : "reset";
	const std::vector<std::string>& patterns = !only_p.empty() ? only_p : !exclude_p.empty() && include_p.empty() ? exclude_p : include_p;
	const size_t named = !only_p.empty() ? only.size() : op == "exclude" ? exclude.size() : include.size();
	const std::string card = assistant::scope_card(op, patterns, named);
	app_.assistant().record(params["session"].as_string(), card, before);
	const std::vector<std::string> tops = ws.top_folders();
	std::vector<std::string> named_list = !only_p.empty() ? only : op == "exclude" ? exclude : include;
	return text(std::format("{}: {}. Now: {} ({} of {} top folders in scope). The user can undo it.", card, join(named_list),
		next.active() ? next.chip_text() : std::string("every folder searched"), next.count_in(tops), tops.size()));
}

Json EditorBridge::editor_commands(const Json& params) {
	const std::string query = scope::fold(params["query"].as_string());
	Json list = Json::array();
	size_t count = 0;
	for (const auto& c : app_.commands().all()) {
		if (c->title.empty() || (c->available && !c->available())) continue;
		if (!query.empty() && scope::fold(c->id + " " + c->title).find(query) == std::string::npos) continue;
		if (++count > 300) break;
		Json one = Json::object({ { "id", c->id }, { "title", c->title } });
		if (!c->keys.empty()) one.set("keys", CommandRegistry::display(c->keys));
		if (assistant::dangerous_command(c->id, c->title)) one.set("asks_first", true);
		list.push(std::move(one));
	}
	return text(Json::object({ { "commands", std::move(list) },
							   { "note", "run_editor_command {id} runs one (commands take no arguments; those with asks_first ask the user)" } })
			.dump());
}

void EditorBridge::run_editor_command(const Json& params, ipc::Server::Reply reply) {
	const std::string id = params["id"].as_string();
	const Command* c = app_.commands().find(id);
	auto answer = [reply](const std::string& message, bool error) { reply(Json::object({ { "result", text(message, error) } })); };
	if (!c) return answer("No command " + id + ": editor_commands lists them.", true);
	if (c->available && !c->available()) return answer(id + " is not available now.", true);
	if (const std::string why = CommandRegistry::blocked(id); !why.empty()) return answer(why, true);
	if (id.starts_with("assistant.")) return answer("The assistant's own commands are the user's.", true);
	const std::string session = params["session"].as_string();
	const std::string title = c->title.empty() ? id : c->title;
	auto run = [this, id, title, session, answer](bool yes) {
		if (!yes) return answer("The user did not let " + title + " run.", false);
		app_.assistant().record(session, "Ran " + title);
		app_.commands().run(id);
		answer("Ran " + title + ".", false);
	};
	if (!assistant::dangerous_command(id, c->title)) return run(true);
	// it quits, deletes, resets...: the user's word first (a card in the assistant, else the inbox)
	if (app_.assistant().confirm(session, "Run “" + title + "”?", run)) return;
	Inbox::Approval a;
	a.session = app_.sessions().resolve_session(session, fs::path(params["cwd"].as_string()));
	a.title = "Run the editor command “" + title + "”?";
	a.body = "An AI session asks to run `" + id + "` in the editor.";
	a.actions = { "Run" };
	a.timeout_s = 600;
	a.reply = [run](Json r) { run(r["result"]["text"].as_string() == "The user chose: Run"); };
	app_.inbox().request_approval(std::move(a));
}

bool EditorBridge::team_tool(const std::string& method, const Json& params, ipc::Server::Reply& reply) {
	static constexpr std::string_view kTools[] = { "team_list", "engines_list", "workflow_get", "teammate_set", "teammate_create", "workflow_set" };
	if (std::find(std::begin(kTools), std::end(kTools), method) == std::end(kTools)) return false;
	if (!team_store_) team_store_ = assistant::app_team_store(app_);
	auto answer = [reply](const std::string& message, bool error) { reply(Json::object({ { "result", text(message, error) } })); };
	if (method == "team_list" || method == "engines_list" || method == "workflow_get") {
		const Json r = method == "team_list" ? assistant::team_list(*team_store_)
			: method == "engines_list"       ? assistant::engines_list(*team_store_, params)
											 : assistant::workflow_get(*team_store_);
		if (r["error"].is_string()) answer(r["error"].as_string(), true);
		else answer(r.dump(), false);
		return true;
	}
	assistant::Change c = method == "teammate_set" ? assistant::teammate_set(*team_store_, params)
		: method == "teammate_create"            ? assistant::teammate_create(*team_store_, params)
												 : assistant::workflow_set(*team_store_, params);
	if (!c.apply) {
		answer(c.error.empty() ? c.done : c.error, !c.error.empty());
		return true;
	}
	// the user's word first, with the diff: a card in the assistant's drawer (another session: the inbox)
	const std::string session = params["session"].as_string();
	auto change = std::make_shared<assistant::Change>(std::move(c));
	std::weak_ptr<bool> alive = alive_;
	auto run = [this, alive, change, session, answer](bool yes) {
		const auto a = alive.lock();
		if (!a || !*a) return;
		if (!yes) return answer("The user did not apply it: nothing changed (" + change->title + ").", false);
		std::string error;
		if (!change->apply(error)) {
			app_.assistant().record(session, change->card + " \xE2\x80\x94 failed: " + error, std::nullopt, false);
			return answer("Could not apply it: " + error, true);
		}
		app_.assistant().record_change(session, change->card, change->undo, change->diff);
		std::string done = change->done;
		if (!change->notes.empty()) {
			done += "\nNotes:";
			for (const std::string& n : change->notes) done += "\n- " + n;
		}
		answer(done, false);
	};
	std::vector<std::string> detail = change->diff;
	for (const std::string& n : change->notes) detail.push_back("\xE2\x9A\xA0 " + n);
	if (app_.assistant().confirm(session, change->title, run, detail, "Apply")) return true;
	Inbox::Approval a;
	a.session = app_.sessions().resolve_session(session, fs::path(params["cwd"].as_string()));
	a.title = change->title;
	for (const std::string& line : detail) a.body += "- " + line + "\n";
	a.actions = { "Apply" };
	a.timeout_s = 600;
	a.reply = [run](Json r) { run(r["result"]["text"].as_string() == "The user chose: Apply"); };
	app_.inbox().request_approval(std::move(a));
	return true;
}

bool EditorBridge::engine_tool(const std::string& method, const Json& params, ipc::Server::Reply& reply) {
	if (method != "engine_setup_get" && method != "engine_mcp_add" && method != "engine_mcp_remove") return false;
	if (!team_store_) team_store_ = assistant::app_team_store(app_);
	auto answer = [reply](const std::string& message, bool error) { reply(Json::object({ { "result", text(message, error) } })); };
	const assistant::Pick pick = assistant::resolve_engine(params["engine"].as_string(), team_store_->engines(false, {}));
	if (!pick.found) {
		if (!pick.error.empty()) {
			answer(pick.error, true);
			return true;
		}
		std::string ids;
		for (const auto& e : engine::Registry::get().all()) ids += (ids.empty() ? "" : ", ") + e->id();
		answer(std::format("Which engine? ({})", ids), true);
		return true;
	}
	const std::string id = pick.value.empty() ? team_store_->default_engine() : pick.value;
	std::shared_ptr<const engine::Setup> setup = engine::setup_of(id);
	const engine::SetupContext ctx = app_.engines().context();
	const std::string session = params["session"].as_string();
	const std::string engine_name = setup->profile().name;
	std::weak_ptr<bool> alive = alive_;

	if (method == "engine_setup_get") {
		const engine::SetupStatus status = setup->status(engine::Detector::get().of(id));
		const std::vector<engine::SetupModel> models = setup->models();
		run_async_slow([setup, ctx, status, models, answer] {
			engine::SetupSnapshot s = engine::read_setup(*setup, ctx);
			s.status = status;
			s.models = models;
			post_ui([answer, text = engine::snapshot_json(s).dump()] { answer(text, false); });
		});
		return true;
	}

	if (!setup->caps().mcp_write) {
		std::string why;
		if (method == "engine_mcp_add") setup->mcp_add_argv({}, why);
		else setup->mcp_remove_argv({}, {}, why);
		answer(why + " (engine_setup_get lists its MCP servers, read only)", true);
		return true;
	}
	// the user's word first: a card in the assistant's drawer (another session: the inbox)
	auto ask = [this, session, params](const std::string& title, std::vector<std::string> detail, std::function<void(bool)> run) {
		if (app_.assistant().confirm(session, title, run, detail, "Apply")) return;
		Inbox::Approval a;
		a.session = app_.sessions().resolve_session(session, fs::path(params["cwd"].as_string()));
		a.title = title;
		for (const std::string& line : detail) a.body += "- " + line + "\n";
		a.actions = { "Apply" };
		a.timeout_s = 600;
		a.reply = [run](Json r) { run(r["result"]["text"].as_string() == "The user chose: Apply"); };
		app_.inbox().request_approval(std::move(a));
	};

	if (method == "engine_mcp_add") {
		engine::McpSpec spec;
		spec.name = params["name"].as_string();
		spec.command = params["command"].as_string_or(params["url"].as_string());
		for (const Json& a : params["args"].items()) spec.args.push_back(a.as_string());
		if (params["env"].is_object()) {
			for (const auto& [k, v] : params["env"].members()) spec.env.push_back(k + "=" + v.as_string());
		} else {
			for (const Json& e : params["env"].items()) spec.env.push_back(e.as_string());
		}
		spec.scope = params["scope"].as_string();
		const bool url = spec.command.starts_with("http://") || spec.command.starts_with("https://");
		spec.transport = url ? "http" : "stdio";
		if (spec.scope.empty() && !setup->caps().mcp_scopes.empty()) spec.scope = setup->caps().mcp_scopes.front();
		std::string error;
		// the command the card shows (values of the environment hidden)
		engine::McpSpec shown = spec;
		for (std::string& e : shown.env) e = e.substr(0, e.find('=')) + "=\xE2\x80\xA2\xE2\x80\xA2\xE2\x80\xA2";
		std::vector<std::string> argv = setup->mcp_add_argv(shown, error);
		if (spec.name.empty() || spec.command.empty()) error = "engine_mcp_add needs a name and a command (or url).";
		if (!error.empty()) {
			answer(error, true);
			return true;
		}
		std::string line;
		for (const std::string& w : argv) line += (line.empty() ? "" : " ") + w;
		const std::string title = "Add the MCP server \xE2\x80\x9C" + spec.name + "\xE2\x80\x9D to " + engine_name + "?";
		ask(title, { "runs: " + line, "scope: " + spec.scope }, [this, alive, setup, ctx, spec, session, engine_name, answer, line](bool yes) {
			if (!yes) return answer("The user did not apply it: nothing changed.", false);
			run_async_slow([this, alive, setup, ctx, spec, session, engine_name, answer, line] {
				const engine::OpResult r = setup->add_mcp(ctx, spec);
				post_ui([this, alive, setup, ctx, spec, session, engine_name, answer, line, r] {
					const auto a = alive.lock();
					if (!a || !*a) return;
					if (!r.ok) {
						app_.assistant().record(session, engine_name + ": adding " + spec.name + " \xE2\x80\x94 failed: " + r.error, std::nullopt, false);
						return answer("Could not add it: " + r.error, true);
					}
					// Undo: removed again through the same CLI
					auto undo = [setup, ctx, spec] {
						run_async_slow([setup, ctx, spec] { setup->remove_mcp(ctx, spec.name, spec.scope); });
					};
					app_.assistant().record_change(session, engine_name + ": added MCP server " + spec.name, undo, { line });
					answer(engine_name + ": added the MCP server " + spec.name + " (" + spec.scope + "). New sessions of " + engine_name + " have it.", false);
				});
			});
		});
		return true;
	}

	// engine_mcp_remove: the server as listed (its scope, its project), then the user's word
	const std::string name = params["name"].as_string();
	if (name.empty()) {
		answer("engine_mcp_remove needs the server's name (engine_setup_get lists them).", true);
		return true;
	}
	run_async_slow([this, alive, setup, ctx, name, answer, ask, session, engine_name, scope = params["scope"].as_string()] {
		std::string error;
		const std::vector<engine::McpEntry> list = setup->mcp_servers(ctx, error);
		post_ui([this, alive, setup, ctx, name, answer, ask, session, engine_name, list, error, scope] {
			const auto a = alive.lock();
			if (!a || !*a) return;
			const engine::McpEntry* found = nullptr;
			for (const engine::McpEntry& e : list) {
				if (e.name == name && (scope.empty() || e.scope == scope)) found = &e;
			}
			if (!found) return answer("No MCP server " + name + " in " + engine_name + (error.empty() ? std::string() : " (" + error + ")") + ".", true);
			if (!found->removable) return answer(name + " comes with a plugin: it is not removed on its own.", true);
			const engine::McpEntry e = *found;
			std::string why;
			std::string line;
			for (const std::string& w : setup->mcp_remove_argv(e.name, e.scope, why)) line += (line.empty() ? "" : " ") + w;
			ask("Remove the MCP server \xE2\x80\x9C" + e.name + "\xE2\x80\x9D from " + engine_name + "?",
				{ "runs: " + line, "was: " + e.transport + " " + e.target, "no Undo: add it again with its command to bring it back" },
				[this, alive, setup, ctx, e, session, engine_name, answer](bool yes) {
					if (!yes) return answer("The user did not apply it: nothing changed.", false);
					run_async_slow([this, alive, setup, ctx, e, session, engine_name, answer] {
						const engine::OpResult r = setup->remove_mcp(ctx, e.name, e.scope, e.project);
						post_ui([this, alive, e, session, engine_name, answer, r] {
							const auto a = alive.lock();
							if (!a || !*a) return;
							app_.assistant().record(session, engine_name + ": removed MCP server " + e.name + (r.ok ? std::string() : " \xE2\x80\x94 failed: " + r.error), std::nullopt, r.ok);
							if (r.ok) answer(engine_name + ": removed the MCP server " + e.name + ".", false);
							else answer("Could not remove it: " + r.error, true);
						});
					});
				});
		});
	});
	return true;
}

namespace {

// the workspaces the editor knows (the repository index's roots, the last project): open_git and
// open_workspace find one there with no folder open (local folders that still exist; a test's
// temporary ones left out)
std::vector<gitstatus::IndexedRoot> known_workspaces(const fs::path& last_project) {
	std::vector<gitstatus::IndexedRoot> known = gitstatus::load_all_indexes(files::config_dir());
	std::error_code error;
	const std::string temp = files::generic(fs::temp_directory_path(error));
	std::erase_if(known, [&](const gitstatus::IndexedRoot& w) {
		std::error_code e;
		const std::string path = files::generic(w.root);
		return remote::is_remote_path(w.root) || !fs::is_directory(w.root, e) || (!temp.empty() && path.starts_with(temp)) ||
			path.starts_with("/tmp/") || path.starts_with("/private/var/folders/") || path.starts_with("/var/folders/");
	});
	if (!last_project.empty() && !remote::is_remote_path(last_project) &&
		std::none_of(known.begin(), known.end(), [&](const gitstatus::IndexedRoot& w) { return files::same_path(w.root, last_project); }))
		known.push_back({ last_project, {} });
	return known;
}

// a repository from its files: the branch checked out (HEAD), a merge in progress, a local branch
assistant::RepoCandidate candidate_of(const gitstatus::RepoInfo& repo, const std::string& branch) {
	assistant::RepoCandidate c;
	c.root = files::generic(repo.root);
	std::string head;
	if (files::read(repo.git_dir / "HEAD", head) && head.starts_with("ref: refs/heads/")) {
		c.branch = head.substr(16);
		while (!c.branch.empty() && (c.branch.back() == '\n' || c.branch.back() == '\r' || c.branch.back() == ' ')) c.branch.pop_back();
	}
	std::error_code error;
	c.busy = fs::exists(repo.git_dir / "MERGE_HEAD", error);
	if (!branch.empty() && c.branch != branch) {
		const fs::path common = repo.common_dir.empty() ? repo.root / ".git" : repo.common_dir;
		std::string packed;
		c.has_branch = fs::exists(common / "refs" / "heads" / fs::path(branch), error) ||
			(files::read(common / "packed-refs", packed) && packed.find(" refs/heads/" + branch + "\n") != std::string::npos);
	}
	return c;
}

} // namespace

bool EditorBridge::switch_workspace(const fs::path& folder) {
	Workspace& ws = app_.workspace();
	ws.open_folder(folder);
	const auto& roots = ws.roots().list();
	return std::any_of(roots.begin(), roots.end(), [&](const WorkspaceRoot& r) { return files::same_path(r.path, folder); }) ||
		(!ws.file().empty() && files::same_path(ws.file(), folder));
}

Json EditorBridge::open_git(const Json& params) {
	const std::string view = params["view"].as_string_or("studio");
	if (view != "merge" && view != "studio" && view != "conflicts" && view != "history")
		return text("open_git view is merge, studio, conflicts or history.", true);
	const std::string branch = params["branch"].as_string(), repo = params["repo"].as_string();
	Workspace& ws = app_.workspace();
	// the workspace's repositories as the status engine knows them
	std::vector<assistant::RepoCandidate> candidates;
	std::vector<fs::path> roots;
	for (const auto& [key, snap] : app_.git().repo_statuses()) {
		if (!snap) continue;
		assistant::RepoCandidate c = candidate_of(snap->repo, branch);
		c.branch = snap->status.branch;
		c.busy = snap->status.count_conflicts() > 0 || c.busy;
		candidates.push_back(std::move(c));
		roots.push_back(snap->repo.root);
	}
	const bool asked = !repo.empty() || !branch.empty();
	assistant::RepoPick pick = assistant::pick_repo(candidates, repo, branch);
	fs::path where, open_first; // open_first: the workspace to open before (the repository is not in this one)
	std::string current;
	auto list_choices = [&](const assistant::RepoPick& p, const std::vector<assistant::RepoCandidate>& list) {
		std::vector<std::string> names;
		for (int i : p.choices) {
			const auto& c = list[static_cast<size_t>(i)];
			names.push_back(std::format("{} ({}{})", files::name_of(c.root), c.root, c.branch.empty() ? std::string() : ", " + c.branch));
		}
		return text(p.error + (names.empty() ? std::string() : " " + join(names, 20)), true);
	};
	if (pick.index >= 0) {
		where = roots[static_cast<size_t>(pick.index)];
		current = candidates[static_cast<size_t>(pick.index)].branch;
	} else if (!pick.choices.empty()) {
		return list_choices(pick, candidates);
	} else if (!asked && !app_.git().repo_root().empty()) {
		where = app_.git().repo_root();
		current = app_.git().branch();
	} else {
		// not in this workspace (or no folder open): a path, else every workspace the editor knows
		const std::vector<gitstatus::IndexedRoot> known = known_workspaces(ws.last_project());
		std::vector<std::string> folders;
		for (const auto& w : known) folders.push_back(files::generic(w.root));
		std::error_code error;
		if (!repo.empty() && fs::path(repo).is_absolute() && fs::is_directory(repo, error)) {
			const std::optional<gitstatus::RepoInfo> info = gitfiles::locate(fs::path(repo));
			if (!info) return text(repo + " is not in a git repository.", true);
			where = info->root;
			current = candidate_of(*info, branch).branch;
		} else {
			std::vector<assistant::RepoCandidate> others;
			std::vector<fs::path> other_roots;
			for (const auto& w : known) {
				for (const gitstatus::RepoInfo& r : w.repos) {
					if (std::any_of(other_roots.begin(), other_roots.end(), [&](const fs::path& p) { return files::same_path(p, r.root); })) continue;
					if (!fs::is_directory(r.root, error)) continue;
					others.push_back(candidate_of(r, branch));
					other_roots.push_back(r.root);
				}
			}
			if (!asked) {
				std::vector<std::string> names;
				for (const auto& c : others) names.push_back(files::name_of(c.root));
				return text(ws.has_folder() ? std::string("This workspace has no git repository: name one with repo.") +
							(names.empty() ? std::string() : " Known: " + join(names, 30))
						: std::string("No folder is open: name the repository with repo (or branch), or open a workspace with open_workspace.") +
							(names.empty() ? std::string() : " Known repositories: " + join(names, 30)),
					true);
			}
			const assistant::RepoPick other = assistant::pick_repo(others, repo, branch);
			if (!other.choices.empty()) return list_choices(other, others);
			if (other.index < 0) {
				std::vector<std::string> names;
				for (const auto& c : others) names.push_back(files::name_of(c.root));
				return text((ws.has_folder() ? pick.error : other.error) + " (looked in this workspace and in the " +
								std::to_string(known.size()) + " known ones" + (names.empty() ? std::string(")") : "; known repositories: " + join(names, 30) + ")"),
					true);
			}
			where = other_roots[static_cast<size_t>(other.index)];
			current = others[static_cast<size_t>(other.index)].branch;
		}
		// the workspace it belongs to (the deepest known one that holds it), else the repository itself
		const int w = assistant::workspace_of(folders, files::generic(where));
		open_first = w >= 0 ? known[static_cast<size_t>(w)].root : where;
		const auto& open_roots = ws.roots().list();
		const bool inside = std::any_of(open_roots.begin(), open_roots.end(), [&](const WorkspaceRoot& r) {
			const std::string root = files::generic(r.path), path = files::generic(where);
			return path == root || (path.size() > root.size() && path.starts_with(root) && path[root.size()] == '/');
		});
		if (inside) open_first.clear();
	}
	if (where.empty()) return text("No repository is open: name one with repo or branch.", true);
	const std::string name = where.filename().string();
	if (!open_first.empty() && !switch_workspace(open_first))
		return text(std::format("{} is in the workspace {}, which did not open (unsaved files kept?).", name, files::generic(open_first)), true);
	std::string note;
	if (!branch.empty() && branch != current)
		note = std::format(" ({} is not checked out there: {} is; Git Studio shows the repository, its branch picker switches)", branch, current);
	if (!open_first.empty()) note += std::format(" (opened the workspace {} first)", files::generic(open_first));
	app_.git().show_repo(where, [this, view, name] {
		Git& git = app_.git();
		const int conflicts = git.status().count_conflicts();
		if ((view == "merge" || view == "conflicts") && conflicts > 0) {
			if (view == "conflicts") git.show_conflicts();
			else git.resolve();
		} else if (view == "history") {
			app_.commands().run("git.history");
		} else {
			app_.layout().open_panel(ToolPanel::Git);
			if (view == "merge" || view == "conflicts") app_.status("{}: no merge in progress, no conflict: Git Studio shows the repository.", name);
		}
	});
	app_.assistant().record(params["session"].as_string(), std::format("Git: {} of {}{}", view, name, branch.empty() ? std::string() : " · " + branch));
	return text(std::format("Opening git's {} view for {} ({}){}.", view, name, files::generic(where), note));
}

Json EditorBridge::open_workspace(const Json& params) {
	const std::string path = params["path"].as_string(), name = params["name"].as_string();
	Workspace& ws = app_.workspace();
	fs::path target;
	if (!path.empty()) {
		std::error_code error;
		target = fs::path(path);
		if (remote::is_remote_path(target)) return text("open_workspace opens local folders (a remote one: Open Recent).", true);
		if (!fs::exists(target, error)) return text("No such folder: " + path, true);
	} else {
		const std::vector<gitstatus::IndexedRoot> known = known_workspaces(ws.last_project());
		std::vector<std::string> folders;
		for (const auto& w : known) folders.push_back(files::generic(w.root));
		const assistant::WorkspacePick pick = assistant::pick_workspace(folders, name);
		if (pick.index < 0) {
			std::vector<std::string> names;
			const bool all = pick.choices.empty();
			for (size_t i = 0; i < folders.size(); ++i) {
				if (all || std::find(pick.choices.begin(), pick.choices.end(), static_cast<int>(i)) != pick.choices.end())
					names.push_back(std::format("{} ({})", files::name_of(folders[i]), folders[i]));
			}
			if (name.empty()) return text(names.empty() ? "No known workspace yet: give a path." : "Known workspaces: " + join(names, 40) + ".");
			return text(pick.error + (names.empty() ? std::string() : (pick.choices.empty() ? " Known: " : " ") + join(names, 40)), true);
		}
		target = known[static_cast<size_t>(pick.index)].root;
	}
	if (ws.has_folder() && ws.roots().list().size() == 1 && files::same_path(ws.roots().list().front().path, target))
		return text(files::generic(target) + " is already open.");
	if (!switch_workspace(target)) return text(std::format("{} did not open (unsaved files kept, or not a folder).", files::generic(target)), true);
	app_.assistant().record(params["session"].as_string(), "Opened the workspace " + files::name_of(files::generic(target)));
	return text(std::format("Opened the workspace {}.", files::generic(target)));
}

Json EditorBridge::open_view(const Json& params) {
	std::string name = scope::fold(params["name"].as_string());
	if (name.empty()) return text("open_view needs a name: " + join(assistant::view_names(), 40), true);
	auto open = [&](const char* command, const std::string& title) {
		app_.commands().run(command);
		app_.assistant().record(params["session"].as_string(), "Opened " + title);
		return text("Opened " + title + ".");
	};
	if (name.starts_with("settings")) {
		static const std::pair<const char*, int> sections[] = { { "editor", 0 }, { "appearance", 1 }, { "theme", 1 }, { "keymap", 2 },
			{ "shortcuts", 3 }, { "keyboard", 3 }, { "files", 4 }, { "search", 4 }, { "git", 5 }, { "review", 5 }, { "ai", 6 }, { "engines", 6 },
			{ "sessions", 7 }, { "claude", 7 }, { "approval", 7 }, { "panels", 8 }, { "remote", 9 }, { "privacy", 10 }, { "account", 11 } };
		const std::string section = name.size() > 9 ? name.substr(9) : std::string();
		int index = -1;
		for (const auto& [key, i] : sections) {
			if (!section.empty() && section.starts_with(key)) {
				index = i;
				break;
			}
		}
		if (!section.empty() && index < 0) return text("No Settings section " + section + ": editor, appearance, keymap, shortcuts, files, git, ai, sessions, panels, remote, privacy, account.", true);
		app_.layout().open_settings(index);
		app_.assistant().record(params["session"].as_string(), section.empty() ? "Opened Settings" : "Opened Settings \xE2\x80\xBA " + section);
		return text(section.empty() ? "Opened Settings." : "Opened Settings at " + section + ".");
	}
	static const std::pair<const char*, std::pair<const char*, const char*>> views[] = {
		{ "pipelines", { "ci.show", "Pipelines & MRs" } }, { "merge_requests", { "ci.mrs", "Merge Requests" } }, { "mrs", { "ci.mrs", "Merge Requests" } },
		{ "containers", { "containers.show", "Containers" } }, { "run", { "run.show", "Run" } }, { "board", { "board.show", "the Bots Board" } },
		{ "background", { "background.show", "Background" } }, { "inbox", { "inbox.show", "Waiting for You" } }, { "routines", { "routines.show", "Routines" } },
		{ "team", { "team.show", "Team" } }, { "flows", { "flows.show", "the flow graph" } }, { "hub", { "ai.mcp_servers", "the AI hub (MCP Servers)" } }, { "engines", { "ai.engines", "Engines" } }, { "connectors", { "ai.mcp_servers", "MCP Servers (every engine's)" } }, { "mcp_servers", { "ai.mcp_servers", "MCP Servers (every engine's)" } }, { "skills", { "ai.skills", "Skills (every engine's)" } },
		{ "search", { "search.show", "Search in Files" } }, { "explorer", { "sidebar.explorer", "the File Explorer" } }, { "git", { "git.studio", "Git Studio" } },
		{ "terminal", { "terminal.toggle", "the terminal" } }, { "sessions", { "claude.sessions", "the AI sessions" } },
		{ "shortcuts", { "settings.shortcuts", "Keyboard Shortcuts" } } };
	for (const auto& [key, what] : views) {
		if (name == key) {
			if (!app_.commands().find(what.first)) break;
			return open(what.first, what.second);
		}
	}
	return text("No view " + name + ". Views: " + join(assistant::view_names(), 40), true);
}

Json EditorBridge::editor_state(const Json& params) {
	Json out = Json::object();
	const std::string key = app_.sessions().resolve_session(params["session"].as_string(), fs::path(params["cwd"].as_string()));
	if (!key.empty()) {
		Json session = Json::object({ { "title", app_.sessions().session_title(key) }, { "folder", files::generic(app_.sessions().session_folder(key)) },
			{ "is_context", key == app_.sessions().context_session() } });
		if (const auto* st = app_.sessions().session_status(key)) session.set("status", st->text);
		out.set("session", std::move(session));
	}
	Json roots = Json::array();
	for (const WorkspaceRoot& r : app_.workspace().roots().list()) roots.push(files::generic(r.path));
	out.set("workspace_folders", std::move(roots));
	Json tabs = Json::array();
	for (const auto& doc : app_.docs().all()) {
		if (!doc->untitled()) tabs.push(files::generic(doc->path()));
	}
	out.set("open_files", std::move(tabs));
	if (Document* doc = app_.docs().current(); doc && !doc->untitled()) {
		const TextPos pos = doc->cursor();
		Json active = Json::object({ { "path", files::generic(doc->path()) }, { "line", pos.line + 1 }, { "column", pos.column + 1 },
			{ "language", doc->language() }, { "modified", doc->modified() } });
		TextRange range;
		if (doc->selection(range)) {
			std::string sel = doc->selected_text();
			if (sel.size() > 4000) sel = sel.substr(0, 4000) + "\n[...truncated]";
			active.set("selection", Json::object({ { "from_line", range.from.line + 1 }, { "to_line", range.to.line + 1 }, { "text", sel } }));
		}
		out.set("active_file", std::move(active));
	}
	Json places = Json::array();
	for (const auto& p : app_.sessions().working_projects()) {
		if (p.root.empty()) continue;
		places.push(Json::object({ { "path", files::generic(p.root) }, { "branch", p.branch }, { "worktree", p.worktree },
			{ "changed_files", p.changed }, { "added", p.added }, { "removed", p.removed } }));
	}
	out.set("places", std::move(places));
	return out;
}

Json EditorBridge::open_file(const Json& params) {
	const fs::path path = tool_path(params, "path");
	std::error_code ec;
	if (path.empty() || !fs::is_regular_file(path, ec)) return text("No such file: " + files::generic(path), true);
	const int line = std::max(1, params["line"].as_int(1));
	const int line_end = std::max(line, params["line_end"].as_int(line));
	Document* doc = app_.docs().open_at(path, { line - 1, 0 });
	if (!doc) return text("Cannot open " + files::generic(path), true);
	if (params.has("line")) {
		const int last = std::min(line_end - 1, std::max(0, doc->line_count() - 1));
		doc->select({ line - 1, 0 }, { last, static_cast<int>(doc->line(last).size()) });
		doc->scroll_to_line(line - 1);
	}
	doc->focus();
	Rwindow_focus(app_.window());
	return text(std::format("Opened {} at line {}", files::generic(path), line));
}

Json EditorBridge::show_diff(const Json& params) {
	const std::string key = app_.sessions().resolve_session(params["session"].as_string(), fs::path(params["cwd"].as_string()));
	if (key.empty()) return text("No AI session of the editor matches this one.", true);
	std::string message;
	const bool ok = app_.sessions().show_session_diff(key, tool_path(params, "path"), tool_path(params, "place"), message);
	return text(message, !ok);
}

Json EditorBridge::mark_for_review(const Json& params) {
	const std::string key = app_.sessions().resolve_session(params["session"].as_string(), fs::path(params["cwd"].as_string()));
	if (key.empty()) return text("No AI session of the editor matches this one: open it in the editor first.", true);
	std::vector<Sessions::ReviewMark> marks;
	for (const Json& f : params["files"].items()) {
		Json one = f.is_object() ? f : Json::object({ { "path", f } });
		if (params["cwd"].is_string()) one.set("cwd", params["cwd"]);
		const fs::path path = tool_path(one, "path");
		if (path.empty()) continue;
		Sessions::ReviewMark m;
		m.path = files::generic(path);
		m.note = f["note"].as_string();
		marks.push_back(std::move(m));
	}
	if (marks.empty()) return text("mark_for_review needs files: [{path, note}].", true);
	const size_t n = marks.size();
	app_.sessions().mark_for_review(key, std::move(marks), params["summary"].as_string());
	return text(std::format("{} file{} marked for review in the editor (top of the session's AI CHANGES, flagged).", n, n == 1 ? "" : "s"));
}

Json EditorBridge::add_place(const Json& params) {
	const std::string key = app_.sessions().resolve_session(params["session"].as_string(), fs::path(params["cwd"].as_string()));
	if (key.empty()) return text("No AI session of the editor matches this one.", true);
	std::string message;
	const bool ok = app_.sessions().add_session_place(key, tool_path(params, "path"), message);
	return text(message, !ok);
}

Json EditorBridge::run_targets() {
	RunCenter& run = app_.run_center();
	const Json list = run.targets_json();
	if (list.size() == 0)
		return text("Nothing to run in the user's places: no docker-compose.yml / compose.yaml, Go main package, Spring Boot "
					"(Maven / Gradle) or [[run]] target in editor.toml.");
	std::string out = "Run targets (id, name, kind, state, ports):\n";
	for (const Json& t : list.items()) {
		out += std::format("- {} | {} | {} | {}", t["id"].as_string(), t["name"].as_string(), t["kind"].as_string(), t["state"].as_string());
		std::string ports;
		for (const Json& p : t["ports"].items()) ports += (ports.empty() ? "" : ", ") + p.as_string();
		if (!ports.empty()) out += " | ports " + ports;
		if (t["exit_code"].is_number()) out += std::format(" | exit {}", t["exit_code"].as_int());
		out += "\n";
	}
	return text(out);
}

Json EditorBridge::run_action(const std::string& method, const Json& params) {
	RunCenter& run = app_.run_center();
	std::string error;
	const run::Target* t = run.resolve(params["target"].as_string(), error);
	if (!t) return text(error, true);
	if (method == "run_start") return text(run.start(*t, params["rebuild"].as_bool()));
	if (method == "run_stop") return text(run.stop(*t));
	return text(run.restart(*t, params["rebuild"].as_bool()));
}

Json EditorBridge::set_status(const Json& params) {
	const std::string key = app_.sessions().resolve_session(params["session"].as_string(), fs::path(params["cwd"].as_string()));
	if (key.empty()) return text("No AI session of the editor matches this one.", true);
	Sessions::AgentStatus status;
	status.text = params["text"].as_string();
	status.state = params["state"].as_string_or("working");
	if (status.state != "working" && status.state != "waiting" && status.state != "done" && status.state != "error") status.state = "working";
	app_.sessions().set_session_status(key, status);
	return text("Status shown: " + status.text);
}

// ---------------------------------------------------------------------------
//  ask_user: a dialog in front of the user; the tool call waits for it
// ---------------------------------------------------------------------------

void EditorBridge::ask(Question question) {
	questions_.push_back(std::move(question));
	if (!asking_) show_next_question();
}

void EditorBridge::show_next_question() {
	if (asking_ || questions_.empty()) return;
	const Question& q = questions_.front();
	const std::string who = q.session.empty() ? std::string("Agent") : app_.sessions().session_title(q.session);
	std::string options_xml;
	for (size_t i = 0; i < q.options.size(); ++i) {
		options_xml += std::format(R"(<Button Name="ask.option.{}" Style="Flat" Slot.HAlign="Left">&#x203A;  {}</Button>)", i, escape_xml(q.options[i]));
	}
	const std::string xml = std::format(
		R"(<Border Class="overlay" Padding="16" MinWidth="480" MaxWidth="680">
			<VBox Spacing="10">
				<HBox Spacing="8">
					<Label Class="section">&#x2726;  CLAUDE ASKS</Label>
					<Label Class="muted" Slot.Fill="1">{}</Label>
				</HBox>
				<Label Wrap="true" TextSize="15">{}</Label>
				<VBox Name="ask.options" Spacing="4">{}</VBox>
				<TextInput Name="ask.input" Placeholder="{}"/>
				<HBox Spacing="8">
					<Label Name="ask.timer" Class="dim" Slot.VAlign="Center" Slot.Fill="1"/>
					<Button Name="ask.decline" Style="Flat">Decline</Button>
					<Button Name="ask.send" Style="Primary">Answer</Button>
				</HBox>
			</VBox>
		</Border>)",
		escape_xml(who), escape_xml(q.question), options_xml, q.options.empty() ? "Your answer" : "Or type another answer");
	dialog_ = Rwidget_create_from_xml(xml.c_str(), xml.size());
	if (dialog_ == R_INVALID_ID) {
		finish_question(text("The editor could not show the question.", true));
		return;
	}
	asking_ = true;
	shown_options_ = q.options;
	answer_input_ = Rwidget_find(dialog_, "ask.input");
	for (size_t i = 0; i < q.options.size(); ++i) {
		const Rid b = Rwidget_find(dialog_, std::format("ask.option.{}", i).c_str());
		Rwidget_set_user_handle(b, reinterpret_cast<void*>(static_cast<uintptr_t>(i + 2)));
		Rbutton_set_clicked_callback(b, &EditorBridge::on_option_clicked, this);
	}
	Rwidget_set_user_handle(Rwidget_find(dialog_, "ask.send"), reinterpret_cast<void*>(static_cast<uintptr_t>(1)));
	Rbutton_set_clicked_callback(Rwidget_find(dialog_, "ask.send"), &EditorBridge::on_option_clicked, this);
	Rwidget_set_user_handle(Rwidget_find(dialog_, "ask.decline"), nullptr);
	Rbutton_set_clicked_callback(Rwidget_find(dialog_, "ask.decline"), &EditorBridge::on_option_clicked, this);
	Rtext_input_set_committed_callback(answer_input_, [](Rid input, const char*, void*) { Rdialog_close(input, 1); }, nullptr);
	set_text(Rwidget_find(dialog_, "ask.timer"), std::format("waits {} min", (q.timeout_s + 59) / 60));
	// the session's tab comes forward: the question is about its work
	if (!q.session.empty()) app_.sessions().open_session(q.session);
	Rwindow_focus(app_.window());
	Rdialog_open(app_.window(), dialog_, &EditorBridge::on_question_closed, this);
	Rwidget_focus(answer_input_);
	question_timer_.start(static_cast<double>(q.timeout_s), false, [this] {
		if (dialog_ != R_INVALID_ID) Rdialog_close(dialog_, -1);
	});
}

void EditorBridge::on_option_clicked(Rid button, void*) {
	const auto handle = reinterpret_cast<uintptr_t>(Rwidget_get_user_handle(button));
	Rdialog_close(button, static_cast<int>(handle)); // 0 decline, 1 the typed answer, 2.. an option
}

void EditorBridge::on_question_closed(Rid, int result, void* user_data) {
	auto* self = static_cast<EditorBridge*>(user_data);
	std::string typed;
	if (self->answer_input_ != R_INVALID_ID) {
		const char* t = Rtext_input_get_text(self->answer_input_);
		typed = t ? t : "";
	}
	Json answer;
	if (result >= 2 && static_cast<size_t>(result - 2) < self->shown_options_.size()) {
		answer = Json::object({ { "text", "The user answered: " + self->shown_options_[static_cast<size_t>(result - 2)] }, { "is_error", false } });
	} else if (result == 1 && !typed.empty()) {
		answer = Json::object({ { "text", "The user answered: " + typed }, { "is_error", false } });
	} else if (result == -1) {
		answer = text("The user did not answer in time. Go on with your best judgement or ask again later.", false);
	} else {
		answer = text("The user declined to answer.", false);
	}
	self->dialog_ = R_INVALID_ID;
	self->answer_input_ = R_INVALID_ID;
	self->finish_question(std::move(answer));
}

void EditorBridge::finish_question(Json answer) {
	question_timer_.cancel();
	if (!questions_.empty()) {
		questions_.front().reply(Json::object({ { "result", std::move(answer) } }));
		questions_.pop_front();
	}
	asking_ = false;
	// the next question after this frame (the dialog is still closing)
	std::weak_ptr<bool> alive = alive_;
	post_ui([this, alive] {
		if (const auto a = alive.lock(); a && *a) show_next_question();
	});
}

void EditorBridge::answer_question(const std::string& answer, bool decline) {
	if (dialog_ == R_INVALID_ID) return;
	if (!decline && answer_input_ != R_INVALID_ID) Rtext_input_set_text(answer_input_, answer.c_str());
	Rdialog_close(dialog_, decline ? 0 : 1);
}

} // namespace ed
