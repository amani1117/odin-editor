#include "engine/acp_engine.hpp"
#include "engine/node_runtime.hpp"
#include "core/brand.hpp"

#include "session/attachments.hpp"
#include "core/files.hpp"
#include "core/process.hpp"
#include "core/raven.hpp"
#include "engine/acp_protocol.hpp"
#include "engine/engine_setup.hpp"
#include "engine/kiro_model.hpp"
#include "engine/slash_commands.hpp"
#include "remote/host.hpp"
#include "team/claude_config.hpp"
#include "team/workflow.hpp"

#include <cstdio>
#include <cstdlib>
#include <format>

namespace ed::engine {

// ---------------------------------------------------------------------------
//  Session: one agent process speaking ACP
// ---------------------------------------------------------------------------

struct AcpEngineSession::Inbox {
	std::mutex mutex;
	std::string partial;
	std::vector<std::string> lines;
	std::string errors;
	bool scheduled = false, exited = false;
	int exit_code = 0;
};

struct AcpEngineSession::Impl {
	AcpEngineSession* self = nullptr;
	AcpProfile profile;
	std::unique_ptr<Process> process;
	std::shared_ptr<Inbox> inbox;
	std::shared_ptr<bool> alive = std::make_shared<bool>(true);
	acp::Client client;
	fs::path cwd;
	std::vector<std::string> pending_transcript; // lines before the session has its id
	bool exit_reported = false;
	std::string node_problem; // the Node.js it needs is nowhere: said when it exits

