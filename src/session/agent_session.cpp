#include "session/agent_session.hpp"

#include "core/files.hpp"
#include "engine/engine_usage.hpp"
#include "engine/context_window.hpp"
#include "core/log.hpp"
#include "core/power.hpp"
#include "core/raven.hpp"

#include <cstdio>
#include <map>
#include <format>
#include <utility>

namespace ed::session {

namespace {
AgentSession::Approver& approver() {
	static AgentSession::Approver a;
	return a;
}
AgentSession::Forwarder& forwarder() {
	static AgentSession::Forwarder f;
	return f;
}
} // namespace

void AgentSession::set_forwarder(Forwarder f) { forwarder() = std::move(f); }

namespace {
AgentSession::UsageDescriber& usage_describer() {
	static AgentSession::UsageDescriber d;
	return d;
}
} // namespace

void AgentSession::set_usage_describer(UsageDescriber d) { usage_describer() = std::move(d); }

AgentSession::ModelsObserver& AgentSession::models_observer() {
	static ModelsObserver observer;
	return observer;
}

void AgentSession::set_models_observer(ModelsObserver observer) { models_observer() = std::move(observer); }

void AgentSession::set_approver(Approver a) { approver() = std::move(a); }

AgentSession::AgentSession(std::string key, fs::path cwd, std::string engine)
	: key_(std::move(key)), engine_id_(engine::Registry::get().engine(engine).id()), cwd_(std::move(cwd)) {}

AgentSession::~AgentSession() {
	*alive_ = false;
	backend_.reset(); // terminates the process and joins its readers
}

std::string AgentSession::session_id() const {
	const std::string& live = conversation_.info().session_id;
	return live.empty() ? resume_id_ : live;
}

void AgentSession::set_state(State state) {
	if (state_ == state) return;
	state_ = state;
	if (on_state) on_state();
}

engine::StartParams AgentSession::params() const {
	engine::StartParams p;
	p.cwd = cwd_;
	p.resume_id = session_id();
	p.model = model_;
	p.permission_mode = mode_;
	p.agents_file = agents_file_;
	p.agent = agent_;
	p.native_agent = native_agent_;
	p.extra_env = extra_env_;
	p.system_prompt = system_prompt_;
	p.mcp_config = mcp_config_;
	p.disallowed_tools = disallowed_tools_;
	p.add_dirs = add_dirs_;
	return p;
}

bool AgentSession::start() {
	if (running()) return true;
	backend_ = engine::Registry::get().engine(engine_id_).new_session();
	std::weak_ptr<bool> alive = alive_;
	backend_->on_events = [this, alive](std::vector<engine::Event> events) {
		if (const auto a = alive.lock(); a && *a) on_events(std::move(events));
	};
	system_counted_ = false; // Claude Code gets the system prompt again with this process
	// a new session of the engine (not a resume): its first message carries what goes before it, even when
	// the engine has named the session by then (an ACP agent's session/new answers before the first send)
	starts_fresh_ = session_id().empty();
	if (!backend_->start(params())) {
		backend_.reset();
		const engine::Engine& eng = engine::Registry::get().engine(engine_id_);
		conversation_.add_notice(std::format("Cannot start {} (is it installed and on your PATH? Settings › AI › Engines)", eng.name()), true);
		set_state(State::Exited);
		if (on_changed) on_changed();
		return false;
	}
	set_state(State::Starting);
	return true;
}

void AgentSession::on_events(std::vector<engine::Event> events) {
	const size_t before = conversation_.size();
	if (!events.empty()) last_event_ = power::wall_now();
	bool exited = false;
	int code = 0;
	for (const engine::Event& e : events) {
		if (e.kind == engine::Event::Kind::Exited) {
			exited = true;
			code = e.code;
			errors_ = e.text;
			continue;
		}
		handle(e);
	}
	const bool changed = !events.empty() || conversation_.size() != before;
	if (conversation_.take_files_touched() && on_files_touched) on_files_touched();
	log_compactions();
	if (conversation_.take_turn_finished()) {
		in_turn_ = false;
		injected_open_ = false;
		conversation_.note_injected(turn_injected_);
		log_turn();
		// a background agent's prompt outlives the turn: still waiting for the user
		set_state(conversation_.pending_approvals() > 0 ? State::Waiting : State::Idle);
		if (on_turn_finished) on_turn_finished();
	} else if (state_ == State::Waiting && conversation_.pending_approvals() == 0) {
		set_state(in_turn_ ? State::Working : State::Idle); // withdrawn by Claude Code (control_cancel_request)
	}
	if (exited && !limit_hit_) limit_hit_ = limits_.exited(); // ended after the limit, before its result
	if (exited && state_ != State::Exited) {
		if (code != 0 && state_ != State::Idle) {
			std::string tail = errors_.size() > 600 ? errors_.substr(errors_.size() - 600) : errors_;
			conversation_.add_notice(std::format("{} exited ({}){}{}", engine::Registry::get().engine(engine_id_).name(), code,
										 tail.empty() ? "" : "\n", tail),
				true);
		}
		backend_.reset();
		conversation_.settle(); // nothing of it runs any more (its prompts expire)
		in_turn_ = false;
		set_state(State::Exited);
	}
	if (changed && on_changed) on_changed();
	if (limit_hit_) {
		const UsageLimit limit = std::move(*limit_hit_);
		limit_hit_.reset();
		if (on_usage_limit) on_usage_limit(limit);
	}
}

std::vector<std::string> AgentSession::running_tasks() const {
	std::vector<std::string> out;
	for (const SideTask& t : conversation_.activity().tasks()) {
		if (t.state != SideTask::State::Running) continue;
		std::string what = t.description.empty() ? t.summary : t.description;
		if (what.empty()) what = t.command.empty() ? t.task_id : t.command;
		const std::string who = t.kind == SideTask::Kind::Agent ? (t.agent_type.empty() ? std::string("agent") : t.agent_type) : std::string("command");
		out.push_back(std::format("{} ({}{})", what, who, t.task_id.empty() ? "" : ", task " + t.task_id));
	}
	return out;
}

std::string AgentSession::last_request() const {
	const auto& blocks = conversation_.blocks();
	for (size_t i = blocks.size(); i-- > 0;) {
		if (blocks[i].kind == Block::Kind::User) return blocks[i].text;
	}
	return {};
}

// The background-task events and what the editor made of them, for diagnosis
// (<config>/logs/activity.log, kept under 1 MB).
static void log_task_event(std::string_view line, const Activity& activity) {
	const fs::path file = files::config_dir() / "logs" / "activity.log";
	std::error_code error;
	fs::create_directories(file.parent_path(), error);
	if (const auto size = fs::file_size(file, error); !error && size > 1024 * 1024) fs::rename(file, file.string() + ".1", error);
	std::string text(line.substr(0, 1500));
	text += std::format("\n  -> running {} agents {} tasks {}\n", activity.running(), activity.running_agents(), activity.tasks().size());
	files::append(file, text);
}

void AgentSession::handle(const engine::Event& event) {
	using Kind = engine::Event::Kind;
	// the session's life in the crash reports' breadcrumbs: names and codes, never a prompt, an
	// answer or a tool's input
	switch (event.kind) {
	case Kind::Ready: log::breadcrumb("session", std::format("{} ready ({})", key_.substr(0, 8), engine_id_)); break;
	case Kind::ToolStarted: log::breadcrumb("session", std::format("{} tool {}", key_.substr(0, 8), event.name)); break;
	case Kind::TaskStarted: log::breadcrumb("session", std::format("{} task started{}", key_.substr(0, 8), event.background ? " (background)" : "")); break;
	case Kind::TaskEnded: log::breadcrumb("session", std::format("{} task ended{}", key_.substr(0, 8), event.error ? " (error)" : "")); break;
	case Kind::TurnResult: log::breadcrumb("session", std::format("{} turn done{}", key_.substr(0, 8), event.error ? " (error)" : "")); break;
	case Kind::Exited: log::breadcrumb("session", std::format("{} engine exited ({})", key_.substr(0, 8), event.code)); break;
	default: break;
	}
	if (event.kind == Kind::Ready) {
		models_.clear();
		for (const auto& m : event.models) models_.push_back({ m.value, m.label, m.resolved });
		if (models_observer() && !models_.empty()) models_observer()(engine_id_, models_);
		if (mode_.empty()) mode_ = event.permission_mode;
		if (state_ == State::Starting) set_state(State::Idle);
		if (on_state) on_state();
		return;
	}
	if (event.kind == Kind::ApprovalRequest) {
		const size_t before = conversation_.size();
		conversation_.apply(event.json);
		if (conversation_.size() == before) return; // one already shown (the same request_id again)
		// a rule of the editor answers it: no prompt (an MCP server's elicitation: always the user)
		if (approver()) {
			const size_t index = conversation_.size() - 1;
			const Block& b = conversation_.blocks()[index];
			if (b.kind == Block::Kind::Approval && b.answer == Block::Answer::Pending && b.request_kind.empty()) {
				if (const auto auto_answer = approver()(*this, b)) {
					conversation_.block(index).result = auto_answer->why;
					answer(index, auto_answer->answer);
					return;
				}
			}
		}
		set_state(State::Waiting);
		if (on_approval) on_approval();
		return;
	}
	if (event.kind == Kind::Title) {
		if (on_title) on_title(event.text, event.name);
		return;
	}
	// what the engine offers beyond turns: kept here, the UI hears of it
	if (event.kind == Kind::Commands) {
		commands_ = event.commands;
		if (on_commands) on_commands();
		return;
	}
	if (event.kind == Kind::McpStatus) {
		// the init line's short list keeps what mcp_status said of a server whose status is the same
		std::vector<engine::McpServerState> next = event.mcp;
		for (engine::McpServerState& s : next) {
			for (const engine::McpServerState& old : mcp_) {
				if (old.name != s.name || old.status != s.status) continue;
				if (s.error.empty()) s.error = old.error;
				if (s.error_code.empty()) s.error_code = old.error_code;
				if (s.transport.empty()) s.transport = old.transport;
				if (s.scope.empty()) s.scope = old.scope;
				if (s.version.empty()) s.version = old.version;
				if (s.tools.empty() && s.tool_count < 0) s.tools = old.tools;
			}
		}
		mcp_ = std::move(next);
		mcp_reported_ = true;
		// a server signed in to (or reconnected) is not watched any more
		std::erase_if(auth_watches_, [&](const AuthWatch& w) {
			for (const engine::McpServerState& s : mcp_) {
				if (s.name == w.server) return s.status == "connected" || s.status == "disabled";
			}
			return false;
		});
		if (auth_watches_.empty() && auth_timer_) auth_timer_->cancel();
		if (on_mcp) on_mcp();
		return;
	}
	if (event.kind == Kind::AuthUrl) {
		if (!event.name.empty()) watch_auth(event.name, false); // Claude Code reconnects it once the browser is done
		if (on_auth_url) on_auth_url(event.name, event.text);
		return;
	}
	if (event.kind == Kind::OpResult) {
		if (on_op_result) on_op_result(event);
		return;
	}
	if (event.kind == Kind::Status) {
		for (const auto& [k, v] : event.json.members()) status_.set(k, v);
		if (on_status) on_status();
		return;
	}
	if (event.kind == Kind::Notice && event.error) limits_.notice(event.text, static_cast<int64_t>(power::wall_now()), system_zone_offset());
	if (event.kind != Kind::Line) {
		conversation_.apply(event); // a typed event of an engine with its own wire format
		if (event.kind == Kind::Text || event.kind == Kind::Thinking || event.kind == Kind::ToolStarted) {
			if (state_ == State::Starting || state_ == State::Idle) set_state(State::Working);
		}
		return;
	}
	const std::string_view text = event.text;
	struct Log {
		std::string_view text;
		const Activity& activity;
		bool on;
		~Log() {
			if (on) log_task_event(text, activity);
		}
	} log{ text, conversation_.activity(),
		text.find("\"subtype\":\"task_") != std::string_view::npos || text.find("background_tasks_changed") != std::string_view::npos ||
			(text.find("\"tool_use\"") != std::string_view::npos && text.find("\"name\":\"Agent\"") != std::string_view::npos &&
				text.find("\"type\":\"assistant\"") != std::string_view::npos) };
	const Json& line = event.json;
	const std::string& type = line["type"].as_string();
	if (type == "system" && line["subtype"].as_string() == "init") {
		if (mode_.empty()) mode_ = line["permissionMode"].as_string();
		if (model_.empty()) model_ = line["model"].as_string();
	}
	if (auto limit = limits_.line(line, static_cast<int64_t>(power::wall_now()), system_zone_offset())) limit_hit_ = std::move(limit);
	// how much of the plan's limit is used: the status bar's "✦ Claude · 50%" (engine/engine_usage)
	if (type == "rate_limit_event") {
		if (auto usage = engine::claude_usage_of(line, power::wall_now())) engine::UsageStore::get().report(engine_id_, *usage);
	}
	conversation_.apply(line);
	if (type == "assistant" || type == "stream_event") {
		if (state_ == State::Starting || state_ == State::Idle) set_state(State::Working);
	}
}

bool AgentSession::send(const std::string& text) { return send(text, {}); }

bool AgentSession::send(const std::string& text, const std::vector<ImageAttachment>& images) {
	if (text.empty() && images.empty()) return false;
	if (!running() && !start()) return false;
	// the chat shows the images themselves above the text
	std::vector<BlockImageRef> shown;
	for (const ImageAttachment& image : images) {
		auto ref = std::make_shared<BlockImage>();
		ref->name = image.name;
		ref->media_type = image.media_type;
		ref->data = image.data;
		shown.push_back(std::move(ref));
	}
	conversation_.add_user(text, std::move(shown));
	conversation_.activity().begin_turn();
	in_turn_ = true;
	stopped_by_user_ = false;
	last_event_ = power::wall_now();
	// an engine that takes no system prompt of ours (an ACP agent): it goes before the first message, and
	// so does the bot's definition carried to it (its persona, team/persona.hpp)
	std::string first;
	const bool fresh = std::exchange(starts_fresh_, false) || session_id().empty();
	// what Odin adds of its own, counted for the usage log (a turn's sends add up: queued messages)
	if (!injected_open_) turn_injected_ = {};
	injected_open_ = true;
	Injected& injected = turn_injected_;
	// the engine switch: the conversation so far, before anything else (a transcript hides it again)
	if (!handoff_.empty() && fresh) {
		injected.handoff += static_cast<int64_t>(handoff_.size());
		first += std::exchange(handoff_, {}) + "\n\n";
	}
	if (!carried_.empty() && !carried_sent_ && fresh) {
		carried_sent_ = true;
		injected.skills += static_cast<int64_t>(carried_skills_);
		injected.persona += static_cast<int64_t>(carried_.size() - carried_skills_);
		first += carried_ + "\n";
	}
	if (!system_prompt_.empty() && !takes_system_prompt() && !prompt_sent_ && fresh) {
		prompt_sent_ = true;
		injected.instructions += static_cast<int64_t>(system_prompt_.size());
		first += "<instructions>\n" + system_prompt_ + "\n</instructions>\n\n";
	}
	// Claude Code: the system prompt went with its start (--append-system-prompt), in every call's
	// context; counted with the first message of each process
	if (!system_prompt_.empty() && takes_system_prompt() && !system_counted_) {
		system_counted_ = true;
		injected.instructions += static_cast<int64_t>(system_prompt_.size());
	}
	backend_->send(first.empty() ? text : first + text, images);
	set_state(State::Working);
	if (on_changed) on_changed();
	return true;
}

void AgentSession::interrupt() {
	stopped_by_user_ = true;
	if (!running()) return;
	backend_->interrupt();
}

bool AgentSession::can_stop_task() const { return backend_ && backend_->can_stop_task(); }

void AgentSession::stop_task(const std::string& task_id) {
	if (!running() || !backend_) return;
	backend_->stop_task(task_id);
}

bool AgentSession::takes_system_prompt() const {
	// a stream-json engine (Claude Code) takes it at start (StartParams::system_prompt); an ACP agent has no such thing
	const engine::EngineProfile* p = engine::Registry::get().engine(engine_id_).profile_of();
	return p && p->kind == engine::EngineKind::Claude;
}

void AgentSession::switch_engine(const std::string& engine, std::string handoff) {
	stopped_by_user_ = true;
	backend_.reset(); // the old engine's process ends here; its late events are dropped with it
	conversation_.settle();
	conversation_.forget_session();
	conversation_.reset_context();
	engine_id_ = engine::Registry::get().engine(engine).id();
	resume_id_.clear();
	model_.clear();
	mode_.clear();
	models_.clear();
	commands_.clear();
	mcp_.clear();
	mcp_reported_ = false;
	status_ = Json::object();
	native_agent_.clear();
	carried_.clear();
	carried_sent_ = false;
	prompt_sent_ = false;
	in_turn_ = false;
	handoff_ = std::move(handoff);
	log::breadcrumb("session", std::format("{} switched to {}", key_.substr(0, 8), engine_id_));
	set_state(State::Idle);
	if (on_changed) on_changed();
}

void AgentSession::restart_fresh(std::string handoff) {
	stopped_by_user_ = true;
	backend_.reset(); // this context ends here; the next message starts a new session of the engine
	conversation_.settle();
	conversation_.forget_session();
	conversation_.reset_context();
	resume_id_.clear();
	commands_.clear();
	status_ = Json::object();
	carried_sent_ = false;
	prompt_sent_ = false;
	in_turn_ = false;
	handoff_ = std::move(handoff);
	log::breadcrumb("session", std::format("{} restarted fresh on {}", key_.substr(0, 8), engine_id_));
	set_state(State::Idle);
	if (on_changed) on_changed();
}

AgentSession::ContextView AgentSession::context() const {
	const ContextUsage& c = conversation_.context();
	ContextView v;
	v.used = c.used;
	v.size = c.size;
	v.compactions = c.compactions;
	if (v.size <= 0) {
		const std::string& live = conversation_.info().model;
		v.size = engine::context_window_estimate(engine_id_, live.empty() ? model_ : live);
		if (v.size <= 0 && !live.empty()) v.size = engine::context_window_estimate(engine_id_, model_);
		v.size_estimated = v.size > 0;
	}
	// more in it than the window holds: the size is wrong (a 1M-context model the engine or the
	// estimate called 200k): the next size up, as an estimate
	if (v.size > 0 && v.used > v.size) {
		v.size = v.used <= 1'000'000 ? 1'000'000 : (v.used / 100'000 + 1) * 100'000;
		v.size_estimated = true;
	}
	return v;
}

UsageMeta AgentSession::usage_meta() const {
	UsageMeta m;
	m.session = key_;
	m.engine = engine_id_.empty() ? std::string("claude") : engine_id_;
	m.model = conversation_.last_turn().model.empty() ? conversation_.info().model : conversation_.last_turn().model;
	if (m.model.empty()) m.model = model_;
	m.cwd = files::generic(cwd_);
	m.bot = agent_;
	m.title = conversation_.title();
	if (usage_describer()) usage_describer()(*this, m.title, m.origin);
	return m;
}

void AgentSession::log_turn() {
	TurnStats s = conversation_.last_turn();
	if (s.context_size <= 0) s.context_size = context().size; // the estimate (engine/context_window)
	const int64_t now = static_cast<int64_t>(power::wall_now());
	if (!usage_append(usage_dir(), usage_turn_line(usage_meta(), s, now), now)) log::warn(std::format("usage log: cannot write {}", files::generic(usage_dir())));
}

void AgentSession::log_compactions() {
	const std::vector<Compaction> seen = conversation_.take_compactions();
	if (seen.empty()) return;
	const UsageMeta meta = usage_meta();
	const int64_t now = static_cast<int64_t>(power::wall_now());
	for (const Compaction& c : seen) usage_append(usage_dir(), usage_compaction_line(meta, c, now), now);
}

void AgentSession::stop() {
	stopped_by_user_ = true;
	if (!backend_) return;
	backend_->stop();
}

bool AgentSession::rename(const std::string& title) {
	if (!running() || !backend_ || !backend_->can_rename() || title.empty()) return false;
	backend_->rename(title);
	return true;
}

bool AgentSession::generate_title(const std::string& description, bool persist) {
	return running() && backend_ && backend_->generate_title(description, persist);
}

void AgentSession::set_model(std::string model) {
	model_ = std::move(model);
	if (running()) backend_->set_model(model_);
	if (on_state) on_state();
}

void AgentSession::set_permission_mode(std::string mode) {
	mode_ = std::move(mode);
	if (running()) backend_->set_permission_mode(mode_);
	if (on_state) on_state();
}

void AgentSession::answer(size_t index, Block::Answer answer) {
	if (index >= conversation_.size()) return;
	Block& b = conversation_.block(index);
	if (b.kind != Block::Kind::Approval || b.answer != Block::Answer::Pending) return;
	b.answer = answer;
	++b.revision;
	const bool allow = answer == Block::Answer::Allowed || answer == Block::Answer::AlwaysAllowed;
	if (!b.forward_key.empty()) {
		// another session's prompt: answered there (this session's state does not wait on it)
		const std::string key = b.forward_key, id = b.forward_id;
		if (forwarder().answer) forwarder().answer(key, id, answer);
		if (on_changed) on_changed();
		return;
	}
	if (b.request_kind == "elicitation") {
		if (answer == Block::Answer::AlwaysAllowed) b.answer = Block::Answer::Allowed; // no rule to keep
		if (backend_) backend_->answer_elicitation(b.request_id, allow, b.input_json);
	} else if (b.tool_name == kAskTool && !allow) {
		if (backend_)
			backend_->answer_permission(b.request_id, false, false, b.input_json, {},
				"The user skipped the question. Go on with your best judgement; you can ask again later if it still matters.");
	} else {
		// the search scope's denial (session/approvals): the agent is told why, so it stays inside
		std::string why;
		if (!allow && b.result.starts_with("outside the workspace's search scope")) why = "Denied by Odin: " + b.result + ".";
		if (backend_) backend_->answer_permission(b.request_id, allow, answer == Block::Answer::AlwaysAllowed, b.input_json, b.suggestions_json, why);
	}
	conversation_.activity().permission_answered();
	// still waiting on another one? (a background agent's answer, between turns: idle again)
	set_state(conversation_.pending_approvals() > 0 ? State::Waiting : in_turn_ || state_ != State::Waiting ? State::Working : State::Idle);
	if (on_changed) on_changed();
}

void AgentSession::answer_questions(size_t index, const std::vector<std::pair<std::string, std::string>>& answers) {
	if (index >= conversation_.size()) return;
	Block& b = conversation_.block(index);
	if (b.kind != Block::Kind::Approval || b.answer != Block::Answer::Pending) return;
	b.answer = Block::Answer::Allowed;
	// what was answered, on the card
	b.result.clear();
	for (const auto& [question, answer] : answers) {
		if (answer.empty()) continue;
		if (!b.result.empty()) b.result += "\n";
		b.result += question + " \xE2\x86\x92 " + answer;
	}
	++b.revision;
	if (!b.forward_key.empty()) {
		const std::string key = b.forward_key, id = b.forward_id;
		if (forwarder().questions) forwarder().questions(key, id, answers);
		if (on_changed) on_changed();
		return;
	}
	if (backend_) backend_->answer_questions(b.request_id, b.input_json, answers);
	conversation_.activity().permission_answered();
	bool waiting = false;
	for (const Block& other : conversation_.blocks()) waiting = waiting || (other.kind == Block::Kind::Approval && other.answer == Block::Answer::Pending);
	set_state(waiting ? State::Waiting : State::Working);
	if (on_changed) on_changed();
}

// ---- what the engine offers beyond turns ----

const std::vector<engine::Command>& AgentSession::commands() const {
	if (!commands_.empty()) return commands_;
	// before the engine listed its own: what the editor knows of it
	static std::map<std::string, std::vector<engine::Command>> known;
	auto& list = known[engine_id_];
	if (list.empty()) list = engine::Registry::get().engine(engine_id_).builtin_commands();
	return list;
}

engine::Capabilities AgentSession::capabilities() const { return backend_ && backend_->running() ? backend_->capabilities() : engine::Capabilities{}; }

engine::EngineSession* AgentSession::ensure_backend() {
	if (!running() && !start()) return nullptr;
	return backend_.get();
}

void AgentSession::mcp_refresh() {
	if (auto* b = ensure_backend()) b->mcp_refresh();
}
void AgentSession::mcp_authenticate(const std::string& server) {
	if (auto* b = ensure_backend()) b->mcp_authenticate(server);
}
void AgentSession::mcp_reconnect(const std::string& server) {
	if (auto* b = ensure_backend()) b->mcp_reconnect(server);
}
void AgentSession::mcp_toggle(const std::string& server, bool enabled) {
	if (auto* b = ensure_backend()) b->mcp_toggle(server, enabled);
}
void AgentSession::login() {
	if (auto* b = ensure_backend()) b->login();
}
void AgentSession::request_status() {
	if (auto* b = ensure_backend()) b->request_status();
}

void AgentSession::watch_auth(const std::string& server, bool reconnect) {
	constexpr double kWatchSeconds = 10 * 60.0;
	const double until = power::wall_now() + kWatchSeconds;
	bool found = false;
	for (AuthWatch& w : auth_watches_) {
		if (w.server != server) continue;
		w.reconnect = w.reconnect || reconnect;
		w.until = until;
		found = true;
	}
	if (!found) auth_watches_.push_back({ server, reconnect, until });
	if (!auth_timer_) auth_timer_ = std::make_unique<Timer>();
	if (!auth_timer_->active()) {
		std::weak_ptr<bool> alive = alive_;
		auth_timer_->start(4.0, true, [this, alive] {
			if (const auto a = alive.lock(); a && *a) poll_auth();
		});
	}
}

void AgentSession::poll_auth() {
	const double now = power::wall_now();
	std::erase_if(auth_watches_, [&](const AuthWatch& w) { return w.until <= now; });
	if (auth_watches_.empty() || !running()) {
		auth_watches_.clear();
		if (auth_timer_) auth_timer_->cancel();
		return;
	}
	bool refresh = false;
	for (const AuthWatch& w : auth_watches_) {
		if (w.reconnect) backend_->mcp_reconnect(w.server); // its answer asks the status again
		else refresh = true;
	}
	if (refresh) backend_->mcp_refresh();
}

} // namespace ed::session
