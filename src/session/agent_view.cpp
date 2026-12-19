#include "session/agent_view.hpp"
#include "flow/flow_center.hpp"
#include "session/handoff.hpp"
#include "session/context_edit.hpp"
#include "session/context_editor.hpp"
#include "core/modal_panel.hpp"
#include "workspace/file_kind_ui.hpp"
#include "features/find_widget.hpp"
#include "engine/engine.hpp"
#include "engine/engine_setup.hpp"
#include "engine/skill_dirs.hpp"
#include "team/team.hpp"
#include "session/sessions.hpp"
#include "team/presence.hpp"

#include "analytics/usage_window.hpp"
#include "app/editor_app.hpp"
#include "ci/ci_center.hpp"
#include "app/editor_bridge.hpp"
#include "session/attachments.hpp"
#include "session/image_preview.hpp"
#include "session/inline_rename.hpp"
#include "session/mention_picker.hpp"
#include "session/slash_picker.hpp"
#include "session/status_sheet.hpp"
#include "session/subagent_viewer.hpp"
#include "session/skill_sheet.hpp"
#include "session/skill_use.hpp"
#include "team/claude_config.hpp"
#include "core/files.hpp"
#include "core/log.hpp"
#include "remote/host.hpp"
#include "remote/remote_ui.hpp"
#include "remote/routing.hpp"
#include "remote/target.hpp"
#include "core/process.hpp"
#include "core/profile.hpp"
#include "session/session_index.hpp"
#include "core/raven.hpp"
#include "core/toast.hpp"
#include "core/ui_kit.hpp"
#include "editor/document_manager.hpp"
#include "git/diff_view.hpp"
#include "git/git.hpp"
#include "hub/hub.hpp"
#include "workspace/workspace.hpp"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <format>
#include <future>
#include <mutex>
#include <optional>
#include <unordered_map>

namespace ed::session {

namespace {

// the folder an engine's user skills are under (<it>/skills): Claude Code's ~/.claude, Codex's
// ~/.codex, Antigravity's ~/.gemini/config; "" none (skill_scope then names only plugins, the editor's)
fs::path skills_home(const std::string& engine_id) {
	const std::string id = engine::record_engine(engine_id);
	if (id == "claude") return team::claude_dir(files::home());
	engine::SkillTargetEnv env;
	env.home = files::home();
	if (const char* codex = std::getenv("CODEX_HOME")) env.codex_home = codex;
	const fs::path dir = engine::skills_dir(id, env);
	return dir.empty() ? fs::path() : dir.parent_path();
}

// the engine's CLI resumes a session in a terminal (`claude --resume`, `codex resume`): the tab's Terminal button
bool resumes_in_terminal(const std::string& engine_id, const fs::path& cwd) {
	// any id: whether the engine has a resume command at all
	return !engine::Registry::get().engine(engine::record_engine(engine_id)).resume_command(cwd, "session").empty();
}

// what Resume says to a stalled session
constexpr const char* kNudge = "The editor saw no activity from you for a while (the computer may have slept, or a request hung). "
							   "Continue where you left off; check your background tasks and restart any that are stuck.";

enum Button { kSend, kStop, kMention, kModel, kMode, kTerminal, kRefresh, kReviewAll, kDiffAll, kFileDiff, kFileRevert,
	kGroupToggle, kGroupDiff, kGroupReview, kGroupRevert, kGroupLink, kHideTests, kAllPlaces, kAiToggle, kGitToggle, kAiDiffAll, kAiDiff,
	kAiRevert, kTasksToggle, kTaskRow, kPlanToggle, kBuilds, kAiReviewed, kClips, kFlow, kDiagnose, kAiGroupToggle, kAiGroupDiff,
	kBadge, kSidePin, kSideClose, kEngine, kCompact, kCtxMenu };

// the changes docked at the right (pinned) or in a drawer over the chat: one choice for every session
bool& changes_docked() {
	static bool docked = [] {
		std::string text;
		if (!files::read(files::config_dir() / "changes-drawer.json", text)) return false;
		const auto j = Json::parse(text);
		return j && j->is_object() && (*j)["docked"].is_bool() && (*j)["docked"].as_bool();
	}();
	return docked;
}

// the AI section's share of the drawer's height (the rest is GIT CHANGES), kept with the pin
float& changes_split() {
	static float share = [] {
		std::string text;
		if (!files::read(files::config_dir() / "changes-drawer.json", text)) return 0.5f;
		const auto j = Json::parse(text);
		return j && j->is_object() && (*j)["split"].is_number() ? static_cast<float>((*j)["split"].as_number()) : 0.5f;
	}();
	return share;
}

void save_changes_drawer() {
	Json j = Json::object({ { "docked", Json(changes_docked()) }, { "split", Json(static_cast<double>(changes_split())) } });
	std::error_code error;
	fs::create_directories(files::config_dir(), error);
	files::write(files::config_dir() / "changes-drawer.json", j.dump());
}

// Changes settings shared by every session, kept in the config folder (claude/review.txt):
// "Hide tests" (on by default) and "all" places at once (off: the selected place only)
std::string& review_settings_text() {
	static std::string text = [] {
		std::string t;
		files::read(files::config_dir() / "claude" / "review.txt", t);
		return t;
	}();
	return text;
}
bool& hide_tests() {
	static bool value = review_settings_text().find("hide_tests=0") == std::string::npos;
	return value;
}
bool& show_all_places() {
	static bool value = review_settings_text().find("all_places=1") != std::string::npos;
	return value;
}
// the AI CHANGES / GIT CHANGES sections open (both by default)
bool& ai_open() {
	static bool value = review_settings_text().find("ai_open=0") == std::string::npos;
	return value;
}
bool& git_open() {
	static bool value = review_settings_text().find("git_open=0") == std::string::npos;
	return value;
}
// the plan card under the activity bar (closed by default)
bool& plan_open() {
	static bool value = review_settings_text().find("plan_open=1") != std::string::npos;
	return value;
}
void save_review_settings() {
	std::error_code error;
	fs::create_directories(files::config_dir() / "claude", error);
	files::write(files::config_dir() / "claude" / "review.txt",
		std::format("hide_tests={}\nall_places={}\nai_open={}\ngit_open={}\nplan_open={}\n", hide_tests() ? 1 : 0, show_all_places() ? 1 : 0,
			ai_open() ? 1 : 0, git_open() ? 1 : 0, plan_open() ? 1 : 0));
}

std::string xml_escape(std::string_view text) {
	std::string out;
	out.reserve(text.size());
	for (char c : text) {
		switch (c) {
		case '&': out += "&amp;"; break;
		case '<': out += "&lt;"; break;
		case '>': out += "&gt;"; break;
		case '"': out += "&quot;"; break;
		default: out += c;
		}
	}
	return out;
}

struct ModeChoice {
	const char* value;
	const char* label;
};
constexpr ModeChoice kModes[] = {
	{ "manual", "Ask before acting" },
	{ "acceptEdits", "Accept edits" },
	{ "plan", "Plan only" },
	{ "auto", "Auto" },
	{ "dontAsk", "Don't ask (deny what would ask)" },
	{ "bypassPermissions", "Bypass permissions" },
};

std::string mode_label(std::string_view mode) {
	for (const ModeChoice& m : kModes) {
		if (mode == m.value) return m.label;
	}
	return mode.empty() ? std::string("Default permissions") : std::string(mode);
}

const char* state_text(AgentSession::State s) {
	switch (s) {
	case AgentSession::State::Idle: return "idle";
	case AgentSession::State::Starting: return "starting…";
	case AgentSession::State::Working: return "working";
	case AgentSession::State::Waiting: return "needs approval";
	case AgentSession::State::Exited: return "ended";
	}
	return "";
}

// at most `max` bytes, cut on a character boundary, "…" when cut
std::string shorten(std::string s, size_t max) {
	if (s.size() <= max) return s;
	size_t cut = max;
	while (cut > 0 && (static_cast<unsigned char>(s[cut]) & 0xC0) == 0x80) --cut;
	return s.substr(0, cut) + "…";
}

std::string trim(std::string s) {
	while (!s.empty() && (s.back() == '\n' || s.back() == ' ' || s.back() == '\r' || s.back() == '\t')) s.pop_back();
	size_t i = 0;
	while (i < s.size() && (s[i] == '\n' || s[i] == ' ' || s[i] == '\r' || s[i] == '\t')) ++i;
	return s.substr(i);
}

} // namespace

AgentView::AgentView(EditorApp& app, Host host, const SessionRecord& record)
	: app_(app), host_(std::move(host)), key_(record.key) {
	// Esc closes the changes drawer wherever the keyboard is (the tree, the filter, the chat)
	ModalPanel::add_escape_hook(this, [this] {
		if (!drawer_open_ || changes_docked()) return false;
		drawer_open_ = false;
		apply_dock();
		return true;
	});
	const fs::path cwd = record.cwd.empty() ? fs::path(record.repo) : fs::path(record.cwd);
	// a record without an engine is Claude Code's (sessions.tsv leaves "claude" out), whatever the default is now
	session_ = std::make_unique<AgentSession>(key_, cwd, record.engine.empty() ? std::string("claude") : record.engine);
	session_->set_resume_id(record.claude_id);
	session_->set_extra_env(app_.bridge().claude_env(key_));
	session_->set_add_dirs(record.add_dirs); // the workspace's other folders (a multi-folder workspace)
	if (!record.model.empty()) session_->set_model(record.model);
	if (app_.config().ai_bypass_permissions && record.mode != "plan" && !app_.sessions().is_background(key_))
		session_->set_permission_mode("bypassPermissions");
	else if (!record.mode.empty()) session_->set_permission_mode(record.mode);
	else if (record.claude_id.empty()) {
		// a new session: the permission mode set for its engine (the Engines window), if any
		const engine::EngineProfile* p = engine::Registry::get().engine(session_->engine_id()).profile_of();
		if (p && !p->permission_mode.empty()) session_->set_permission_mode(p->permission_mode);
	}
	// the team it can hand work to, and who it is (Maestro unless started as plain Claude)
	session_->set_team(app_.team().agents_file(), record.agent);
	apply_persona(record.agent);
	build();
	wire_engine(); // slash commands, MCP servers, sign-in (session/agent_view_engine.cpp)

	std::weak_ptr<bool> alive = alive_;
	session_->on_changed = [this] {
		if (chat_) chat_->refresh();
		update_activity();
		update_context(); // the meter moves while it works
		// Mod+F open on this conversation: its matches again once the stream pauses
		if (chat_ && chat_->has_find_marks() && !find_timer_.active())
			find_timer_.start(0.4, false, [this] { app_.find().refresh_highlights(); });
	};
	session_->on_state = [this] {
		update_header();
		if (ctx_editor_) ctx_editor_->sync(); // its Apply waits for the turn
		sync_record();
		update_activity();
		push_name();
	};
	// the engine named it (Claude Code: a rename, its own AI title; an ACP agent: its session's title)
	session_->on_title = [this](const std::string& title, const std::string& source) { app_.sessions().engine_titled(key_, title, source); };
	session_->on_turn_finished = [this] {
		if (nudge_pending_) {
			// the stalled turn stopped: the nudge goes now
			nudge_pending_ = false;
			nudge_timer_.cancel();
			post_ui([this, alive = std::weak_ptr<bool>(alive_)] {
				if (const auto a = alive.lock(); a && *a) session_->send(kNudge);
			});
		}
		sync_record();
		ask_title();
		refresh_changes();
		if (host_.attention) host_.attention(key_);
		// the engine in use changed during the turn: this session goes there now
		if (follow_pending_)
			post_ui([this, alive = std::weak_ptr<bool>(alive_)] {
				if (const auto a = alive.lock(); a && *a) follow_engine();
			});
	};
	session_->on_files_touched = [this] {
		// open tabs follow what Claude wrote; badges follow git
		app_.docs().reload_changed();
		app_.git().refresh();
		refresh_changes();
	};
	session_->on_approval = [this] {
		if (!background_) show();
		if (host_.attention) host_.attention(key_);
		// a question from Claude is answered in the chat (its options are buttons there); the
		// dialog opens from "Other answer..." for a typed one
	};
	// a usage limit ended the turn: paused, resumed once it resets
	session_->on_usage_limit = [this](const UsageLimit& limit) { on_usage_limit(limit); };
	// the computer slept through the reset: it goes on as it wakes
	wake_listener_ = power::add_wake_listener([this, alive = std::weak_ptr<bool>(alive_)] {
		if (const auto a = alive.lock(); !a || !*a || !pause_ || !pause_->resume_at) return;
		if (power::wall_now() + 0.5 >= static_cast<double>(pause_->resume_at)) resume_after_limit(true);
		else {
			arm_limit_timer();
			update_activity();
		}
	});
	update_header();
	// a saved session loads its transcript next (load_transcript): one refresh after it, not two
	post_ui([this, weak = std::weak_ptr<bool>(alive_)] {
		const auto a = weak.lock();
		if (a && *a && !transcript_pending_) refresh_changes();
	});
}

void AgentView::apply_persona(const std::string& agent) {
	// a bot's persona on this engine: one of the engine's own agents, else its definition carried
	if (agent.empty()) return;
	const team::Teammate* bot = app_.team().find(agent);
	if (!bot) return;
	const team::PersonaPlan plan = app_.team().persona_plan(*bot, session_->engine_id());
	if (plan.kind == team::PersonaPlan::Kind::Native) session_->set_persona(plan.native, {}, plan.label);
	else if (plan.kind == team::PersonaPlan::Kind::Carried) session_->set_persona({}, plan.carried, plan.label, plan.skills_chars);
	else session_->set_persona({}, {}, plan.label);
}

bool AgentView::switch_engine(const std::string& engine_id, std::string handoff) {
	const engine::Engine& to = engine::Registry::get().engine(engine_id);
	if (to.id() != engine_id || to.id() == session_->engine_id()) return false;
	const std::string from = engine::Registry::get().engine(session_->engine_id()).name();
	const std::string prev_mode = session_->permission_mode();
	nudge_pending_ = false;
	nudge_timer_.cancel();
	// the same session, the same tab, the same conversation on screen: only the engine behind it changes
	session_->switch_engine(to.id(), std::move(handoff));
	app_.sessions().apply_scope(key_); // the search scope's folders and workspace map, for the new engine's first turn
	skill_index_at_ = -1.0; // the new engine's skills
	set_visible(find_widget(root_, "agent.terminal"), resumes_in_terminal(to.id(), session_->cwd()));
	if (const engine::EngineProfile* p = to.profile_of();
		(app_.config().ai_bypass_permissions && prev_mode != "plan" && !background_) || prev_mode == "bypassPermissions")
		session_->set_permission_mode("bypassPermissions");
	else if (p && !p->permission_mode.empty())
		session_->set_permission_mode(p->permission_mode);
	apply_persona(session_->agent());
	if (SessionRecord* r = host_.record(key_)) {
		r->engine = to.id() == "claude" ? std::string() : to.id();
		// the old engine's session, transcript, model and mode: the new one starts its own
		retire_engine_id(*r);
		r->transcript.clear();
		r->model.clear();
		r->mode.clear();
		// its name stays (the new engine's own title for "a handed-over session" would replace it)
		if (r->custom_title.empty() && !r->title.empty()) r->custom_title = r->title;
		refresh_title(*r);
	}
	session_->conversation().add_notice(std::format("Now on {}: your next message goes to it, with the whole conversation so far on {}.", to.name(), from));
	set_visible(find_widget(root_, "agent.terminal"), to.id() == "claude");
	if (composer_ != R_INVALID_ID)
		Rtext_editor_set_placeholder(composer_, std::format("Message {}… (@ mentions a file)", engine::Registry::get().short_name(to.id())).c_str());
	chat_->set_placeholder(std::format("Ask {} to change something in {}", engine::Registry::get().short_name(to.id()), session_->cwd().filename().string()));
	chat_->refresh();
	update_header();
	sync_record();
	push_name();
	return true;
}

std::string AgentView::wanted_engine() const {
	// a bot with an engine of its own keeps it; every other session runs on the engine in use
	if (!session_->agent().empty())
		if (const team::Teammate* bot = app_.team().find(session_->agent()); bot && !bot->engine.empty())
			if (engine::Registry::get().engine(bot->engine).id() == bot->engine) return bot->engine;
	return engine::Registry::get().default_id();
}

void AgentView::follow_engine() {
	const std::string want = wanted_engine();
	if (want == session_->engine_id()) {
		follow_pending_ = false;
		return;
	}
	// a saved conversation still loading, a turn at work: it moves once that is done
	const AgentSession::State st = session_->state();
	if (transcript_pending_ || st == AgentSession::State::Working || st == AgentSession::State::Waiting || st == AgentSession::State::Starting) {
		follow_pending_ = true;
		return;
	}
	follow_pending_ = false;
	const std::vector<Block>& blocks = session_->conversation().blocks();
	const bool talked = std::any_of(blocks.begin(), blocks.end(), [](const Block& b) { return b.kind == Block::Kind::User; });
	switch_engine(want, talked ? engine_handoff(want) : std::string());
}

void AgentView::apply_bypass(bool on) {
	if (background_) return;
	const std::string cur = session_->permission_mode();
	if (on) {
		if (cur != "plan" && cur != "bypassPermissions") {
			session_->set_permission_mode("bypassPermissions");
			sync_record();
		}
		app_.sessions().approvals().resolve_pending(*session_);
	} else if (cur == "bypassPermissions") {
		const engine::EngineProfile* p = engine::Registry::get().engine(session_->engine_id()).profile_of();
		const std::string next = p && !p->permission_mode.empty() ? p->permission_mode
																  : (session_->engine_id() == "claude" ? std::string("default") : std::string("manual"));
		session_->set_permission_mode(next);
		sync_record();
	}
}

std::string AgentView::engine_handoff(const std::string& engine_id) const {
	engine::Registry& registry = engine::Registry::get();
	HandoffInfo info;
	info.from_engine = registry.engine(session_->engine_id()).name();
	info.to_engine = registry.engine(engine_id).name();
	if (const SessionRecord* r = host_.record(key_)) info.title = r->title;
	info.cwd = files::generic(session_->cwd());
	info.session_id = session_->session_id();
	const std::vector<Block>& blocks = session_->conversation().blocks();
	// the whole conversation kept as a file too (a very long one is referenced there, its latest part inline)
	std::error_code ec;
	const fs::path dir = files::config_dir() / "handoffs";
	fs::create_directories(dir, ec);
	const fs::path file = dir / std::format("{}-{}.md", static_cast<long long>(power::wall_now()), key_.substr(0, 12));
	files::write(file, handoff_transcript(blocks, info));
	// the notes pinned to the session (Edit Context…) go along
	return handoff_wrap(info.from_engine, files::generic(file),
		handoff_prompt(blocks, info, files::generic(file), kHandoffInline) + pinned_notes_section(read_pinned_notes(files::config_dir(), key_)));
}

AgentView::~AgentView() {
	ModalPanel::remove_escape_hook(this);
	*alive_ = false;
	if (wake_listener_) power::remove_wake_listener(wake_listener_);
	if (busy_reported_) power::set_busy(key_, false);
	if (root_ != R_INVALID_ID && Ris_initialized() && Rwidget_is_valid(root_)) {
		// dropped while its tab is open (continued in a terminal): the tab goes too
		Rwidget_set_destroy_callback(root_, nullptr, nullptr);
		if (composer_ != R_INVALID_ID && Rwidget_is_valid(composer_)) Rwidget_set_event_callback(composer_, nullptr, nullptr);
		Rwidget_destroy(root_);
	}
	// the drawer lives over the window, not in the tab (the panel in it goes with it)
	for (Rid w : { drawer_, backdrop_ }) {
		if (w != R_INVALID_ID && Ris_initialized() && Rwidget_is_valid(w)) Rwidget_destroy(w);
	}
	if (menu_ != R_INVALID_ID && Ris_initialized() && Rwidget_is_valid(menu_)) Rwidget_destroy(menu_);
	if (ai_menu_ != R_INVALID_ID && Ris_initialized() && Rwidget_is_valid(ai_menu_)) Rwidget_destroy(ai_menu_);
	session_.reset(); // ends the process
}

bool AgentView::valid() const { return root_ != R_INVALID_ID && Rwidget_is_valid(root_); }

std::string AgentView::base() const {
	const SessionRecord* r = host_.record ? host_.record(key_) : nullptr;
	// a session found on disk has no base of ours: what is not committed yet
	return r && !r->base_rev.empty() ? r->base_rev : std::string("HEAD");
}

fs::path AgentView::repo() const {
	const SessionRecord* r = host_.record ? host_.record(key_) : nullptr;
	return r ? fs::path(r->repo) : session_->cwd();
}

void AgentView::build() {
	const std::string xml = files::generic(app_.ui_dir() / "panels" / "claude_agent.xml");
	root_ = Rwidget_create_from_xml_file(xml.c_str());
	if (root_ == R_INVALID_ID) return;
	Rwidget_set_destroy_callback(root_, &AgentView::on_root_destroyed, this);
	title_ = find_widget(root_, "agent.title");
	// the session's name: a click edits it in place (Enter keeps it, Esc cancels)
	if (title_ != R_INVALID_ID) {
		Rwidget_set_tooltip(title_, "Click to rename this session (F2 in the lists; empty: the automatic title)");
		Rwidget_set_event_callback(title_, [](Rid, const REvent* event, void* user_data) {
			if (event->type != R_EVENT_MOUSE_DOWN || event->button != R_MOUSE_LEFT) return R_FALSE;
			auto* self = static_cast<AgentView*>(user_data);
			self->begin_rename();
			return R_TRUE;
		}, this);
	}
	cwd_label_ = find_widget(root_, "agent.cwd");
	state_ = find_widget(root_, "agent.state");
	state_box_ = find_widget(root_, "agent.state.box");
	model_button_ = find_widget(root_, "agent.model");
	engine_button_ = find_widget(root_, "agent.engine");
	mode_button_ = find_widget(root_, "agent.mode");
	send_button_ = find_widget(root_, "agent.send");
	stop_button_ = find_widget(root_, "agent.stop");
	files_ = find_widget(root_, "agent.files");
	files_count_ = find_widget(root_, "agent.files.count");
	files_stats_ = find_widget(root_, "agent.files.stats");
	conflicts_banner_ = find_widget(root_, "agent.git.conflicts");
	if (conflicts_banner_ != R_INVALID_ID) {
		Rbutton_set_clicked_callback(conflicts_banner_, [](Rid, void* user_data) {
			auto* self = static_cast<AgentView*>(user_data);
			const fs::path root = self->conflicts_root_;
			post_ui([self, root] { self->app_.git().resolve_in(root); });
		}, this);
	}
	Rwidget_set_hit_testable(files_stats_, R_TRUE); // its tooltip has the details

	chat_ = std::make_unique<ChatView>(Rfont_get_default(), app_.code_font(), app_.config().font_size);
	Rwidget_add_child(find_widget(root_, "agent.chat"), chat_->widget());
	Rslot_set_fill(chat_->widget(), 1.0f);
	chat_->set_conversation(&session_->conversation());
	chat_->set_placeholder(std::format("Ask {} to change something in {}", engine::Registry::get().short_name(session_->engine_id()),
		session_->cwd().filename().string()));
	chat_->on_answer = [this](size_t block, Block::Answer answer) {
		if (answer == Block::Answer::AlwaysAllowed && host_.always_allow) {
			host_.always_allow(key_, block);
			return;
		}
		session_->answer(block, answer);
	};
	chat_->on_ask = [this](size_t block) { ask(block); };
	chat_->on_answer_questions = [this](size_t block, std::vector<std::pair<std::string, std::string>> answers) {
		const Conversation& c = session_->conversation();
		if (block >= c.size() || c.blocks()[block].answer != Block::Answer::Pending) return;
		session_->answer_questions(block, answers);
		chat_->refresh();
	};
	chat_->on_open_image = [this](const BlockImageRef& image) { open_image(image); };
	// a bot's report: a file's diff (the session's changes to it)
	chat_->on_open_diff = [this](const std::string& encoded) {
		fs::path p(flow::diff_link_path("odin-diff:" + encoded));
		if (p.empty()) return;
		if (p.is_relative()) p = session_->cwd() / p;
		std::string message;
		if (!app_.sessions().show_session_diff(key_, p, {}, message) && !message.empty()) app_.status("{}", message);
	};
	chat_->on_open_path = [this](const std::string& path) {
		fs::path p(path);
		if (p.is_relative()) p = session_->cwd() / p;
		app_.docs().open(p);
	};
	// a skill's card: its badge and description (the skills of this machine), its sheet on a click
	chat_->skill_card = [this](const Block& b) {
		ChatView::SkillCard card;
		SkillScope scope = skill_scope(b.tool_arg, b.skill_dir, skills_home(session_->engine_id()), Hub::editor_skills_dir());
		if (const hub::SkillFile* known = find_skill(skill_index(), b.tool_arg, b.skill_dir)) {
			if (scope.kind.empty() || b.skill_dir.empty()) scope = scope_of(*known);
			card.description = known->description;
		}
		card.scope = scope.label();
		return card;
	};
	chat_->on_open_skill = [this](size_t block) { open_skill(block); };
	// file names in Claude's text: clickable (session/chat_view links)
	update_link_roots();
	// who answers: the session's teammate (Maestro also for plain Claude)
	chat_->live = [this] { return live_rows_; };
	chat_->on_open_task = [this](const std::string& key) { open_task(key); };
	chat_->on_stop_task = [this](const std::string& key) { stop_task(key); };
	chat_->on_press = [this] { close_changes(); };
	// a background task's line: a small menu (open it, stop it, copy its id)
	chat_->on_task_menu = [this](const std::string& key) {
		const Activity& a = session_->conversation().activity();
		const SideTask* t = nullptr;
		for (const SideTask& x : a.tasks()) {
			if (!key.empty() && (x.tool_use_id == key || x.task_id == key)) t = &x;
		}
		if (task_menu_ != R_INVALID_ID && Rwidget_is_valid(task_menu_)) Rwidget_destroy(task_menu_);
		task_menu_ = Rwidget_create(R_WIDGET_MENU);
		task_menu_key_ = key;
		task_menu_id_ = t ? (t->task_id.empty() ? t->tool_use_id : t->task_id) : key;
		auto add = [this](const char* text, uintptr_t what, bool enabled) {
			const Rid item = Rmenu_add_item(task_menu_, text);
			Rwidget_set_user_handle(item, reinterpret_cast<void*>(what));
			Rwidget_set_enabled(item, enabled ? R_TRUE : R_FALSE);
			Rmenu_item_set_clicked_callback(item, [](Rid it, void* u) {
				auto* self = static_cast<AgentView*>(u);
				const auto what = reinterpret_cast<uintptr_t>(Rwidget_get_user_handle(it));
				const std::string k = self->task_menu_key_, id = self->task_menu_id_;
				post_ui([self, what, k, id] {
					if (what == 1) self->open_task(k);
					else if (what == 2) self->stop_task(k);
					else if (what == 3) {
						Rclipboard_set_text(id.c_str());
						self->app_.status("Task id copied: {}", id);
					}
				});
			}, this);
		};
		add(t && t->kind == SideTask::Kind::Agent ? "Open the Agent" : "Open Its Output", 1, true);
		add("\xE2\x9C\x95  Stop This Task", 2, t && t->state == SideTask::State::Running);
		Rmenu_add_separator(task_menu_);
		add("Copy Task Id", 3, true);
		float mx = 0, my = 0;
		Rwindow_get_mouse_position(app_.window(), &mx, &my);
		Rmenu_open(task_menu_, app_.window(), mx, my);
	};
	chat_->on_stall = [this](const std::string& what) {
		post_ui([this, alive = std::weak_ptr<bool>(alive_), what] {
			if (const auto a = alive.lock(); !a || !*a) return;
			if (mcp_notice_action(what)) return;
			if (what == "stop") stop_stalled();
			else if (what == "limit:resume") resume_after_limit(false);
			else if (what == "limit:cancel") cancel_auto_resume();
			else if (what == "limit:edit") edit_resume_message();
			else resume_stalled();
		});
	};
	// the pipelines its tool calls wait on (ci/ci_center): cards in the chat, redrawn when a watch moves
	chat_->pipeline_card = [this](const std::string& key) -> std::optional<ci::Card> {
		// a task still running: its card is in its live bubble
		for (const SideTask& t : session_->conversation().activity().tasks()) {
			if (t.state == SideTask::State::Running && (t.tool_use_id == key || t.task_id == key)) return std::nullopt;
		}
		return app_.ci().card(key);
	};
	chat_->on_pipeline = [this](const std::string& key, const std::string& what) {
		if (what != "menu") {
			app_.ci().card_action(key, what);
			return;
		}
		// the card's ⋯: stop watching it, mute its repository, dismiss it
		if (card_menu_ != R_INVALID_ID && Rwidget_is_valid(card_menu_)) Rwidget_destroy(card_menu_);
		card_menu_ = Rwidget_create(R_WIDGET_MENU);
		card_menu_key_ = key;
		const std::pair<const char*, const char*> items[] = { { "Stop Watching This Pipeline", "unwatch" },
			{ "Mute Pipelines of This Repository", "mute" }, { "Dismiss", "dismiss" } };
		for (const auto& [text, act] : items) {
			const Rid item = Rmenu_add_item(card_menu_, text);
			Rwidget_set_user_handle(item, const_cast<char*>(act));
			Rmenu_item_set_clicked_callback(item, [](Rid it, void* u) {
				auto* self = static_cast<AgentView*>(u);
				const std::string act = static_cast<const char*>(Rwidget_get_user_handle(it));
				const std::string key = self->card_menu_key_;
				post_ui([self, key, act] { self->app_.ci().card_action(key, act); });
			}, this);
		}
		float mx = 0, my = 0;
		Rwindow_get_mouse_position(app_.window(), &mx, &my);
		Rmenu_open(card_menu_, app_.window(), mx, my);
	};
	{
		std::weak_ptr<bool> alive = alive_;
		app_.ci().on_cards([this, alive] {
			const auto a = alive.lock();
			if (!a || !*a) return false;
			update_presence(Activity::now());
			return true;
		});
	}
	chat_->speaker = [this] {
		const team::Teammate& who = app_.team().who(session_->agent());
		ChatView::Speaker s{ app_.team().texture(who.mascot, who.color), who.name, who.role };
		if (const auto c = team::parse_hex(who.color)) {
			s.r = c->r;
			s.g = c->g;
			s.b = c->b;
		}
		return s;
	};
	// a teammate's report: that teammate's face and color, "via Maestro" and the task it was given;
	// an agent outside the team speaks with the session's face, the agent's task as its note
	chat_->report_status = [this](std::string_view report) -> std::pair<int, std::string> {
		const team::WorkflowProfile* p = app_.team().workflow();
		const team::StatusMark m = team::status_of(report, p ? p->vocab : team::default_vocab());
		return { static_cast<int>(m.kind), m.word };
	};
	chat_->agent_speaker = [this](const std::string& agent, const std::string& task) {
		Team& team = app_.team();
		const team::Teammate& main = team.who(session_->agent());
		const team::Teammate* who = team.find(agent);
		const team::Teammate& t = who ? *who : main;
		ChatView::Speaker s{ team.texture(t.mascot, t.color), t.name, std::string() };
		const std::string via = who && who != &main ? "via " + main.name : agent;
		s.via = task.empty() ? via : via + " \xC2\xB7 " + task;
		if (const auto c = team::parse_hex(t.color)) {
			s.r = c->r;
			s.g = c->g;
			s.b = c->b;
		}
		return s;
	};
	chat_->on_save_clip = [this](size_t block, const std::string& text) {
		if (host_.save_clip) host_.save_clip(key_, static_cast<int>(block), text);
	};
	chat_->on_open_location = [this](const fs::path& path, int line, int column, int end_line, bool other_pane) {
		std::error_code missing;
		if (!fs::exists(path, missing)) {
			app_.status("{} does not exist (yet).", files::generic(path));
			return;
		}
		// a deliverable Claude wrote (an HTML report, a CSV table): its preview (Mod+click: the source)
		if (!other_pane && line <= 0 && app_.hub().preview(path)) return;
		DocumentManager& docs = app_.docs();
		if (other_pane) {
			if (!docs.split_visible()) docs.toggle_split();
			docs.focus_pane(1 - docs.active_pane());
		}
		Document* doc = docs.open_at(path, { std::max(0, line - 1), std::max(0, column - 1) });
		// a range ":32-36": its lines selected
		if (doc && end_line > line && line > 0) doc->select({ line - 1, 0 }, { end_line - 1, static_cast<int>(doc->line(end_line - 1).size()) });
	};

	composer_ = Rtext_editor_create(nullptr);
	Rtext_editor_set_line_numbers(composer_, R_FALSE);
	Rtext_editor_set_word_wrap(composer_, R_TRUE);
	Rtext_editor_set_completion(composer_, R_FALSE);
	Rtext_editor_set_auto_pairs(composer_, R_FALSE);
	// it sits in the composer card (macOS): no frame, no band on the caret's line, the card's surface
	Rwidget_set_metric(composer_, R_METRIC_BORDER_WIDTH, 0.0f);
	Rwidget_set_color(composer_, R_COLOR_ROW_HOVERED, 0.0f, 0.0f, 0.0f, 0.0f);
	Rwidget_set_color(composer_, R_COLOR_INPUT, 0.0f, 0.0f, 0.0f, 0.0f);
	// the code font when it draws ligatures: what you type shows -> => != as one sign
	if (app_.config().ligatures && app_.code_font() != R_INVALID_ID) Rtext_editor_set_font(composer_, app_.code_font(), app_.config().font_size);
	else Rtext_editor_set_font(composer_, Rfont_get_default(), app_.config().font_size + 1.0f);
	{
		// the engine the session runs on names it (Claude, Codex, Gemini, Kiro...)
		const std::string who = engine::Registry::get().short_name(session_->engine_id());
		Rtext_editor_set_placeholder(composer_, std::format("Message {}… (@ mentions a file)", who).c_str());
	}
	Rwidget_set_event_callback(composer_, &AgentView::on_composer_event, this);
	Rwidget_add_child(find_widget(root_, "agent.composer"), composer_);
	Rslot_set_fill(composer_, 1.0f);
	// "@" + typing: the workspace's files, fuzzily (session/mention_picker)
	mentions_ = std::make_unique<MentionPicker>(app_, composer_, find_widget(root_, "agent.mentions.box"), find_widget(root_, "agent.mentions"),
		session_->cwd());
	Rtext_editor_set_changed_callback(composer_, [](Rid, void* user_data) {
		auto* self = static_cast<AgentView*>(user_data);
		self->mentions_->update();
		if (self->slash_) self->slash_->update(); // "/" at the start: the engine's commands
	}, this);
	// files dragged from Explorer / Finder onto the composer or the conversation: images are
	// attached, other files mentioned (the window's own drop, which opens files, is not used here)
	attachments_box_ = find_widget(root_, "agent.attachments");
	Rwidget_set_drop_callback(composer_, &AgentView::on_drop, this);
	Rwidget_set_drop_callback(chat_->widget(), &AgentView::on_drop, this);

	auto bind = [this](const char* name, int what) {
		const Rid button = find_widget(root_, name);
		if (button == R_INVALID_ID) return;
		bindings_.push_back({ this, what, {} });
		Rbutton_set_clicked_callback(button, &AgentView::on_clicked, &bindings_.back());
	};
	bind("agent.send", kSend);
	bind("agent.stop", kStop);
	bind("agent.mention", kMention);
	bind("agent.builds", kBuilds);
	bind("agent.clips", kClips);
	bind("agent.flow", kFlow);
	clips_button_ = find_widget(root_, "agent.clips");
	builds_button_ = find_widget(root_, "agent.builds");
	bind("agent.engine", kEngine);
	bind("agent.ctx.compact", kCompact);
	bind("agent.ctx.label", kCtxMenu);
	ctx_box_ = find_widget(root_, "agent.ctx");
	ctx_bar_ = find_widget(root_, "agent.ctx.bar");
	ctx_label_ = find_widget(root_, "agent.ctx.label");
	ctx_button_ = find_widget(root_, "agent.ctx.compact");
	if (ctx_box_ != R_INVALID_ID) Rwidget_set_hit_testable(ctx_box_, R_TRUE); // its tooltip has the details
	bind("agent.model", kModel);
	bind("agent.mode", kMode);
	bind("agent.terminal", kTerminal);
	// the engine's own CLI in a terminal (Engine::resume_command): hidden for an engine without one
	set_visible(find_widget(root_, "agent.terminal"), resumes_in_terminal(session_->engine_id(), session_->cwd()));
	bind("agent.files.refresh", kRefresh);
	bind("agent.files.review_all", kReviewAll);
	bind("agent.files.diff_all", kDiffAll);
	bind("agent.files.tests", kHideTests);
	tests_button_ = find_widget(root_, "agent.files.tests");
	bind("agent.files.all", kAllPlaces);
	bind("agent.files.diagnose", kDiagnose);
	all_button_ = find_widget(root_, "agent.files.all");
	bind("agent.ai.toggle", kAiToggle);
	bind("agent.git.toggle", kGitToggle);
	bind("agent.ai.diff_all", kAiDiffAll);
	// the changes: badges in the header, the panel docked or in a drawer (Mod+Alt+K)
	bind("agent.badge.ai", kBadge);
	bind("agent.badge.git", kBadge);
	bind("agent.side.pin", kSidePin);
	bind("agent.side.close", kSideClose);
	badge_ai_ = find_widget(root_, "agent.badge.ai");
	badge_git_ = find_widget(root_, "agent.badge.git");
	badge_dot_ = find_widget(root_, "agent.badge.dot");
	side_ = find_widget(root_, "agent.side");
	split_ = find_widget(root_, "agent.split");
	bind("agent.side.refresh", kRefresh);
	bind("agent.side.done", kSideClose);
	{
		// the drawer over the whole window (the toolbar and the status bar too): a dimmed, blurred
		// backdrop (a click on it closes) and the sheet at the right edge
		const Rid layer = app_.widget("window.overlay");
		static const char kBackdrop[] = R"(<Border Class="drawer-backdrop" Visibility="Collapsed"/>)";
		static const char kDrawer[] = R"(<Border Class="inspector" Visibility="Collapsed" Slot.HAlign="Right" Slot.VAlign="Fill"/>)";
		backdrop_ = Rwidget_create_from_xml(kBackdrop, sizeof(kBackdrop) - 1);
		drawer_ = Rwidget_create_from_xml(kDrawer, sizeof(kDrawer) - 1);
		if (layer != R_INVALID_ID && backdrop_ != R_INVALID_ID && drawer_ != R_INVALID_ID) {
			Rwidget_add_child(layer, backdrop_);
			Rwidget_add_child(layer, drawer_);
			Rwidget_set_hit_testable(backdrop_, R_TRUE);
			Rwidget_set_event_callback(backdrop_, [](Rid, const REvent* e, void* u) -> int {
				if (e->type != R_EVENT_MOUSE_DOWN) return R_FALSE;
				static_cast<AgentView*>(u)->close_changes();
				return R_TRUE;
			}, this);
		}
	}
	side_pin_ = find_widget(root_, "agent.side.pin");
	{
		// after the constructor found every widget of the panel in the tab: then it may move to the drawer
		std::weak_ptr<bool> alive = alive_;
		post_ui([this, alive] {
			if (const auto a = alive.lock(); a && *a) apply_dock();
		});
	}
	ai_files_ = find_widget(root_, "agent.ai.files");
	setup_trees();
	ai_count_ = find_widget(root_, "agent.ai.count");
	ai_stats_ = find_widget(root_, "agent.ai.stats");
	changes_filter_ = find_widget(root_, "agent.changes.filter");
	if (changes_filter_ != R_INVALID_ID) {
		Rtext_input_set_changed_callback(changes_filter_, [](Rid, const char* text, void* user_data) {
			auto* self = static_cast<AgentView*>(user_data);
			self->filter_text_ = text ? text : "";
			std::transform(self->filter_text_.begin(), self->filter_text_.end(), self->filter_text_.begin(),
				[](unsigned char c) { return static_cast<char>(std::tolower(c)); });
			self->update_ai();
			self->update_files();
		}, this);
	}
	Rwidget_set_hit_testable(ai_stats_, R_TRUE);
	ai_note_ = find_widget(root_, "agent.ai.note");
	ai_body_ = find_widget(root_, "agent.ai.body");
	git_body_ = find_widget(root_, "agent.git.body");
	ai_toggle_label_ = find_widget(root_, "agent.ai.toggle.label");
	git_toggle_label_ = find_widget(root_, "agent.git.toggle.label");
	activity_box_ = find_widget(root_, "agent.activity");
	activity_spin_ = find_widget(root_, "agent.activity.spin");
	activity_text_ = find_widget(root_, "agent.activity.text");
	activity_meta_ = find_widget(root_, "agent.activity.meta");
	presence_box_ = find_widget(root_, "agent.presence");
	plan_chat_ = find_widget(root_, "agent.plan.chat");
	tasks_button_ = find_widget(root_, "agent.activity.tasks");
	tasks_label_ = find_widget(root_, "agent.activity.tasks.label");
	tasks_box_ = find_widget(root_, "agent.tasks.box");
	tasks_list_ = find_widget(root_, "agent.tasks");
	bind("agent.activity.tasks", kTasksToggle);
	plan_button_ = find_widget(root_, "agent.activity.plan");
	plan_label_ = find_widget(root_, "agent.activity.plan.label");
	plan_box_ = find_widget(root_, "agent.plan.box");
	plan_list_ = find_widget(root_, "agent.plan");
	bind("agent.activity.plan", kPlanToggle);
	update_sections();
}

void AgentView::detach() {
	if (!valid()) return;
	const DocumentManager& docs = app_.docs();
	for (int i = 0; i < DocumentManager::kPanes; ++i) {
		if (Rtab_view_find_tab(docs.pane(i).tabs, root_) >= 0) Rwidget_remove_child(docs.pane(i).tabs, root_);
	}
}

bool AgentView::in_panes() const {
	if (!valid()) return false;
	const DocumentManager& docs = app_.docs();
	for (int i = 0; i < DocumentManager::kPanes; ++i) {
		if (Rtab_view_find_tab(docs.pane(i).tabs, root_) >= 0) return true;
	}
	return false;
}

void AgentView::show() {
	if (!valid()) return;
	const DocumentManager& docs = app_.docs();
	Rid tabs = R_INVALID_ID;
	for (int i = 0; i < DocumentManager::kPanes; ++i) {
		if (Rtab_view_find_tab(docs.pane(i).tabs, root_) >= 0) tabs = docs.pane(i).tabs;
	}
	const std::string title = tab_mark() + tab_title();
	if (tabs == R_INVALID_ID) {
		tabs = docs.pane(docs.active_pane()).tabs;
		Rtab_view_add_tab(tabs, title.c_str(), root_);
	} else {
		Rtab_view_set_tab_title(tabs, root_, title.c_str());
	}
	Rtab_view_show_tab(tabs, root_);
}

void AgentView::focus_composer() {
	if (composer_ != R_INVALID_ID && Rwidget_is_valid(composer_)) Rwidget_focus(composer_);
}

void AgentView::start_now() {
	session_->start();
	update_header();
}

void AgentView::set_composer_text(const std::string& text) {
	if (composer_ == R_INVALID_ID) return;
	Rtext_editor_set_text(composer_, text.c_str());
	const int lines = Rtext_editor_get_line_count(composer_);
	const char* last = Rtext_editor_get_line(composer_, lines - 1);
	Rtext_editor_set_cursor(composer_, lines - 1, last ? static_cast<int>(std::string_view(last).size()) : 0);
	focus_composer();
}

namespace {

std::string escape_xml_text(std::string_view text) {
	std::string out;
	for (const char c : text) {
		switch (c) {
		case '&': out += "&amp;"; break;
		case '<': out += "&lt;"; break;
		case '>': out += "&gt;"; break;
		case '"': out += "&quot;"; break;
		default: out += c;
		}
	}
	return out;
}

} // namespace

void AgentView::accept_files(const std::vector<fs::path>& paths) {
	std::string mentions;
	for (const fs::path& path : paths) {
		if (!image_media_type(path).empty()) {
			std::string error;
			if (auto image = image_from_file(path, error)) add_attachment(std::move(*image));
			else app_.toast().show(Toast::Kind::Error, error);
			continue;
		}
		// a local file for a session on a remote: uploaded to a temporary folder there, mentioned by
		// that path (Claude Code there cannot read this computer)
		if (const std::optional<remote::Split> at = remote::split_path(session_->cwd()); at && !files::is_remote(path)) {
			const std::shared_ptr<remote::Host> host = remote::host_by_key(at->target.key());
			std::string data;
			if (!host || !files::read(path, data)) {
				app_.toast().show(Toast::Kind::Error, "Cannot send " + path.filename().string() + " to " + at->target.label());
				continue;
			}
			const std::string dir = "/tmp/odin-uploads/" + key_;
			const std::string dest = dir + "/" + path.filename().string();
			std::weak_ptr<bool> alive = alive_;
			host->mkdir(dir, true, [this, alive, host, dest, data = std::move(data), name = path.filename().string()](remote::Result<bool>) mutable {
				host->write(dest, std::move(data), std::nullopt, [this, alive, name](remote::Result<remote::FileStat> r) {
					if (r.ok()) return;
					post_ui([this, alive, name, why = r.error->message] {
						const auto a = alive.lock();
						if (a && *a) app_.toast().show(Toast::Kind::Error, "Upload of " + name + " failed: " + why);
					});
				});
			});
			mentions += (dest.find(' ') != std::string::npos ? "@\"" + dest + "\" " : "@" + dest + " ");
			continue;
		}
		mentions += mention_for(path, session_->cwd());
	}
	if (!mentions.empty()) insert_mention(mentions);
	show_attachments();
	focus_composer();
}

bool AgentView::paste_image() {
	const char* text = Rclipboard_get_text();
	if (text && *text) return false; // text wins (a file copied in Explorer / Finder also carries its icon)
	int width = 0, height = 0;
	const unsigned char* pixels = Rclipboard_get_image(&width, &height);
	if (!pixels) return false;
	std::string error;
	auto image = image_from_rgba(pixels, width, height, std::format("pasted-{}.png", attachments_.size() + 1), error);
	if (!image) {
		app_.toast().show(Toast::Kind::Error, error);
		return true;
	}
	add_attachment(std::move(*image));
	show_attachments();
	return true;
}

void AgentView::add_attachment(ImageAttachment image) {
	auto ref = std::make_shared<BlockImage>();
	ref->name = image.name;
	ref->media_type = image.media_type;
	ref->data = image.data;
	attachment_refs_.push_back(std::move(ref));
	attachments_.push_back(std::move(image));
}

void AgentView::attach_context(const std::string& label, const std::string& markdown, const std::string& png) {
	ImageAttachment a;
	a.name = label;
	a.context = markdown;
	if (!png.empty()) {
		a.media_type = "image/png";
		a.data = png;
	}
	add_attachment(std::move(a));
	show_attachments();
}

void AgentView::open_image(const BlockImageRef& image) {
	if (!preview_) {
		const Rid find = app_.widget("findwidget");
		const Rid overlay = find != R_INVALID_ID ? Rwidget_get_parent(find) : R_INVALID_ID;
		if (overlay == R_INVALID_ID) return;
		preview_ = std::make_unique<ImagePreview>(overlay, files::generic(app_.ui_dir()));
	}
	preview_->open(image);
}

void AgentView::show_attachments() {
	if (attachments_box_ == R_INVALID_ID) return;
	Rwidget_clear_children(attachments_box_);
	attachment_buttons_.clear();
	attachment_thumbs_.clear();
	constexpr float kThumb = 56.0f;
	for (size_t i = 0; i < attachments_.size(); ++i) {
		const ImageAttachment& image = attachments_[i];
		const BlockImageRef ref = i < attachment_refs_.size() ? attachment_refs_[i] : nullptr;
		const double kb = static_cast<double>(image.data.size()) / 1024.0;
		std::string size = kb >= 1024.0 ? std::format("{:.1f} MB", kb / 1024.0) : std::format("{:.0f} KB", kb);
		if (!image.context.empty()) size = image.data.empty() ? "context" : "element \xC2\xB7 " + size;
		const std::string dims = image.width > 0 ? std::format(" \xC2\xB7 {}\xC3\x97{}", image.width, image.height) : std::string();
		// the picture (a click shows it whole), its name and size, × removes it
		int w = image.width, h = image.height;
		bool failed = false;
		std::weak_ptr<bool> alive = alive_;
		const Rid texture = image.data.empty() ? R_INVALID_ID : Thumbnails::get().texture(ref, [this, alive] {
			if (const auto a = alive.lock(); a && *a) show_attachments();
		}, &w, &h, &failed);
		const float tw = thumbnail_width(w, h, kThumb);
		const std::string xml = std::format(
			R"xml(<Border Class="plate" Padding="4,4,2,4" Tooltip="Sent with the next message">
				<HBox Spacing="8">
					<Button Name="thumb" Style="Flat" Padding="0" Tooltip="Show the image"><Border Width="{}" Height="{}">{}</Border></Button>
					<VBox Spacing="2" Slot.VAlign="Center">
						<Label FontSize="12" Wrap="false">{}</Label>
						<Label Class="dim" FontSize="11" Wrap="false">{}{}</Label>
					</VBox>
					<Button Name="remove" Style="Flat" Tooltip="Remove" Slot.VAlign="Top">×</Button>
				</HBox>
			</Border>)xml",
			tw, kThumb,
			texture != R_INVALID_ID ? std::string(R"(<Image Name="img" Slot.HAlign="Fill" Slot.VAlign="Fill"/>)")
									: std::string(image.data.empty() ? R"(<Label Class="t-red" FontSize="13" Slot.HAlign="Center" Slot.VAlign="Center">⚠</Label>)"
																	  : R"(<Label Class="t-violet" FontSize="11" Slot.HAlign="Center" Slot.VAlign="Center">IMG</Label>)"),
			escape_xml_text(shorten(image.name, 32)), size, dims);
		const Rid chip = Rwidget_create_from_xml(xml.c_str(), xml.size());
		if (chip == R_INVALID_ID) continue;
		Rwidget_add_child(attachments_box_, chip);
		if (texture != R_INVALID_ID) {
			const Rid img = find_widget(chip, "img");
			Rimage_set_texture(img, texture);
			Rimage_set_stretch(img, R_STRETCH_COVER);
			Rimage_set_corner_radius(img, 6.0f);
		}
		const Rid remove = find_widget(chip, "remove");
		attachment_buttons_.push_back(remove);
		Rbutton_set_clicked_callback(remove, &AgentView::on_attachment_removed, this);
		const Rid thumb = find_widget(chip, "thumb");
		attachment_thumbs_.push_back(thumb);
		Rbutton_set_clicked_callback(thumb, &AgentView::on_attachment_clicked, this);
	}
	set_visible(attachments_box_, !attachments_.empty());
}