	void drain();
	void apply(acp::Out& out);
	void append_transcript(std::vector<std::string>& lines);
};

AcpEngineSession::AcpEngineSession(AcpProfile profile) : impl_(std::make_unique<Impl>()) {
	impl_->self = this;
	impl_->profile = std::move(profile);
}

AcpEngineSession::~AcpEngineSession() {
	*impl_->alive = false;
	impl_->process.reset();
}

bool AcpEngineSession::running() const { return impl_->process && impl_->process->running(); }

void AcpEngineSession::Impl::append_transcript(std::vector<std::string>& lines) {
	if (lines.empty()) return;
	const std::string& id = client.session_id();
	if (id.empty()) {
		for (std::string& l : lines) pending_transcript.push_back(std::move(l));
		return;
	}
	const fs::path file = AcpHistory(profile.id).transcript(cwd, id);
	std::error_code ec;
	fs::create_directories(file.parent_path(), ec);
	std::string text;
	for (std::string& l : pending_transcript) text += l + "\n";
	pending_transcript.clear();
	for (const std::string& l : lines) text += l + "\n";
	files::append(file, text);
}

void AcpEngineSession::Impl::apply(acp::Out& out) {
	// the agent's mode, as the editor's permission mode when the profile maps it (the header's popup)
	if (!profile.modes.empty()) {
		for (Event& e : out.events) {
			if (e.kind == Event::Kind::Ready) {
				if (std::string m = editor_mode(profile, e.permission_mode); !m.empty()) e.permission_mode = std::move(m);
			} else if (e.kind == Event::Kind::Line && e.json["type"].as_string() == "system" && e.json["subtype"].as_string() == "init") {
				if (std::string m = editor_mode(profile, e.json["permissionMode"].as_string()); !m.empty()) e.json.set("permissionMode", Json(m));
			}
		}
	}
	for (const std::string& line : out.send) {
		if (process) process->write(line);
	}
	append_transcript(out.transcript);
	if (!out.events.empty() && self->on_events) self->on_events(std::move(out.events));
}

bool AcpEngineSession::start(const StartParams& params) {
	if (running()) return true;
	Impl& im = *impl_;
	im.process.reset();
	im.exit_reported = false;
	im.cwd = params.cwd;
	im.client = acp::Client{};
	const fs::path root = params.cwd;
	const std::vector<std::string> extra_roots = params.add_dirs;
	im.client.read_file = [](const std::string& path) -> std::optional<std::string> {
		std::error_code ec;
		const auto size = fs::file_size(fs::path(path), ec);
		if (ec || size > 8u * 1024u * 1024u) return std::nullopt;
		std::string text;
		if (!files::read(fs::path(path), text)) return std::nullopt;
		return text;
	};
	im.client.write_file = [root, extra_roots](const std::string& path, const std::string& text) {
		// only inside the session's folder (or the workspace's other folders)
		std::error_code ec;
		const std::string target = files::generic(fs::weakly_canonical(fs::path(path), ec));
		auto inside = [&](const fs::path& folder) {
			std::error_code e;
			const std::string base = files::generic(fs::weakly_canonical(folder, e));
			return !base.empty() && (target == base || target.starts_with(base + "/"));
		};
		bool allowed = inside(root);
		for (const std::string& extra : extra_roots) allowed = allowed || inside(fs::path(extra));
		if (!allowed) return false;
		fs::create_directories(fs::path(path).parent_path(), ec);
		return files::write(fs::path(path), text);
	};
	auto inbox = std::make_shared<Inbox>();
	im.inbox = inbox;
	std::weak_ptr<bool> alive = im.alive;
	Impl* impl = impl_.get();
	auto schedule = [impl, inbox, alive] {
		{
			std::lock_guard lock(inbox->mutex);
			if (inbox->scheduled) return;
			inbox->scheduled = true;
		}
		post_events([impl, alive] {
			if (const auto a = alive.lock(); a && *a) impl->drain();
		});
	};
	// its command, else the fallback (Codex: the ACP adapter through npx); on a remote host the
	// command is looked up there (the profile's own command line)
	std::vector<std::string> argv = is_remote_cwd(params.cwd) ? std::vector<std::string>{} : launch_argv(im.profile, [](const std::string& p) { return Process::which(p); });
	if (argv.empty()) {
		if (im.profile.command.empty()) return false;
		argv = { im.profile.command };
		argv.insert(argv.end(), im.profile.args.begin(), im.profile.args.end());
	}
	// the bot's persona: one of the engine's own agents (agy --agent <name>; OpenCode's, Kiro's as the mode)
	std::string native_mode;
	if (!params.native_agent.empty()) apply_native_agent(im.profile, params.native_agent, argv, native_mode);
	std::vector<std::string> env = params.extra_env;
	env.insert(env.end(), im.profile.env.begin(), im.profile.env.end());
	// a Node program that needs a newer Node than the PATH's (codex-acp: 22.15): a new enough one first
	if (const auto min = im.profile.min_node.empty() || is_remote_cwd(params.cwd) ? std::nullopt : node::parse(im.profile.min_node)) {
		const node::Pick pick = node::pick(*min);
		if (!pick.bin.empty()) {
			const char* path = std::getenv("PATH");
#ifdef _WIN32
			const char sep = ';';
#else
			const char sep = ':';
#endif
			env.push_back("PATH=" + pick.bin.string() + (path && *path ? std::string(1, sep) + path : std::string()));
			// npx / node themselves from there too (the PATH lookup of the spawn is the editor's)
			std::error_code error;
			for (const char* tool : { "node", "npx", "npm" })
				if (!argv.empty() && argv[0] == tool && fs::exists(pick.bin / tool, error)) argv[0] = (pick.bin / tool).string();
		} else if (!pick.ok) {
			im.node_problem = std::format(
				"{} needs Node.js {} or newer{}. Install a newer one (`nvm install 22`, `brew install node` or nodejs.org), then start the session again.",
				im.profile.name, im.profile.min_node, pick.found.empty() ? std::string(", and none was found") : std::format(" (found {})", pick.found));
		}
	}
	im.process = Process::spawn(
		argv, params.cwd,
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
	// the editor's MCP server, for its tools (open_file, mark_for_review, pipelines...)
	Json mcp_env = Json::array();
	// on a remote: the remote server's own `--mcp`, its bridge's endpoint (inherited) instead of ours
	std::string mcp_command = files::generic(files::executable_path());
	const remote::Located at = is_remote_cwd(params.cwd) ? remote::host_for(params.cwd) : remote::Located{};
	if (at.host && !at.host->server_executable().empty()) mcp_command = at.host->server_executable();
	for (const std::string& kv : params.extra_env) {
		if (at.host && (brand::is_env_entry(kv, "IPC") || brand::is_env_entry(kv, "EVENTS"))) continue;
		const size_t eq = kv.find('=');
		if (eq != std::string::npos) mcp_env.push(Json::object({ { "name", Json(kv.substr(0, eq)) }, { "value", Json(kv.substr(eq + 1)) } }));
	}
	acp::Options options;
	options.cwd = at.host ? at.path : files::generic(params.cwd);
	options.resume_id = params.resume_id;
	options.model = params.model;
	options.mode = native_mode;
	// a session as one of the editor's teammates: Kiro's agent of that name (published by the editor)
	if (options.mode.empty() && im.profile.kiro && !params.agent.empty()) {
		std::error_code ec;
		const fs::path agents = kiro::kiro_dir(files::home()) / "agents";
		if (!at.host && fs::exists(agents / kiro::agent_file_name(params.agent), ec)) options.mode = std::string(kiro::kAgentPrefix) + params.agent;
		// published before the rename to Odin and not since
		else if (!at.host && fs::exists(agents / kiro::legacy_agent_file_name(params.agent), ec))
			options.mode = std::string(kiro::kLegacyAgentPrefix) + params.agent;
	}
	// the editor's permission mode as one of the agent's modes ("a|b": the first it offers)
	if (options.mode.empty() && !params.permission_mode.empty()) {
		for (const auto& [from, to] : im.profile.modes) {
			if (from == params.permission_mode) options.mode = to;
		}
	}
	options.client_fs = im.profile.client_fs && !at.host; // a remote agent reads its files itself
	if (!at.host) options.additional_directories = params.add_dirs; // (a remote session: its host's folders, not these)
	options.mcp_servers = Json::array({ Json::object({ { "name", "odin" }, { "command", Json(mcp_command) },
		{ "args", Json::array({ "--mcp" }) }, { "env", std::move(mcp_env) } }) });
	acp::Out out;
	im.client.begin(options, out);
	im.apply(out);
	return true;
}

void AcpEngineSession::Impl::drain() {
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
	acp::Out out;
	for (const std::string& line : lines) client.receive(line, out);
	if (exited && !exit_reported) {
		exit_reported = true;
		Event e;
		e.kind = Event::Kind::Exited;
		e.code = code;
		e.text = node_problem.empty() ? std::move(errors) : node_problem;
		out.events.push_back(std::move(e));
	}
	apply(out);
	if (exit_reported) process.reset();
}

void AcpEngineSession::stop() {
	if (impl_->process) impl_->process->terminate();
}

void AcpEngineSession::send(const std::string& text, const std::vector<session::ImageAttachment>& images) {
	std::vector<std::pair<std::string, std::string>> encoded;
	for (const session::ImageAttachment& image : images) encoded.emplace_back(image.media_type, session::base64(image.data));
	acp::Out out;
	impl_->client.prompt(text, encoded, out);
	impl_->apply(out);
}

void AcpEngineSession::interrupt() {
	acp::Out out;
	impl_->client.cancel(out);
	impl_->apply(out);
}

void AcpEngineSession::set_model(const std::string& model) {
	acp::Out out;
	impl_->client.set_model(model, out);
	impl_->apply(out);
}

void AcpEngineSession::set_permission_mode(const std::string& mode) {
	acp::Out out;
	// the editor's mode as the agent's (the profile's map), else one of the agent's own modes
	const std::string mapped = agent_mode(impl_->profile, mode, impl_->client.modes());
	impl_->client.set_mode(mapped.empty() ? mode : mapped, out);
	impl_->apply(out);
}

void AcpEngineSession::answer_permission(const std::string& request_id, bool allow, bool always, const std::string&, const std::string&,
	const std::string&) {
	acp::Out out;
	impl_->client.answer_permission(request_id, allow, always, out);
	impl_->apply(out);
}

void AcpEngineSession::answer_questions(const std::string& request_id, const std::string&, const std::vector<std::pair<std::string, std::string>>&) {
	// ACP has no questions of the AskUserQuestion kind: a question it asks is a permission
	acp::Out out;
	impl_->client.answer_permission(request_id, true, false, out);
	impl_->apply(out);
}

std::vector<Command> AcpEngine::builtin_commands() const { return slash::editor_common(!login_command().empty()); }
std::vector<std::string> AcpEngine::login_command() const { return slash::login_argv(profile_.login); }

Capabilities AcpEngineSession::capabilities() const {
	Capabilities c;
	c.login = !impl_->client.auth_methods().items().empty();
	return c;
}

void AcpEngineSession::login() {
	acp::Out out;
	if (impl_->client.authenticate(out)) impl_->apply(out);
}

// ---------------------------------------------------------------------------
//  History, configuration
// ---------------------------------------------------------------------------

fs::path AcpHistory::root() const { return files::config_dir() / "acp-sessions" / id_; }
fs::path AcpHistory::sessions_dir(const fs::path& cwd) const { return root() / acp::transcript_folder_name(files::generic(cwd)); }
fs::path AcpHistory::transcript(const fs::path& cwd, const std::string& id) const {
	std::string safe;
	for (char c : id) safe += (std::isalnum(static_cast<unsigned char>(c)) || c == '-' || c == '_' || c == '.') ? c : '_';
	return sessions_dir(cwd) / (safe + ".jsonl");
}
fs::path AcpHistory::subagents_dir(const fs::path& session_transcript) const {
	return session_transcript.parent_path() / session_transcript.stem() / "subagents";
}
NativeHistory AcpHistory::native() const {
	NativeHistory h;
	if (id_ != "codex") return h;
	const char* codex_home = std::getenv("CODEX_HOME");
	const fs::path base = codex_home && *codex_home ? fs::path(codex_home) : files::home() / ".codex";
	if (base.empty()) return h;
	h.root = base / "sessions";
	h.format = "codex-rollout";
	return h;
}

// what the user configured for it: its engine::Setup's (its own agents, skills, MCP servers, instructions)
fs::path AcpConfig::config_dir(const fs::path& home) const { return setup_of(id_)->config_dir(home); }

team::EngineSetup AcpConfig::discover(const fs::path& home, const std::vector<fs::path>& project_roots) const {
	SetupContext ctx = default_context(project_roots, {});
	ctx.home = home;
	return setup_of(id_)->discover(ctx);
}

team::SetupText AcpConfig::setup_text(const fs::path& home, const std::vector<fs::path>& project_roots) const {
	SetupContext ctx = default_context(project_roots, {});
	ctx.home = home;
	return setup_of(id_)->setup_text(ctx);
}

// ---------------------------------------------------------------------------
//  Engine, profiles
// ---------------------------------------------------------------------------

AcpEngine::AcpEngine(AcpProfile profile) : profile_(std::move(profile)), history_(profile_.id), config_(profile_.id) {}

bool AcpEngine::available() const {
	std::lock_guard lock(mutex_);
	if (!available_) available_ = !launch_argv(profile_, [](const std::string& p) { return Process::which(p); }).empty();
	return *available_;
}

void AcpEngine::set_profile(const EngineProfile& profile) {
	std::lock_guard lock(mutex_);
	if (profile.id != profile_.id) return;
	profile_ = profile;
	available_.reset();
}

std::unique_ptr<EngineSession> AcpEngine::new_session() {
	std::lock_guard lock(mutex_);
	return std::make_unique<AcpEngineSession>(profile_);
}

AcpProfile kiro_profile() {
	for (const EngineProfile& p : builtin_profiles()) {
		if (p.id == "kiro") return p;
	}
	return {};
}

void register_engines(const std::vector<EngineProfile>& profiles) {
	Registry& r = Registry::get();
	register_builtin();
	for (const EngineProfile& p : profiles) {
		if (p.id.empty()) continue;
		bool known = false;
		for (const auto& e : r.all()) {
			if (e->id() == p.id) {
				e->set_profile(p);
				known = true;
			}
		}
		if (known || p.kind == EngineKind::Claude) continue;
		// a legacy engine (the Gemini CLI) only for those who have it
		if (!p.legacy.empty() && !p.configured && launch_argv(p, [](const std::string& c) { return Process::which(c); }).empty()) continue;
		r.add(std::make_unique<AcpEngine>(p));
	}
}

} // namespace ed::engine
