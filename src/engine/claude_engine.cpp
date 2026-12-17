#include "engine/claude_engine.hpp"

#include "session/agent_protocol.hpp"
#include "session/attachments.hpp"
#include "session/session_model.hpp"
#include "core/brand.hpp"
#include "core/files.hpp"
#include "core/log.hpp"
#include "core/process.hpp"
#include "remote/host.hpp"
#include "core/raven.hpp"
#include "engine/slash_commands.hpp"
#include "panels/claude_integration.hpp"
#include "team/claude_config.hpp"
#include "team/workflow.hpp"

#include <cctype>
#include <format>
#include <map>
#include <mutex>

namespace ed::engine {

// ---------------------------------------------------------------------------
//  Session: one `claude -p` process
// ---------------------------------------------------------------------------

// shared with the reader threads, which outlive nothing they touch: the session is reached
// only from the UI thread, after checking `alive`
struct ClaudeEngineSession::Inbox {
	std::mutex mutex;
	std::string partial;            // reader thread only
	std::vector<std::string> lines; // complete lines, for the UI thread
	std::string errors;             // stderr tail
	bool scheduled = false;
	bool exited = false;
	int exit_code = 0;
};

struct ClaudeEngineSession::Impl {
	ClaudeEngineSession* self = nullptr;
	EngineProfile profile;
	std::unique_ptr<Process> process;
	std::shared_ptr<Inbox> inbox;
	std::shared_ptr<bool> alive = std::make_shared<bool>(true);
	std::string init_request;
	int request_counter = 0;
	bool exit_reported = false;
	std::map<std::string, bool> title_requests; // generate_session_title in flight: request id -> persist
	// the other control requests in flight: request id -> (subtype, its MCP server)
	std::map<std::string, std::pair<std::string, std::string>> requests;
	bool mcp_asked = false; // mcp_status asked once the handshake is done