void AgentView::on_attachment_clicked(Rid button, void* user_data) {
	auto* self = static_cast<AgentView*>(user_data);
	const auto it = std::find(self->attachment_thumbs_.begin(), self->attachment_thumbs_.end(), button);
	if (it == self->attachment_thumbs_.end()) return;
	const auto index = static_cast<size_t>(it - self->attachment_thumbs_.begin());
	if (index < self->attachment_refs_.size()) self->open_image(self->attachment_refs_[index]);
}

void AgentView::on_attachment_removed(Rid button, void* user_data) {
	auto* self = static_cast<AgentView*>(user_data);
	const auto it = std::find(self->attachment_buttons_.begin(), self->attachment_buttons_.end(), button);
	if (it == self->attachment_buttons_.end()) return;
	const auto index = static_cast<size_t>(it - self->attachment_buttons_.begin());
	if (index < self->attachments_.size()) self->attachments_.erase(self->attachments_.begin() + static_cast<std::ptrdiff_t>(index));
	if (index < self->attachment_refs_.size()) self->attachment_refs_.erase(self->attachment_refs_.begin() + static_cast<std::ptrdiff_t>(index));
	// the chips are rebuilt after this click has returned (the button is one of them)
	std::weak_ptr<bool> alive = self->alive_;
	post_ui([self, alive] {
		if (const auto a = alive.lock(); a && *a) self->show_attachments();
	});
}

int AgentView::on_drop(Rid, const RDropEvent* event, void* user_data) {
	auto* self = static_cast<AgentView*>(user_data);
	// a drag inside the editor (a tab, a tree row) has a type: not here. (drag_source is 0, not
	// R_INVALID_ID, in a drop from another application: it tells nothing)
	if (event->drag_type != nullptr) return R_FALSE;
	// while a drag from another application moves, the system gives no paths yet (macOS,
	// Windows): taking it here is what lets the drop come at all
	if (event->phase != R_DROP_DROPPED) return R_TRUE;
	if (event->path_count <= 0) return R_FALSE; // dropped text: not files
	std::vector<fs::path> paths;
	for (int i = 0; i < event->path_count; ++i) paths.emplace_back(event->paths[i]); // UTF-8 (the process code page on Windows)
	self->accept_files(paths);
	return R_TRUE;
}

void AgentView::ask(size_t block) {
	const Conversation& c = session_->conversation();
	auto waiting = [&](size_t i) {
		const Block& b = c.blocks()[i];
		return b.kind == Block::Kind::Approval && b.answer == Block::Answer::Pending && b.tool_name == kAskTool;
	};
	if (block == static_cast<size_t>(-1)) {
		for (size_t i = c.size(); i-- > 0;) {
			if (waiting(i)) {
				block = i;
				break;
			}
		}
	}
	if (block >= c.size() || !waiting(block)) return;
	if (!questions_) questions_ = std::make_unique<QuestionDialog>(app_);
	if (questions_->is_open()) return;
	std::vector<AskQuestion> list = ask_questions(c.blocks()[block].input_json);
	if (list.empty()) {
		session_->answer(block, Block::Answer::Denied); // nothing to show: skipped, Claude goes on
		return;
	}
	const SessionRecord* r = host_.record ? host_.record(key_) : nullptr;
	const std::string who = r ? shown_title(*r) : std::string("New session");
	const std::string request = c.blocks()[block].request_id;
	std::weak_ptr<bool> alive = alive_;
	questions_->open(std::move(list), who, [this, alive, block, request](bool answered, std::vector<std::pair<std::string, std::string>> answers) {
		const auto a = alive.lock();
		if (!a || !*a) return;
		// the same request still (a session restarted meanwhile has other blocks)
		const Conversation& now = session_->conversation();
		if (block >= now.size() || now.blocks()[block].request_id != request) return;
		if (answered) session_->answer_questions(block, answers);
		else session_->answer(block, Block::Answer::Denied);
		chat_->refresh();
	});
}

void AgentView::insert_mention(const std::string& text) {
	if (composer_ == R_INVALID_ID) return;
	const char* current = Rtext_editor_get_text(composer_);
	const int length = Rtext_editor_get_length(composer_);
	// after what is there, on a word boundary
	std::string insert = text;
	if (current && length > 0 && current[length - 1] != ' ' && current[length - 1] != '\n') insert = " " + insert;
	const int lines = Rtext_editor_get_line_count(composer_);
	const char* last = Rtext_editor_get_line(composer_, lines - 1);
	Rtext_editor_set_cursor(composer_, lines - 1, last ? static_cast<int>(std::string_view(last).size()) : 0);
	Rtext_editor_insert_text(composer_, insert.c_str());
	focus_composer();
}

void AgentView::load_transcript(const fs::path& jsonl) {
	transcript_pending_ = true;
	std::weak_ptr<bool> alive = alive_;
	profile::mark("transcript open");
	// parsed off the UI thread (a long session is megabytes of JSON); shown when parsed. `part`:
	// only its newest turns (a long transcript's tail, shown first), the whole follows
	auto show = [this, alive](std::shared_ptr<Conversation> conversation, bool part) {
		post_ui([this, alive, conversation, part] {
			const auto a = alive.lock();
			if (!a || !*a || session_->running()) return;
			// a part only on an empty chat; the whole over nothing or over its part
			if (session_->conversation().size() > 0 && (part || !transcript_part_)) return;
			const bool replacing = transcript_part_;
			transcript_part_ = part;
			session_->conversation() = std::move(*conversation);
			session_->conversation().add_notice(part ? "Saved session · loading earlier messages\xE2\x80\xA6" : "Saved session · your next message resumes it");
			if (chat_) {
				if (replacing) chat_->replace_conversation(&session_->conversation());
				else {
					chat_->set_conversation(&session_->conversation());
					chat_->scroll_to_bottom();
				}
				chat_->profile_next_paint = true;
			}
			profile::mark(part ? "transcript shown (newest part)" : "transcript shown");
			update_header();
			update_activity();
			if (part) return;
			transcript_pending_ = false;
			refresh_changes();
			if (follow_pending_ || wanted_engine() != session_->engine_id()) follow_engine();
		});
	};
	run_async([this, alive, jsonl, show] {
		auto parse = [](std::string_view text) {
			auto conversation = std::make_shared<Conversation>();
			size_t start = 0;
			while (start < text.size()) {
				size_t end = text.find('\n', start);
				if (end == std::string::npos) end = text.size();
				conversation->apply_line(text.substr(start, end - start));
				start = end + 1;
			}
			conversation->take_turn_finished();
			conversation->take_compactions(); // a saved session's: logged when they happened
			conversation->take_files_touched();
			conversation->settle(); // a saved session: what it did, nothing running
			return conversation;
		};
		std::error_code error;
		uintmax_t size = 0;
		if (files::is_remote(jsonl)) { // a remote host's transcript: its size from there (a ranged read below)
			if (const auto st = remote::stat_blocking(jsonl)) size = st->size;
			else error = std::make_error_code(std::errc::no_such_file_or_directory);
		} else {
			size = fs::file_size(jsonl, error);
		}
		// a long one: its newest turns first (the bottom of the chat, where it opens), at once
		if (!error && size >= kTailFirstFrom) {
			profile::Scope time("transcript.tail (worker)");
			const std::string tail = read_range(jsonl, size - kTailFirstBytes, kTailFirstBytes);
			if (const size_t at = tail_turn_start(tail); at != std::string::npos) show(parse(std::string_view(tail).substr(at)), true);
		}
		std::string text;
		{
			profile::Scope time("transcript.read (worker)");
			if (!files::read(jsonl, text)) {
				post_ui([this, alive] {
					if (const auto a = alive.lock(); a && *a) {
						transcript_part_ = transcript_pending_ = false;
						follow_engine();
					}
				});
				return;
			}
		}
		std::shared_ptr<Conversation> conversation;
		{
			profile::Scope time("transcript.parse (worker)");
			conversation = parse(text);
		}
		if (profile::enabled()) std::fprintf(stderr, "[profile] transcript: %zu bytes, %zu blocks\n", text.size(), conversation->size());
		show(std::move(conversation), false);
	});
}

// ---------------------------------------------------------------------------
//  Composer and header
// ---------------------------------------------------------------------------

void AgentView::send() {
	if (composer_ == R_INVALID_ID) return;
	const char* raw = Rtext_editor_get_text(composer_);
	const std::string text = trim(raw ? raw : "");
	if (text.empty() && attachments_.empty()) return;
	// "/mcp", "/login", "/model"...: what the engine's terminal UI would do, done by the editor
	// (engine/slash_commands.hpp); any other command goes to the engine as typed
	if (!text.empty() && text.front() == '/' && attachments_.empty() && run_slash(text)) {
		if (slash_) slash_->hide();
		Rtext_editor_set_text(composer_, "");
		return;
	}
	// the context blocks (src/browser) go after the text; only real pictures go as images
	std::string message = text;
	std::vector<ImageAttachment> images;
	for (const ImageAttachment& a : attachments_) {
		if (!a.context.empty()) message += (message.empty() ? "" : "\n\n") + a.context;
		if (!a.data.empty()) images.push_back(a);
	}
	if (transcript_part_) {
		// the whole transcript is a moment away: the resumed turn goes after all of it
		app_.status("Loading the session's earlier messages: send again in a moment.");
		return;
	}
	if (session_->state() == AgentSession::State::Working || session_->state() == AgentSession::State::Waiting) {
		// Claude Code queues a message sent mid-turn; say so
		app_.status("The agent is busy: the message is queued for after this turn.");
	}
	// the user takes over from a pause: no resume by itself after this
	if (pause_) cancel_auto_resume(true);
	// a session still on another engine than the one in use goes there first (the conversation along)
	follow_engine();
	if (!session_->send(message, images)) return;
	attachments_.clear();
	attachment_refs_.clear();
	show_attachments();
	Rtext_editor_set_text(composer_, "");
	if (chat_) chat_->scroll_to_bottom();
	sync_record();
	show(); // the title may have changed
	focus_composer();
}

int AgentView::on_composer_event(Rid, const REvent* event, void* user_data) {
	auto* self = static_cast<AgentView*>(user_data);
	if (event->type != R_EVENT_KEY_DOWN) return R_FALSE;
	if (self->slash_ && self->slash_->handle_key(*event)) return R_TRUE; // the /command list first
	if (self->mentions_ && self->mentions_->handle_key(*event)) return R_TRUE; // the @file list next
	const bool shift = (event->modifiers & R_MOD_SHIFT) != 0;
#ifdef __APPLE__
	constexpr Ruint kPasteMod = R_MOD_SUPER;
#else
	constexpr Ruint kPasteMod = R_MOD_CTRL;
#endif
	// Mod+V with an image on the clipboard (a screenshot): attached; text pastes as always
	if (event->key == R_KEY_V && (event->modifiers & (kPasteMod | R_MOD_SHIFT | R_MOD_ALT)) == kPasteMod && self->paste_image()) return R_TRUE;
	if ((event->key == R_KEY_ENTER || event->key == R_KEY_KP_ENTER) && !shift && !Rtext_editor_is_completing(self->composer_)) {
		self->send();
		return R_TRUE;
	}
	// Esc closes the changes drawer first
	if (event->key == R_KEY_ESCAPE && self->drawer_open_ && !changes_docked()) {
		self->drawer_open_ = false;
		self->apply_dock();
		return R_TRUE;
	}
	if (event->key == R_KEY_ESCAPE && (self->session_->state() == AgentSession::State::Working || self->session_->state() == AgentSession::State::Waiting)) {
		self->session_->interrupt();
		return R_TRUE;
	}
	return R_FALSE;
}

bool AgentView::file_reviewed(size_t group, const ReviewFile& file) const {
	const SessionRecord* r = host_.record(key_);
	return r && group < groups_.size() && r->reviewed.count(review_key(groups_[group], file)) > 0;
}

void AgentView::set_agent_status(std::string text, std::string state) {
	agent_status_ = std::move(text);
	agent_state_ = std::move(state);
	update_header();
}

void AgentView::update_header() {
	if (!valid()) return;
	const SessionRecord* r = host_.record(key_);
	// its name (click: rename); where it runs is the line under it: "project · branch · id"
	std::string title = r ? r->title : std::string();
	if (title.empty()) title = derive_title(session_->conversation().first_prompt());
	if (!(InlineRename::shared().active() && InlineRename::shared().target() == title_))
		set_text(title_, title.empty() ? std::string("New session") : shorten(title, 72));
	const fs::path cwd = session_->cwd();
	const std::string id = session_->session_id();
	std::string line = r ? app_.sessions().session_line(key_, id.empty() ? std::string() : id.substr(0, 8)) : files::generic(cwd);
	if (!agent_status_.empty()) {
		const char* mark = agent_state_ == "error" ? "\xE2\x9C\x95" : agent_state_ == "done" ? "\xE2\x9C\x93" : agent_state_ == "waiting" ? "\xE2\x97\x86" : "\xE2\x97\x8F";
		line += std::format("  ·  {} {}", mark, shorten(agent_status_, 60));
	}
	set_text(cwd_label_, line);
	// the host it runs on, when that is a remote: a badge (and the full place in its tooltip)
	if (const Rid host = find_widget(root_, "agent.host"); host != R_INVALID_ID) {
		const std::optional<remote::Split> at = remote::split_path(cwd);
		set_visible(host, at.has_value());
		if (at) {
			set_text(find_widget(root_, "agent.host.label"), "\xE2\x87\x84 " + at->target.label());
			const std::string tip = engine::Registry::get().engine(session_->engine_id()).name() + " runs on " + at->target.label() + " in " + at->path;
			Rwidget_set_tooltip(host, tip.c_str());
		}
	}
	const auto state = session_->state();
	set_text(state_, state_text(state));
	set_class(state_, "t-emerald", state == AgentSession::State::Working);
	set_class(state_, "t-amber", state == AgentSession::State::Waiting || state == AgentSession::State::Starting);
	set_class(state_, "muted", state == AgentSession::State::Idle || state == AgentSession::State::Exited);
	// model: its display name when the CLI listed it
	std::string model = session_->model();
	for (const ModelChoice& m : session_->models()) {
		if (m.value == model || (!m.resolved.empty() && m.resolved == model && m.value != "default")) {
			model = m.label;
			break;
		}
	}
	if (model.empty()) model = session_->conversation().info().model;
	set_text(model_button_, (model.empty() ? std::string("Default model") : model) + "  ▾");
	set_text(engine_button_, engine::Registry::get().engine(session_->engine_id()).name() + "  ▾");
	set_text(mode_button_, mode_label(session_->permission_mode()) + "  ▾");
	set_class(mode_button_, "warn", session_->permission_mode() == "bypassPermissions");
	const bool busy = state == AgentSession::State::Working || state == AgentSession::State::Waiting;
	set_visible(stop_button_, busy);
	update_context();
}

// ---- the context meter ----

std::string AgentView::context_text() const {
	const AgentSession::ContextView c = session_->context();
	if (c.used <= 0 && c.compactions > 0 && session_->conversation().context().compacted) return "compacted";
	return context_label(c.used, c.size);
}

std::string AgentView::context_tooltip() const {
	const AgentSession::ContextView c = session_->context();
	const ContextUsage& raw = session_->conversation().context();
	std::string tip;
	if (c.used > 0) {
		const int p = context_percent(c.used, c.size);
		tip = p >= 0 ? std::format("Context window: {} of {} tokens used ({}%)", short_tokens(c.used), short_tokens(c.size), p)
					 : std::format("Context window: {} tokens used (size not known)", short_tokens(c.used));
	} else {
		tip = raw.compacted ? "Context window: compacted, the next answer tells how full it is" : "Context window: not measured yet";
	}
	if (c.size_estimated) tip += "\nSize: an estimate for this model (the engine does not report it)";
	const TurnStats& t = session_->conversation().last_turn();
	if (t.input_tokens > 0 || t.output_tokens > 0) {
		tip += std::format("\nLast turn: {} in \xC2\xB7 {} cache read \xC2\xB7 {} cache write \xC2\xB7 {} out", short_tokens(t.fresh_input),
			short_tokens(t.cache_read), short_tokens(t.cache_write), short_tokens(t.output_tokens));
		if (t.input_tokens > 0) tip += std::format("\nCache hit rate: {}%", (t.cache_read * 100 + t.input_tokens / 2) / t.input_tokens);
	}
	tip += c.compactions == 0 ? std::string("\nCompactions: none yet")
							  : std::format("\nCompactions: {} (last: {}{})", c.compactions, raw.last_trigger,
									raw.last_pre_tokens > 0 ? ", " + short_tokens(raw.last_pre_tokens) + " before" : std::string());
	if (const ToolStats& tools = session_->conversation().tool_totals(); tools.calls > 0) {
		tip += std::format("\nThis session: {} tool call{} \xC2\xB7 {} file{} re-read", tools.calls, tools.calls == 1 ? "" : "s", tools.files_reread,
			tools.files_reread == 1 ? "" : "s");
		if (tools.dup_read_tokens > 0) tip += std::format(" (~{} tokens)", short_tokens(tools.dup_read_tokens));
		if (tools.dup_searches > 0) tip += std::format(" \xC2\xB7 {} repeated search{}", tools.dup_searches, tools.dup_searches == 1 ? "" : "es");
	}
	const Injected& in = session_->injected();
	if (in.total() > 0) {
		std::string parts;
		auto part = [&](const char* name, int64_t chars) {
			if (chars <= 0) return;
			parts += (parts.empty() ? "" : ", ") + std::format("{} {}", name, short_tokens(Injected::tokens(chars)));
		};
		part("handoff", in.handoff);
		part("instructions", in.instructions);
		part("persona", in.persona);
		part("skills", in.skills);
		part("other", in.other);
		tip += std::format("\nAdded by Odin (estimate): ~{} tokens ({})", short_tokens(Injected::tokens(in.total())), parts);
	}
	return tip;
}

bool AgentView::can_compact() const {
	const engine::EngineProfile* p = engine::Registry::get().engine(session_->engine_id()).profile_of();
	if (p && p->kind == engine::EngineKind::Claude) return true; // Claude Code's builtin /compact
	for (const engine::Command& c : session_->commands()) {
		if (c.name == "compact") return true;
	}
	return false;
}

void AgentView::compact_context() {
	const auto st = session_->state();
	if (st == AgentSession::State::Working || st == AgentSession::State::Waiting) {
		app_.status("The bot is working: compact once this turn is over.");
		return;
	}
	if (can_compact()) {
		session_->send("/compact Keep: the files touched and why, the decisions made, the current task and its next steps.");
		if (chat_) chat_->scroll_to_bottom();
		focus_composer();
		return;
	}
	// no compaction there: the same engine starts a new session with a short handoff of this one
	const engine::Engine& eng = engine::Registry::get().engine(session_->engine_id());
	HandoffInfo info;
	info.from_engine = info.to_engine = eng.name();
	if (const SessionRecord* r = host_.record(key_)) info.title = r->title;
	info.cwd = files::generic(session_->cwd());
	info.session_id = session_->session_id();
	const std::vector<Block>& blocks = session_->conversation().blocks();
	std::error_code ec;
	const fs::path dir = files::config_dir() / "handoffs";
	fs::create_directories(dir, ec);
	const fs::path file = dir / std::format("{}-{}-fresh.md", static_cast<long long>(power::wall_now()), key_.substr(0, 12));
	files::write(file, handoff_transcript(blocks, info));
	// compact: the summary and the latest part inline (~4k tokens), the whole conversation in the file
	session_->restart_fresh(handoff_wrap(info.from_engine, files::generic(file),
		handoff_prompt(blocks, info, files::generic(file), 16000) + pinned_notes_section(read_pinned_notes(files::config_dir(), key_))));
	forget_engine_session();
	app_.sessions().apply_scope(key_); // a fresh context: the search scope's folders and workspace map again
	session_->conversation().add_notice(std::format("Continuing fresh: your next message starts a new {} session with a summary of this one "
		"(the whole conversation is in {})", eng.name(), files::generic(file)));
	ctx_shown_.clear();
	update_context();
	if (chat_) chat_->refresh();
	focus_composer(); // the next message goes there (Enter must not press the button again)
}

void AgentView::forget_engine_session() {
	// a fresh start: the record no longer points at the old engine session (a restart of the editor
	// would resume it, with the context just dropped); its name stays
	if (SessionRecord* r = host_.record(key_)) {
		retire_engine_id(*r);
		r->transcript.clear();
		if (r->custom_title.empty() && !r->title.empty()) r->custom_title = r->title;
		refresh_title(*r);
	}
}

void AgentView::edit_context() {
	if (!valid()) return;
	if (!ctx_editor_) ctx_editor_ = std::make_unique<ContextEditor>(app_, *this);
	ctx_editor_->open();
}

void AgentView::test_context_edit(const std::string& what) {
	if (!ctx_editor_) ctx_editor_ = std::make_unique<ContextEditor>(app_, *this);
	ctx_editor_->test(what);
}

bool AgentView::apply_context_edit(const ContextEdit& edit, const std::string& notes, const std::string& summary) {
	const auto st = session_->state();
	if (st == AgentSession::State::Working || st == AgentSession::State::Waiting || st == AgentSession::State::Starting) {
		app_.status("The bot is working: edit the context once this turn is over.");
		return false;
	}
	const engine::Engine& eng = engine::Registry::get().engine(session_->engine_id());
	HandoffInfo info;
	info.from_engine = info.to_engine = eng.name();
	if (const SessionRecord* r = host_.record(key_)) info.title = r->title;
	info.cwd = files::generic(session_->cwd());
	info.session_id = session_->session_id();
	const std::vector<Block>& blocks = session_->conversation().blocks();
	const std::vector<bool> keep = edit.keep_mask();
	// the notes stay with the session: every later fresh restart / engine switch carries them too
	write_pinned_notes(files::config_dir(), key_, notes);
	// what is handed over, kept as a file too (as every handoff); referenced only when too big to go inline
	std::error_code ec;
	const fs::path dir = files::config_dir() / "handoffs";
	fs::create_directories(dir, ec);
	const fs::path file = dir / std::format("{}-{}-edited.md", static_cast<long long>(power::wall_now()), key_.substr(0, 12));
	std::string copy = curated_transcript(blocks, keep, info);
	if (const std::string pinned = pinned_notes_section(notes); !pinned.empty()) copy += "\n" + pinned;
	if (summary.find_first_not_of(" \n\t\r") != std::string::npos) copy += "\n<summary>\n" + summary + "\n</summary>\n";
	files::write(file, copy);
	session_->restart_fresh(
		handoff_wrap(info.from_engine, files::generic(file), handoff_from_selection(blocks, keep, info, notes, summary, files::generic(file), kHandoffInline)));
	forget_engine_session();
	app_.sessions().apply_scope(key_); // a fresh context: the search scope's folders and workspace map again
	log::breadcrumb("session", std::format("{} context edited: kept {} of {}", key_.substr(0, 8), edit.kept_count(), edit.total_count()));
	session_->conversation().add_notice(context_edited_notice(edit, notes));
	if (!edit.composer_text().empty()) set_composer_text(edit.composer_text());
	ctx_shown_.clear();
	update_context();
	sync_record();
	if (chat_) {
		chat_->refresh();
		chat_->scroll_to_bottom();
	}
	focus_composer();
	return true;
}

void AgentView::update_context() {
	if (!valid() || ctx_box_ == R_INVALID_ID) return;
	const AgentSession::ContextView c = session_->context();
	const std::string text = context_text();
	const int p = context_percent(c.used, c.size);
	const int level = p >= 90 ? 2 : p >= 80 ? 1 : 0;
	const bool offer = level > 0;
	const bool compacts = offer && can_compact();
	const std::string shown = std::format("{}|{}|{}|{}|{}|{}|{}", text, level, offer, compacts, session_->conversation().last_turn().output_tokens,
		session_->conversation().context().revision, session_->injected().total() + session_->conversation().tool_totals().calls);
	if (shown == ctx_shown_) return;
	ctx_shown_ = shown;
	set_visible(ctx_box_, !text.empty());
	set_text(ctx_label_, text);
	set_visible(ctx_bar_, p >= 0);
	if (p >= 0) Rprogress_bar_set_value(ctx_bar_, static_cast<float>(std::min(p, 100)) / 100.0f);
	set_class(ctx_label_, "muted", level == 0);
	set_class(ctx_label_, "t-amber", level == 1);
	set_class(ctx_label_, "t-red", level == 2);
	// the bar in the label's color (amber / red as the theme has them); the accent below 80%
	if (level == 0) Rwidget_clear_color(ctx_bar_, R_COLOR_ACCENT);
	else {
		// the theme's warning / danger color (the label is a button now: its text color is not the class's)
		float r = 0, g = 0, b = 0, a = 1;
		Rwidget_get_color(ctx_bar_, level == 2 ? R_COLOR_DANGER : R_COLOR_WARNING, &r, &g, &b, &a);
		Rwidget_set_color(ctx_bar_, R_COLOR_ACCENT, r, g, b, 1.0f);
	}
	const std::string tip = context_tooltip();
	Rwidget_set_tooltip(ctx_box_, tip.c_str());
	set_visible(ctx_button_, offer);
	if (offer) {
		set_text(ctx_button_, compacts ? "Compact" : "Continue fresh");
		set_class(ctx_button_, "t-red", level == 2);
		set_class(ctx_button_, "t-amber", level == 1);
		const std::string button_tip = compacts ? "Summarize the conversation so far to free up the context window (/compact)"
			: "This engine cannot compact: start it afresh with a short summary of this session (the next message goes there)";
		Rwidget_set_tooltip(ctx_button_, button_tip.c_str());
	}
}

void AgentView::sync_record() {
	SessionRecord* r = host_.record(key_);
	if (!r) return;
	const std::string id = session_->session_id();
	if (!id.empty()) r->claude_id = id;
	if (r->prompt.empty() && !session_->conversation().first_prompt().empty()) {
		r->prompt = session_->conversation().first_prompt();
		const std::string before = r->title;
		refresh_title(*r);
		if (r->title != before) post_ui([this, alive = std::weak_ptr<bool>(alive_)] {
			if (const auto a = alive.lock(); a && *a) app_.sessions().titles_changed(key_);
		});
	}
	r->model = session_->model();
	r->mode = session_->permission_mode();
	switch (session_->state()) {
	case AgentSession::State::Working:
	case AgentSession::State::Starting: r->status = Status::Working; break;
	case AgentSession::State::Waiting: r->status = Status::Waiting; break;
	default: r->status = Status::Stopped; break;
	}
	if (r->transcript.empty() && !id.empty()) r->transcript = files::generic(history().transcript(session_->cwd(), id));
	r->history = false;
	if (host_.changed) host_.changed(key_);
}

void AgentView::on_root_destroyed(Rid, void* user_data) {
	auto* self = static_cast<AgentView*>(user_data);
	self->root_ = R_INVALID_ID;
	self->composer_ = R_INVALID_ID;
	const std::string key = self->key_;
	auto closed = self->host_.closed;
	// the view is dropped after the destroy has returned
	post_ui([closed, key] {
		if (closed) closed(key);
	});
}

// ---------------------------------------------------------------------------
//  Buttons and menus
// ---------------------------------------------------------------------------

void AgentView::on_clicked(Rid, void* user_data) {
	auto* b = static_cast<Binding*>(user_data);
	AgentView* self = b->self;
	switch (b->what) {
	case kSend: self->send(); break;
	case kStop:
		self->cancel_auto_resume(true);
		self->session_->interrupt();
		break;
	case kMention:
		// "@" at the end of the message: the list of files opens (the open ones first)
		self->insert_mention("@");
		if (self->mentions_) self->mentions_->update();
		break;
	case kBuilds:
		if (self->host_.show_builds) self->host_.show_builds(self->key_);
		break;
	case kClips:
		if (self->host_.show_clips) self->host_.show_clips(self->key_);
		break;
	case kFlow: self->app_.flows().open(self->key_); break;
	case kCompact: self->compact_context(); break;
	case kCtxMenu: self->choose_context(); break;
	case kEngine: self->choose_engine(); break;
	case kModel: self->choose_model(); break;
	case kMode: self->choose_mode(); break;
	case kTerminal:
		if (self->host_.open_terminal) self->host_.open_terminal(self->key_);
		break;
	case kRefresh: self->refresh_changes(); break;
	case kReviewAll:
		if (SessionRecord* r = self->host_.record(self->key_)) {
			for (const ChangeGroup& g : self->groups_) {
				for (const ReviewFile& f : g.files) r->reviewed.insert(self->review_key(g, f));
			}
			if (self->host_.changed) self->host_.changed(self->key_);
			self->update_files();
		}
		break;
	case kDiffAll:
		self->show_all_diffs();
		self->close_changes(); // what opens takes the place of the drawer
		break;
	case kDiagnose: self->diagnose_changes(); break;
	case kAiGroupToggle: {
		const std::string root = b->path;
		if (!self->ai_collapsed_.erase(root)) self->ai_collapsed_.insert(root);
		post_ui([self] { self->update_ai(); });
		break;
	}
	case kAiGroupDiff: {
		const std::string root = b->path;
		post_ui([self, root] { self->show_ai_all(root); });
		break;
	}
	case kHideTests:
		hide_tests() = !hide_tests();
		save_review_settings();
		post_ui([self] { self->update_files(); });
		break;
	case kAllPlaces:
		show_all_places() = !show_all_places();
		save_review_settings();
		post_ui([self] { self->update_files(); });
		break;
	case kAiToggle:
		ai_open() = !ai_open();
		save_review_settings();
		post_ui([self] { self->update_sections(); });
		break;
	case kGitToggle:
		git_open() = !git_open();
		save_review_settings();
		post_ui([self] { self->update_sections(); });
		break;
	case kAiDiffAll:
		self->show_ai_all();
		self->close_changes();
		break;
	case kBadge: self->toggle_changes(); break;
	case kSidePin: {
		changes_docked() = !changes_docked();
		save_changes_drawer();
		self->drawer_open_ = false;
		self->apply_dock();
		break;
	}
	case kSideClose:
		if (changes_docked()) {
			// docked: closing unpins it (back to the drawer, closed)
			changes_docked() = false;
			save_changes_drawer();
		}
		self->drawer_open_ = false;
		self->apply_dock();
		break;
	case kTasksToggle:
		self->tasks_open_ = !(self->tasks_open_ || self->tasks_auto_);
		self->tasks_toggled_ = true;
		self->tasks_revision_ = UINT32_MAX;
		post_ui([self] { self->update_activity(); });
		break;
	case kPlanToggle:
		plan_open() = !plan_open();
		save_review_settings();
		self->plan_revision_ = UINT32_MAX;
		post_ui([self] { self->update_activity(); });
		break;
	case kTaskRow: {
		const std::string id = b->path;
		post_ui([self, id] { self->open_task(id); });
		break;
	}
	case kAiDiff: self->show_ai_diff(b->path); break;
	case kAiReviewed: {
		const std::string path = b->path;
		post_ui([self, path] {
			if (self->host_.review_done) self->host_.review_done(self->key_, path);
		});
		break;
	}
	case kAiRevert: {
		const std::string path = b->path;
		post_ui([self, path] { self->revert_ai(path); });
		break;
	}
	case kFileDiff: self->show_diff(b->group, b->path); break;
	// the rows are rebuilt by these: the work goes to the next frame with copies
	case kFileRevert: {
		const std::string path = b->path;
		const size_t group = b->group;
		post_ui([self, group, path] { self->revert(group, path); });
		break;
	}
	case kGroupToggle: {
		if (b->group < self->groups_.size()) {
			const std::string root = files::generic(self->groups_[b->group].root);
			if (!self->collapsed_groups_.erase(root)) self->collapsed_groups_.insert(root);
		}
		post_ui([self] { self->update_files(); });
		break;
	}
	case kGroupDiff: self->diff_group(b->group); break;
	case kGroupReview: {
		const size_t group = b->group;
		post_ui([self, group] { self->review_group(group); });
		break;
	}
	case kGroupRevert: {
		const size_t group = b->group;
		post_ui([self, group] { self->revert_group(group); });
		break;
	}
	case kGroupLink: {
		const size_t group = b->group;
		post_ui([self, group] { self->keep_group(group); });
		break;
	}
	default: break;
	}
}

void AgentView::choose_model() {
	menu_values_.clear();
	std::vector<std::string> labels;
	for (const ModelChoice& m : session_->models()) {
		menu_values_.push_back(m.value);
		labels.push_back(m.label);
	}
	if (menu_values_.empty()) {
		// the models its profile names until the engine lists its own (Claude Code: default, opus...)
		if (const engine::EngineProfile* p = engine::Registry::get().engine(session_->engine_id()).profile_of()) {
			for (const std::string& m : p->models) {
				menu_values_.push_back(m);
				labels.push_back(m);
			}
		}
	}
	menu_is_model_ = true;
	menu_is_ctx_ = false;
	menu_is_engine_ = false;
	if (menu_ != R_INVALID_ID && Rwidget_is_valid(menu_)) Rwidget_destroy(menu_);
	menu_ = Rwidget_create(R_WIDGET_MENU);
	for (size_t i = 0; i < labels.size(); ++i) {
		const Rid item = Rmenu_add_item(menu_, labels[i].c_str());
		Rmenu_item_set_checkable(item, R_TRUE);
		Rmenu_item_set_checked(item, menu_values_[i] == session_->model() ? R_TRUE : R_FALSE);
		Rmenu_item_set_clicked_callback(item, &AgentView::on_menu_item, this);
		Rwidget_set_user_handle(item, reinterpret_cast<void*>(static_cast<uintptr_t>(i + 1)));
	}
	if (labels.empty()) {
		const Rid item = Rmenu_add_item(menu_, "The agent lists no models: its default one runs");
		Rwidget_set_enabled(item, R_FALSE);
	}
	open_menu(model_button_);
}