	std::string next_request_id() { return std::format("ed_{}", ++request_counter); }
	// a control request whose answer becomes an event (see control_answer)
	void ask(Json request, const std::string& server = {}) {
		if (!process) return;
		const std::string id = next_request_id();
		requests[id] = { request["subtype"].as_string(), server };
		write(session::control_request_line(id, std::move(request)));
	}
	void control_answer(const std::string& subtype, const std::string& server, const Json& response, std::vector<Event>& out);
	void write(const std::string& line) {
		if (!process) return;
		// what the editor sends Claude Code's control channel: in the log, to diagnose a lost prompt
		if (line.starts_with("{\"type\":\"control_")) {
			if (const auto value = Json::parse(line); value)
				if (const std::string text = session::control_log_line("out", *value); !text.empty()) log::info(text);
		}
		process->write(line);
	}
	void drain();
	void handle(std::string_view text, std::vector<Event>& out);
};

ClaudeEngineSession::ClaudeEngineSession(EngineProfile profile) : impl_(std::make_unique<Impl>()) {
	impl_->self = this;
	impl_->profile = std::move(profile);
}

ClaudeEngineSession::~ClaudeEngineSession() {
	*impl_->alive = false;
	impl_->process.reset(); // terminates and joins the readers
}

bool ClaudeEngineSession::running() const { return impl_->process && impl_->process->running(); }

bool ClaudeEngineSession::start(const StartParams& params) {
	if (running()) return true;
	Impl& im = *impl_;
	im.process.reset();
	im.exit_reported = false;
	im.mcp_asked = false;
	im.requests.clear();
	auto inbox = std::make_shared<Inbox>();
	im.inbox = inbox;
	std::weak_ptr<bool> alive = im.alive;
	Impl* impl = impl_.get();
	auto schedule = [impl, inbox, alive] {
		// once per frame however many chunks arrive
		{
			std::lock_guard lock(inbox->mutex);
			if (inbox->scheduled) return;
			inbox->scheduled = true;
		}
		post_events([impl, alive] {
			if (const auto a = alive.lock(); a && *a) impl->drain();
		});
	};
	std::vector<std::string> argv = session::agent_argv(params.resume_id, params.model, params.permission_mode, params.agents_file,
		params.native_agent.empty() ? params.agent : params.native_agent, // a bot run as another Claude Code agent (its persona)
		is_remote_cwd(params.cwd) ? std::vector<std::string>{} : params.add_dirs); // (a remote session: its host's folders, not these)
	// the profile's command and arguments ([ai.engines.claude]), unless ODIN_CLAUDE_CMD overrides it (tests, a wrapper)
	if (const char* override_cmd = brand::env(session::kCommandEnv); !(override_cmd && *override_cmd) && im.profile.kind == EngineKind::Claude)
		apply_profile_command(im.profile, argv);
	std::vector<std::string> env = params.extra_env;
	env.insert(env.end(), im.profile.env.begin(), im.profile.env.end());
	if (!params.system_prompt.empty()) {
		argv.push_back("--append-system-prompt");
		argv.push_back(params.system_prompt);
	}
	std::vector<std::string> disallowed = params.disallowed_tools;
	if (!params.mcp_config.empty()) {
		argv.push_back("--mcp-config");
		argv.push_back(params.mcp_config);
	} else if (!params.extra_env.empty() && !is_remote_cwd(params.cwd)) {
		// the editor's plugin is installed but its MCP server is another copy of the program or an
		// older version (its tool list is not this editor's): this editor's own server, as "odin",
		// and the plugin's tools hidden (the same tools twice, the older ones answering wrong)
		const panels::IntegrationState state = panels::load_integration_state();
		if (state.installed && !panels::integration_serves(state, files::executable_path())) {
			argv.push_back("--mcp-config");
			argv.push_back(panels::mcp_json(files::executable_path(), "odin", {}));
			disallowed.push_back(panels::kPluginToolsPrefix);
		}
	}
	if (!disallowed.empty()) {
		std::string list;
		for (const std::string& t : disallowed) list += (list.empty() ? "" : ",") + t;
		argv.push_back("--disallowedTools");
		argv.push_back(list);
	}
	// on a remote (docs/remote.md, phase 2): the editor's MCP server is the remote server's own
	// `--mcp` (its calls come back over the connection), the team file goes inline (it is this
	// computer's), the process runs there through the routing of Process::spawn
	if (const remote::Located at = is_remote_cwd(params.cwd) ? remote::host_for(params.cwd) : remote::Located{}; at.host) {
		// (the editor's plugin installed there brings the same server: not twice)
		if (const std::string exe = at.host->server_executable(); !exe.empty() && !panels::remote_integration_current(at.host->target().key())) {
			argv.push_back("--mcp-config");
			argv.push_back(Json::object({ { "mcpServers", Json::object({ { "odin",
				Json::object({ { "command", exe }, { "args", Json::array({ "--mcp" }) } }) } }) } }).dump());
		}
		if (!params.agents_file.empty()) {
			std::string team;
			for (size_t i = 0; i + 1 < argv.size(); ++i) {
				if (argv[i] == "--agents" && argv[i + 1] == params.agents_file && files::read(params.agents_file, team)) argv[i + 1] = team;
			}
		}
	}
	im.process = Process::spawn(argv, params.cwd,
		[inbox, schedule](std::string_view chunk) {
			{
				std::lock_guard lock(inbox->mutex);
				size_t start = 0;
				while (start < chunk.size()) {
					const size_t nl = chunk.find('\n', start);
					if (nl == std::string_view::npos) {
						inbox->partial.append(chunk.substr(start));
						break;
					}
					inbox->partial.append(chunk.substr(start, nl - start));
					inbox->lines.push_back(std::move(inbox->partial));
					inbox->partial.clear();
					start = nl + 1;
				}
			}
			schedule();
		},
		[inbox, schedule](int code) {
			{
				std::lock_guard lock(inbox->mutex);
				if (!inbox->partial.empty()) inbox->lines.push_back(std::move(inbox->partial));
				inbox->partial.clear();
				inbox->exited = true;
				inbox->exit_code = code;
			}
			schedule();
		},
		env, [inbox](std::string_view chunk) {
			std::lock_guard lock(inbox->mutex);
			inbox->errors.append(chunk);
			if (inbox->errors.size() > 8192) inbox->errors.erase(0, inbox->errors.size() - 8192);
		});
	if (!im.process) return false;
	// the host's handshake: models, the permission mode in use, commands
	im.init_request = im.next_request_id();
	im.write(session::control_request_line(im.init_request, Json::object({ { "subtype", "initialize" }, { "hooks", Json() }, { "perTaskStopAffordance", Json(true) } })));
	return true;
}

void ClaudeEngineSession::Impl::drain() {
	std::vector<std::string> lines;
	bool exited = false;
	int code = 0;
	std::string errors;
	{
		std::lock_guard lock(inbox->mutex);
		lines.swap(inbox->lines);
		inbox->scheduled = false;
		exited = inbox->exited;
		code = inbox->exit_code;
		errors = inbox->errors;
	}
	std::vector<Event> out;
	out.reserve(lines.size() + 1);
	for (const std::string& line : lines) handle(line, out);
	if (exited && !exit_reported) {
		exit_reported = true;
		process.reset();
		Event e;
		e.kind = Event::Kind::Exited;
		e.code = code;
		e.text = std::move(errors);
		out.push_back(std::move(e));
	}
	if (!out.empty() && self->on_events) self->on_events(std::move(out));
}

void ClaudeEngineSession::Impl::handle(std::string_view text, std::vector<Event>& out) {
	while (!text.empty() && (text.back() == '\r' || text.back() == ' ')) text.remove_suffix(1);
	if (text.empty() || text.front() != '{') return;
	auto value = Json::parse(text);
	if (!value || !value->is_object()) return;
	const Json& line = *value;
	const std::string& type = line["type"].as_string();
	// what Claude Code's control channel brings (a prompt, its withdrawal, an answer): in the log
	if (type.starts_with("control_")) log::info(session::control_log_line("in", line));
	if (type == "control_response") {
		const Json& response = line["response"];
		// a title asked for (generate_session_title): {"title": "..."}; an error: no title
		if (const auto asked = title_requests.find(response["request_id"].as_string()); asked != title_requests.end()) {
			const bool persist = asked->second;
			title_requests.erase(asked);
			if (const std::string& title = response["response"]["title"].as_string(); response["subtype"].as_string() != "error" && !title.empty()) {
				Event e;
				e.kind = Event::Kind::Title;
				e.text = title;
				e.name = persist ? "ai" : "generated";
				out.push_back(std::move(e));
			}
			return;
		}
		if (const auto asked = requests.find(response["request_id"].as_string()); asked != requests.end()) {
			const auto [subtype, server] = asked->second;
			requests.erase(asked);
			control_answer(subtype, server, response, out);
			return;
		}
		if (response["request_id"].as_string() != init_request) return;
		const Json& init = response["response"];
		Event e;
		e.kind = Event::Kind::Ready;
		for (const Json& m : init["models"].items()) {
			std::string label = m["displayName"].as_string();
			if (label.empty()) label = m["value"].as_string();
			e.models.push_back({ m["value"].as_string(), std::move(label), m["resolvedModel"].as_string() });
		}
		e.permission_mode = init["current_permission_mode"].as_string();
		out.push_back(std::move(e));
		// its slash commands (the editor's own targets for the ones a headless session refuses),
		// then the MCP servers' status (before any turn: the init line comes with the first one)
		Event commands;
		commands.kind = Event::Kind::Commands;
		commands.commands = slash::merge(slash::from_claude(init["commands"]), slash::claude_builtin());
		out.push_back(std::move(commands));
		if (!mcp_asked) {
			mcp_asked = true;
			ask(Json::object({ { "subtype", "mcp_status" } }));
		}
		// prompts this process had already raised (a host joining late): shown like live ones (the
		// conversation keeps one card per request_id). Each is the request as it was sent.
		for (const char* list : { "pending_permission_requests", "pending_elicitation_requests" }) {
			for (const Json& p : response[list].items()) {
				Json frame = p["request"].is_object() ? p : Json::object({ { "type", "control_request" }, { "request_id", p["request_id"] }, { "request", p } });
				frame.set("type", Json("control_request"));
				if (frame["request_id"].as_string().empty()) continue;
				Event pending;
				pending.kind = Event::Kind::ApprovalRequest;
				pending.json = std::move(frame);
				out.push_back(std::move(pending));
			}
		}
		return;
	}
	if (type == "control_request") {
		const std::string& subtype = line["request"]["subtype"].as_string();
		// a tool to allow (from any agent: the main one, a subagent, a background agent: agent_id)
		// or an MCP server's elicitation: a card in the chat and in "Waiting for you"
		if (subtype == "can_use_tool" || subtype == "elicitation") {
			Event e;
			e.kind = Event::Kind::ApprovalRequest;
			e.json = std::move(*value);
			out.push_back(std::move(e));
		} else {
			// anything else the CLI asks the host (hook callbacks, MCP): not handled here
			Json answer = Json::object({ { "type", "control_response" },
				{ "response", Json::object({ { "subtype", "error" }, { "request_id", line["request_id"] },
					{ "error", Json(std::format("unsupported request: {}", subtype)) } }) } });
			write(answer.dump() + "\n");
		}
		return;
	}
	// the slash commands changed (skills found, plugins reloaded): the whole list again
	if (type == "system" && line["subtype"].as_string() == "commands_changed") {
		Event e;
		e.kind = Event::Kind::Commands;
		e.commands = slash::merge(slash::from_claude(line["commands"]), slash::claude_builtin());
		out.push_back(std::move(e));
		return;
	}
	// each turn's init line says the servers' status in short (no errors, no tools but their names):
	// an event of its own too, and the line goes on to the conversation
	if (type == "system" && line["subtype"].as_string() == "init" && line["mcp_servers"].is_array()) {
		Event e;
		e.kind = Event::Kind::McpStatus;
		e.mcp = slash::mcp_from_init(line);
		bool unsettled = false;
		for (const McpServerState& s : e.mcp) unsettled = unsettled || (s.status != "connected" && s.status != "disabled");
		out.push_back(std::move(e));
		// one not connected: its error (mcp_status says why)
		if (unsettled) ask(Json::object({ { "subtype", "mcp_status" } }));
	}
	// the session's name (a rename by the host or by another process: Claude Code's custom-title)
	if (type == "system" && line["subtype"].as_string() == "session_title_changed") {
		if (const std::string& title = line["title"].as_string(); !title.empty()) {
			Event e;
			e.kind = Event::Kind::Title;
			e.text = title;
			e.name = "custom";
			out.push_back(std::move(e));
		}
		return;
	}
	Event e;
	e.kind = Event::Kind::Line;
	e.text = std::string(text); // the raw line (the diagnostics log reads it)
	e.json = std::move(*value);
	out.push_back(std::move(e));
}

void ClaudeEngineSession::stop() {
	if (impl_->process) impl_->process->terminate();
}

void ClaudeEngineSession::send(const std::string& text, const std::vector<session::ImageAttachment>& images) {
	impl_->write(session::user_message_line(text, images));
}

void ClaudeEngineSession::interrupt() {
	if (!running()) return;
	impl_->write(session::control_request_line(impl_->next_request_id(), Json::object({ { "subtype", "interrupt" } })));
}

// Claude Code's control request "stop_task" {task_id}: one background command or subagent stops
void ClaudeEngineSession::stop_task(const std::string& task_id) {
	if (!running() || task_id.empty()) return;
	impl_->write(session::control_request_line(impl_->next_request_id(), Json::object({ { "subtype", "stop_task" }, { "task_id", Json(task_id) } })));
}

void ClaudeEngineSession::set_model(const std::string& model) {
	if (running())
		impl_->write(session::control_request_line(impl_->next_request_id(), Json::object({ { "subtype", "set_model" }, { "model", Json(model) } })));
}

void ClaudeEngineSession::set_permission_mode(const std::string& mode) {
	if (running())
		impl_->write(
			session::control_request_line(impl_->next_request_id(), Json::object({ { "subtype", "set_permission_mode" }, { "mode", Json(mode) } })));
}

// Claude Code's control request "rename_session" {title, source: "host"}: it writes the name to the
// session's transcript itself (a "custom-title" line, what `claude --resume` lists) and answers with
// a session_title_changed message. The editor never writes transcripts.
void ClaudeEngineSession::rename(const std::string& title) {
	if (!running() || title.empty()) return;
	impl_->write(session::control_request_line(impl_->next_request_id(),
		Json::object({ { "subtype", "rename_session" }, { "title", Json(title) }, { "source", "host" } })));
}

// "generate_session_title" {description, persist}: a small tool-free model call of Claude Code's.
// persist: the title it keeps with the session (an "ai-title" line; the one it already made, or
// the user's name, when it has one: then no call); otherwise a fresh one, not kept.
bool ClaudeEngineSession::generate_title(const std::string& description, bool persist) {
	if (!running() || description.empty()) return false;
	const std::string id = impl_->next_request_id();
	impl_->title_requests[id] = persist;
	impl_->write(session::control_request_line(id,
		Json::object({ { "subtype", "generate_session_title" }, { "description", Json(description) }, { "persist", Json(persist) } })));
	return true;
}

void ClaudeEngineSession::answer_permission(const std::string& request_id, bool allow, bool always, const std::string& input_json,
	const std::string& suggestions_json, const std::string& deny_message) {
	impl_->write(session::permission_response_line(request_id, allow, input_json, suggestions_json, always, deny_message));
}

void ClaudeEngineSession::answer_elicitation(const std::string& request_id, bool accept, const std::string& schema_json) {
	impl_->write(session::elicitation_response_line(request_id, accept, schema_json));
}

void ClaudeEngineSession::answer_questions(const std::string& request_id, const std::string& input_json,
	const std::vector<std::pair<std::string, std::string>>& answers) {
	impl_->write(session::question_response_line(request_id, input_json, answers));
}

// The answers of the control requests `ask` sent: events for the UI
void ClaudeEngineSession::Impl::control_answer(const std::string& subtype, const std::string& server, const Json& response, std::vector<Event>& out) {
	const bool failed = response["subtype"].as_string() == "error";
	const Json& body = response["response"];
	auto result = [&](std::string text, bool error) {
		Event e;
		e.kind = Event::Kind::OpResult;
		e.name = subtype;
		e.id = server;
		e.error = error;
		e.text = std::move(text);
		out.push_back(std::move(e));
	};
	if (subtype == "mcp_status") {
		if (failed) return;
		Event e;
		e.kind = Event::Kind::McpStatus;
		e.mcp = slash::mcp_from_status(body);
		out.push_back(std::move(e));
		return;
	}
	if (subtype == "mcp_authenticate") {
		// {authUrl, requiresUserAction, callbackExpected, redirectScheme: "localhost", callbackPort, state}:
		// the CLI listens on localhost for the browser's redirect, stores the token and reconnects
		// the server itself; no authUrl: signed in already
		if (failed) {
			result(response["error"].as_string(), true);
			return;
		}
		if (const std::string& url = body["authUrl"].as_string(); !url.empty() && body["requiresUserAction"].as_bool(true)) {
			Event e;
			e.kind = Event::Kind::AuthUrl;
			e.name = server;
			e.text = url;
			e.json = body;
			out.push_back(std::move(e));
		} else {
			result("signed in", false);
		}
		ask(Json::object({ { "subtype", "mcp_status" } }));
		return;
	}
	if (subtype == "mcp_reconnect" || subtype == "mcp_toggle") {
		result(failed ? response["error"].as_string() : std::string(), failed);
		ask(Json::object({ { "subtype", "mcp_status" } }));
		return;
	}
	if (subtype == "claude_authenticate") {
		// {manualUrl, automaticUrl}: the browser goes to the automatic one (a localhost redirect),
		// then the flow's end is waited for
		if (failed) {
			result(response["error"].as_string(), true);
			return;
		}
		std::string url = body["automaticUrl"].as_string();
		if (url.empty()) url = body["manualUrl"].as_string();
		Event e;
		e.kind = Event::Kind::AuthUrl;
		e.text = url;
		e.json = body;
		out.push_back(std::move(e));
		ask(Json::object({ { "subtype", "claude_oauth_wait_for_completion" } }));
		return;
	}
	if (subtype == "claude_oauth_wait_for_completion") {
		const std::string& email = body["account"]["email"].as_string();
		Event e;
		e.kind = Event::Kind::OpResult;
		e.name = "login";
		e.error = failed;
		e.text = failed ? response["error"].as_string() : email.empty() ? std::string("signed in") : "signed in as " + email;
		out.push_back(std::move(e));
		return;
	}
	if (subtype == "get_context_usage" || subtype == "get_session_cost") {
		if (failed) return;
		Event e;
		e.kind = Event::Kind::Status;
		if (subtype == "get_session_cost") e.json = Json::object({ { "cost_text", body["text"] } });
		else e.json = Json::object({ { "context", body }, { "model", body["model"] } });
		out.push_back(std::move(e));
	}
}

Capabilities ClaudeEngineSession::capabilities() const {
	Capabilities c;
	c.mcp_status = c.mcp_auth = c.mcp_reconnect = c.mcp_toggle = true;
	c.login = true;
	c.status = true;
	return c;
}

void ClaudeEngineSession::mcp_refresh() { impl_->ask(Json::object({ { "subtype", "mcp_status" } })); }

void ClaudeEngineSession::mcp_authenticate(const std::string& server) {
	impl_->ask(Json::object({ { "subtype", "mcp_authenticate" }, { "serverName", Json(server) } }), server);
}

void ClaudeEngineSession::mcp_reconnect(const std::string& server) {
	impl_->ask(Json::object({ { "subtype", "mcp_reconnect" }, { "serverName", Json(server) } }), server);
}

void ClaudeEngineSession::mcp_toggle(const std::string& server, bool enabled) {
	impl_->ask(Json::object({ { "subtype", "mcp_toggle" }, { "serverName", Json(server) }, { "enabled", Json(enabled) } }), server);
}

void ClaudeEngineSession::login() { impl_->ask(Json::object({ { "subtype", "claude_authenticate" }, { "loginWithClaudeAi", Json(true) } })); }

void ClaudeEngineSession::request_status() {
	impl_->ask(Json::object({ { "subtype", "get_context_usage" }, { "detail", "summary" } }));
	impl_->ask(Json::object({ { "subtype", "get_session_cost" } }));
}

// ---------------------------------------------------------------------------
//  History, configuration, integration
// ---------------------------------------------------------------------------

namespace {
// a session on a remote (docs/remote.md, phase 2): Claude Code there keeps its transcripts in that
// host's ~/.claude/projects (read through the Host); empty while the target is not connected
fs::path remote_projects_dir(const remote::Split& at) {
	const std::shared_ptr<remote::Host> host = remote::host_by_key(at.target.key());
	const std::string home = host ? host->home() : std::string();
	if (home.empty()) return {};
	std::string slug = at.path;
	for (char& c : slug) {
		if (!std::isalnum(static_cast<unsigned char>(c))) c = '-';
	}
	return fs::path(remote::join(at.target, home + "/.claude/projects/" + slug));
}
} // namespace

fs::path ClaudeHistory::sessions_dir(const fs::path& cwd) const {
	if (const std::optional<remote::Split> at = remote::split_path(cwd)) return remote_projects_dir(*at);
	return session::projects_dir(cwd);
}
fs::path ClaudeHistory::transcript(const fs::path& cwd, const std::string& id) const {
	const fs::path dir = sessions_dir(cwd);
	return dir.empty() ? fs::path() : dir / (id + ".jsonl");
}
fs::path ClaudeHistory::root() const { return session::claude_home() / "projects"; }
fs::path ClaudeHistory::subagents_dir(const fs::path& session_transcript) const {
	return session_transcript.parent_path() / session_transcript.stem() / "subagents";
}

fs::path ClaudeConfig::config_dir(const fs::path& home) const { return team::claude_dir(home); }
team::ClaudeSetup ClaudeConfig::discover(const fs::path& home, const std::vector<fs::path>& project_roots) const {
	return team::discover(team::claude_dir(home), team::claude_json(home), project_roots);
}
team::SetupText ClaudeConfig::setup_text(const fs::path& home, const std::vector<fs::path>& project_roots) const {
	return team::collect_setup(team::claude_dir(home), project_roots, home);
}

bool ClaudeIntegration::install(std::string& log) { return panels::install_integration(log); }
bool ClaudeIntegration::uninstall(std::string& log) { return panels::uninstall_integration(log); }
bool ClaudeIntegration::installed() const { return panels::load_integration_state().installed; }
bool ClaudeIntegration::outdated() const { return panels::integration_outdated(panels::load_integration_state()); }
fs::path ClaudeIntegration::events_log() const { return panels::events_log(); }

bool ClaudeEngine::available() const {
	if (available_ < 0) available_ = Process::which(profile_.command.empty() ? std::string("claude") : profile_.command).empty() ? 0 : 1;
	return available_ == 1;
}
std::unique_ptr<EngineSession> ClaudeEngine::new_session() { return std::make_unique<ClaudeEngineSession>(profile_); }
std::vector<Command> ClaudeEngine::builtin_commands() const { return slash::claude_builtin(); }

// ---------------------------------------------------------------------------
//  Registry
// ---------------------------------------------------------------------------

Registry& Registry::get() {
	static Registry registry;
	return registry;
}

void Registry::add(std::unique_ptr<Engine> engine) {
	for (auto& e : engines_) {
		if (e->id() == engine->id()) {
			e = std::move(engine);
			return;
		}
	}
	engines_.push_back(std::move(engine));
}

Engine& Registry::engine(const std::string& id) {
	if (engines_.empty()) register_builtin();
	const std::string& want = id.empty() ? default_ : id;
	for (auto& e : engines_) {
		if (e->id() == want) return *e;
	}
	for (auto& e : engines_) {
		if (e->id() == default_) return *e;
	}
	return *engines_.front();
}

std::vector<EngineProfile> Registry::profiles() const {
	std::vector<EngineProfile> out;
	for (const auto& e : engines_) {
		if (const EngineProfile* known = e->profile_of()) out.push_back(*known);
		else {
			EngineProfile p;
			p.id = e->id();
			p.name = e->name();
			out.push_back(std::move(p));
		}
	}
	return out;
}

std::string Registry::short_name(const std::string& id) {
	const Engine& e = engine(id);
	if (const EngineProfile* p = e.profile_of()) return engine::short_name(*p);
	return e.name();
}

void register_builtin() {
	Registry& r = Registry::get();
	for (const auto& e : r.all()) {
		if (e->id() == "claude") return;
	}
	r.add(std::make_unique<ClaudeEngine>());
}

} // namespace ed::engine