void AgentView::open_menu(Rid anchor) {
	float x = 0, y = 0, w = 0, h = 0;
	Rwidget_get_rect(anchor, &x, &y, &w, &h);
	Rmenu_open(menu_, app_.window(), x, y + h);
}

void AgentView::choose_engine() {
	menu_values_.clear();
	menu_is_model_ = false;
	menu_is_engine_ = true;
	menu_is_ctx_ = false;
	if (menu_ != R_INVALID_ID && Rwidget_is_valid(menu_)) Rwidget_destroy(menu_);
	menu_ = Rwidget_create(R_WIDGET_MENU);
	const engine::Registry& registry = engine::Registry::get();
	const std::string current = session_->engine_id();
	{
		// a running session keeps its engine: the menu starts another one from here
		const Rid item = Rmenu_add_item(menu_, std::format("Runs on {}", engine::Registry::get().engine(current).name()).c_str());
		Rmenu_item_set_checkable(item, R_TRUE);
		Rmenu_item_set_checked(item, R_TRUE);
		Rwidget_set_enabled(item, R_FALSE);
	}
	Rmenu_add_separator(menu_);
	size_t i = 0;
	for (const auto& e : registry.all()) {
		if (e->id() == current) continue;
		menu_values_.push_back(e->id());
		const std::string label = std::format("Continue in {}\xE2\x80\xA6{}", e->name(), e->available() ? "" : "  (not installed)");
		const Rid item = Rmenu_add_item(menu_, label.c_str());
		Rmenu_item_set_clicked_callback(item, &AgentView::on_menu_item, this);
		Rwidget_set_user_handle(item, reinterpret_cast<void*>(static_cast<uintptr_t>(++i)));
	}
	Rmenu_add_separator(menu_);
	menu_values_.emplace_back("settings");
	const Rid settings = Rmenu_add_item(menu_, "Engines\xE2\x80\xA6 (Settings \xE2\x80\xBA AI)");
	Rmenu_item_set_clicked_callback(settings, &AgentView::on_menu_item, this);
	Rwidget_set_user_handle(settings, reinterpret_cast<void*>(static_cast<uintptr_t>(++i)));
	open_menu(engine_button_);
}

void AgentView::choose_context() {
	menu_values_.clear();
	menu_is_model_ = false;
	menu_is_engine_ = false;
	menu_is_ctx_ = true;
	if (menu_ != R_INVALID_ID && Rwidget_is_valid(menu_)) Rwidget_destroy(menu_);
	menu_ = Rwidget_create(R_WIDGET_MENU);
	// what the tooltip says, as lines of the menu
	const std::string tip = context_tooltip();
	for (size_t at = 0; at < tip.size();) {
		size_t end = tip.find('\n', at);
		if (end == std::string::npos) end = tip.size();
		if (end > at) Rwidget_set_enabled(Rmenu_add_item(menu_, tip.substr(at, end - at).c_str()), R_FALSE);
		at = end + 1;
	}
	Rmenu_add_separator(menu_);
	size_t i = 0;
	auto add = [&](const std::string& value, const std::string& label, bool enabled) {
		menu_values_.push_back(value);
		const Rid item = Rmenu_add_item(menu_, label.c_str());
		Rmenu_item_set_clicked_callback(item, &AgentView::on_menu_item, this);
		Rwidget_set_user_handle(item, reinterpret_cast<void*>(static_cast<uintptr_t>(++i)));
		if (!enabled) Rwidget_set_enabled(item, R_FALSE);
	};
	const bool idle = session_->state() == AgentSession::State::Idle;
	if (can_compact()) add("compact", "Compact Now (summarize the conversation, /compact)", idle);
	else add("compact", "Continue Fresh (this engine, from a short summary)", idle);
	add("edit", "Edit Context\xE2\x80\xA6 (choose what the model keeps, pin facts)", true);
	const std::string engine_name = engine::Registry::get().short_name(session_->engine_id());
	add("usage-engine", std::format("Token Usage: This Project on {}\xE2\x80\xA6", engine_name), true);
	add("usage-project", "Token Usage: This Project\xE2\x80\xA6", true);
	add("usage-all", "Token Usage & Analytics: Everything\xE2\x80\xA6", true);
	open_menu(ctx_label_);
}

void AgentView::choose_mode() {
	menu_values_.clear();
	menu_is_model_ = false;
	menu_is_engine_ = false;
	menu_is_ctx_ = false;
	if (menu_ != R_INVALID_ID && Rwidget_is_valid(menu_)) Rwidget_destroy(menu_);
	menu_ = Rwidget_create(R_WIDGET_MENU);
	// another engine: the modes its profile maps onto its own (Codex: read-only, auto, full access)
	const engine::Engine& eng = engine::Registry::get().engine(session_->engine_id());
	const engine::EngineProfile* profile = eng.profile_of();
	const bool mapped = eng.id() == "claude" || (profile && !profile->modes.empty());
	if (!mapped) {
		const Rid item = Rmenu_add_item(menu_, std::format("{} keeps its own permission modes", eng.name()).c_str());
		Rwidget_set_enabled(item, R_FALSE);
	}
	size_t i = 0;
	for (const ModeChoice& m : kModes) {
		if (!mapped) break;
		if (eng.id() != "claude" && std::none_of(profile->modes.begin(), profile->modes.end(), [&](const auto& p) { return p.first == m.value; }))
			continue;
		menu_values_.emplace_back(m.value);
		const Rid item = Rmenu_add_item(menu_, m.label);
		Rmenu_item_set_checkable(item, R_TRUE);
		Rmenu_item_set_checked(item, session_->permission_mode() == m.value ? R_TRUE : R_FALSE);
		Rmenu_item_set_clicked_callback(item, &AgentView::on_menu_item, this);
		Rwidget_set_user_handle(item, reinterpret_cast<void*>(static_cast<uintptr_t>(++i)));
	}
	open_menu(mode_button_);
}

void AgentView::on_menu_item(Rid item, void* user_data) {
	auto* self = static_cast<AgentView*>(user_data);
	const auto index = reinterpret_cast<uintptr_t>(Rwidget_get_user_handle(item));
	if (index == 0 || index > self->menu_values_.size()) return;
	const std::string value = self->menu_values_[index - 1];
	if (self->menu_is_ctx_) {
		EditorApp* app = &self->app_;
		const std::string engine = self->session_->engine_id();
		if (value == "compact") self->compact_context();
		else if (value == "edit") post_ui([self, alive = std::weak_ptr<bool>(self->alive_)] {
			if (const auto a = alive.lock(); a && *a) self->edit_context();
		});
		else if (value == "usage-all") post_ui([app] { app->commands().run("ai.usage"); });
		else post_ui([app, engine, all = value == "usage-project"] { app->usage().open_for_project(all ? std::string() : engine); });
		return;
	}
	if (self->menu_is_engine_) {
		const std::string key = self->key_;
		if (value == "settings") {
			EditorApp* app = &self->app_;
			post_ui([app] { app->commands().run("settings.ai"); });
		}
		else if (self->host_.continue_in) {
			auto continue_in = self->host_.continue_in;
			post_ui([continue_in, key, value] { continue_in(key, value); });
		}
		return;
	}
	if (self->menu_is_model_) self->session_->set_model(value);
	else self->session_->set_permission_mode(value);
	self->sync_record();
}

// ---------------------------------------------------------------------------
//  Changes
// ---------------------------------------------------------------------------

// ---------------------------------------------------------------------------
//  Changes: every repository / worktree the session touched, and files outside git
// ---------------------------------------------------------------------------

struct AgentView::ToplevelCache {
	std::mutex mutex;
	std::unordered_map<std::string, std::string> map; // folder -> toplevel ("" none)
};

namespace {

std::string trimmed(std::string s) {
	while (!s.empty() && (s.back() == '\n' || s.back() == '\r' || s.back() == ' ')) s.pop_back();
	return s;
}

// lines of an untracked file (it is all new)
// the lines of a new file: small text files only (a big or binary one keeps no count)
void count_untracked(const fs::path& root, ReviewFile& f) {
	std::string text;
	std::error_code error;
	if (fs::file_size(root / fs::path(f.path), error) >= 512u * 1024u || error || !files::read(root / fs::path(f.path), text)) return;
	if (text.find('\0') != std::string::npos) return; // binary
	f.added = static_cast<int>(std::count(text.begin(), text.end(), '\n')) + (text.empty() || text.back() == '\n' ? 0 : 1);
	f.removed = 0;
}

// the changes of a repository since `base`, limited to pathspec ("." from cwd). The three
// git commands each walk the tree: they run side by side (a big repository: ~3x faster).
std::vector<ReviewFile> changes_since(const fs::path& cwd, const fs::path& root, const std::string& base, std::string& error) {
	profile::Scope time("changes.git (worker)");
	// statuses and line counts in one walk of the tree; the new files in another, side by side
	auto untracked = std::async(std::launch::async, [&] {
		return Process::run({ "git", "--no-optional-locks", "ls-files", "--others", "--exclude-standard", "--full-name", "-z", "--", "." }, cwd);
	});
	const ProcessResult ns = Process::run({ "git", "--no-optional-locks", "diff", "--raw", "--numstat", "--no-renames", "-z", base, "--", "." }, cwd);
	const ProcessResult un = untracked.get();
	std::vector<ReviewFile> list = parse_raw_numstat(ns.out, un.out);
	// new files that are no file of this repository's own: a nested repository / worktree
	// ("worktrees/x/", its own group), dependencies and build output
	std::erase_if(list, [](const ReviewFile& f) { return f.status == '?' && skip_untracked(f.path); });
	// git lists a nested worktree as "dir/" only when it recognizes it; files under a folder with
	// a .git of its own (a worktree, a submodule, a clone) are never this repository's
	{
		std::vector<ReviewFile> fresh;
		for (auto it = list.begin(); it != list.end();) {
			if (it->status == '?') {
				fresh.push_back(std::move(*it));
				it = list.erase(it);
			} else {
				++it;
			}
		}
		drop_nested_repos(root, fresh);
		for (ReviewFile& f : fresh) list.push_back(std::move(f));
	}
	// counting new files reads them: a burst of thousands (a generated folder) is left uncounted
	size_t counted = 0;
	for (ReviewFile& f : list) {
		if (f.status == '?' && f.added < 0 && counted++ < 2000) count_untracked(root, f);
	}
	error = ns.started && ns.exit_code == 0 ? "" : (ns.err.empty() ? std::string("not a git repository") : trimmed(ns.err));
	return list;
}

} // namespace

std::vector<fs::path> AgentView::workspace_root_paths() const {
	std::vector<fs::path> roots;
	for (const WorkspaceRoot& r : app_.workspace().roots().list()) roots.push_back(r.path);
	return roots;
}

bool AgentView::in_workspace(const fs::path& root) const { return app_.workspace().roots().root_of(root) >= 0; }

std::string AgentView::review_key(const ChangeGroup& group, const ReviewFile& file) const {
	if (group.own) return file.path; // as before: relative to the session's repository
	if (group.root.empty()) return file.path;
	return files::generic(group.root / fs::path(file.path));
}

void AgentView::refresh_changes() {
	refresh_ai();
	if (refreshing_) {
		refresh_again_ = true;
		return;
	}
	refreshing_ = true;
	if (!toplevels_) toplevels_ = std::make_shared<ToplevelCache>();
	const fs::path own_root = repo();
	const fs::path cwd = session_->cwd();
	const std::string own_base = base();
	const SessionRecord* record = host_.record ? host_.record(key_) : nullptr;
	const int64_t started = record ? record->started : 0;
	const int generation = ++files_generation_;
	// what the session touched: files it edited, folders its commands ran in
	const fs::path home = files::home();
	std::vector<TouchedPath> touched;
	auto edits = std::make_shared<std::unordered_map<std::string, int>>(); // absolute '/' path -> times edited
	for (const auto& [path, n] : session_->conversation().edited()) {
		const fs::path p = normalize_tool_path(path, cwd, home);
		(*edits)[files::generic(p)] += n;
		touched.push_back({ p, false });
	}
	for (const std::string& dir : session_->conversation().touched_dirs()) touched.push_back({ normalize_tool_path(dir, cwd, home), true });
	// what its agents (subagents, background ones) edited and where their commands ran
	for (const std::string& path : ai_touched_files_) {
		const fs::path p = normalize_tool_path(path, cwd, home);
		if ((*edits).emplace(files::generic(p), 1).second) touched.push_back({ p, false });
	}
	for (const std::string& dir : ai_touched_dirs_) touched.push_back({ normalize_tool_path(dir, cwd, home), true });
	std::weak_ptr<bool> alive = alive_;
	auto cache = toplevels_;
	const std::vector<std::string> candidates = app_.config().review_base_branches;
	const bool recorded_base = record && !record->base_rev.empty() && record->base_rev != "HEAD";
	// branch, HEAD, worktree and conflicts of each place: the status engine, no git process
	std::shared_ptr<gitstatus::Engine> engine = app_.git().engine();
	run_async([this, alive, own_root, cwd, own_base, started, generation, touched, edits, cache, candidates, recorded_base, engine] {
		profile::Scope total_time("changes.refresh (worker)");
		auto groups = std::make_shared<std::vector<ChangeGroup>>();
		// a base that exists: the recorded one, else where HEAD was when the session started,
		// else HEAD, else the empty tree (a repository with no commit yet)
		auto usable_base = [&](const fs::path& root, std::string base) {
			auto exists = [&](const std::string& rev) {
				const ProcessResult r = Process::run({ "git", "rev-parse", "--verify", "-q", rev + "^{commit}" }, root);
				return r.started && r.exit_code == 0;
			};
			// "HEAD" is no recorded base: it moves with every commit (a commit would hide the work)
			if (!base.empty() && base != "HEAD" && exists(base)) return base;
			if (started > 0) {
				std::string before = trimmed(Process::run({ "git", "rev-list", "-1", std::format("--before=@{}", started), "HEAD" }, root).out);
				if (!before.empty()) return before;
			}
			if (exists("HEAD")) return std::string("HEAD");
			return std::string("4b825dc642cb6eb9a060e54bf8d69288fbee4904"); // git's empty tree
		};
		// the session's own repository, limited to its folder (a project of a monorepo). A folder
		// that is no repository (Claude started in ~/dev, above several repos) has none: what it
		// touched is grouped by repository below. (git diff outside a repository compares paths
		// instead: "Could not access 'HEAD'".)
		// a place is a folder with a .git of its own; the home folder (a dotfiles repository) and a
		// drive's root never are, even when git says they are the top of a repository
		const fs::path home_dir = files::home();
		// one rule for every place (session::place_rule): a .git of its own, the top of a work tree,
		// not home nor a drive, no mere folder of other checkouts
		auto place_of = [&](const fs::path& dir) { return place_of_dir(dir, home_dir); };
		// a folder makes a repository a place only when it is a part of it (tracked at HEAD):
		// a "worktrees" folder that just lies under some repository is not
		auto dir_counts = [&](const fs::path& root, const fs::path& dir) {
			if (files::same_path(root, dir)) return true;
			std::string rel = files::relative_to(dir, root);
			if (rel.empty() || rel.starts_with("..")) return false;
			const ProcessResult r = Process::run({ "git", "rev-parse", "--verify", "-q", "HEAD:" + rel }, root);
			return r.started && r.exit_code == 0;
		};
		fs::path own_top = place_of(cwd);
		if (!own_top.empty() && !dir_counts(own_top, cwd)) own_top.clear(); // the session runs above its repositories
		if (!own_top.empty()) {
			ChangeGroup own;
			own.root = own_top;
			own.own = true;
			// a base recorded when the session started here; else the branch against its base branch
			if (!recorded_base) {
				const ReviewBase rb = choose_review_base(own_top, candidates);
				if (!rb.commit.empty()) {
					own.base = rb.commit;
					own.base_label = rb.label;
				}
			}
			if (own.base.empty()) own.base = usable_base(own_top, own_base);
			own.name = own_top.filename().string();
			own.repo = own.name;
			own.files = changes_since(cwd, own_top, own.base, own.error);
			if (const auto info = gitstatus::head_info(engine.get(), own_top)) {
				own.branch = info->branch;
				own.head = info->head;
				own.worktree = info->worktree;
				if (own.worktree) {
					own.repo = info->repo_name;
					own.name = own.repo + " \xE2\x8E\x87 " + own_top.filename().string();
				}
			} else {
				{
					const std::string heads = Process::run({ "git", "rev-parse", "--abbrev-ref", "HEAD", "HEAD" }, own_top).out;
					const size_t nl = heads.find('\n');
					own.branch = trimmed(heads.substr(0, nl));
					own.head = nl == std::string::npos ? std::string() : trimmed(heads.substr(nl + 1)).substr(0, 7);
				}
				{
					// a worktree (its git folder is not the common one): "api ⎇ ISSUE-123-checkout"
					const std::string dirs = Process::run({ "git", "rev-parse", "--absolute-git-dir", "--git-common-dir" }, own_top).out;
					const size_t nl = dirs.find('\n');
					const std::string git_dir = trimmed(dirs.substr(0, nl));
					const std::string common = nl == std::string::npos ? std::string() : trimmed(dirs.substr(nl + 1));
					std::error_code error;
					const fs::path common_abs = fs::weakly_canonical(fs::path(common).is_relative() ? own_top / common : fs::path(common), error);
					own.worktree = !git_dir.empty() && !common.empty() && !files::same_path(fs::weakly_canonical(git_dir, error), common_abs);
					if (own.worktree) {
						own.repo = common_abs.parent_path().filename().string();
						own.name = own.repo + " \xE2\x8E\x87 " + own_top.filename().string();
					}
				}
			}
			for (ReviewFile& f : own.files) {
				if (const auto it = edits->find(files::generic(own_top / fs::path(f.path))); it != edits->end()) f.claude_edits = it->second;
			}
			groups->push_back(std::move(own));
		}
		(void)own_root;
		// the rest: other repositories, worktrees, files outside git
		auto resolve = [&](const fs::path& dir) {
			const std::string key = files::generic(dir);
			{
				std::lock_guard lock(cache->mutex);
				if (const auto it = cache->map.find(key); it != cache->map.end()) return fs::path(it->second);
			}
			const fs::path root = place_of(dir);
			std::lock_guard lock(cache->mutex);
			cache->map[key] = files::generic(root);
			return root;
		};
		// the session's own repository shows at once; the others follow (they may be big)
		auto sort_claude_first = [](ChangeGroup& g) {
			std::stable_sort(g.files.begin(), g.files.end(), [](const ReviewFile& a, const ReviewFile& b) { return (a.claude_edits > 0) > (b.claude_edits > 0); });
		};
		const auto touched_groups = group_by_root(touched, resolve, dir_counts);
		const bool more = std::any_of(touched_groups.begin(), touched_groups.end(), [&](const TouchedGroup& t) {
			return t.root.empty() || own_top.empty() || !files::same_path(t.root, own_top);
		});
		if (more && !groups->empty()) {
			auto first = std::make_shared<std::vector<ChangeGroup>>(*groups);
			for (ChangeGroup& g : *first) sort_claude_first(g);
			post_ui([this, alive, generation, first] {
				const auto a = alive.lock();
				if (!a || !*a || generation != files_generation_) return;
				groups_ = std::move(*first);
				update_files();
			});
		}
		// every other repository / worktree side by side: each one is a few git commands
		std::vector<std::future<ChangeGroup>> pending;
		for (const TouchedGroup& t : touched_groups) {
			if (!t.root.empty() && !own_top.empty() && files::same_path(t.root, own_top)) continue; // the group above
			pending.push_back(std::async(std::launch::async, [&, t] {
				ChangeGroup g;
				g.root = t.root;
				if (t.root.empty()) {
					g.name = "Outside git";
					for (const fs::path& p : t.files) {
						ReviewFile f;
						f.path = files::generic(p);
						f.status = 'M';
						if (const auto it = edits->find(f.path); it != edits->end()) f.claude_edits = it->second;
						g.files.push_back(std::move(f));
					}
					return g;
				}
				// where HEAD was when the session started (a branch made during it: its branch point)
				// the branch against the newest merge-base with its base branches (develop, release/*...):
				// what was committed on it shows too, not only what is not committed yet
				const ReviewBase rb = choose_review_base(t.root, candidates);
				g.base = rb.commit.empty() ? usable_base(t.root, std::string()) : rb.commit;
				g.base_label = rb.label;
				if (const auto info = gitstatus::head_info(engine.get(), t.root)) {
					g.branch = info->branch;
					g.head = info->head;
					g.worktree = info->worktree;
					g.repo = g.worktree ? info->repo_name : t.root.filename().string();
				} else {
					const std::string heads = Process::run({ "git", "rev-parse", "--abbrev-ref", "HEAD", "HEAD" }, t.root).out;
					const size_t hl = heads.find('\n');
					g.branch = trimmed(heads.substr(0, hl));
					g.head = hl == std::string::npos ? std::string() : trimmed(heads.substr(hl + 1)).substr(0, 7);
					// a worktree: its git folder is not the repository's common one
					const std::string dirs = Process::run({ "git", "rev-parse", "--absolute-git-dir", "--git-common-dir" }, t.root).out;
					const size_t nl = dirs.find('\n');
					const std::string git_dir = trimmed(dirs.substr(0, nl));
					const std::string common = nl == std::string::npos ? std::string() : trimmed(dirs.substr(nl + 1));
					std::error_code error;
					const fs::path common_abs = fs::weakly_canonical(fs::path(common).is_relative() ? t.root / common : fs::path(common), error);
					g.worktree = !git_dir.empty() && !common.empty() && !files::same_path(fs::weakly_canonical(git_dir, error), common_abs);
					g.repo = g.worktree ? common_abs.parent_path().filename().string() : t.root.filename().string();
				}
				g.name = g.worktree ? g.repo + " \xE2\x8E\x87 " + t.root.filename().string() : g.repo; // "git-crab ⎇ main-logs"
				g.files = changes_since(t.root, t.root, g.base, g.error);
				for (ReviewFile& f : g.files) {
					if (const auto it = edits->find(files::generic(t.root / fs::path(f.path))); it != edits->end()) f.claude_edits = it->second;
				}
				return g;
			}));
		}
		for (auto& f : pending) groups->push_back(f.get());
		for (ChangeGroup& g : *groups) sort_claude_first(g); // Claude's files first, then the rest
		// files with merge conflicts in each place (a merge / rebase left half done)
		for (ChangeGroup& g : *groups) {
			if (g.root.empty()) continue;
			// the status engine just computed it (head_info above)
			if (const gitstatus::SnapshotPtr snap = engine ? engine->get(g.root) : nullptr; snap && snap->ok) {
				g.conflicts = snap->status.count_conflicts();
				continue;
			}
			const ProcessResult u = Process::run({ "git", "diff", "--name-only", "--diff-filter=U" }, g.root);
			if (u.exit_code != 0) continue;
			for (char c : u.out) g.conflicts += c == '\n' ? 1 : 0;
		}
		post_ui([this, alive, generation, groups] {
			const auto a = alive.lock();
			if (!a || !*a) return;
			refreshing_ = false;
			if (generation == files_generation_) {
				groups_ = std::move(*groups);
				update_link_roots();
				update_files();
				// AI CHANGES names its files by the places just found
				for (AiRow& r : ai_rows_) r.shown = shown_path(fs::path(r.path));
				update_ai();
				update_tab_title();
				if (host_.groups_changed) host_.groups_changed(key_); // the sidebar's WORKING ON tree
			}
			if (std::exchange(refresh_again_, false)) refresh_changes();
		});
	});
}

void AgentView::refit() {
	if (!valid() || files_ == R_INVALID_ID || groups_.empty()) return;
	float x = 0, y = 0, w = 0, h = 0;
	Rwidget_get_rect(files_, &x, &y, &w, &h);
	if (w > 0 && std::fabs(w - fitted_width_) > 4.0f) {
		fitted_width_ = w;
		update_files();
	}
}

void AgentView::update_link_roots() {
	if (!chat_) return;
	// where relative paths in Claude's text are looked for: its folder, its repository,
	// every root of the workspace (linked repositories and worktrees included)
	std::vector<fs::path> roots = { session_->cwd(), repo() };
	for (const WorkspaceRoot& r : app_.workspace().roots().list()) roots.push_back(r.path);
	for (const ChangeGroup& g : groups_) {
		if (!g.root.empty()) roots.push_back(g.root);
	}
	chat_->set_link_roots(std::move(roots));
	// the composer's @mentions offer what the session works in outside the workspace
	if (mentions_) {
		std::vector<fs::path> extra;
		for (const ChangeGroup& g : groups_) {
			if (!g.root.empty() && !g.own && !in_workspace(g.root)) extra.push_back(g.root);
		}
		mentions_->set_extra_roots(std::move(extra));
	}
}

void AgentView::keep_group(size_t index) {
	if (index >= groups_.size() || groups_[index].root.empty() || in_workspace(groups_[index].root)) return;
	app_.workspace().add_folder(groups_[index].root);
	update_files();
}

void AgentView::update_files() {
	if (!valid() || files_ == R_INVALID_ID) return;
	Rwidget_clear_children(files_);
	git_group_rows_ = R_INVALID_ID;
	file_bindings_.clear();
	const SessionRecord* r = host_.record(key_);
	int reviewed = 0, added = 0, removed = 0, by_claude = 0;
	size_t total = 0;
	size_t shown = 0;
	std::vector<ChangesTree::Group> git_tree_groups;
	std::vector<ChangesTree::File> git_tree_files;
	// every group has its header: its branch names it (a lone own repository too)
	const bool headers = !groups_.empty();
	auto bind_button = [this](Rid row, const char* name, int what, size_t group, const std::string& path) {
		const Rid button = Rwidget_find(row, name);
		if (button == R_INVALID_ID) return;
		file_bindings_.push_back({ this, what, path, group });
		Rbutton_set_clicked_callback(button, &AgentView::on_clicked, &file_bindings_.back());
	};
	const bool skip_tests = hide_tests();
	set_class(tests_button_, "active", skip_tests);
	size_t tests_hidden = 0;
	auto hidden = [&](const ReviewFile& f) { return (skip_tests && is_test_path(f.path)) || !matches_filter(f.path); };
	// a panel item selected elsewhere narrows the groups to its folders
	auto under = [](const std::string& path, const std::string& dir) {
		return path.size() >= dir.size() && files::same_path(fs::path(path.substr(0, dir.size())), fs::path(dir)) &&
			(path.size() == dir.size() || path[dir.size()] == '/');
	};
	auto in_scope = [&](const ChangeGroup& g) {
		if (scope_filter_.empty()) return true;
		for (const fs::path& scope : scope_filter_) {
			const std::string sp = files::generic(scope);
			if (!g.root.empty()) {
				const std::string root = files::generic(g.root);
				if (under(sp, root) || under(root, sp)) return true;
			} else {
				for (const ReviewFile& f : g.files) {
					if (under(f.path, sp)) return true;
				}
			}
		}
		return false;
	};
	size_t scoped_out = 0;
	// one place at a time unless "all": the one picked in PLACES, else the session's own, else the first
	// nothing picked and no own group (the session runs above its repositories, e.g. in ~/dev):
	// every group, never just the first one found
	const bool own_exists = std::any_of(groups_.begin(), groups_.end(), [](const ChangeGroup& g) { return g.own; });
	const bool nothing_picked = selected_place_.empty() && !selected_outside_;
	const bool all = show_all_places() || places_all_ || !scope_filter_.empty() || (nothing_picked && !own_exists);
	set_class(all_button_, "active", show_all_places());
	const size_t picked = all ? groups_.size() : picked_group();
	size_t other_places = 0;
	for (size_t gi = 0; gi < groups_.size(); ++gi) {
		const ChangeGroup& g = groups_[gi];
		if (g.files.empty() && !g.own && g.root.empty()) continue;
		if (!all && gi != picked) {
			++other_places;
			continue;
		}
		if (!in_scope(g)) {
			++scoped_out;
			continue;
		}
		const bool collapsed = collapsed_groups_.count(files::generic(g.root)) > 0;
		int g_added = 0, g_removed = 0;
		for (const ReviewFile& f : g.files) {
			if (hidden(f)) continue;
			g_added += std::max(0, f.added);
			g_removed += std::max(0, f.removed);
		}
		if (headers) {
			const bool outside = g.root.empty();
			const bool linkable = !outside && !g.own && !in_workspace(g.root);
			const std::string tip = outside ? std::string("Files the agent edited outside any git repository: click one to open it")
				: files::generic(g.root) + (!g.base_label.empty() ? "\nvs " + g.base_label : g.base.empty() ? std::string() : "\nsince " + g.base.substr(0, 10));
			// the branch names the place; under it "<repo> · worktree · vs origin/develop"; counts on the right
			PlaceLabel label = outside ? PlaceLabel{ "Outside git", "files outside any repository", false }
				: place_label(g.branch, g.head, g.repo.empty() ? g.name : g.repo, g.worktree, g.base_label, 30);
			// the second line fitted to the pane: the base is never cut, the repository's name shrinks first
			if (!outside) {
				float fx = 0, fy = 0, fw = 0, fh = 0;
				Rwidget_get_rect(files_, &fx, &fy, &fw, &fh);
				label.detail = fit_place_detail(g.repo.empty() ? g.name : g.repo, g.worktree, g.base_label, fw > 0 ? std::max(60.0f, fw - 40.0f) : 220.0f,
					[](std::string_view text) {
						float w = 0, h = 0;
						Rfont_measure_text(Rfont_get_default(), 10.0f, std::string(text).c_str(), &w, &h);
						return w;
					});
			}
			// the tree's top row for the place: its branch, where it is (an error after it)
			std::string detail = label.detail;
			if (!g.error.empty() && !outside) detail += " \xC2\xB7 " + shorten(g.error, 60);
			if (label.main_checkout && !outside) detail += " \xC2\xB7 principal";
			(void)tip;
			(void)linkable;
			(void)collapsed;
			git_tree_groups.push_back({ std::to_string(gi), label.title, detail, static_cast<int>(gi) });
		} else {
			git_tree_groups.push_back({ std::to_string(gi), g.root.empty() ? std::string("Outside git") : fs::path(g.root).filename().string(), {}, static_cast<int>(gi) });
		}
		for (const ReviewFile& f : g.files) {
			if (hidden(f)) {
				++tests_hidden;
				continue;
			}
			++total;
			const bool done = r && r->reviewed.count(review_key(g, f));
			reviewed += done ? 1 : 0;
			added += std::max(0, f.added);
			removed += std::max(0, f.removed);
			by_claude += f.claude_edits > 0 ? 1 : 0;
			++shown;
			ChangesTree::File tf;
			tf.group = std::to_string(gi);
			tf.rel = f.path.starts_with('/') ? f.path.substr(1) : f.path;
			tf.id = review_key(g, f);
			tf.added = f.added;
			tf.removed = f.removed;
			tf.state = g.root.empty() ? '?' : f.status == '?' ? 'U' : f.status;
			tf.reviewed = done;
			git_tree_files.push_back(std::move(tf));
		}
	}
	if (git_tree_) git_tree_->set(std::move(git_tree_groups), std::move(git_tree_files));
	update_sections();
	{
		// the caption: where (the session's project · its branch), the title says what
		std::string where = session_->cwd().filename().string(), branch;
		for (const ChangeGroup& g : groups_)
			if (g.own && !g.branch.empty()) branch = g.branch;
		if (branch.empty() && !groups_.empty()) branch = groups_.front().branch;
		set_text(Rwidget_find(side_, "agent.side.caption"), branch.empty() ? where : where + " \xC2\xB7 " + branch);
	}
	set_text(files_count_, std::to_string(total));
	set_badge(badge_git_, "\xC2\xB1 ", total, git_badge_n_);
	// a place with merge conflicts: a banner on top, to the resolver
	int conflicts = 0;
	conflicts_root_.clear();
	std::string where;
	for (const ChangeGroup& g : groups_) {
		if (g.conflicts <= 0) continue;
		conflicts += g.conflicts;
		if (conflicts_root_.empty()) {
			conflicts_root_ = g.root;
			where = g.branch.empty() ? g.name : g.branch;
		}
	}
	if (conflicts_banner_ != R_INVALID_ID) {
		set_visible(conflicts_banner_, conflicts > 0);
		if (conflicts > 0)
			Rbutton_set_text(conflicts_banner_, std::format("\xE2\x9A\xA0 {} conflict{} in {} \xC2\xB7 Resolve\xE2\x80\xA6", conflicts, conflicts == 1 ? "" : "s", where).c_str());
	}
	const std::string own_error = !groups_.empty() && groups_.front().own ? groups_.front().error : std::string();
	if (total == 0 && !own_error.empty()) set_text(files_stats_, "Cannot read the changes: " + shorten(own_error, 200));
	else if (total == 0) set_text(files_stats_, "No change since the session started");
	else {
		// the line says the size; the details are in its tooltip
		set_text(files_stats_, std::format("+{} \xE2\x88\x92{} \xC2\xB7 {}/{} reviewed", added, removed, reviewed, total));
		std::string tip = std::format("{} changed by the agent", by_claude);
		if (groups_.size() > 1) tip += std::format("\n{} places", groups_.size());
		if (tests_hidden) tip += std::format("\n{} test file{} hidden (Hide tests)", tests_hidden, tests_hidden == 1 ? "" : "s");
		if (!all && other_places > 0) tip += std::format("\n{} other place{}: All shows them", other_places, other_places == 1 ? "" : "s");
		Rwidget_set_tooltip(files_stats_, tip.c_str());
	}
	if (!scope_filter_.empty())
		set_text(files_stats_, std::format("Only the selected panel item's folders ({} other place{} hidden) · ", scoped_out, scoped_out == 1 ? "" : "s") +
			std::string(Rlabel_get_text(files_stats_) ? Rlabel_get_text(files_stats_) : ""));
}

size_t AgentView::picked_group() const {
	for (size_t gi = 0; gi < groups_.size(); ++gi) {
		const ChangeGroup& g = groups_[gi];
		if (selected_outside_ ? g.root.empty() : (!selected_place_.empty() && !g.root.empty() && files::same_path(g.root, selected_place_))) return gi;
	}
	for (size_t gi = 0; gi < groups_.size(); ++gi) {
		if (groups_[gi].own) return gi;
	}
	return 0;
}

void AgentView::select_place(const fs::path& root, bool outside) {
	if (files::same_path(root, selected_place_) && outside == selected_outside_ && places_all_ == (root.empty() && !outside)) return;
	selected_place_ = root;
	selected_outside_ = outside;
	// PLACES' "all" row: every group
	places_all_ = root.empty() && !outside;
	update_files();
}

std::pair<int, int> AgentView::reviewed_of(size_t group) const {
	if (group >= groups_.size()) return { 0, 0 };
	const SessionRecord* r = host_.record ? host_.record(key_) : nullptr;
	const ChangeGroup& g = groups_[group];
	int reviewed = 0, total = 0;
	for (const ReviewFile& f : g.files) {
		if (hide_tests() && is_test_path(f.path)) continue;
		++total;
		if (r && r->reviewed.count(review_key(g, f))) ++reviewed;
	}
	return { reviewed, total };
}

// the tab's name: the session's title (the user's, the engine's, its first prompt's); where it runs
// is in its header
std::string AgentView::tab_title() const {
	const SessionRecord* r = host_.record ? host_.record(key_) : nullptr;
	std::string title = r ? r->title : std::string();
	if (title.empty()) title = derive_title(session_->conversation().first_prompt());
	if (title.empty()) title = "New session";
	if (title.size() > 28) {
		size_t cut = 26;
		while (cut > 0 && (static_cast<unsigned char>(title[cut]) & 0xC0) == 0x80) --cut;
		title = title.substr(0, cut) + "…";
	}
	return title;
}

void AgentView::titles_changed() {
	update_header();
	update_tab_title();
}

void AgentView::begin_rename() {
	const SessionRecord* r = host_.record ? host_.record(key_) : nullptr;
	if (!r || title_ == R_INVALID_ID) return;
	const std::string key = key_;
	const Rid title = title_;
	app_.sessions().rename_inline(key, [title] { return title; });
}

// Claude Code's own title, once, after the first turn: generate_session_title with persist (it
// answers with the title it made itself already, at no cost, or makes it now and keeps it with the
// session: an "ai-title" line). Never waited for: the title comes as an event. A name the user
// gave, or one the engine sent already, needs none.
void AgentView::ask_title() {
	if (title_asked_) return;
	const SessionRecord* r = host_.record ? host_.record(key_) : nullptr;
	if (!r || !r->custom_title.empty() || !r->auto_title.empty()) return;
	const std::string& prompt = session_->conversation().first_prompt();
	if (prompt.empty()) return;
	title_asked_ = session_->generate_title(prompt, true);
}

// a name given while Claude Code was not running: it gets it once it runs (rename_session)
void AgentView::push_name() {
	const SessionRecord* r = host_.record ? host_.record(key_) : nullptr;
	if (!r || r->custom_title.empty() || r->custom_title == r->claude_seen || name_pushed_ == r->custom_title) return;
	if (session_->state() != AgentSession::State::Idle || session_->session_id().empty()) return;
	if (session_->rename(r->custom_title)) name_pushed_ = r->custom_title;
}

void AgentView::update_tab_title() {
	if (!valid()) return;
	const DocumentManager& docs = app_.docs();
	for (int i = 0; i < DocumentManager::kPanes; ++i) {
		if (Rtab_view_find_tab(docs.pane(i).tabs, root_) >= 0) Rtab_view_set_tab_title(docs.pane(i).tabs, root_, (tab_mark() + tab_title()).c_str());
	}
}

std::string AgentView::tab_mark() const {
	if (pause_) return "\xE2\x8F\xB8 "; // ⏸ a usage limit: waits for its reset
	const Activity& a = session_->conversation().activity();
	if (a.phase() == Activity::Phase::Permission) return "\xE2\x97\x86 "; // ◆
	if (a.phase() != Activity::Phase::Idle) return "\xE2\x97\x8F "; // ●
	if (a.running() > 0) return "\xE2\x97\x8C "; // ◌ only side work runs
	return "\xE2\x9C\xA6 "; // ✦
}

namespace {

const char* task_glyph(const SideTask& t) {
	switch (t.state) {
	case SideTask::State::Running: return "\xE2\x97\x8F"; // ●
	case SideTask::State::Done: return "\xE2\x9C\x93";    // ✓
	case SideTask::State::Failed: return "\xE2\x9C\x95";  // ✕
	case SideTask::State::Stopped: return "\xE2\x96\xA0"; // ■
	case SideTask::State::Unknown: break;
	}
	return "?";
}

const char* task_class(const SideTask& t) {
	switch (t.state) {
	case SideTask::State::Running: return t.kind == SideTask::Kind::Agent ? "t-violet" : "t-cyan";
	case SideTask::State::Done: return "t-emerald";
	case SideTask::State::Failed: return "t-red";
	case SideTask::State::Stopped: return "muted";
	case SideTask::State::Unknown: break;
	}
	return "dim";
}

std::string task_title(const SideTask& t) {
	if (!t.description.empty()) return t.description;
	if (!t.command.empty()) return t.command;
	if (!t.summary.empty()) return t.summary;
	return t.task_id.empty() ? std::string("task") : t.task_id;
}

// whose agent it is: Claude Code's own (general-purpose, Explore, Plan...), a copy of this
// session (fork), one of a plugin ("plugin:name"), or one of yours (.claude/agents)
std::string agent_origin(const std::string& type) {
	if (type.empty()) return "agent";
	if (type == "fork") return "fork of this session";
	static const char* const kBuiltIn[] = { "general-purpose", "Explore", "Plan", "statusline-setup", "claude-code-guide", "web-fetch",
		"output-style-setup" };
	for (const char* b : kBuiltIn) {
		if (type == b) return "built-in \xC2\xB7 " + type;
	}
	if (const size_t colon = type.find(':'); colon != std::string::npos)
		return "plugin " + type.substr(0, colon) + " \xC2\xB7 " + type.substr(colon + 1);
	return "your agent \xC2\xB7 " + type;
}

std::string task_kind(const SideTask& t) {
	std::string kind = t.kind == SideTask::Kind::Agent ? agent_origin(t.agent_type)
		: t.kind == SideTask::Kind::Bash ? std::string("command") : std::string("task");
	if (t.background) kind += " \xC2\xB7 background";
	return kind;
}

} // namespace

void AgentView::update_activity() {
	if (!valid() || activity_box_ == R_INVALID_ID) return;
	// the builds it ran (session/builds): the composer's button, and "Builds..." hears about it
	if (const BuildLog& log = session_->conversation().builds(); log.revision() != builds_revision_) {
		builds_revision_ = log.revision();
		if (builds_button_ != R_INVALID_ID) {
			const size_t running = log.running();
			size_t failed = 0;
			if (!log.builds().empty() && log.builds().back().state == Build::State::Failed) failed = 1;
			std::string label = running > 0 ? std::format("Builds \xC2\xB7 {}", running) : std::string("Builds");
			Rbutton_set_text(builds_button_, label.c_str());
			set_class(builds_button_, "t-cyan", running > 0);
			set_class(builds_button_, "t-red", running == 0 && failed > 0);
		}
		if (host_.builds_changed) host_.builds_changed(key_);
	}
	const Activity& a = session_->conversation().activity();
	const double now = Activity::now();
	const bool active = a.active();
	// paused by a usage limit: nothing keeps the computer awake just to wait for the reset
	report_busy(active && !pause_);
	const bool shown = active || !a.tasks().empty() || !a.plan().empty();
	// what happens now is told in the chat (the teammates' presence bubbles): no bar above the composer
	set_visible(activity_box_, false);
	if (shown) {
		const bool asking = a.phase() == Activity::Phase::Permission;
		const bool side_only = a.phase() == Activity::Phase::Idle && a.running() > 0;
		std::string text = a.label(now);
		if (text.empty()) text = "Idle";
		set_text(activity_text_, shorten(text, 120));
		set_class(activity_text_, "t-amber", asking);
		set_class(activity_text_, "t-cyan", side_only);
		set_class(activity_text_, "muted", !active);
		static const char* const kFrames[] = { "\xE2\x97\x90", "\xE2\x97\x93", "\xE2\x97\x91", "\xE2\x97\x92" }; // ◐◓◑◒
		set_visible(activity_spin_, active);
		set_text(activity_spin_, asking ? "\xE2\x97\x86" : kFrames[spin_ % 4]);
		set_class(activity_spin_, "t-amber", asking);
		set_class(activity_spin_, "t-violet", !asking && !side_only);
		set_class(activity_spin_, "t-cyan", side_only);
		const std::string meta = a.phase() != Activity::Phase::Idle && a.turn_since() > 0.0
			? "turn " + Activity::elapsed(now - a.turn_since())
			: a.last_turn();
		set_text(activity_meta_, meta);
		// the side work: "2 agents · 1 command running ▾", or what ran
		const auto& tasks = a.tasks();
		size_t agents = 0, commands = 0;
		for (const SideTask& t : tasks) {
			if (t.state != SideTask::State::Running) continue;
			if (t.kind == SideTask::Kind::Agent) ++agents;
			else ++commands;
		}
		// what ran earlier is history: the chip only while something runs (or the list is open)
		set_visible(tasks_button_, agents + commands > 0 || tasks_open_);
		if (!tasks.empty()) {
			std::string chip;
			auto plural = [](size_t n, const char* one, const char* many) { return std::format("{} {}", n, n == 1 ? one : many); };
			if (agents + commands > 0) {
				if (agents > 0) chip = plural(agents, "agent", "agents");
				if (commands > 0) chip += (chip.empty() ? "" : " \xC2\xB7 ") + plural(commands, "command", "commands");
				chip += " running";
			} else {
				chip = plural(tasks.size(), "agent / task", "agents / tasks") + " started";
			}
			set_text(tasks_label_, chip);
		}
	}
	// the plan: "Plan 3/7 · Reviewing M4" on the bar, its steps in a card
	set_visible(plan_button_, shown && !a.plan().empty());
	if (!a.plan().empty()) {
		// the card open shows the step: the chip just counts (room for what is awaited)
		const std::string count = std::format("Plan {}/{}", a.plan_done(), a.plan().size());
		set_text(plan_label_, plan_open() ? count : shorten("Plan " + a.plan_line(), 70));
	}
	set_visible(plan_box_, shown && plan_open() && !a.plan().empty());
	if (shown && plan_open() && !a.plan().empty()) {
		if (a.plan_revision() != plan_revision_) rebuild_plan();
		else if (plan_time_ != R_INVALID_ID) {
			if (const PlanItem* p = a.plan_current(); p && p->status == PlanItem::Status::InProgress) set_text(plan_time_, Activity::elapsed(now - p->since));
		}
	}
	// while agents or commands run, they are listed by themselves (what each does, no click),
	// until the list is opened or closed by hand
	// the presence rows say who is working: the detailed list only on demand
	const bool auto_list = false;
	if (auto_list != tasks_auto_) {
		tasks_auto_ = auto_list;
		tasks_revision_ = UINT32_MAX;
	}
	const bool list_open = tasks_open_ || tasks_auto_;
	set_visible(tasks_box_, shown && list_open && !a.tasks().empty());
	if (list_open && shown) {
		if (a.tasks_revision() != tasks_revision_) rebuild_tasks();
		else {
			// only the elapsed times move
			for (const TaskRow& row : task_rows_) {
				for (const SideTask& t : a.tasks()) {
					if (t.tool_use_id == row.tool_use_id && t.state == SideTask::State::Running) set_text(row.state, shorten(Activity::describe(t, now), 110));
				}
			}
		}
	}
	// the viewer of a running agent follows its state
	if (viewer_ && viewer_->visible()) {
		for (const SideTask& t : a.tasks()) viewer_->update_state(t.tool_use_id, Activity::describe(t, now), t.state == SideTask::State::Running);
	}
	update_presence(now);
	update_plan_bubble(now);
	// animate only while something runs (or a finished teammate hops): no frame at all when idle
	const bool animating = active || presence_animating(now);
	if (animating && !activity_timer_.active()) {
		activity_timer_.start(0.25, true, [this] {
			++spin_;
			// the wall clock jumped between two ticks: the computer slept while it worked
			if (busy_reported_) {
				if (const double slept = sleep_.tick(power::wall_now(), power::awake_now()); slept > 0.0) {
					woke_at_ = power::wall_now();
					app_.toast().show(Toast::Kind::Error,
						std::format("The computer slept {} while the agent was working: check the task", Activity::elapsed(slept)), "Show",
						[this, alive = std::weak_ptr<bool>(alive_)] {
							if (const auto a = alive.lock(); a && *a) show();
						},
						12.0);
				}
			}
			update_activity();
		});
	} else if (!animating) {
		activity_timer_.cancel();
	}
	// the tab and the sessions list follow (only when the words change)
	const std::string summary = a.summary() + "|" + tab_mark();
	if (summary != summary_) {
		summary_ = summary;
		update_tab_title();
		if (host_.changed) host_.changed(key_);
	}
}

void AgentView::rebuild_tasks() {
	if (tasks_list_ == R_INVALID_ID) return;
	const Activity& a = session_->conversation().activity();
	tasks_revision_ = a.tasks_revision();
	Rwidget_clear_children(tasks_list_);
	task_rows_.clear();
	task_bindings_.clear();
	// running first (in the order they started), then the ended ones, the latest first
	std::vector<const SideTask*> order;
	for (const SideTask& t : a.tasks()) {
		if (t.state == SideTask::State::Running) order.push_back(&t);
	}
	for (size_t i = a.tasks().size(); i-- > 0 && !(tasks_auto_ && !tasks_open_);) {
		if (a.tasks()[i].state != SideTask::State::Running) order.push_back(&a.tasks()[i]);
	}
	if (order.size() > 40) order.resize(40);
	const double now = Activity::now();
	for (const SideTask* t : order) {
		const bool can_open = t->kind == SideTask::Kind::Agent || !t->output_file.empty();
		const std::string tip = t->kind == SideTask::Kind::Agent ? "click: what this bot does (its conversation)"
			: !t->output_file.empty() ? "click: open its output\n" + t->output_file
			: t->command;
		const std::string xml = std::format(
			// one line: glyph, what it is, whose, then what it does now and its time on the right
			R"(<Button Style="Flat" Tooltip="{}"><HBox Spacing="8" Slot.Padding="6,1,6,1">
				<Label Class="{}" FontSize="10" Slot.VAlign="Center">{}</Label>
				<Label FontSize="12" Wrap="false" Slot.VAlign="Center">{}</Label>
				<Label Class="dim" FontSize="11" Wrap="false" Slot.VAlign="Center">{}</Label>
				<Label Name="task.state" Class="{}" FontSize="11" Wrap="false" Slot.Fill="1" Slot.VAlign="Center">{}</Label>
			</HBox></Button>)",
			xml_escape(tip), task_class(*t), task_glyph(*t), xml_escape(shorten(task_title(*t), 48)),
			xml_escape(t->kind == SideTask::Kind::Agent ? [&] {
				const team::Teammate& who = app_.team().who(t->agent_type);
				return std::format("{} \xC2\xB7 {}{}", who.name, who.role, t->background ? " \xC2\xB7 background" : "");
			}() : task_kind(*t)),
			t->state == SideTask::State::Failed ? "t-red" : "dim", xml_escape(shorten(Activity::describe(*t, now), 70)));
		const Rid row = Rwidget_create_from_xml(xml.c_str(), xml.size());
		if (row == R_INVALID_ID) continue;
		Rwidget_add_child(tasks_list_, row);
		task_rows_.push_back({ t->tool_use_id, find_widget(row, "task.state") });
		if (can_open) {
			task_bindings_.push_back({ this, kTaskRow, t->tool_use_id.empty() ? t->task_id : t->tool_use_id });
			Rbutton_set_clicked_callback(row, &AgentView::on_clicked, &task_bindings_.back());
		}
	}
}

void AgentView::rebuild_plan() {
	if (plan_list_ == R_INVALID_ID) return;
	const Activity& a = session_->conversation().activity();
	plan_revision_ = a.plan_revision();
	Rwidget_clear_children(plan_list_);
	plan_time_ = R_INVALID_ID;
	const double now = Activity::now();
	const PlanItem* current = a.plan_current();
	for (const PlanItem& p : a.plan()) {
		const bool doing = p.status == PlanItem::Status::InProgress;
		const bool done = p.status == PlanItem::Status::Completed;
		// ✓ done (dim), ◐ in progress (with its time), ○ to do; the next one when nothing is in progress
		const char* glyph = done ? "\xE2\x9C\x93" : doing ? "\xE2\x97\x90" : "\xE2\x97\x8B";
		const char* glyph_class = done ? "t-emerald" : doing ? "t-cyan" : "dim";
		const char* text_class = done ? "dim" : doing ? "t-cyan" : &p == current ? "" : "muted";
		const std::string words = doing && !p.active_form.empty() ? p.active_form : p.subject;
		const std::string xml = std::format(
			R"(<HBox Spacing="8" Slot.Padding="6,2,6,2">
				<Label Class="{}" FontSize="12" Slot.VAlign="Center">{}</Label>
				<Label Class="{}" FontSize="12" Wrap="false" Slot.Fill="1" Slot.VAlign="Center" Tooltip="{}">{}</Label>
				<Label Name="plan.time" Class="dim" Wrap="false" Slot.VAlign="Center">{}</Label>
			</HBox>)",
			glyph_class, glyph, text_class, xml_escape(p.subject), xml_escape(shorten(words, 110)), doing ? Activity::elapsed(now - p.since) : std::string());
		const Rid row = Rwidget_create_from_xml(xml.c_str(), xml.size());
		if (row == R_INVALID_ID) continue;
		Rwidget_add_child(plan_list_, row);
		if (doing && plan_time_ == R_INVALID_ID) plan_time_ = find_widget(row, "plan.time");
	}
}

// One background task stops (its ✕ in a live bubble, "Stop this task"): Claude Code's stop_task
// control request with its task id; an engine without it is asked in words. A subagent asks first.
// The changes: the right pane of the splitter when pinned, else in the drawer over the chat
// (shown while drawer_open_). The panel itself moves between the two.
void AgentView::apply_dock() {
	if (side_ == R_INVALID_ID || split_ == R_INVALID_ID || drawer_ == R_INVALID_ID) return;
	const bool docked = changes_docked();
	const Rid parent = Rwidget_get_parent(side_);
	if (docked && parent != split_) {
		Rwidget_remove_child(parent, side_);
		Rwidget_add_child(split_, side_);
		Rslot_set_fill(side_, 1.0f);
	} else if (!docked && parent != drawer_) {
		Rwidget_remove_child(parent, side_);
		Rwidget_add_child(drawer_, side_);
	}
	const bool open = !docked && drawer_open_;
	if (open) {
		// ~38% of the window (420..760), the whole height; in front of the rest of the overlay
		int ww = 0, wh = 0;
		Rwindow_get_size(app_.window(), &ww, &wh);
		const float w = std::clamp(static_cast<float>(ww) * 0.38f, 420.0f, std::max(420.0f, std::min(760.0f, static_cast<float>(ww) - 120.0f)));
		Rwidget_set_size(drawer_, w, static_cast<float>(wh));
		const Rid layer = Rwidget_get_parent(drawer_);
		if (layer != R_INVALID_ID) {
			Rwidget_remove_child(layer, backdrop_);
			Rwidget_remove_child(layer, drawer_);
			Rwidget_add_child(layer, backdrop_);
			Rwidget_add_child(layer, drawer_);
		}
	}
	set_visible(backdrop_, open);
	set_visible(drawer_, open);
	if (open) {
		std::weak_ptr<bool> alive = alive_;
		post_ui([this, alive] {
			if (const auto a = alive.lock(); a && *a) update_sections();
		});
	}
	{
		// the title: what is in it
		const size_t ai = ai_badge_n_ == static_cast<size_t>(-1) ? 0 : ai_badge_n_;
		const size_t git = git_badge_n_ == static_cast<size_t>(-1) ? 0 : git_badge_n_;
		(void)ai;
		(void)git;
	}
	set_class(side_pin_, "active", docked);
	set_class(badge_ai_, "active", docked || drawer_open_);
	set_class(badge_git_, "active", docked || drawer_open_);
	update_inspector(false);
}

// the divider between the two sections, as the user left it (only when both are open)
void AgentView::remember_split() {
	if (!ai_open() || !git_open() || side_ == R_INVALID_ID) return;
	float x = 0, y = 0, w = 0, ah = 0, gh = 0;
	Rwidget_get_rect(Rwidget_find(side_, "agent.ai.pane"), &x, &y, &w, &ah);
	Rwidget_get_rect(Rwidget_find(side_, "agent.git.pane"), &x, &y, &w, &gh);
	if (ah + gh < 100.0f) return;
	const float share = ah / (ah + gh);
	if (std::fabs(share - changes_split()) < 0.01f) return;
	changes_split() = share;
	save_changes_drawer();
}

void AgentView::toggle_changes() {
	if (drawer_open_) remember_split();
	if (changes_docked()) return; // docked: always shown
	drawer_open_ = !drawer_open_;
	apply_dock();
	if (drawer_open_ && changes_filter_ != R_INVALID_ID) Rwidget_focus(changes_filter_);
}

void AgentView::close_changes() {
	if (!drawer_open_ || changes_docked()) return;
	remember_split();
	drawer_open_ = false;
	apply_dock();
}

// a badge's number; it lights up for a moment when it grows (no animation that keeps running)
void AgentView::set_badge(Rid badge, const char* prefix, size_t n, size_t& last) {
	set_text(badge, std::format("{}{}", prefix, n));
	const bool grew = n > last && last != static_cast<size_t>(-1);
	last = n;
	{
		const size_t ai = ai_badge_n_ == static_cast<size_t>(-1) ? 0 : ai_badge_n_;
		const size_t git = git_badge_n_ == static_cast<size_t>(-1) ? 0 : git_badge_n_;
		(void)ai;
		(void)git;
	}
	update_inspector(grew);
	if (grew) {
		set_class(badge, "chip-amber", true);
		badge_flash_.start(0.9, false, [this, badge] {
			if (Rwidget_is_valid(badge)) set_class(badge, "chip-amber", false);
		});
	}
}

// the toolbar's inspector button: the session in front's count (AI + git) and review dot; it lights
// up for a moment when the count grows (no animation that keeps running)
void AgentView::update_inspector(bool grew) {
	if (app_.sessions().focus_view() != this) return;
	const size_t ai = ai_badge_n_ == static_cast<size_t>(-1) ? 0 : ai_badge_n_;
	const size_t git = git_badge_n_ == static_cast<size_t>(-1) ? 0 : git_badge_n_;
	const Rid box = app_.widget("header.inspector.badge");
	set_text(app_.widget("header.inspector.count"), std::format("{}", ai + git));
	set_visible(box, ai + git > 0);
	set_visible(app_.widget("header.inspector.dot"), host_.review_marks && !host_.review_marks(key_).empty());
	set_class(app_.widget("header.inspector"), "active", changes_docked() || drawer_open_);
	if (grew) {
		set_class(box, "chip-amber", true);
		inspector_flash_.start(0.9, false, [box] {
			if (Rwidget_is_valid(box)) set_class(box, "chip-amber", false);
		});
	}
}

void AgentView::stop_task(const std::string& key) {
	const Activity& a = session_->conversation().activity();
	const SideTask* t = nullptr;
	for (const SideTask& x : a.tasks()) {
		if (!key.empty() && (x.tool_use_id == key || x.task_id == key)) t = &x;
	}
	if (!t || t->state != SideTask::State::Running) return;
	const std::string what = !t->description.empty() ? t->description : !t->command.empty() ? t->command : t->task_id;
	if (t->kind == SideTask::Kind::Agent &&
		!confirm(app_.window(), "Stop the bot", std::format("Stop \"{}\"? Its work so far stays; it does not finish.", shorten(what, 80))))
		return;
	const std::string mark = t->tool_use_id.empty() ? t->task_id : t->tool_use_id;
	stopping_[mark] = Activity::now();
	if (session_->can_stop_task() && !t->task_id.empty()) {
		session_->stop_task(t->task_id);
	} else {
		// no control request (another engine, an id not known yet): the model stops it with its own tool
		const std::string id = t->task_id.empty() ? t->tool_use_id : t->task_id;
		session_->send(std::format("Stop the background task {} (\"{}\") now with your task-stopping tool (TaskStop / KillShell), "
								   "then go on without it.",
						   id, shorten(what, 80)),
			{});
		session_->conversation().add_notice(std::format("\xE2\x8F\xB9 stop requested: {}", shorten(what, 80)));
	}
	update_activity();
}

void AgentView::open_task(const std::string& id) {
	const Activity& a = session_->conversation().activity();
	const SideTask* task = nullptr;
	for (const SideTask& t : a.tasks()) {
		if ((!t.tool_use_id.empty() && t.tool_use_id == id) || (!t.task_id.empty() && t.task_id == id)) task = &t;
	}
	if (!task) return;
	if (task->kind != SideTask::Kind::Agent) {
		if (!task->output_file.empty()) app_.docs().open(fs::path(task->output_file));
		return;
	}
	const fs::path transcript = transcript_path();
	if (transcript.empty()) {
		app_.status("This session has no transcript yet.");
		return;
	}
	if (!viewer_) viewer_ = std::make_unique<SubagentViewer>(app_);
	SubagentViewer::Target target;
	target.title = task_title(*task);
	target.state = task_kind(*task) + " \xC2\xB7 " + Activity::describe(*task, Activity::now());
	target.dir = history().subagents_dir(transcript);
	target.agent_id = task->agent_id;
	target.tool_use_id = task->tool_use_id;
	target.live = task->state == SideTask::State::Running;
	target.agent_type = task->agent_type;
	viewer_->open(std::move(target));
}

void AgentView::set_scope_filter(std::vector<fs::path> scope) {
	if (scope == scope_filter_) return;
	scope_filter_ = std::move(scope);
	update_files();
}

void AgentView::show_diff(size_t group, const std::string& path) {
	if (group >= groups_.size()) return;
	const ChangeGroup& g = groups_[group];
	const auto it = std::find_if(g.files.begin(), g.files.end(), [&](const ReviewFile& f) { return f.path == path; });
	if (it == g.files.end()) return;
	if (g.root.empty()) {
		app_.docs().open(fs::path(path)); // outside git: the file itself
		return;
	}
	const bool untracked = it->status == '?';
	const fs::path root = g.root;
	const std::string from = g.base;
	const std::string key = "claude:" + key_ + ":" + files::generic(root / fs::path(path));
	const std::string title = "Δ " + fs::path(path).filename().string() + " ✦";
	std::weak_ptr<bool> alive = alive_;
	run_async([this, alive, root, from, path, untracked, key, title] {
		const ProcessResult diff = untracked ? Process::run({ "git", "diff", "--no-color", "--no-index", "--", "/dev/null", path }, root)
											 : Process::run({ "git", "diff", "--no-color", from, "--", path }, root);
		auto text = std::make_shared<std::string>(diff.out);
		post_ui([this, alive, text, key, title, root, path] {
			const auto a = alive.lock();
			if (!a || !*a) return;
			if (text->empty()) {
				// no difference any more: open the file itself
				const fs::path file = root / fs::path(path);
				if (fs::exists(file)) app_.docs().open(file);
				app_.status("No difference any more: opened the file.");
				return;
			}
			std::weak_ptr<bool> still = alive_;
			app_.git().diffs().show(key, title, *text, root, [this, still, root](const fs::path& file) {
				if (const auto s = still.lock(); s && *s) mark_file_reviewed(root, file);
			});
		});
	});
}

// a file reviewed from a diff's context menu (Mark File Reviewed)
void AgentView::mark_file_reviewed(const fs::path& root, const fs::path& file) {
	SessionRecord* r = host_.record ? host_.record(key_) : nullptr;
	if (!r) return;
	for (const ChangeGroup& g : groups_) {
		if (g.root.empty() || !files::same_path(g.root, root)) continue;
		const std::string relative = files::relative_to(file, g.root);
		for (const ReviewFile& f : g.files) {
			if (f.path == relative) r->reviewed.insert(review_key(g, f));
		}
	}
	if (host_.changed) host_.changed(key_);
	update_files();
	app_.status("Reviewed {}", file.filename().string());
}

void AgentView::diff_group(size_t index) {
	if (index >= groups_.size() || groups_[index].root.empty()) return;
	const ChangeGroup& g = groups_[index];
	std::vector<std::string> untracked;
	for (const ReviewFile& f : g.files) {
		if (f.status == '?' && untracked.size() < 60) untracked.push_back(f.path);
	}
	const fs::path where = g.own ? session_->cwd() : g.root;
	const fs::path root = g.root;
	const std::string from = g.base;
	const std::string key = "claude:" + key_ + ":*" + files::generic(root);
	const std::string title = "Δ Agent · " + shorten(g.name, 30);
	std::weak_ptr<bool> alive = alive_;
	run_async([this, alive, where, root, from, untracked, key, title] {
		auto text = std::make_shared<std::string>(Process::run({ "git", "diff", "--no-color", from, "--", "." }, where).out);
		for (const std::string& path : untracked) *text += Process::run({ "git", "diff", "--no-color", "--no-index", "--", "/dev/null", path }, root).out;
		post_ui([this, alive, text, key, title, root] {
			const auto a = alive.lock();
			if (!a || !*a) return;
			if (text->empty()) {
				app_.status("No change since the session started.");
				return;
			}
			std::weak_ptr<bool> still = alive_;
			app_.git().diffs().show(key, title, *text, root, [this, still, root](const fs::path& file) {
				if (const auto s = still.lock(); s && *s) mark_file_reviewed(root, file);
			});
		});
	});
}

void AgentView::show_all_diffs() {
	// one diff per repository: the session's own first
	for (size_t i = 0; i < groups_.size(); ++i) {
		if (!groups_[i].root.empty() && !groups_[i].files.empty()) diff_group(i);
	}
	if (groups_.empty() || std::all_of(groups_.begin(), groups_.end(), [](const ChangeGroup& g) { return g.files.empty(); }))
		app_.status("No change since the session started.");
}

void AgentView::review_group(size_t index) {
	if (index >= groups_.size()) return;
	if (SessionRecord* r = host_.record(key_)) {
		for (const ReviewFile& f : groups_[index].files) r->reviewed.insert(review_key(groups_[index], f));
		if (host_.changed) host_.changed(key_);
		update_files();
	}
}

void AgentView::revert(size_t group, const std::string& path) {
	if (group >= groups_.size() || groups_[group].root.empty()) return;
	const ChangeGroup& g = groups_[group];
	const auto it = std::find_if(g.files.begin(), g.files.end(), [&](const ReviewFile& f) { return f.path == path; });
	if (it == g.files.end()) return;
	const char status = it->status;
	const bool created = status == '?' || status == 'A';
	const std::string where = g.own ? std::string() : std::format(" (in {})", g.name);
	if (!confirm(app_.window(), "Revert file",
			created ? std::format("Delete {}{}? It did not exist when the session started.", path, where)
					: std::format("Revert {}{} to how it was when the session started? Its changes are lost.", path, where)))
		return;
	const fs::path root = g.root;
	const std::string from = g.base;
	std::weak_ptr<bool> alive = alive_;
	run_async([this, alive, root, from, path, created] {
		std::string error;
		if (created) {
			std::error_code ec;
			fs::remove(root / fs::path(path), ec);
			if (ec) error = ec.message();
		} else {
			const ProcessResult r = Process::run({ "git", "checkout", from, "--", path }, root);
			if (r.exit_code != 0) error = r.err.empty() ? "git checkout failed" : r.err;
		}
		post_ui([this, alive, path, error] {
			const auto a = alive.lock();
			if (!a || !*a) return;
			if (!error.empty()) app_.status("Cannot revert {}: {}", path, error);
			else app_.status("Reverted {}", path);
			app_.docs().reload_changed();
			app_.git().refresh();
			refresh_changes();
		});
	});
}

void AgentView::revert_group(size_t index) {
	if (index >= groups_.size() || groups_[index].root.empty() || groups_[index].files.empty()) return;
	const ChangeGroup& g = groups_[index];
	if (!confirm(app_.window(), "Revert changes",
			std::format("Revert the {} file{} the session changed in {}{}? New files are deleted; nothing outside {} is touched.", g.files.size(),
				g.files.size() == 1 ? "" : "s", g.name, g.worktree ? " (a worktree)" : "", files::generic(g.root))))
		return;
	const fs::path root = g.root;
	const std::string from = g.base;
	std::vector<std::string> tracked, created;
	for (const ReviewFile& f : g.files) (f.status == '?' || f.status == 'A' ? created : tracked).push_back(f.path);
	std::weak_ptr<bool> alive = alive_;
	run_async([this, alive, root, from, tracked, created] {
		std::string error;
		if (!tracked.empty()) {
			std::vector<std::string> args = { "git", "checkout", from, "--" };
			args.insert(args.end(), tracked.begin(), tracked.end());
			const ProcessResult r = Process::run(args, root);
			if (r.exit_code != 0) error = r.err.empty() ? "git checkout failed" : r.err;
		}
		for (const std::string& path : created) {
			std::error_code ec;
			fs::remove(root / fs::path(path), ec);
		}
		post_ui([this, alive, error, root] {
			const auto a = alive.lock();
			if (!a || !*a) return;
			if (!error.empty()) app_.status("Cannot revert: {}", error);
			else app_.status("Reverted the session's changes in {}", files::generic(root));
			app_.docs().reload_changed();
			app_.git().refresh();
			refresh_changes();
		});
	});
}

// ---------------------------------------------------------------------------
//  AI CHANGES: the session's own edits, from its transcript (session/ai_changes)
// ---------------------------------------------------------------------------

struct AgentView::AiState {
	std::mutex mutex;
	AiChangeLog log;
	fs::path transcript; // read incrementally; another one (the id became known): read anew
	struct Counted {
		uintmax_t size = 0;
		int64_t mtime = 0;
		size_t baseline = 0;
		int added = 0, removed = 0;
	};
	std::unordered_map<std::string, Counted> counts; // path -> the last +/− (a refresh recounts changed files only)
};

namespace {

std::optional<std::string> read_disk(const fs::path& path) {
	std::error_code error;
	// a remote file: read there (worker threads; a read that fails is a file that is not there)
	if (!files::is_remote(path) && !fs::is_regular_file(files::os_path(path), error)) return std::nullopt; // long Windows paths too
	std::string text;
	if (!files::read(path, text)) return std::nullopt;
	return text;
}

int line_count(std::string_view text) {
	if (text.empty()) return 0;
	return static_cast<int>(std::count(text.begin(), text.end(), '\n')) + (text.back() == '\n' ? 0 : 1);
}

fs::path ai_temp_file(const std::string& key, const std::string& path) {
	const fs::path dir = fs::temp_directory_path() / "odin_ai";
	std::error_code error;
	fs::create_directories(dir, error);
	return dir / std::format("{:016x}.before", std::hash<std::string>{}(key + "\n" + path));
}

// `git diff --no-index` of the baseline and the file, its paths named `shown`
// (absent: /dev/null on that side)
std::string baseline_diff(const std::string& key, const std::string& path, const AiBaseline& base, bool exists, const std::string& shown,
	bool numstat_only, int* added = nullptr, int* removed = nullptr) {
	const fs::path before = ai_temp_file(key, path);
	if (!base.absent) files::write(before, base.text);
	// a remote file: its content now in a local copy, both sides compared here
	fs::path now_copy;
	std::string after = path;
	if (exists && files::is_remote(fs::path(path))) {
		std::string now;
		if (files::read(fs::path(path), now)) {
			now_copy = ai_temp_file(key, path + "\nnow");
			files::write(now_copy, now);
			after = files::generic(now_copy);
		}
	}
	std::vector<std::string> argv = { "git", "diff", "--no-index", "--no-color" };
	if (numstat_only) argv.push_back("--numstat");
	argv.push_back("--");
	argv.push_back(base.absent ? std::string("/dev/null") : files::generic(before));
	argv.push_back(exists ? after : std::string("/dev/null"));
	const ProcessResult r = Process::run(argv, fs::temp_directory_path());
	std::error_code error;
	fs::remove(before, error);
	if (!now_copy.empty()) fs::remove(now_copy, error);
	if (numstat_only) {
		if (added) *added = std::atoi(r.out.c_str());
		if (removed) {
			const size_t tab = r.out.find('\t');
			*removed = tab == std::string::npos ? 0 : std::atoi(r.out.c_str() + tab + 1);
		}
		return {};
	}
	// the temporary names become the file's
	std::string out;
	size_t start = 0;
	while (start < r.out.size()) {
		size_t end = r.out.find('\n', start);
		if (end == std::string::npos) end = r.out.size();
		std::string_view line(r.out.data() + start, end - start);
		if (line.starts_with("diff --git ")) out += std::format("diff --git a/{0} b/{0}", shown);
		else if (line.starts_with("--- a/")) out += "--- a/" + shown;
		else if (line.starts_with("+++ b/")) out += "+++ b/" + shown;
		else out += line;
		out += '\n';
		start = end + 1;
	}
	return out;
}

} // namespace

fs::path AgentView::transcript_path() const {
	const SessionRecord* r = host_.record ? host_.record(key_) : nullptr;
	if (r && !r->transcript.empty()) return fs::path(r->transcript);
	std::string id = session_->session_id();
	if (id.empty() && r) id = r->claude_id;
	if (id.empty()) return {};
	return history().transcript(session_->cwd(), id);
}

std::string AgentView::shown_path(const fs::path& path) const {
	// relative_to gives the path back whole when it is not below the root: not "inside" then
	const std::string whole = files::generic(path);
	auto inside = [&](const fs::path& root) -> std::string {
		if (root.empty()) return {};
		const std::string rel = files::relative_to(path, root);
		return rel.empty() || rel == whole || rel.starts_with("..") ? std::string() : rel;
	};
	if (std::string rel = inside(session_->cwd()); !rel.empty()) return rel;
	// the places the session works in (a worktree out of its folder): "<place>/<path>"
	for (const ChangeGroup& g : groups_) {
		if (std::string rel = inside(g.root); !rel.empty()) return g.root.filename().string() + "/" + rel;
	}
	for (const fs::path& root : workspace_root_paths()) {
		if (std::string rel = inside(root); !rel.empty()) return root.filename().string() + "/" + rel;
	}
	if (std::string rel = inside(files::home()); !rel.empty()) return "~/" + rel;
	return files::generic(path);
}

void AgentView::refresh_ai() {
	if (ai_refreshing_) {
		ai_again_ = true;
		return;
	}
	const fs::path transcript = transcript_path();
	if (transcript.empty()) {
		update_ai();
		return;
	}
	ai_refreshing_ = true;
	if (!ai_) ai_ = std::make_shared<AiState>();
	const int generation = ++ai_generation_;
	std::weak_ptr<bool> alive = alive_;
	auto state = ai_;
	const std::string key = key_;
	run_async([this, alive, state, transcript, generation, key] {
		profile::Scope time("changes.ai (worker)");
		auto rows = std::make_shared<std::vector<AiRow>>();
		auto dirs = std::make_shared<std::vector<std::string>>();
		bool commands = false;
		{
			std::lock_guard lock(state->mutex);
			if (!files::same_path(state->transcript, transcript)) {
				state->log = AiChangeLog{};
				state->counts.clear();
				state->transcript = transcript;
			}
			state->log.read_session(transcript);
			commands = state->log.ran_commands();
			*dirs = state->log.command_dirs();
			// worktrees the commands printed (git-wt switch --create, git worktree add): only real
			// linked worktrees (a .git file at their root), so a listing of paths adds nothing
			for (const std::string& printed : state->log.printed_paths()) {
#ifdef _WIN32
				const fs::path p(files::windows_path(printed));
#else
				const fs::path p(printed.starts_with("~/") ? (files::home() / printed.substr(2)).string() : printed);
#endif
				std::error_code error;
				if (fs::is_regular_file(files::os_path(p / ".git"), error) &&
					std::find(dirs->begin(), dirs->end(), files::generic(p)) == dirs->end())
					dirs->push_back(files::generic(p));
			}
			for (const AiFile& f : state->log.files()) {
				AiRow row;
				row.path = f.path;
				row.edits = static_cast<int>(f.steps.size());
				const std::optional<std::string> disk = read_disk(fs::path(f.path));
				const AiBaseline base = ai_baseline(f, disk);
				if (!base.known) {
					row.state = '?';
					row.added = f.added;
					row.removed = f.removed;
				} else if (base.absent) {
					row.state = disk ? 'A' : 'R';
					row.added = disk ? line_count(*disk) : 0;
				} else if (!disk) {
					row.state = 'D';
					row.removed = line_count(base.text);
				} else if (*disk == base.text) {
					row.state = 'R';
				} else {
					row.state = 'M';
					// recounted only when the file or its baseline changed
					std::error_code error;
					const uintmax_t size = disk->size();
					const auto mtime = fs::last_write_time(fs::path(f.path), error).time_since_epoch().count();
					const size_t baseline = std::hash<std::string>{}(base.text);
					AiState::Counted& c = state->counts[f.path];
					if (c.size != size || c.mtime != static_cast<int64_t>(mtime) || c.baseline != baseline) {
						c = AiState::Counted{ size, static_cast<int64_t>(mtime), baseline, 0, 0 };
						baseline_diff(key, f.path, base, true, {}, true, &c.added, &c.removed);
					}
					row.added = c.added;
					row.removed = c.removed;
				}
				rows->push_back(std::move(row));
			}
		}
		post_ui([this, alive, rows, dirs, commands, generation] {
			const auto a = alive.lock();
			if (!a || !*a) return;
			ai_refreshing_ = false;
			if (generation == ai_generation_) {
				ai_rows_ = std::move(*rows);
				for (AiRow& r : ai_rows_) r.shown = shown_path(fs::path(r.path));
				ai_commands_ = commands;
				update_ai();
				// the agents' edits and folders (a worktree a subagent worked in) are the session's
				// places too: GIT CHANGES and PLACES follow when new ones appear
				std::vector<std::string> files;
				for (const AiRow& r : ai_rows_) files.push_back(r.path);
				if (files != ai_touched_files_ || *dirs != ai_touched_dirs_) {
					ai_touched_files_ = std::move(files);
					ai_touched_dirs_ = std::move(*dirs);
					refresh_changes();
				}
			}
			if (std::exchange(ai_again_, false)) refresh_ai();
		});
	});
}

void AgentView::update_sections() {
	if (!valid()) return;
	set_visible(ai_body_, ai_open());
	set_visible(git_body_, git_open());
	set_text(ai_toggle_label_, ai_open() ? "▾ AI CHANGES" : "▸ AI CHANGES");
	set_text(git_toggle_label_, git_open() ? "▾ GIT CHANGES" : "▸ GIT CHANGES");
	// each section its share of the height (the divider drags; kept in changes-drawer.json); a closed
	// one only its header, the other gets the room
	const Rid ai_pane = Rwidget_find(side_, "agent.ai.pane"), git_pane = Rwidget_find(side_, "agent.git.pane");
	const float share = std::clamp(changes_split(), 0.1f, 0.9f);
	// an empty section keeps only its summary line: no blank box taking half the height
	const bool ai_full = ai_open() && ai_tree_ && !ai_tree_->empty();
	const bool git_full = git_open() && git_tree_ && !git_tree_->empty();
	set_visible(Rwidget_find(side_, "agent.ai.treebox"), ai_full);
	set_visible(Rwidget_find(side_, "agent.git.treebox"), git_full);
	// (the splitter's weights are shares of its height: a small pane gets the weight of its own
	// height, its header and summary, the other the rest)
	float sx = 0, sy = 0, sw = 0, sh = 0;
	Rwidget_get_rect(Rwidget_find(side_, "agent.side.split"), &sx, &sy, &sw, &sh);
	auto small = [&](bool open) {
		const float want = open ? 112.0f : 40.0f;
		return sh > want * 2.0f ? 10.0f * want / (sh - want) : 2.0f;
	};
	Rslot_set_fill(ai_pane, !ai_full ? small(ai_open()) : git_full ? share * 10.0f : 10.0f);
	Rslot_set_fill(git_pane, !git_full ? small(git_open()) : ai_full ? (1.0f - share) * 10.0f : 10.0f);
}

// The path inside root ("src/main.go"), or empty when path is not below root. Lexical first (with
// the file system's case rules), then through the real paths: /tmp vs /private/tmp, a symlinked
// checkout, C:/Users/GUILHE~1 vs C:/Users/jane.doe - the forms Claude and git each report.
static std::string path_in(const fs::path& path, const fs::path& root) {
	if (root.empty()) return {};
	auto inside = [](const fs::path& p, const fs::path& r) -> std::string {
		const std::string rel = files::relative_to(p, r);
		if (rel.empty() || rel.starts_with("..") || fs::path(rel).is_absolute() || files::same_path(fs::path(rel), p)) return {};
		return rel;
	};
	if (std::string rel = inside(path, root); !rel.empty()) return rel;
	std::error_code error;
	const fs::path real_path = fs::weakly_canonical(path, error);
	if (error) return {};
	const fs::path real_root = fs::weakly_canonical(root, error);
	if (error) return {};
	return inside(real_path, real_root);
}

void AgentView::update_ai() {
	if (!valid() || ai_files_ == R_INVALID_ID) return;
	Rwidget_clear_children(ai_files_);
	ai_group_rows_ = R_INVALID_ID;
	ai_bindings_.clear();
	int added = 0, removed = 0, changed = 0, back = 0, unknown = 0;
	size_t shown = 0;
	// Claude's review requests (mark_for_review) on top, flagged, with its note; then the rest
	const auto marks = host_.review_marks ? host_.review_marks(key_) : std::vector<std::pair<std::string, std::string>>{};
	std::vector<std::pair<AiRow, const std::string*>> order;
	for (const auto& [path, note] : marks) {
		const auto it = std::find_if(ai_rows_.begin(), ai_rows_.end(), [&](const AiRow& r) { return files::same_path(fs::path(r.path), fs::path(path)); });
		AiRow row;
		if (it != ai_rows_.end()) row = *it;
		else {
			row.path = path;
			row.shown = shown_path(fs::path(path));
			row.state = ' '; // asked for, no change by Claude
		}
		order.emplace_back(std::move(row), &note);
	}
	for (const AiRow& r : ai_rows_) {
		if (std::none_of(marks.begin(), marks.end(), [&](const auto& m) { return files::same_path(fs::path(m.first), fs::path(r.path)); }))
			order.emplace_back(r, nullptr);
	}
	// grouped by the repository / worktree each file belongs to (the places of GIT CHANGES), the
	// session's own first, then by first activity; files outside every place: "Outside git"
	auto root_of = [&](const std::string& path) -> std::string {
		std::string best;
		for (const ChangeGroup& g : groups_) {
			if (g.root.empty()) continue;
			const std::string root = files::generic(g.root);
			if (root.size() > best.size() && !path_in(fs::path(path), g.root).empty()) best = root;
		}
		return best;
	};
	std::vector<std::string> group_keys;
	std::unordered_map<std::string, size_t> group_rank;
	std::vector<std::string> row_key(order.size());
	for (size_t i = 0; i < order.size(); ++i) {
		row_key[i] = root_of(order[i].first.path);
		if (group_rank.emplace(row_key[i], group_keys.size()).second) group_keys.push_back(row_key[i]);
	}
	for (const ChangeGroup& g : groups_) {
		if (!g.own) continue;
		const std::string own = files::generic(g.root);
		if (const auto it = group_rank.find(own); it != group_rank.end()) {
			for (auto& [k, rank] : group_rank) rank += rank < it->second ? 1 : 0;
			it->second = 0;
		}
	}
	std::vector<size_t> sorted(order.size());
	for (size_t i = 0; i < sorted.size(); ++i) sorted[i] = i;
	std::stable_sort(sorted.begin(), sorted.end(), [&](size_t a, size_t b) { return group_rank[row_key[a]] < group_rank[row_key[b]]; });
	// each group's counts, over the files the filter keeps
	struct GroupSum { int added = 0, removed = 0, files = 0; };
	std::unordered_map<std::string, GroupSum> sums;
	for (size_t i = 0; i < order.size(); ++i) {
		const AiRow& r = order[i].first;
		if (!matches_filter(r.shown.empty() ? r.path : r.shown)) continue;
		GroupSum& gs = sums[row_key[i]];
		gs.added += r.added;
		gs.removed += r.removed;
		if (r.state != 'R' && r.state != ' ') ++gs.files;
	}
	// the tree: a top row per place, the files under their folders (virtualized: every file, no cap)
	std::vector<ChangesTree::Group> tree_groups;
	std::vector<ChangesTree::File> tree_files;
	std::set<std::string> seen_groups;
	for (const size_t oi : sorted) {
		const auto& [r, note] = order[oi];
		if (!matches_filter(r.shown.empty() ? r.path : r.shown)) continue; // the path as shown: not the folders above the project
		const std::string& gkey = row_key[oi];
		if (seen_groups.insert(gkey).second) {
			const auto [title, detail] = ai_group_label(gkey);
			tree_groups.push_back({ gkey, title, detail, 0 });
		}
		if (r.state == 'R') ++back;
		else if (r.state != ' ') ++changed;
		if (r.state == '?') ++unknown;
		added += r.added;
		removed += r.removed;
		++shown;
		// the path inside its repository (the group's row names the repository)
		const std::string in_repo = gkey.empty() ? std::string() : path_in(fs::path(r.path), fs::path(gkey));
		ChangesTree::File f;
		f.group = gkey;
		f.rel = fs::path(in_repo.empty() ? r.shown : in_repo).generic_string();
		f.id = r.path;
		f.added = r.added;
		f.removed = r.removed;
		f.state = r.state == ' ' ? 'M' : r.state;
		f.flagged = note != nullptr;
		f.reviewed = r.state == 'R';
		if (note) f.note = *note;
		tree_files.push_back(std::move(f));
	}
	if (ai_tree_) ai_tree_->set(std::move(tree_groups), std::move(tree_files));
	update_sections();
	set_text(ai_count_, std::to_string(changed));
	set_badge(badge_ai_, "\xE2\x9C\xA6 ", changed, ai_badge_n_);
	{
		// a dot when Claude asks for a review of some of them
		set_visible(badge_dot_, host_.review_marks && !host_.review_marks(key_).empty());
	}
	std::string stats;
	if (ai_rows_.empty()) stats = transcript_path().empty() ? "No change by the agent yet" : "The agent has not changed a file in this session";
	else {
		stats = std::format("+{} −{} · {} file{}", added, removed, changed, changed == 1 ? "" : "s");
	}
	set_text(ai_stats_, stats);
	std::string ai_tip;
	if (back) ai_tip += std::format("{} back as before (=)", back);
	if (unknown) ai_tip += std::format("{}{} changed outside the agent too (~)", ai_tip.empty() ? "" : "\n", unknown);
	Rwidget_set_tooltip(ai_stats_, ai_tip.c_str());
	set_visible(ai_note_, ai_commands_);
}

int AgentView::on_ai_row_event(Rid, const REvent* event, void* user_data) {
	if (event->type != R_EVENT_MOUSE_DOWN) return R_FALSE;
	auto* b = static_cast<Binding*>(user_data);
	AgentView* self = b->self;
	const std::string path = b->path;
	// a double click opens the file itself (a single one shows its diff)
	if (event->button == R_MOUSE_LEFT && event->clicks == 2) {
		post_ui([self, path] {
			std::error_code error;
			if (fs::exists(files::os_path(fs::path(path)), error)) self->app_.docs().open(fs::path(path));
			else self->app_.status("{} is not on disk.", path);
		});
		return R_TRUE;
	}
	if (event->button != R_MOUSE_RIGHT) return R_FALSE;
	const float x = event->x, y = event->y;
	post_ui([self, path, x, y] { self->open_ai_menu(path, x, y); });
	return R_TRUE;
}

void AgentView::open_ai_menu(const std::string& path, float x, float y) {
	const auto it = std::find_if(ai_rows_.begin(), ai_rows_.end(), [&](const AiRow& r) { return r.path == path; });
	if (it == ai_rows_.end()) return;
	if (ai_menu_ != R_INVALID_ID && Rwidget_is_valid(ai_menu_)) Rwidget_destroy(ai_menu_);
	ai_menu_ = Rwidget_create(R_WIDGET_MENU);
	ai_menu_path_ = path;
	auto add = [this](const char* text, uintptr_t what, bool enabled = true) {
		const Rid item = Rmenu_add_item(ai_menu_, text);
		Rwidget_set_user_handle(item, reinterpret_cast<void*>(what));
		Rmenu_item_set_clicked_callback(item, &AgentView::on_ai_menu_item, this);
		if (!enabled) Rwidget_set_enabled(item, R_FALSE);
	};
	const bool exists = it->state != 'D' && !(it->state == 'R' && it->added == 0 && it->removed == 0 && !fs::exists(fs::path(path)));
	add("Open File", 1, exists);
	add("Diff Since the Session Started", 2);
	Rmenu_add_separator(ai_menu_);
	add("Revert to the Session's Start...", 3, it->state != '?' && it->state != 'R');
	Rmenu_add_separator(ai_menu_);
	add("Copy Path", 4);
	Rmenu_open(ai_menu_, app_.window(), x, y);
}

void AgentView::on_ai_menu_item(Rid item, void* user_data) {
	auto* self = static_cast<AgentView*>(user_data);
	const auto what = reinterpret_cast<uintptr_t>(Rwidget_get_user_handle(item));
	const std::string path = self->ai_menu_path_;
	post_ui([self, what, path] {
		switch (what) {
		case 1: self->app_.docs().open(fs::path(path)); break;
		case 2: self->show_ai_diff(path); break;
		case 3: self->revert_ai(path); break;
		case 4:
			Rclipboard_set_text(path.c_str());
			self->app_.status("Copied {}", path);
			break;
		default: break;
		}
	});
}

void AgentView::show_ai_diff(const std::string& path) {
	const auto it = std::find_if(ai_rows_.begin(), ai_rows_.end(), [&](const AiRow& r) { return files::same_path(fs::path(r.path), fs::path(path)); });
	// asked for a review without a change by Claude: the file itself
	if (!ai_ || it == ai_rows_.end()) {
		if (fs::exists(fs::path(path))) app_.docs().open(fs::path(path));
		return;
	}
	const fs::path file(path);
	const std::string shown = file.filename().string();
	const std::string key = "claude-ai:" + key_ + ":" + path;
	const std::string title = "Δ " + shown + " ✦ session";
	std::weak_ptr<bool> alive = alive_;
	auto state = ai_;
	const std::string session = key_;
	run_async([this, alive, state, path, shown, key, title, session] {
		auto text = std::make_shared<std::string>();
		{
			std::lock_guard lock(state->mutex);
			for (const AiFile& f : state->log.files()) {
				// the same file however its path was written (C:/ c:\ /c/ on Windows)
				if (f.path != path && !files::same_path(fs::path(f.path), fs::path(path))) continue;
				const std::optional<std::string> disk = read_disk(fs::path(path));
				const AiBaseline base = ai_baseline(f, disk);
				*text = base.known ? baseline_diff(session, path, base, disk.has_value(), shown, false) : std::string();
				// unknown start, or back as it was on disk (reverted, another branch): Claude's own steps
				if (text->empty()) *text = ai_steps_diff(f, shown);
			}
		}
		const fs::path dir = fs::path(path).parent_path();
		post_ui([this, alive, text, key, title, dir, path] {
			const auto a = alive.lock();
			if (a && *a) show_ai_diff_text(key, title, *text, dir, path);
		});
	});
}

// out of the nested lambdas above: MSVC 14.5x crashes (C1001) compiling this body inside them
void AgentView::show_ai_diff_text(const std::string& key, const std::string& title, const std::string& text, const fs::path& dir, const std::string& path) {
	if (text.empty()) {
		// never a click that does nothing: open the file itself, and say why there is no diff
		if (fs::exists(fs::path(path))) app_.docs().open(fs::path(path));
		app_.toast().show(Toast::Kind::Info, "No diff to show: the file is as it was when the session started, or its start is unknown. Opened the file.");
		return;
	}
	app_.git().diffs().show(key, title, text, dir);
}

// a macOS inset group under a section title: a rounded container whose rows are split by hairlines
Rid AgentView::new_group(Rid parent) {
	static const char kXml[] = R"(<Border Class="group" Padding="0"><VBox Name="rows" Spacing="0"/></Border>)";
	const Rid box = Rwidget_create_from_xml(kXml, sizeof(kXml) - 1);
	if (box == R_INVALID_ID) return R_INVALID_ID;
	Rwidget_add_child(parent, box);
	return Rwidget_find(box, "rows");
}

// a row into the group (a hairline before it, but the first), else straight into `fallback`
void AgentView::add_group_row(Rid group, Rid fallback, Rid row) {
	if (group == R_INVALID_ID) {
		Rwidget_add_child(fallback, row);
		return;
	}
	if (Rwidget_get_child_count(group) > 0) {
		static const char kLine[] = R"(<Separator Slot.Padding="48,0,0,0"/>)";
		if (const Rid line = Rwidget_create_from_xml(kLine, sizeof(kLine) - 1); line != R_INVALID_ID) Rwidget_add_child(group, line);
	}
	Rwidget_add_child(group, row);
}

void AgentView::add_menu_item(Rid menu, const char* text, std::function<void()> action, bool enabled) {
	const Rid item = Rmenu_add_item(menu, text);
	menu_actions_.push_back(std::move(action));
	Rwidget_set_user_handle(item, reinterpret_cast<void*>(menu_actions_.size() - 1));
	Rwidget_set_enabled(item, enabled ? R_TRUE : R_FALSE);
	Rmenu_item_set_clicked_callback(item, [](Rid it, void* u) {
		auto* self = static_cast<AgentView*>(u);
		const auto i = reinterpret_cast<uintptr_t>(Rwidget_get_user_handle(it));
		if (i >= self->menu_actions_.size()) return;
		auto action = self->menu_actions_[i];
		post_ui([action] { action(); });
	}, this);
}

// The two trees and what their rows do. Opening something (a diff, a file) closes the drawer;
// selecting, reviewing and reverting keep it open.
void AgentView::setup_trees() {
	ai_tree_ = std::make_unique<ChangesTree>(app_, find_widget(root_, "agent.ai.tree"));
	git_tree_ = std::make_unique<ChangesTree>(app_, find_widget(root_, "agent.git.tree"));
	auto run = [this](int what, const std::string& path, size_t group) {
		Binding b{ this, what, path, group };
		on_clicked(R_INVALID_ID, &b);
	};
	auto gi_of = [](const ChangesTree::Target& t) { return t.g ? static_cast<size_t>(t.g->index) : static_cast<size_t>(0); };
	// ---- AI CHANGES ----
	ai_tree_->on_open = [this, run](const ChangesTree::Target& t) {
		if (t.files.empty()) return;
		run(kAiDiff, t.files.front()->id, 0);
		close_changes();
	};
	ai_tree_->on_review = [this, run](const ChangesTree::Target& t, bool) {
		for (const auto* f : t.files)
			if (f->flagged) run(kAiReviewed, f->id, 0);
	};
	ai_tree_->on_menu = [this, run](const ChangesTree::Target& t, Rid menu) {
		menu_actions_.clear();
		if (t.kind == ChangesTree::Target::Kind::File && !t.files.empty()) {
			const std::string path = t.files.front()->id;
			add_menu_item(menu, "Diff Since the Session Started", [this, run, path] { run(kAiDiff, path, 0); close_changes(); });
			add_menu_item(menu, "Open File", [this, path] { app_.docs().open(fs::path(path)); close_changes(); }, fs::exists(fs::path(path)));
			if (t.files.front()->flagged) add_menu_item(menu, "Mark Reviewed (the flag goes)", [run, path] { run(kAiReviewed, path, 0); });
			Rmenu_add_separator(menu);
			add_menu_item(menu, "Revert to the Session's Start...", [run, path] { run(kAiRevert, path, 0); });
			add_menu_item(menu, "Copy Path", [path] { Rclipboard_set_text(path.c_str()); });
		} else {
			const std::string root = t.group;
			add_menu_item(menu, t.kind == ChangesTree::Target::Kind::Group ? "Diff of This Place" : "Diff of This Place (the folder's files in it)",
				[this, root] { show_ai_all(root); close_changes(); });
			std::vector<std::string> flagged;
			for (const auto* f : t.files)
				if (f->flagged) flagged.push_back(f->id);
			add_menu_item(menu, "Mark Every Flag Reviewed", [run, flagged] { for (const auto& p : flagged) run(kAiReviewed, p, 0); }, !flagged.empty());
		}
	};
	// ---- GIT CHANGES ----
	git_tree_->on_open = [this, run, gi_of](const ChangesTree::Target& t) {
		if (t.files.empty()) return;
		const size_t gi = gi_of(t);
		const std::string rel = t.files.front()->rel;
		const std::string path = gi < groups_.size() && groups_[gi].root.empty() ? "/" + rel : rel;
		run(kFileDiff, path, gi);
		close_changes();
	};
	git_tree_->on_review = [this](const ChangesTree::Target& t, bool on) {
		if (SessionRecord* rec = host_.record(key_)) {
			for (const auto* f : t.files) {
				if (on) rec->reviewed.insert(f->id);
				else rec->reviewed.erase(f->id);
			}
			if (host_.changed) host_.changed(key_);
		}
		post_ui([this] { update_files(); });
	};
	git_tree_->on_menu = [this, run, gi_of](const ChangesTree::Target& t, Rid menu) {
		menu_actions_.clear();
		const size_t gi = gi_of(t);
		const bool outside = gi < groups_.size() && groups_[gi].root.empty();
		const bool all_done = std::all_of(t.files.begin(), t.files.end(), [](const ChangesTree::File* f) { return f->reviewed; });
		auto review = [this, t, all_done] { git_tree_->on_review(t, !all_done); };
		if (t.kind == ChangesTree::Target::Kind::File && !t.files.empty()) {
			const std::string rel = t.files.front()->rel;
			const std::string path = outside ? "/" + rel : rel;
			add_menu_item(menu, "Diff", [this, run, path, gi] { run(kFileDiff, path, gi); close_changes(); }, !outside);
			add_menu_item(menu, "Open File", [this, gi, path] {
				const fs::path full = gi < groups_.size() && !groups_[gi].root.empty() ? groups_[gi].root / path : fs::path(path);
				app_.docs().open(full);
				close_changes();
			});
			add_menu_item(menu, all_done ? "Mark Not Reviewed" : "Mark Reviewed", review);
			Rmenu_add_separator(menu);
			add_menu_item(menu, "Revert to the Session's Start...", [run, path, gi] { run(kFileRevert, path, gi); }, !outside);
		} else {
			if (t.kind == ChangesTree::Target::Kind::Group) {
				add_menu_item(menu, "Diff of This Place", [this, run, gi] { run(kGroupDiff, {}, gi); close_changes(); }, !outside);
				add_menu_item(menu, all_done ? "Mark Not Reviewed" : "Mark Every File Reviewed", review);
				add_menu_item(menu, "Keep in Workspace", [run, gi] { run(kGroupLink, {}, gi); }, !outside);
				Rmenu_add_separator(menu);
				add_menu_item(menu, "Revert This Place to the Session's Start...", [run, gi] { run(kGroupRevert, {}, gi); }, !outside);
			} else {
				add_menu_item(menu, "Diff of This Place", [this, run, gi] { run(kGroupDiff, {}, gi); close_changes(); }, !outside);
				add_menu_item(menu, all_done ? "Mark Not Reviewed" : "Mark Every File Here Reviewed", review);
			}
		}
	};
}

// the title and the second line of an AI CHANGES place: its branch, where it is
std::pair<std::string, std::string> AgentView::ai_group_label(const std::string& root) const {
	std::string title = "Outside git", detail = "files outside any repository";
	for (const ChangeGroup& g : groups_) {
		if (g.root.empty() || !files::same_path(g.root, fs::path(root))) continue;
		const PlaceLabel label = place_label(g.branch, g.head, g.repo.empty() ? g.name : g.repo, g.worktree, g.base_label, 30);
		title = label.title;
		detail = label.detail;
	}
	if (!root.empty() && title == "Outside git") {
		title = fs::path(root).filename().string();
		detail = root;
	}
	return { title, detail };
}

void AgentView::add_ai_group_header(const std::string& root, int added, int removed, int files_count) {
	const bool folded = ai_collapsed_.count(root) > 0;
	std::string title = "Outside git", detail = "files outside any repository";
	for (const ChangeGroup& g : groups_) {
		if (g.root.empty() || !files::same_path(g.root, fs::path(root))) continue;
		const PlaceLabel label = place_label(g.branch, g.head, g.repo.empty() ? g.name : g.repo, g.worktree, g.base_label, 30);
		title = label.title;
		detail = label.detail;
	}
	if (!root.empty() && title == "Outside git") {
		title = fs::path(root).filename().string();
		detail = root;
	}
	const std::string xml = std::format(
		R"(<HBox Spacing="4" Slot.Padding="2,6,2,1">
			<Button Name="toggle" Style="Flat" Slot.Fill="1" Tooltip="{}"><VBox Spacing="0">
				<Label Class="section">{} {}</Label>
				<Label Class="dim" FontSize="10" Slot.Padding="18,0,0,0">{}</Label>
			</VBox></Button>
			<Label Class="dim" FontSize="10" Slot.VAlign="Center">{} file{}</Label>
			<Label Class="t-emerald" FontSize="10" Slot.VAlign="Center">{}</Label>
			<Label Class="t-red" FontSize="10" Slot.VAlign="Center">{}</Label>
			<Button Name="diff" Style="Flat" Tooltip="One diff of this repository's files">Diff</Button>
		</HBox>)",
		xml_escape(root.empty() ? std::string("Files outside any git repository") : root), folded ? "\xE2\x96\xB8" : "\xE2\x96\xBE",
		xml_escape(shorten(title, 34)), xml_escape(shorten(detail, 48)), files_count, files_count == 1 ? "" : "s",
		added > 0 ? std::format("+{}", added) : std::string(), removed > 0 ? std::format("\xE2\x88\x92{}", removed) : std::string());
	const Rid row = Rwidget_create_from_xml(xml.c_str(), xml.size());
	if (row == R_INVALID_ID) return;
	Rwidget_add_child(ai_files_, row);
	ai_group_rows_ = folded ? R_INVALID_ID : new_group(ai_files_);
	if (const Rid toggle = Rwidget_find(row, "toggle"); toggle != R_INVALID_ID) {
		ai_bindings_.push_back({ this, kAiGroupToggle, root, 0 });
		Rbutton_set_clicked_callback(toggle, &AgentView::on_clicked, &ai_bindings_.back());
	}
	if (const Rid diff = Rwidget_find(row, "diff"); diff != R_INVALID_ID) {
		ai_bindings_.push_back({ this, kAiGroupDiff, root, 0 });
		Rbutton_set_clicked_callback(diff, &AgentView::on_clicked, &ai_bindings_.back());
	}
}

void AgentView::show_ai_all(const std::string& only_root) {
	if (!ai_ || ai_rows_.empty()) {
		app_.status("The agent has not changed a file in this session.");
		return;
	}
	const fs::path cwd = only_root.empty() ? session_->cwd() : fs::path(only_root);
	std::vector<std::pair<std::string, std::string>> files; // path, shown relative to cwd
	for (const AiRow& r : ai_rows_) {
		if (r.state == 'R') continue;
		if (!only_root.empty()) {
			if (path_in(fs::path(r.path), fs::path(only_root)).empty()) continue;
		}
		std::string rel = fs::path(r.path).lexically_relative(cwd).generic_string();
		if (rel.empty()) rel = r.path;
		files.emplace_back(r.path, rel);
	}
	const std::string key = "claude-ai:" + key_ + ":" + (only_root.empty() ? std::string("*") : only_root);
	const std::string title = only_root.empty() ? std::string("Δ Agent · this session") : "Δ Agent · " + fs::path(only_root).filename().string();
	std::weak_ptr<bool> alive = alive_;
	auto state = ai_;
	const std::string session = key_;
	run_async([this, alive, state, files, key, title, session, cwd] {
		auto text = std::make_shared<std::string>();
		{
			std::lock_guard lock(state->mutex);
			for (const auto& [path, shown] : files) {
				for (const AiFile& f : state->log.files()) {
					if (f.path != path && !files::same_path(fs::path(f.path), fs::path(path))) continue;
					const std::optional<std::string> disk = read_disk(fs::path(path));
					const AiBaseline base = ai_baseline(f, disk);
					*text += base.known ? baseline_diff(session, path, base, disk.has_value(), shown, false) : ai_steps_diff(f, shown);
				}
			}
		}
		post_ui([this, alive, text, key, title, cwd] {
			const auto a = alive.lock();
			if (!a || !*a) return;
			if (text->empty()) {
				app_.status("Everything is back as it was when the session started.");
				return;
			}
			app_.git().diffs().show(key, title, *text, cwd);
		});
	});
}

void AgentView::revert_ai(const std::string& path) {
	if (!ai_) return;
	const auto it = std::find_if(ai_rows_.begin(), ai_rows_.end(), [&](const AiRow& r) { return r.path == path; });
	if (it == ai_rows_.end() || it->state == '?' || it->state == 'R') return;
	const bool created = it->state == 'A';
	if (!confirm(app_.window(), "Revert file",
			created ? std::format("Delete {}? The agent created it in this session.", it->shown)
					: std::format("Put {} back as it was when the session started? Every change made to it since is lost (the agent's and any other).",
						  it->shown)))
		return;
	std::weak_ptr<bool> alive = alive_;
	auto state = ai_;
	run_async([this, alive, state, path] {
		std::string error;
		{
			std::lock_guard lock(state->mutex);
			for (const AiFile& f : state->log.files()) {
				if (f.path != path) continue;
				const AiBaseline base = ai_baseline(f, read_disk(fs::path(path)));
				if (!base.known) error = "the file changed outside the agent: its start is not known";
				else if (base.absent) {
					std::error_code ec;
					fs::remove(fs::path(path), ec);
					if (ec) error = ec.message();
				} else {
					std::error_code ec;
					fs::create_directories(fs::path(path).parent_path(), ec);
					if (!files::write(fs::path(path), base.text)) error = "cannot write the file";
				}
			}
		}
		post_ui([this, alive, path, error] {
			const auto a = alive.lock();
			if (!a || !*a) return;
			if (!error.empty()) app_.status("Cannot revert {}: {}", fs::path(path).filename().string(), error);
			else app_.status("Reverted {}", fs::path(path).filename().string());
			app_.docs().reload_changed();
			app_.git().refresh();
			refresh_changes();
		});
	});
}

} // namespace ed::session

namespace ed::session {

// the filter above AI CHANGES / GIT CHANGES: a part of the path, any case ("" every file)
bool AgentView::matches_filter(std::string_view path) const {
	if (filter_text_.empty()) return true;
	// a name ("editor"): the file's name only; with a '/' ("src/session"): the path
	if (filter_text_.find('/') == std::string::npos) {
		const size_t slash = path.find_last_of("/\\");
		if (slash != std::string_view::npos) path.remove_prefix(slash + 1);
	}
	std::string lower(path);
	std::transform(lower.begin(), lower.end(), lower.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
	return lower.find(filter_text_) != std::string::npos;
}

} // namespace ed::session

namespace ed::session {

bool AgentView::presence_animating(double now) const {
	return std::any_of(endings_.begin(), endings_.end(), [&](const Ending& e) { return e.until > now; });
}

// One row per active teammate, messenger style: its mascot (bobbing while it works),
// "Fixo · Running go test · 40s", "Maestro is waiting for Revi and Fixo", "◆ Lancha needs you".
// A teammate that just finished hops once (failed: shakes, red) and leaves.
void AgentView::update_presence(double now) {
	if (presence_box_ == R_INVALID_ID) return;
	Team& team = app_.team();
	const Activity& a = session_->conversation().activity();
	const team::Teammate& main = team.who(session_->agent());
	std::vector<team::Presence> rows = team::presence(a, team.members(), main, now);
	// who just finished: a short hop, and a word in a toast
	for (const team::Presence& p : team::ended(a, team.members(), main, running_before_)) {
		const bool failed_one = p.state == team::Presence::State::Failed;
		std::string what;
		for (const SideTask& t : a.tasks()) {
			if ((t.tool_use_id.empty() ? t.task_id : t.tool_use_id) == p.task) what = t.summary.empty() ? t.description : t.summary;
		}
		app_.toast().show_as(team.texture(p.who->mascot, p.who->color), failed_one ? Toast::Kind::Error : Toast::Kind::Info,
			shorten(std::format("{} {}{}", p.who->name, failed_one ? "failed" : "is done", what.empty() ? "" : ": " + what), 160));
		Ending e;
		e.mascot = p.who->mascot;
		e.color = p.who->color;
		e.name = p.who->name;
		e.text = p.text;
		e.task = p.task;
		e.what = what;
		e.failed = p.state == team::Presence::State::Failed;
		e.until = now + 1.4;
		endings_.push_back(std::move(e));
	}
	running_before_ = team::running_ids(a);
	std::erase_if(endings_, [&](const Ending& e) { return e.until <= now; });
	// the live bubbles at the end of the conversation (no strip of their own any more)
	set_visible(presence_box_, false);
	const bool shown = !rows.empty() || !endings_.empty();
	set_visible(activity_text_, false);
	set_visible(activity_spin_, false);
	live_rows_.clear();
	auto color_of = [](const std::string& hex) {
		const team::Rgb c = team::parse_hex(hex).value_or(team::Rgb{ 0.65f, 0.55f, 0.98f });
		return c;
	};
	auto strip_name = [](const std::string& text, const std::string& name) {
		if (text.starts_with(name + " is ")) return text.substr(name.size() + 4);
		if (text.starts_with(name + " ")) return text.substr(name.size() + 1);
		return text;
	};
	// ONE bubble per teammate: its own state, and under it the background tasks it runs (one line
	// each: what, its step, its time; a click opens the task's conversation)
	using S = team::Presence::State;
	using L = ChatView::LiveRow::State;
	auto bubble_of = [&](const team::Teammate& who) -> ChatView::LiveRow& {
		for (auto& r : live_rows_) {
			if (r.name == who.name && r.texture == team.texture(who.mascot, who.color)) return r;
		}
		ChatView::LiveRow r;
		r.texture = team.texture(who.mascot, who.color);
		r.name = who.name;
		const team::Rgb c = color_of(who.color);
		r.r = c.r;
		r.g = c.g;
		r.b = c.b;
		r.state = L::Working;
		live_rows_.push_back(std::move(r));
		return live_rows_.back();
	};
	auto task_of = [&](const std::string& key) -> const SideTask* {
		for (const SideTask& t : a.tasks()) {
			if (!key.empty() && (t.tool_use_id == key || t.task_id == key)) return &t;
		}
		return nullptr;
	};
	std::string main_waits; // the main one's "waiting for Revi"
	// the main session first (its bubble leads), then the tasks
	for (int pass = 0; pass < 2; ++pass) {
		for (const auto& p : rows) {
			if ((pass == 0) != p.task.empty()) continue;
			ChatView::LiveRow& r = bubble_of(*p.who);
			if (p.task.empty()) {
				r.main = true;
				r.state = p.state == S::Thinking ? L::Thinking : p.state == S::Writing ? L::Writing : p.state == S::WaitingYou ? L::WaitingYou
					: p.state == S::Failed ? L::Failed : L::Working;
				std::string text = strip_name(p.text, p.who->name);
				if (p.state == S::Thinking || p.state == S::Writing) {
					const size_t dots = text.find("\xE2\x80\xA6");
					if (dots != std::string::npos) text.replace(dots, 3, std::string(static_cast<size_t>(spin_ % 3 + 1), '.'));
				}
				// "waiting for its background work": the lines under it say it better (when it has any:
				// a teammate's delegated work is in that teammate's bubble, so it keeps its words)
				if (p.state == S::WaitingOthers) {
					main_waits = text;
					text.clear();
				}
				// the step with its icon: "🛠 running cmake", "📖 reading x.cpp", "🔎 searching", "✏️ editing x.cpp"
				static const std::pair<const char*, const char*> kSteps[] = { { "Running ", "\xF0\x9F\x9B\xA0 running " },
					{ "Reading ", "\xF0\x9F\x93\x96 reading " }, { "Searching", "\xF0\x9F\x94\x8E searching" },
					{ "Editing ", "\xE2\x9C\x8F\xEF\xB8\x8F editing " }, { "Writing ", "\xE2\x9C\x8F\xEF\xB8\x8F writing " },
					{ "Fetching ", "\xF0\x9F\x8C\x90 fetching " }, { "Starting an agent", "\xF0\x9F\x93\xA3 handing off" } };
				for (const auto& [from, to] : kSteps) {
					if (text.starts_with(from)) {
						text = to + text.substr(std::string_view(from).size());
						break;
					}
				}
				r.line = shorten(compact_step(text), 120);
				if (p.state != S::WaitingYou) r.bob = (spin_ % 4 == 1 || spin_ % 4 == 2) ? 2.0f : 0.0f;
				continue;
			}
			ChatView::LiveRow::Sub sub;
			sub.key = p.task;
			sub.status = p.state == S::WaitingYou ? 4 : 1;
			const SideTask* t = task_of(p.task);
			// a delegated teammate's prompts (shown here for its session) go inside this bubble
			r.prompt_keys.push_back(p.task);
			if (t) {
				if (!t->task_id.empty()) r.prompt_keys.push_back(t->task_id);
				if (!t->agent_id.empty()) r.prompt_keys.push_back(t->agent_id);
			}
			// a running task with a task id can be stopped alone (Claude Code's stop_task; else asked of the model)
			sub.stoppable = t && t->state == SideTask::State::Running && (!t->task_id.empty() || !t->tool_use_id.empty());
			if (sub.stoppable) {
				const auto st = stopping_.find(t->tool_use_id.empty() ? t->task_id : t->tool_use_id);
				sub.stopping = st != stopping_.end() && now - st->second < 30.0;
			}
			// the pipeline it waits on: its card in the bubble (a task that only says so, "Wait for the
			// pipeline", is linked by its words: the newest pipeline watched in the session's repository)
			if (t && !t->tool_use_id.empty() && !app_.ci().linked(t->tool_use_id) && link_asked_.insert(t->tool_use_id).second)
				app_.ci().link(t->tool_use_id, "", t->command, t->description, session_->cwd().string(), p.who->name, p.who->emoji,
					team.texture(p.who->mascot, p.who->color), team.mascot_png(*p.who));
			if (auto card = app_.ci().card(p.task)) {
				const bool seen = std::any_of(r.cards.begin(), r.cards.end(), [&](const ci::Card& x) {
					return x.key == card->key || (card->g.id && x.g.id == card->g.id && x.repo == card->repo);
				});
				if (!seen) r.cards.push_back(std::move(*card));
			}
			const std::string what = t ? (t->description.empty() ? t->command : t->description) : std::string();
			const std::string step = t ? Activity::describe(*t, now) : strip_name(p.text, p.who->name);
			sub.text = shorten(compact_step(what.empty() ? step : what + " \xE2\x80\x94 " + step), 140);
			r.subs.push_back(std::move(sub));
			if (r.state != L::WaitingYou && p.state == S::WaitingYou) r.state = L::WaitingYou;
			r.bob = (spin_ % 4 == 1 || spin_ % 4 == 2) ? 2.0f : 0.0f;
		}
	}
	// tasks that just ended: their line ticks (or crosses) for a moment in their teammate's bubble
	for (const auto& e : endings_) {
		const team::Teammate* who = nullptr;
		for (const auto& m : team.members()) {
			if (m.name == e.name) who = &m;
		}
		ChatView::LiveRow::Sub sub;
		sub.key = e.task;
		sub.status = e.failed ? 3 : 2;
		sub.text = shorten(e.what.empty() ? strip_name(e.text, e.name) : e.what, 140);
		if (who) {
			ChatView::LiveRow& r = bubble_of(*who);
			r.subs.push_back(std::move(sub));
			if (!e.failed && (e.until - now) > 1.0) r.bob = 4.0f; // a hop
			continue;
		}
		ChatView::LiveRow r;
		const team::Rgb c = color_of(e.color);
		r.texture = team.texture(e.mascot, e.color);
		r.name = e.name;
		r.r = c.r;
		r.g = c.g;
		r.b = c.b;
		r.state = e.failed ? L::Failed : L::Done;
		r.subs.push_back(std::move(sub));
		live_rows_.push_back(std::move(r));
	}
	// a bubble with only its tasks: "waiting for 2 tasks" (the main one) or "working on 2 tasks"
	for (auto& r : live_rows_) {
		if (!r.line.empty()) continue;
		const size_t running = static_cast<size_t>(std::count_if(r.subs.begin(), r.subs.end(), [](const auto& x) { return x.status == 1 || x.status == 4; }));
		if (r.main && running == 0 && !main_waits.empty()) r.line = shorten(main_waits, 120); // its teammates' bubbles say the rest
		else if (running > 1 || r.main) r.line = std::format("{} {} task{}", r.main || running > 1 ? "waiting for" : "working on", running, running == 1 ? "" : "s");
		else if (running == 1) {
			// one task: its line is the bubble's line
			for (auto it = r.subs.begin(); it != r.subs.end(); ++it) {
				if (it->status != 1 && it->status != 4) continue;
				r.line = it->text;
				r.line_key = it->key;
				r.line_stoppable = it->stoppable;
				r.line_stopping = it->stopping;
				r.subs.erase(it);
				break;
			}
		} else if (!r.subs.empty()) r.line = r.state == L::Failed ? "failed" : "done";
	}
	// the plan: a checklist in the main bubble while it has steps to do
	if (!a.plan().empty() && a.plan_done() < a.plan().size()) {
		auto it = std::find_if(live_rows_.begin(), live_rows_.end(), [](const ChatView::LiveRow& r) { return r.main; });
		if (it == live_rows_.end()) {
			ChatView::LiveRow r;
			const team::Rgb c = color_of(main.color);
			r.texture = team.texture(main.mascot, main.color);
			r.name = main.name;
			r.r = c.r;
			r.g = c.g;
			r.b = c.b;
			r.main = true;
			r.line = "plan";
			live_rows_.insert(live_rows_.begin(), std::move(r));
			it = live_rows_.begin();
		}
		const PlanItem* current = a.plan_current();
		it->plan_title = std::format("plan {}/{}", a.plan_done(), a.plan().size());
		// a bubble that is only the plan: its title is its line
		if (it->line.empty() || it->line == "plan") {
			it->line = it->plan_title;
			it->plan_title.clear();
		}
		for (const PlanItem& p : a.plan()) {
			ChatView::LiveRow::Step st;
			const bool doing = p.status == PlanItem::Status::InProgress;
			st.status = p.status == PlanItem::Status::Completed ? 2 : doing ? 1 : 0;
			st.text = shorten(doing && !p.active_form.empty() ? p.active_form : p.subject, 90);
			if (doing && &p == current && p.since > 0.0) st.text += " \xC2\xB7 " + Activity::elapsed(now - p.since);
			it->plan.push_back(std::move(st));
		}
	}
	if (const std::string notice = stall_notice(); !notice.empty()) {
		auto it = std::find_if(live_rows_.begin(), live_rows_.end(), [](const ChatView::LiveRow& r) { return r.main; });
		if (it == live_rows_.end()) it = live_rows_.begin();
		if (it != live_rows_.end()) it->notice = notice;
	}
	// a usage limit: the main bubble says when it goes on, with Resume now / Don't resume / Edit message
	if (pause_) {
		auto it = std::find_if(live_rows_.begin(), live_rows_.end(), [](const ChatView::LiveRow& r) { return r.main; });
		if (it == live_rows_.end()) {
			ChatView::LiveRow r;
			const team::Rgb c = color_of(main.color);
			r.texture = team.texture(main.mascot, main.color);
			r.name = main.name;
			r.r = c.r;
			r.g = c.g;
			r.b = c.b;
			r.main = true;
			live_rows_.insert(live_rows_.begin(), std::move(r));
			it = live_rows_.begin();
		}
		const int64_t wall = static_cast<int64_t>(power::wall_now());
		const LimitPause& p = *pause_;
		it->state = L::WaitingYou;
		it->line = std::format("paused \xC2\xB7 {} hit at {}", describe_kind(p.limit.kind), clock_label(p.since, wall));
		if (!p.interrupted.empty()) it->line += std::format(" \xC2\xB7 {} task{} interrupted", p.interrupted.size(), p.interrupted.size() == 1 ? "" : "s");
		it->notice_icon = "\xE2\x8F\xB8"; // ⏸
		if (p.resume_at > 0)
			it->notice = std::format("Usage limit reached \xE2\x80\x94 resumes automatically at {} (in {})", clock_label(p.resume_at, wall),
				until_label(p.resume_at - wall));
		else if (p.limit.resets_at > 0)
			it->notice = std::format("Usage limit reached \xE2\x80\x94 resets at {} (in {}) \xC2\xB7 auto-resume off", clock_label(p.limit.resets_at, wall),
				until_label(p.limit.resets_at - wall));
		else
			it->notice = "Usage limit reached \xE2\x80\x94 auto-resume off";
		it->actions.clear();
		it->actions.push_back({ "limit:edit", "Edit message", false, false });
		if (p.resume_at > 0) it->actions.push_back({ "limit:cancel", "Don't resume", true, false });
		it->actions.push_back({ "limit:resume", "Resume now", false, true });
	}
	add_mcp_notice(); // "🔑 sentry needs sign-in · Authenticate"
	for (auto& r : live_rows_) r.frame = spin_;
	if (chat_) chat_->refresh();
	(void)shown;
	// the sidebar's TEAM follows the session in front
	if (app_.sessions().focus_view() == this) {
		std::vector<PresenceLine> lines;
		for (const auto& p : rows) lines.push_back({ p.who->id, p.who->mascot, p.who->color, p.text, static_cast<int>(p.state) });
		// paused by a usage limit: its row says until when (state 7: paused)
		if (pause_) {
			std::erase_if(lines, [&](const PresenceLine& l) { return l.id == main.id; });
			lines.insert(lines.begin(), { main.id, main.mascot, main.color, paused_label(), 7 });
		}
		team.show_presence(lines, spin_);
	}
}

} // namespace ed::session

namespace ed::session {

// Claude's plan (TodoWrite / TaskCreate) as a checklist in a bubble of the main teammate, under
// the conversation while the plan has steps to do; gone once every step is done.
void AgentView::update_plan_bubble(double) {
	// the plan lives in the main teammate's live bubble in the chat now: no box of its own
	if (plan_chat_ != R_INVALID_ID) set_visible(plan_chat_, false);
}

} // namespace ed::session

namespace ed::session {

void AgentView::insert_into_composer(const std::string& text) {
	if (composer_ == R_INVALID_ID || !Rwidget_is_valid(composer_)) return;
	show();
	Rtext_editor_insert_text(composer_, text.c_str());
	focus_composer();
}

bool AgentView::jump_to_block(int block, const std::string& start) {
	if (!chat_ || block < 0) return false;
	const std::string text = chat_->block_text(static_cast<size_t>(block));
	if (!start.empty() && !text.starts_with(start)) return false;
	show();
	return chat_->scroll_to_block(static_cast<size_t>(block));
}

std::string AgentView::block_text(int block) const { return chat_ && block >= 0 ? chat_->block_text(static_cast<size_t>(block)) : std::string(); }

std::string AgentView::chat_selection() const { return chat_ && chat_->has_selection() ? chat_->selected_text() : std::string(); }

void AgentView::set_clip_count(size_t n) {
	if (clips_button_ == R_INVALID_ID || !Rwidget_is_valid(clips_button_)) return;
	const std::string label = n == 0 ? std::string("\xF0\x9F\x93\x8C") : std::format("\xF0\x9F\x93\x8C {}", n);
	Rbutton_set_text(clips_button_, label.c_str());
}

} // namespace ed::session

namespace ed::session {

const std::vector<hub::SkillFile>& AgentView::skill_index() {
	const double now = Activity::now();
	if (skill_index_at_ >= 0.0 && now - skill_index_at_ < 15.0) return skill_index_;
	std::vector<fs::path> roots;
	for (const WorkspaceRoot& r : app_.workspace().roots().list()) roots.push_back(r.path);
	if (!session_->cwd().empty() && std::find(roots.begin(), roots.end(), session_->cwd()) == roots.end()) roots.push_back(session_->cwd());
	// the session's engine's skills: Claude Code's (its folders, plugins, the editor's), another
	// engine's as its Setup reads them (Codex's $CODEX_HOME/skills, Antigravity's ...)
	const std::string engine_id = engine::record_engine(session_->engine_id());
	if (engine_id == "claude") {
		skill_index_ = hub::all_skills(team::claude_dir(files::home()), roots, Hub::editor_skills_dir());
	} else {
		skill_index_.clear();
		const engine::SetupContext ctx = engine::default_context(roots, Hub::editor_skills_dir());
		for (const engine::SetupItem& item : engine::setup_of(engine_id)->skills(ctx)) {
			hub::SkillFile f;
			f.name = item.name;
			f.description = item.description;
			// its scope as the chip says it: the user's, a project's, the editor's (another name: its plugin)
			f.source = item.scope == "global" ? std::string("user") : item.scope;
			f.dir = item.file;
			skill_index_.push_back(std::move(f));
		}
	}
	skill_index_at_ = now;
	return skill_index_;
}

void AgentView::open_skill(size_t block) {
	const Conversation& c = session_->conversation();
	if (block >= c.size() || c.blocks()[block].kind != Block::Kind::Skill) return;
	const Block& b = c.blocks()[block];
	skill_index_at_ = -1.0; // read again: the sheet shows the files as they are now
	SkillDetails d = skill_details(b, skill_index(), skills_home(session_->engine_id()), Hub::editor_skills_dir());
	if (!b.agent.empty()) {
		const team::Teammate* who = app_.team().find(b.agent);
		d.agent = who ? who->name + " (" + b.agent + ")" : b.agent;
	}
	if (!skill_sheet_) skill_sheet_ = std::make_unique<SkillSheet>(app_);
	skill_sheet_->open(std::move(d));
}

void AgentView::open_first_skill() {
	const Conversation& c = session_->conversation();
	for (size_t i = 0; i < c.size(); ++i) {
		if (c.blocks()[i].kind != Block::Kind::Skill) continue;
		open_skill(i);
		if (skill_sheet_) std::fprintf(stderr, "%s", skill_sheet_->test_dump().c_str());
		return;
	}
}

void AgentView::test_find(const std::string& text) {
	for (int i = 0; i < chat_->find_line_count(); ++i) {
		const size_t at = chat_->find_line(i).find(text);
		if (at == std::string_view::npos) continue;
		chat_->find_select({ i, static_cast<int>(at) }, { i, static_cast<int>(at + text.size()) });
		chat_->set_find_highlights({ FindMatch{ i, static_cast<int>(at), static_cast<int>(text.size()) } });
		std::fprintf(stderr, "chatfind: \"%s\" at line %d\n", text.c_str(), i);
		return;
	}
	std::fprintf(stderr, "chatfind: \"%s\" not found\n", text.c_str());
}

void AgentView::open_first_agent() {
	for (const SideTask& t : session_->conversation().activity().tasks()) {
		if (t.kind != SideTask::Kind::Agent) continue;
		open_task(t.tool_use_id.empty() ? t.task_id : t.tool_use_id);
		return;
	}
}

} // namespace ed::session

namespace ed::session {

void AgentView::set_zen(bool on) {
	if (!valid()) return;
	const Rid split = find_widget(root_, "agent.split");
	if (split == R_INVALID_ID || Rwidget_get_child_count(split) < 2) return;
	set_visible(Rwidget_get_child(split, Rwidget_get_child_count(split) - 1), !on);
}

} // namespace ed::session

namespace ed::session {

// the past sessions of the engine this session runs on
const engine::HistoryProvider& AgentView::history() const { return engine::Registry::get().engine(session_->engine_id()).history(); }

} // namespace ed::session

namespace ed::session {

// "Claude: Diagnose Changes": what GIT CHANGES saw and decided, step by step, in a text file the
// user can send (<config>/logs/changes-diagnose.txt). The same inputs as refresh_changes.
void AgentView::diagnose_changes() {
	ChangesDiagnosis d;
	const SessionRecord* record = host_.record ? host_.record(key_) : nullptr;
	d.session = key_;
	d.cwd = files::generic(session_->cwd());
	d.started = record ? record->started : 0;
	d.base_rev = base();
	d.home = files::generic(files::home());
	d.transcript = files::generic(transcript_path());
	if (!d.transcript.empty()) {
		const fs::path dir = history().subagents_dir(fs::path(d.transcript));
		std::error_code error;
		for (fs::directory_iterator it(dir, error), end; !error && it != end; it.increment(error)) d.subagent_transcripts.push_back(files::generic(it->path()));
	}
	const fs::path cwd = session_->cwd(), home = files::home();
	auto add = [&](const std::string& raw, bool is_dir, const char* why) {
		ChangesDiagnosis::Touched t;
		t.raw = raw;
		t.normalized = files::generic(normalize_tool_path(raw, cwd, home));
		t.is_dir = is_dir;
		t.why = why;
		d.touched.push_back(std::move(t));
	};
	for (const auto& [path, n] : session_->conversation().edited()) add(path, false, "edited by the session");
	for (const std::string& dir : session_->conversation().touched_dirs()) add(dir, true, "commands of the session ran there");
	for (const std::string& path : ai_touched_files_) add(path, false, "edited by an agent");
	for (const std::string& dir : ai_touched_dirs_) add(dir, true, "an agent's commands ran there");
	for (const ChangeGroup& g : groups_) {
		ChangesDiagnosis::Group dg;
		dg.root = files::generic(g.root);
		dg.own = g.own;
		dg.base = g.base;
		dg.base_label = g.base_label;
		dg.branch = g.branch;
		dg.files = g.files.size();
		dg.error = g.error;
		d.groups.push_back(std::move(dg));
	}
	d.show_all = show_all_places();
	d.places_all = places_all_;
	d.selected_place = files::generic(selected_place_);
	d.selected_outside = selected_outside_;
	d.scope_filter = scope_filter_.size();
	d.hide_tests = hide_tests();
	d.filter_text = filter_text_;
	app_.status("Diagnosing the changes...");
	std::weak_ptr<bool> alive = alive_;
	run_async([this, alive, d]() mutable {
		// each touched path: what git says its repository is, and the place decision
		for (auto& t : d.touched) {
			fs::path dir = fs::path(t.normalized);
			std::error_code error;
			if (!t.is_dir) dir = dir.parent_path();
			while (!dir.empty() && !fs::is_directory(dir, error) && dir != dir.parent_path()) dir = dir.parent_path();
			const ProcessResult top = Process::run({ "git", "rev-parse", "--show-toplevel" }, dir);
			t.toplevel = trimmed(top.out);
			t.toplevel_err = trimmed(top.err);
			t.toplevel_exit = top.started ? top.exit_code : -1;
			t.place = files::generic(place_of_dir(dir, fs::path(d.home)));
		}
		for (auto& g : d.groups) {
			if (g.root.empty()) continue;
			const ProcessResult st = Process::run({ "git", "status", "--porcelain=v1" }, fs::path(g.root));
			g.status_lines = static_cast<int>(std::count(st.out.begin(), st.out.end(), '\n'));
			g.status_err = trimmed(st.err);
			g.status_exit = st.started ? st.exit_code : -1;
		}
		const std::string text = diagnosis_report(d);
		const fs::path file = files::config_dir() / "logs" / "changes-diagnose.txt";
		std::error_code error;
		fs::create_directories(file.parent_path(), error);
		files::write(file, text);
		post_ui([this, alive, file] {
			const auto a = alive.lock();
			if (!a || !*a) return;
			app_.docs().open(file);
			app_.status("Changes diagnosis written to {}: send it along with the problem.", files::generic(file));
		});
	});
}

} // namespace ed::session

namespace ed::session {

// The computer kept awake while this session works (any session busy holds it: core/power)
void AgentView::report_busy(bool busy) {
	if (busy == busy_reported_) return;
	busy_reported_ = busy;
	power::set_busy(key_, busy);
	sleep_.reset();
	if (!busy) woke_at_ = 0.0;
}

// "no activity for 12m · may be stalled": a turn (or an agent it waits on) that says nothing for
// [ai] stall_minutes. A background command alone says nothing while it runs: not a stall. After a
// sleep, a minute for the stream to come back before it is called stalled.
std::string AgentView::stall_notice() const {
	if (!busy_reported_ || nudge_pending_) return {};
	const Activity& a = session_->conversation().activity();
	if (a.phase() == Activity::Phase::Permission) return {}; // waiting for the user
	bool talks = a.phase() != Activity::Phase::Idle;
	for (const SideTask& t : a.tasks()) {
		if (t.state == SideTask::State::Running && t.kind == SideTask::Kind::Agent) talks = true;
	}
	if (!talks) return {};
	const int minutes = app_.config().ai_stall_minutes;
	const double now = power::wall_now();
	double since = session_->last_event();
	if (since <= 0.0) return {};
	if (woke_at_ > 0.0) {
		if (now - woke_at_ < 60.0) return {};
		// slept: stalled once it stays silent a minute after waking
		if (since < woke_at_) return std::format("no activity since the computer woke up {} ago \xC2\xB7 may be stalled", Activity::elapsed(now - woke_at_));
	}
	if (!power::stalled(now - since, minutes)) return {};
	return std::format("no activity for {} \xC2\xB7 may be stalled", Activity::elapsed(now - since));
}

// Resume: the stalled turn is interrupted, then told to go on (the process restarted, resuming
// the session, when the interrupt is not answered)
void AgentView::resume_stalled() {
	const bool turn = session_->state() == AgentSession::State::Working || session_->state() == AgentSession::State::Waiting;
	if (!turn) {
		session_->send(kNudge);
		app_.status("Asked the agent to go on");
		return;
	}
	nudge_pending_ = true;
	session_->interrupt();
	app_.status("Interrupting the stalled turn, then asking the agent to go on...");
	std::weak_ptr<bool> alive = alive_;
	nudge_timer_.start(20.0, false, [this, alive] {
		if (const auto a = alive.lock(); !a || !*a || !nudge_pending_) return;
		// no answer to the interrupt: the process is stopped, the session resumed with the nudge
		session_->stop();
		nudge_timer_.start(3.0, false, [this, alive] {
			if (const auto a = alive.lock(); !a || !*a || !nudge_pending_) return;
			nudge_pending_ = false;
			session_->conversation().add_notice("The stalled process was stopped; the session goes on from where it was");
			session_->send(kNudge);
		});
	});
}

void AgentView::stop_stalled() {
	nudge_pending_ = false;
	nudge_timer_.cancel();
	if (session_->state() == AgentSession::State::Working || session_->state() == AgentSession::State::Waiting) session_->interrupt();
	else session_->stop(); // only its background work: the process (and what it runs) ends
}

// ---------------------------------------------------------------------------
//  A usage limit: paused, then resumed once it resets (session/usage_limit)
// ---------------------------------------------------------------------------

std::string AgentView::activity_summary() const {
	if (pause_) return paused_label();
	return session_->conversation().activity().summary();
}

std::string AgentView::paused_label() const {
	if (!pause_) return {};
	const int64_t now = static_cast<int64_t>(power::wall_now());
	if (pause_->resume_at > 0) return "paused until " + clock_label(pause_->resume_at, now);
	return "paused \xC2\xB7 " + describe_kind(pause_->limit.kind);
}

std::string AgentView::resume_text() const {
	if (!pause_) return {};
	const std::string& base = pause_->custom.empty() ? app_.config().ai_resume_message : pause_->custom;
	return resume_message(base, pause_->interrupted, pause_->last_request);
}

void AgentView::on_usage_limit(const UsageLimit& limit) {
	const int64_t now = static_cast<int64_t>(power::wall_now());
	if (pause_) {
		// the same limit again (the process ended after its result): a better reset, nothing more
		if (limit.exact && !pause_->limit.exact && limit.resets_at > 0) {
			pause_->limit.resets_at = limit.resets_at;
			pause_->limit.exact = true;
		}
		update_activity();
		return;
	}
	// a resume that hit the limit again: another attempt (a backoff when the reset is unknown)
	size_t last_user = static_cast<size_t>(-1);
	const auto& blocks = session_->conversation().blocks();
	for (size_t i = blocks.size(); i-- > 0;) {
		if (blocks[i].kind == Block::Kind::User) {
			last_user = i;
			break;
		}
	}
	const bool again = resume_block_ != static_cast<size_t>(-1) && last_user == resume_block_;
	limit_attempt_ = again ? limit_attempt_ + 1 : 0;
	if (!again) last_request_ = session_->last_request();
	constexpr int kMaxAttempts = 8;
	LimitPause p;
	p.limit = limit;
	p.since = now;
	p.attempt = limit_attempt_;
	p.interrupted = session_->running_tasks();
	p.last_request = last_request_;
	// never by itself when the user stopped it, or turned it off
	p.auto_resume = app_.config().ai_auto_resume && !session_->stopped_by_user() && limit_attempt_ < kMaxAttempts;
	if (p.auto_resume) {
		const uint32_t seed = static_cast<uint32_t>(std::hash<std::string>{}(key_) ^ static_cast<size_t>(now));
		if (const auto quick = resume_override()) p.resume_at = now + *quick;
		else p.resume_at = resume_time(limit, now, limit_attempt_, seed);
	}
	pause_ = std::move(p);
	const LimitPause& q = *pause_;
	std::string note = std::format("\xE2\x8F\xB8 {} reached", describe_kind(limit.kind));
	if (limit.resets_at > 0) note += " \xC2\xB7 resets " + clock_label(limit.resets_at, now);
	if (q.resume_at > 0) note += " \xC2\xB7 resumes automatically at " + clock_label(q.resume_at, now);
	else if (limit_attempt_ >= kMaxAttempts) note += std::format(" \xC2\xB7 still limited after {} resumes: resume it yourself", kMaxAttempts);
	else note += " \xC2\xB7 auto-resume off";
	session_->conversation().add_notice(note);
	arm_limit_timer();
	// the countdown on the card: once a minute (the resume itself waits on one timer)
	limit_tick_.start(60.0, true, [this, alive = std::weak_ptr<bool>(alive_)] {
		if (const auto a = alive.lock(); a && *a && pause_) update_activity();
	});
	if (chat_) chat_->refresh();
	update_activity();
	power::release_idle(); // waiting for the reset keeps nothing awake (other sessions at work still do)
	update_tab_title();
	if (host_.changed) host_.changed(key_);
	if (host_.attention) host_.attention(key_);
	app_.status("The agent hit its {}: {}", describe_kind(limit.kind), paused_label());
}

void AgentView::arm_limit_timer() {
	if (!pause_ || pause_->resume_at <= 0) {
		limit_timer_.cancel();
		return;
	}
	double wait = static_cast<double>(pause_->resume_at) - power::wall_now();
	// a timer may not count the time asleep: without wake events, it looks at the wall clock again
	// every quarter of an hour
	if (!power::has_wake_events()) wait = std::min(wait, 900.0);
	limit_timer_.start(std::max(0.25, wait), false, [this, alive = std::weak_ptr<bool>(alive_)] {
		if (const auto a = alive.lock(); !a || !*a || !pause_ || pause_->resume_at <= 0) return;
		if (power::wall_now() + 0.5 < static_cast<double>(pause_->resume_at)) {
			arm_limit_timer();
			return;
		}
		resume_after_limit(true);
	});
}

void AgentView::resume_after_limit(bool automatic) {
	if (!pause_) return;
	if (automatic && (!pause_->auto_resume || pause_->resume_at <= 0)) return;
	if (automatic && session_->stopped_by_user()) {
		// stopped by the user meanwhile: it waits for them
		pause_->auto_resume = false;
		pause_->resume_at = 0;
		limit_timer_.cancel();
		update_activity();
		return;
	}
	// a session on a remote whose connection went away while it waited (hours: a laptop slept):
	// connect again first, then resume there (the process is spawned on that host again)
	if (const std::optional<remote::Split> at = remote::split_path(session_->cwd())) {
		const std::shared_ptr<remote::Host> host = remote::host_by_key(at->target.key());
		if (!host || !host->connected()) {
			if (reconnecting_for_resume_ && automatic) return; // already connecting (a manual resume tries again)
			reconnecting_for_resume_ = true;
			app_.status("AI: connecting to {} to resume the session\xE2\x80\xA6", at->target.label());
			app_.remote().connect(at->target, [this, alive = std::weak_ptr<bool>(alive_), automatic] {
				const auto a = alive.lock();
				if (!a || !*a) return;
				reconnecting_for_resume_ = false;
				resume_after_limit(automatic);
			});
			return;
		}
	}
	const std::string message = resume_text();
	pause_.reset();
	limit_timer_.cancel();
	limit_tick_.cancel();
	if (!session_->send(message)) {
		update_activity();
		return;
	}
	const auto& blocks = session_->conversation().blocks();
	for (size_t i = blocks.size(); i-- > 0;) {
		if (blocks[i].kind == Block::Kind::User) {
			resume_block_ = i;
			break;
		}
	}
	if (chat_) chat_->scroll_to_bottom();
	update_activity();
	update_tab_title();
	sync_record();
	if (host_.changed) host_.changed(key_);
	if (automatic) app_.sessions().notify_resumed(key_);
	else app_.status("Resumed after the usage limit");
}

void AgentView::cancel_auto_resume(bool quiet) {
	if (!pause_) return;
	pause_.reset();
	limit_timer_.cancel();
	limit_tick_.cancel();
	if (!quiet) {
		session_->conversation().add_notice("Auto-resume cancelled: send a message to go on when the limit has reset");
		app_.status("Auto-resume cancelled");
	}
	if (chat_) chat_->refresh();
	update_activity();
	update_tab_title();
	if (host_.changed) host_.changed(key_);
}

void AgentView::edit_resume_message() {
	if (!pause_) return;
	// the words only: what was in progress (interrupted tasks, the last request) still follows them
	const std::string current = !pause_->custom.empty() ? pause_->custom
		: !app_.config().ai_resume_message.empty() ? app_.config().ai_resume_message
												  : std::string(kResumeMessage);
	const auto edited = prompt_text(app_.window(), "Message sent on resume",
		"What the agent is told when the usage limit resets (what was in progress is added after it)", current);
	if (!edited || !pause_) return;
	std::string text = trim(*edited);
	pause_->custom = text.empty() ? std::string() : text;
	app_.status(text.empty() ? "Resume message: the default one." : "Resume message changed for this session.");
}

} // namespace ed::session

namespace ed::session {

void AgentView::set_flow_button(bool on) {
	if (root_ == R_INVALID_ID) return;
	set_visible(find_widget(root_, "agent.flow"), on);
}

} // namespace ed::session
