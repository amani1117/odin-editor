#include "session/sessions.hpp"
#include "workspace/workspaces_panel.hpp"
#include "assistant/assistant_model.hpp"
#include "core/power.hpp"
#include "core/brand.hpp"
#include "engine/engine.hpp"
#include "engine/engine_quick.hpp"
#include "engine/engine_switcher.hpp"
#include "team/team.hpp"
#include "core/toast.hpp"

#include "session/handoff.hpp"
#include "session/inline_rename.hpp"
#include "session/session_index.hpp"
#include "session/session_workspace.hpp"

#include "app/clone_sheet.hpp"
#include "app/editor_app.hpp"
#include "app/editor_bridge.hpp"
#include "app/layout.hpp"
#include "app/status_bar.hpp"
#include "core/command_registry.hpp"
#include "core/files.hpp"
#include "core/json.hpp"
#include "core/process.hpp"
#include "core/profile.hpp"
#include "core/ui_kit.hpp"
#include "editor/document_manager.hpp"
#include "git/git.hpp"
#include "panels/claude_integration.hpp"
#include "terminal/terminal_panel.hpp"
#include "remote/host.hpp"
#include "remote/remote_ui.hpp"
#include "workspace/workspace.hpp"
#include "workspace/explorer.hpp"

#include <algorithm>
#include <chrono>
#include <format>
#include <set>

namespace ed {

using session::SessionRecord;
using session::Status;

namespace {

int64_t now_seconds() {
	return std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count();
}

std::string ago(int64_t when) {
	const int64_t d = now_seconds() - when;
	if (when <= 0) return "";
	if (d < 60) return "just now";
	if (d < 3600) return std::format("{}m ago", d / 60);
	if (d < 86400) return std::format("{}h ago", d / 3600);
	return std::format("{}d ago", d / 86400);
}

std::string xml_escape(std::string_view text) {
	std::string out;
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

} // namespace

Sessions::Sessions(EditorApp& app) : Module(app) {}
Sessions::~Sessions() = default;

// ---------------------------------------------------------------------------
//  Setup
// ---------------------------------------------------------------------------

void Sessions::init() {
	dir_ = files::config_dir() / "claude";
	records_ = session::load_records(dir_ / "sessions.tsv");
	approvals_ = std::make_unique<session::Approvals>(app_);
	// the search scope changed: the open sessions' extra folders and workspace map follow (the next start
	// of the engine, the first turn of one not started yet)
	app_.workspace().on_scope_changed([this, alive = std::weak_ptr<bool>(alive_)] {
		const auto a = alive.lock();
		if (!a || !*a) return;
		std::vector<std::string> keys;
		for (const auto& v : views_)
			if (v && v->valid()) keys.push_back(v->key());
		for (const std::string& k : keys) apply_scope(k);
		warm_scope_details(); // the map's lines read now, before the next session starts
	});
	// the usage log's title and origin of a session (session/usage_log)
	session::AgentSession::set_usage_describer([this](const session::AgentSession& s, std::string& title, std::string& origin) {
		if (const SessionRecord* r = record(s.key()); r && !r->title.empty()) title = r->title;
		if (assistant::is_assistant_key(s.key())) origin = "assistant";
		else if (const auto it = origins_.find(s.key()); it != origins_.end()) origin = it->second;
		else origin = is_background(s.key()) ? "background" : "chat";
	});
	build_panel();

	auto& c = app_.commands();
	c.add("claude.toggle", "AI: Show Agent", "Mod+Alt+J", [this] { toggle(); });
	// in the folder of the current file (several roots: its root), else the first one
	// where it runs is asked (recent repositories / worktrees); the session becomes the context
	// one way in for every engine: a new session runs on the default one ([ai] engine), never chosen per command
	// in the active workspace's folders when it has them (no question asked); a window without a folder asks where
	c.add("claude.new", "AI: New Session (in this workspace)", "", [this] { choose_new_session(); });
	// the primary way in: a workspace is an AI session, a new one on the default engine in a folder
	// or one of any engine's to resume (one sheet: session/resume_picker, Workspace mode)
	// WORKSPACES: another workspace in this window (its folder, a first AI session), switched to
	c.add("workspace.new", "New Workspace\xE2\x80\xA6 (its folder and a first AI session, in this window)", "", [this] { show_start_screen(); });
	session::BuildLog::set_patterns(app_.config().build_patterns);
	builds_ = std::make_unique<session::BuildCenter>(app_, [this] {
		std::vector<session::BuildCenter::Source> out;
		for (const auto& v : views_) {
			if (!v || !v->valid()) continue;
			session::BuildCenter::Source s;
			s.key = v->key();
			s.title = session_title(v->key());
			s.conversation = &v->session().conversation();
			s.cwd = files::generic(v->session().cwd());
			if (const fs::path t = v->transcript_path(); !t.empty()) s.subagents = t.parent_path() / t.stem() / "subagents";
			out.push_back(std::move(s));
		}
		return out;
	});
	// the builds and tests Claude runs (go build / test, mvn, gradle...): the session in front first
	c.add("builds.show", "Builds... (the agent's builds and tests)", "Mod+Shift+B", [this] {
		const session::AgentView* front = nullptr;
		for (const auto& v : views_) {
			if (v && v->valid() && v->key() == context_key_) front = v.get();
		}
		builds_->open(front ? front->key() : std::string());
	});
	// session clips: what was kept of a session (a scenario, a command, an id), copied in one click
	c.add("claude.clips", "Session Clips...", "Mod+Shift+Y", [this] {
		const session::AgentView* v = focus_view();
		show_clips(v ? v->key() : context_key_);
	});
	c.add("claude.clip_selection", "Save Selection to Session Clips", "Mod+Alt+C", [this] { save_selection_clip(); });
	c.add("claude.changes", "AI: Show / Hide the Session's Changes (AI / GIT CHANGES)", "Mod+Alt+K", [this] {
		if (session::AgentView* v = focus_view()) v->toggle_changes();
	});
	c.add("claude.new_here", "AI: New Session in the Current Folder", "", [this] { new_session(app_.workspace().current_root()); });
	c.add("ai.continue_in", "AI: Continue This Session in Another Engine...", "", [this] {
		if (session::AgentView* v = focus_view()) v->choose_engine();
	});
	c.add("claude.new_plain", "AI: New Session without the Team's Orchestrator (plain agent)", "", [this] { new_session(app_.workspace().current_root(), ""); });
	c.add("claude.open", "AI: Open Selected Session", "", [this] {
		if (SessionRecord* r = selected()) open_view(*r, false);
	});
	c.add("claude.resume", "AI: Resume Selected Session", "", [this] {
		if (SessionRecord* r = selected()) open_view(*r, false);
	});
	c.add("claude.transcript", "AI: Show Transcript", "", [this] {
		if (SessionRecord* r = selected()) open_view(*r, false);
	});
	c.add("claude.review", "AI: Review Changes", "", [this] {
		if (SessionRecord* r = selected()) open_view(*r, false);
	});
	// the session in its engine's own CLI in a terminal (`claude --resume`, `codex resume`, ...:
	// Engine::resume_command); an engine without one says so
	c.add("claude.terminal", "AI: Continue Selected Session in Terminal", "", [this] {
		SessionRecord* r = selected();
		if (!r) return;
		open_in_terminal(r->key);
	});
	c.add("claude.stop", "AI: Stop Session", "", [this] { stop_selected(); });
	// the approval waiting in the most recent session (keyboard, palette)
	auto answer = [this](session::Block::Answer a) {
		for (auto it = views_.rbegin(); it != views_.rend(); ++it) {
			session::Conversation& conv = (*it)->session().conversation();
			for (size_t i = 0; i < conv.size(); ++i) {
				const session::Block& b = conv.blocks()[i];
				if (b.kind == session::Block::Kind::Approval && b.answer == session::Block::Answer::Pending) {
					if (a == session::Block::Answer::AlwaysAllowed) always_allow((*it)->key(), i);
					else (*it)->session().answer(i, a);
					return;
				}
			}
		}
		app_.status("AI: nothing waits for an approval.");
	};
	c.add("claude.diagnose_changes", "AI: Diagnose Changes (GIT CHANGES report)", "", [this] {
		if (session::AgentView* v = focus_view()) v->diagnose_changes();
		else app_.status("Open an AI session first.");
	});
	c.add("claude.diff_all", "AI: Diff of the Session's Changes", "", [this] {
		for (auto it = views_.rbegin(); it != views_.rend(); ++it) {
			if ((*it)->valid()) {
				(*it)->show_all_diffs();
				return;
			}
		}
	});
	c.add("claude.allow", "AI: Allow Once", "", [answer] { answer(session::Block::Answer::Allowed); });
	c.add("claude.allow_always", "AI: Always Allow", "", [answer] { answer(session::Block::Answer::AlwaysAllowed); });
	c.add("claude.deny", "AI: Deny", "", [answer] { answer(session::Block::Answer::Denied); });
	c.add("claude.refresh", "AI: Refresh Sessions", "", [this] { scan_history(); });
	// every session on this machine, not only this workspace's
	c.add("claude.resume_any", "AI: Switch Session (any project, any engine)\xE2\x80\xA6", "Mod+Shift+R", [this] {
		ensure_picker();
		picker_->open(session::ResumePicker::Mode::Switch);
	});
	// a session by its id, or the resume line an engine printed (claude --resume <id>, codex resume <id>)
	// what the model of the session in front carries, curated (session/context_editor): every engine
	c.add("claude.edit_context", "AI: Edit Context of This Session\xE2\x80\xA6 (choose what the model keeps, pin facts)", "", [this] {
		if (session::AgentView* v = focus_view()) v->edit_context();
		else app_.status("No AI session in front: open one, then edit its context.");
	});
	c.add("claude.resume_id", "AI: Resume Session by ID\xE2\x80\xA6 (claude --resume, codex resume, any engine)", "", [this] { resume_by_id(); });
	c.add("claude.switch", "AI: Switch Session\xE2\x80\xA6", "", [this] {
		ensure_picker();
		picker_->open(session::ResumePicker::Mode::Switch);
	});
	// the session context's places
	c.add("session.add_folder", "Session: Add Folder to Session...", "", [this] {
		app_.workspace().ask_path(Workspace::Ask::Folder, "Add a folder to this session", [this](fs::path folder) {
			if (!context_key_.empty()) {
				// added by hand: no longer among the removed ones
				std::vector<fs::path> removed = session::load_removed(context_key_);
				std::erase_if(removed, [&](const fs::path& r) { return files::same_path(r, folder); });
				session::save_removed(context_key_, removed);
			}
			app_.workspace().add_folders({ folder });
		});
	});
	c.add("session.remove_place", "Session: Remove Place...", "", [this] { app_.commands().run("workspace.remove_folder"); });
	// its name: the session in front's, edited in its header (F2 / double-click in the lists)
	c.add("session.rename", "Session: Rename...", "", [this] { rename_focused(); });
	c.add("session.generate_title", "Session: Generate Title", "", [this] {
		const session::AgentView* v = focus_view();
		const std::string key = v ? v->key() : selected_key_;
		if (key.empty()) return app_.status("No session: open one first.");
		regenerate_title(key);
	});
	c.add("context.back_to_project", "Back to Project", "", [this] {
		if (!app_.workspace().back_to_project()) app_.status("No project to go back to: Open Folder (Mod+Shift+K) opens one.");
	});
	c.add("claude.send_file", "AI: Send Current File to Session", "", [this] {
		if (Document* doc = app_.docs().current(); doc && !doc->untitled()) send_paths({ doc->path() });
	});

	app_.workspace().on_changed([this](bool switched) { workspace_changed(switched); });
	refresh_list();
	// the history read early, off the UI thread: the start screen and "New Session" folders are ready
	ensure_picker();
	picker_->prefetch();
}

void Sessions::shutdown() {
	*alive_ = false;
	session::AgentSession::set_usage_describer({});
	builds_.reset();
	poll_timer_.cancel();
	save_timer_.cancel();
	for (auto& r : records_) r.status = Status::Stopped;
	save();
	views_.clear(); // ends the processes
	for (const Live& l : live_) {
		std::error_code error;
		fs::remove(l.status_file, error);
	}
}

void Sessions::build_panel() {
	const Rid page = app_.widget("sb.claude");
	if (page == R_INVALID_ID) return;
	const std::string path = files::generic(app_.ui_dir() / "panels" / "claude.xml");
	panel_ = Rwidget_create_from_xml_file(path.c_str());
	if (panel_ == R_INVALID_ID) return;
	Rslot_set_fill(Rwidget_add_child(page, panel_), 1.0f);
	list_ = Rwidget_find(panel_, "claude.list");
	summary_ = Rwidget_find(panel_, "claude.summary");
}

// ---------------------------------------------------------------------------
//  Sessions
// ---------------------------------------------------------------------------

// the repository of the current root, found on disk (git's status may still be on its way)
fs::path Sessions::repo() const {
	const fs::path& folder = app_.workspace().current_root();
	return folder.empty() ? fs::path() : session::find_repo_root(folder);
}

bool Sessions::in_workspace(const std::string& repo_path, const std::string& cwd) const {
	const WorkspaceRoots& roots = app_.workspace().roots();
	if (roots.empty()) return true;
	if (!cwd.empty() && roots.root_of(fs::path(cwd)) >= 0) return true;
	for (const WorkspaceRoot& r : roots.list()) {
		if (!repo_path.empty() && files::same_path(session::find_repo_root(r.path), fs::path(repo_path))) return true;
	}
	return false;
}

// Another workspace: the agent tabs of the old one leave the panes (their sessions
// keep running and come back from the list), the list shows the new one's sessions.
void Sessions::workspace_changed(bool switched) {
	// the context: a session's workspace file, or a project ("" then)
	context_key_ = session::session_key_of(app_.workspace().file());
	if (switched) {
		for (const auto& v : views_) {
			const SessionRecord* r = record(v->key());
			// the sessions of the workspace left go on running, their tabs out of the panes (WORKSPACES shows
			// their activity; switching back shows them again)
			if (r && r->key != context_key_ && !belongs(*r)) v->detach();
		}
		selected_key_.clear();
	}
	refresh_list();
	scan_history();
	update_working();
}

SessionRecord* Sessions::record(const std::string& key) {
	for (auto& r : records_) {
		if (r.key == key) return &r;
	}
	return nullptr;
}

SessionRecord* Sessions::selected() {
	if (SessionRecord* r = record(selected_key_)) return r;
	app_.status("AI: select a session first.");
	return nullptr;
}

void Sessions::save() const { session::save_records(dir_ / "sessions.tsv", records_); }

void Sessions::always_allow(const std::string& key, size_t block) {
	session::AgentView* v = view_of(key);
	if (!v || !approvals_) return;
	if (block < v->session().conversation().size() && v->session().conversation().blocks()[block].request_kind == "elicitation") {
		v->session().answer(block, session::Block::Answer::Allowed); // an MCP server's question: no rule to keep
		return;
	}
	std::weak_ptr<bool> alive = alive_;
	approvals_->open_editor(v->session(), block, [this, alive, key, block](bool allowed) {
		const auto a = alive.lock();
		if (!a || !*a) return;
		session::AgentView* view = view_of(key);
		if (!view || block >= view->session().conversation().size()) return;
		// the rule is the editor's; an ACP agent that offers allow_always gets that option too (Claude
		// Code's suggestions would write its own settings: it gets "allow" and the editor's rule answers next time)
		const bool acp_always = view->session().conversation().blocks()[block].acp_always;
		view->session().answer(block, !allowed ? session::Block::Answer::Denied : acp_always ? session::Block::Answer::AlwaysAllowed : session::Block::Answer::Allowed);
	});
}

session::AgentView* Sessions::view_of(const std::string& key) {
	for (auto& v : views_) {
		if (v->key() == key) return v.get();
	}
	return nullptr;
}

std::string Sessions::engine_for(const std::string& agent, const std::string& chosen) const {
	if (!chosen.empty()) return chosen;
	// a teammate with an engine of its own (its frontmatter's `engine:`) runs on it
	if (!agent.empty()) {
		if (const team::Teammate* t = app_.team().find(agent); t && !t->engine.empty()) return t->engine;
	}
	return {};
}

std::string Sessions::new_session(const fs::path& cwd, const std::string& agent, const std::string& chosen_engine) {
	if (cwd.empty()) {
		app_.status("AI: open a folder first.");
		return {};
	}
	const std::string engine_id = engine_for(agent, chosen_engine);
	fs::path root = session::find_repo_root(cwd);
	SessionRecord fresh;
	fresh.key = std::format("{}-{}", now_seconds(), ++counter_);
	fresh.repo = files::generic(root);
	fresh.cwd = files::generic(cwd);
	fresh.started = fresh.updated = now_seconds();
	fresh.agent = agent;
	// the engine it runs on (the one chosen, else [ai] engine); "claude" is not written down
	if (const std::string& id = engine::Registry::get().engine(engine_id).id(); id != "claude") fresh.engine = id;
	{
		const engine::Engine& eng = engine::Registry::get().engine(fresh.engine.empty() ? std::string("claude") : fresh.engine);
		if (!eng.available()) {
			const engine::EngineProfile* p = eng.profile_of();
			app_.status("{}: not installed{}", eng.name(), p && !p->install.empty() ? " (" + p->install + ")" : std::string());
		}
		// the model its profile starts with ([ai.engines.<id>] model)
		if (const engine::EngineProfile* p = eng.profile_of(); p && !p->model.empty()) fresh.model = p->model;
	}
	// a workspace of several folders: it runs in `cwd` (one of them) and works in the others too
	{
		const Workspace& ws = app_.workspace();
		const int own = ws.roots().root_of(cwd);
		if (own >= 0 && ws.roots().multi() && !ws.remote()) {
			for (size_t i = 0; i < ws.roots().size(); ++i) {
				if (static_cast<int>(i) != own) fresh.add_dirs.push_back(files::generic(ws.roots().list()[i].path));
			}
		}
	}
	// its workspace: the one whose folders hold it (the active one, usually), shown first
	if (app_.workspaces().ready()) {
		fresh.workspace = app_.workspaces().workspace_for_folder(cwd, false);
		if (!fresh.workspace.empty() && fresh.workspace != app_.workspaces().active_id() && !app_.workspaces().activate(fresh.workspace))
			return {};
	}
	// the workspace's search scope narrower than everything: the session runs in its first in-scope folder (the
	// one chosen, else the current file's) with the other ones beside it, the excluded ones left out
	// (session/session_scope.cpp); no scope: as above
	{
		const std::string before = fresh.cwd;
		apply_reach(fresh, true);
		if (fresh.cwd != before) root = fs::path(fresh.repo);
	}
	records_.insert(records_.begin(), std::move(fresh));
	SessionRecord& r = records_.front();
	const std::string key = r.key;
	selected_key_ = key;
	// the base of the changes pane: HEAD now
	run_async([this, key, root] {
		const ProcessResult result = Process::run({ "git", "rev-parse", "--verify", "-q", "HEAD" }, root);
		std::string rev = result.exit_code == 0 ? result.out : "";
		while (!rev.empty() && (rev.back() == '\n' || rev.back() == '\r')) rev.pop_back();
		post_ui([this, key, rev] {
			if (SessionRecord* rec = record(key); rec && rec->base_rev.empty()) {
				rec->base_rev = rev.empty() ? session::kEmptyTree : rev;
				save();
				if (session::AgentView* v = view_of(key)) v->refresh_changes();
			}
		});
	});
	open_view(*record(key), true);
	save();
	refresh_list();
	app_.workspaces().sessions_changed();
	return key;
}

void Sessions::continue_in(const std::string& key, const std::string& engine_id) {
	(void)key; // every session follows the engine in use: this one goes along with the others
	engine_switch::set_default(app_, engine_id);
}

void Sessions::engine_changed() {
	for (const auto& v : views_)
		if (v && v->valid()) v->follow_engine();
	refresh_list();
	activity_changed(); // the Bots Board, Background: their cards name the engine
}

void Sessions::apply_bypass() {
	const bool on = app_.config().ai_bypass_permissions;
	for (const auto& v : views_)
		if (v && v->valid() && !is_background(v->key())) v->apply_bypass(on);
}

size_t Sessions::open_session_count() const {
	size_t n = 0;
	for (const auto& v : views_)
		if (v && v->valid()) ++n;
	return n;
}

session::AgentView* Sessions::open_view(SessionRecord& r, bool start, bool shown) {
	selected_key_ = r.key;
	// a session opened belongs to a workspace from now on (it stays there when the window switches)
	if (r.workspace.empty() && app_.workspaces().ready()) {
		r.workspace = app_.workspaces().workspace_of(r);
		save_timer_.start(0.4, false, [this] {
			save();
			refresh_list();
		});
	}
	if (session::AgentView* v = view_of(r.key); v && v->valid()) {
		if (!shown) return v;
		v->set_background(false);
		v->show();
		v->focus_composer();
		refresh_list();
		return v;
	}
	// a session on a remote whose host is not connected: connect (reconnect) first, then open it
	// there (its folder becomes the workspace: one remote target per window)
	if (const std::optional<remote::Split> at = remote::split_path(fs::path(r.cwd.empty() ? r.repo : r.cwd))) {
		const std::shared_ptr<remote::Host> host = remote::host_by_key(at->target.key());
		if (!host || !host->connected()) {
			const std::string key = r.key;
			const fs::path folder(r.repo.empty() ? r.cwd : r.repo);
			app_.status("AI: connecting to {} to resume the session\xE2\x80\xA6", at->target.label());
			app_.remote().connect(at->target, [this, key, folder, start, shown] {
				if (!files::same_path(app_.workspace().current_root(), folder)) app_.remote().open_folder(folder);
				if (SessionRecord* again = record(key)) open_view(*again, start, shown);
			});
			return nullptr;
		}
	}
	close_view(r.key);
	if (Live* l = live_of(r.key); l && app_.terminal().alive(l->terminal)) {
		// the TUI holds it: two processes on one session would fight
		app_.terminal().show(l->terminal);
		app_.status("AI: this session runs in a terminal; stop it there to open it here.");
		return nullptr;
	}
	session::AgentView::Host host;
	host.record = [this](const std::string& key) { return record(key); };
	host.changed = [this](const std::string& key) {
		if (SessionRecord* rec = record(key)) rec->updated = now_seconds();
		activity_changed();
		// many changes per second while streaming: one save, one list
		save_timer_.start(0.4, false, [this] {
			save();
			refresh_list();
			app_.explorer().refresh_session_rows(); // its activity ("working · 2 agents")
		});
		update_status_bar();
	};
	host.attention = [this](const std::string& key) { attention(key); };
	host.closed = [this](const std::string& key) {
		close_view(key);
		refresh_list();
	};
	host.open_terminal = [this](const std::string& key) { open_in_terminal(key); };
	host.groups_changed = [this](const std::string&) { update_working(); };
	host.review_marks = [this](const std::string& key) {
		std::vector<std::pair<std::string, std::string>> out;
		for (const ReviewMark& m : review_marks(key)) out.emplace_back(m.path, m.note);
		return out;
	};
	host.review_done = [this](const std::string& key, const std::string& path) { review_done(key, path); };
	host.show_builds = [this](const std::string& key) {
		if (builds_) builds_->open(key);
	};
	host.builds_changed = [this](const std::string&) {
		if (builds_) builds_->changed();
	};
	host.save_clip = [this](const std::string& key, int block, const std::string& text) { save_clip(key, block, text); };
	host.show_clips = [this](const std::string& key) { show_clips(key); };
	host.always_allow = [this](const std::string& key, size_t block) { always_allow(key, block); };
	host.continue_in = [this](const std::string& key, const std::string& engine) { continue_in(key, engine); };
	apply_reach(r, false); // the search scope's folders beside its own (resumed: its folder stays)
	views_.push_back(std::make_unique<session::AgentView>(app_, std::move(host), r));
	if (zen_) views_.back()->set_zen(true);
	session::AgentView* v = views_.back().get();
	if (!v->valid()) {
		views_.pop_back();
		app_.status("AI: cannot build the agent view.");
		return nullptr;
	}
	if (!changes_scope_.empty()) v->set_scope_filter(changes_scope_);
	// the workspace map in its first-turn instructions (a search scope set: session/session_scope.cpp)
	if (std::string map = workspace_map_of(r.key); !map.empty()) v->session().set_system_prompt(std::move(map));
	if (const session::ClipList* clips = clips_of(r.key)) v->set_clip_count(clips->items().size());
	if (!shown) return v; // a background session (a routine's): not in the panes
	v->show();
	if (start) v->start_now();
	else {
		// a saved session: what was said, then the next message resumes it
		fs::path transcript = r.transcript;
		if (transcript.empty() && !r.claude_id.empty())
			transcript = engine::Registry::get().engine(r.engine.empty() ? std::string("claude") : r.engine).history().transcript(r.cwd.empty() ? fs::path(r.repo) : fs::path(r.cwd), r.claude_id);
		if (!transcript.empty()) v->load_transcript(transcript);
	}
	if (const auto it = pending_drafts_.find(r.key); it != pending_drafts_.end()) {
		v->set_composer_text(it->second);
		pending_drafts_.erase(it);
	}
	v->focus_composer();
	refresh_list();
	return v;
}

void Sessions::close_view(const std::string& key) {
	std::erase_if(views_, [&](const std::unique_ptr<session::AgentView>& v) { return v->key() == key; });
	if (SessionRecord* r = record(key)) r->status = Status::Stopped;
	update_status_bar();
	if (app_.workspaces().ready()) app_.workspaces().sessions_changed();
}

// Mod+Alt+J: the context's session, else this workspace's (the last one opened), or a new one.
void Sessions::toggle() {
	if (session::AgentView* v = context_key_.empty() ? nullptr : view_of(context_key_); v && v->valid()) {
		v->show();
		v->focus_composer();
		return;
	}
	for (auto it = views_.rbegin(); it != views_.rend(); ++it) {
		const SessionRecord* r = record((*it)->key());
		if ((*it)->valid() && r && belongs(*r)) {
			(*it)->show();
			(*it)->focus_composer();
			return;
		}
	}
	const fs::path& folder = app_.workspace().current_root();
	if (folder.empty()) {
		app_.layout().open_panel(ToolPanel::Claude);
		return;
	}
	new_session(folder);
}

void Sessions::prompt_in(const fs::path& cwd, const std::string& text) {
	if (cwd.empty()) {
		app_.status("AI: the item has no folder (scope_paths) to talk about.");
		return;
	}
	// a live tab working in that folder first
	for (auto& v : views_) {
		if (v->valid() && files::same_path(v->session().cwd(), cwd)) {
			v->show();
			v->set_composer_text(text);
			return;
		}
	}
	new_session(cwd);
	if (!records_.empty()) {
		if (session::AgentView* v = view_of(records_.front().key)) v->set_composer_text(text);
	}
}

void Sessions::draft_prompt(const std::string& text, const fs::path& cwd) {
	if (session::AgentView* v = focus_view(); v && v->valid()) {
		v->show();
		v->set_composer_text(text);
		return;
	}
	prompt_in(cwd.empty() ? app_.workspace().current_root() : cwd, text);
}

void Sessions::set_changes_scope(const std::vector<fs::path>& scope) {
	changes_scope_ = scope;
	for (auto& v : views_) {
		if (v->valid()) v->set_scope_filter(scope);
	}
}

void Sessions::focus_session(const std::string& claude_id, const fs::path& cwd) {
	for (auto& v : views_) {
		const SessionRecord* r = record(v->key());
		if (v->valid() && r && r->claude_id == claude_id) {
			v->show();
			v->focus_composer();
			return;
		}
	}
	// not open here: resume it from its transcript
	session::PastSession past;
	past.id = claude_id;
	past.cwd = files::generic(cwd);
	const fs::path transcript = engine::Registry::get().engine("claude").history().transcript(cwd, claude_id);
	std::error_code error;
	if (fs::exists(transcript, error)) past.transcript = files::generic(transcript);
	resume_past(past, false);
}

void Sessions::resume_by_id(std::string text) {
	if (text.empty()) {
		const auto typed = prompt_text(app_.window(), "Resume Session", "A session id, or the resume command an engine printed (claude --resume <id>, codex resume <id>):", "");
		if (!typed || typed->empty()) return;
		text = *typed;
	}
	const std::optional<session::ResumeRef> ref = session::parse_resume_ref(text, engine::Registry::get().profiles());
	if (!ref) {
		app_.status("No session id in that: paste the id, or a line like `codex resume <id>`.");
		return;
	}
	const std::vector<session::HistoryRoot> roots = session::history_roots();
	const fs::path here = app_.workspace().current_root();
	app_.status("Looking for session {}\xE2\x80\xA6", ref->id);
	run_async([this, alive = std::weak_ptr<bool>(alive_), roots, ref = *ref, here] {
		// every engine's history: where it ran, on which engine, its name
		std::optional<session::PastSession> found;
		for (session::PastSession& p : session::scan_histories(roots)) {
			if (p.id != ref.id) continue;
			if (!ref.engine.empty() && engine::record_engine(p.engine) != ref.engine) continue;
			found = std::move(p);
			break;
		}
		post_ui([this, alive, ref, here, found = std::move(found)] {
			if (const auto a = alive.lock(); !a || !*a) return;
			if (found) return resume_past(*found, false);
			if (ref.engine.empty())
				return app_.status("No session {} in any engine's history: paste the engine's resume line (e.g. `codex resume {}`) to resume it here.", ref.id, ref.id);
			// not in a history the editor reads: the engine resumes it by its id, in this folder
			if (here.empty()) return app_.status("Open a folder first: {} resumes the session in it.", engine::Registry::get().short_name(ref.engine));
			resume_session(ref.id, ref.engine, files::generic(here), {});
		});
	});
}

void Sessions::resume_claude_session(const std::string& claude_id, const std::string& cwd, const std::string& title) {
	resume_session(claude_id, {}, cwd, title);
}

void Sessions::resume_session(const std::string& id, const std::string& engine_id, const std::string& cwd, const std::string& title) {
	if (id.empty() || cwd.empty()) return;
	session::PastSession past;
	past.id = id;
	past.engine = engine::stored_engine(engine_id);
	past.cwd = cwd;
	past.title = title;
	past.updated = now_seconds();
	resume_past(past, false);
}

void Sessions::resume_past(const session::PastSession& session, bool terminal) {
	std::error_code error;
	if (!files::is_remote(fs::path(session.cwd)) && !fs::is_directory(fs::path(session.cwd), error)) {
		// the folder moved or was deleted: Claude Code resumes in the folder it is started in
		if (!confirm(app_.window(), "Resume AI session",
			std::format("The folder of this session no longer exists:\n{}\n\nPick another folder to resume it in?", session.cwd)))
			return;
		session::PastSession moved = session;
		app_.workspace().ask_path(Workspace::Ask::Folder, "Resume the session in", [this, moved](fs::path folder) mutable {
			moved.cwd = files::generic(folder);
			resume_past(moved, false);
		});
		return;
	}
	// the record this editor keeps of it, or a new one
	SessionRecord* r = nullptr;
	// (a record that started with this id and went on elsewhere keeps it as a past id: that one)
	r = session::record_of_engine_id(records_, session.id);
	if (!r) {
		SessionRecord fresh;
		fresh.key = "h-" + session.id;
		fresh.claude_id = session.id;
		fresh.history = true;
		// the engine it ran on ("" Claude Code: sessions.tsv leaves "claude" out)
		if (session.engine != "claude") fresh.engine = session.engine;
		records_.push_back(std::move(fresh));
		r = &records_.back();
	}
	r->cwd = session.cwd;
	// a remote one keeps the repository it was given (no local look at that host's folders)
	if (!files::is_remote(fs::path(session.cwd))) r->repo = files::generic(session::find_repo_root(fs::path(session.cwd)));
	else if (r->repo.empty()) r->repo = session.cwd;
	// its name: the first prompt, and the title the picker showed when it is not just made from that
	if (r->prompt.empty()) r->prompt = !session.prompt.empty() ? session.prompt : session.title;
	if (!session.prompt.empty() && !session.title.empty() && session.title != r->custom_title && session.title != session::derive_title(session.prompt))
		r->auto_title = session.title;
	session::refresh_title(*r);
	if (!session.transcript.empty()) r->transcript = session.transcript;
	r->updated = std::max(r->updated, session.updated);
	if (!r->started) r->started = session.updated;
	// its workspace: the one holding its folder, else a new one for it (the active one takes it when it
	// has no folder yet)
	// A past session resumed from a workspace whose folders hold it comes into that workspace (several
	// workspaces may share a folder: the one the user is in), unless it is running in another one now
	const bool running = view_of(r->key) || live_of(r->key);
	if (app_.workspaces().ready() && !running && app_.workspace().has_folder() && !app_.workspaces().active_id().empty() &&
		in_workspace(r->repo, r->cwd)) {
		r->workspace = app_.workspaces().active_id();
	} else if (app_.workspaces().ready()) {
		bool by_active = false;
		const std::string ws = app_.workspaces().workspace_of(*r, &by_active);
		const bool named = !r->workspace.empty() && ws == r->workspace;
		if (!named) {
			const std::string key_now = r->key;
			const std::string folder = session.cwd;
			const std::string chosen = by_active ? app_.workspaces().workspace_for_folder(fs::path(folder), true) : ws;
			r = record(key_now);
			if (!r) return;
			r->workspace = chosen;
		}
	}
	save();
	const std::string key = r->key;
	// a terminal runs the engine's own CLI (Engine::resume_command): an engine without one opens it as a tab
	if (terminal && !engine::Registry::get().engine(engine::record_engine(r->engine)).resume_command(fs::path(session.cwd), r->claude_id).empty())
		open_in_terminal(key);
	else switch_to_session(key);
	refresh_list();
}

void Sessions::stop_selected() {
	SessionRecord* r = selected();
	if (!r) return;
	if (session::AgentView* v = view_of(r->key)) v->session().stop();
	if (Live* l = live_of(r->key)) {
		app_.terminal().close(l->terminal);
		l->exited = true;
	}
	r->status = Status::Stopped;
	r->updated = now_seconds();
	save();
	refresh_list();
}

void Sessions::drop_files(const std::vector<fs::path>& paths) {
	for (auto it = views_.rbegin(); it != views_.rend(); ++it) {
		if ((*it)->valid() && (*it)->in_panes()) {
			(*it)->accept_files(paths);
			return;
		}
	}
}

void Sessions::refit() {
	for (const auto& v : views_) {
		if (v->valid() && v->in_panes()) v->refit();
	}
}

void Sessions::attention(const std::string& key) {
	activity_changed(); // the inbox counts again
	if (quiet_.count(key)) return; // a routine's session: its routine tells
	const SessionRecord* r = record(key);
	session::AgentView* v = view_of(key);
	if (!r || !v) return;
	const bool waiting = v->session().state() == session::AgentSession::State::Waiting || v->session().pending_approvals() > 0;
	const std::string name = session::shown_title(*r);
	// a question (AskUserQuestion) or a tool to allow; who asks (a subagent / background agent: itself)
	bool question = false;
	std::string asker = v->session().agent();
	std::string tool;
	for (const session::Block& b : v->session().conversation().blocks()) {
		if (b.kind == session::Block::Kind::Approval && b.answer == session::Block::Answer::Pending) {
			question = b.tool_name == session::kAskTool;
			asker = b.agent.empty() ? v->session().agent() : b.agent;
			tool = b.tool_name;
		}
	}
	// an agent that is no teammate (general-purpose...) speaks as itself, not as the session's
	// orchestrator (which is idle, and was named instead: the prompt looked like its own)
	const std::string asker_name = asker != v->session().agent() && !app_.team().find(asker) ? "Agent " + asker : app_.team().who(asker).name;
	const std::string asks = question ? asker_name + " asks you a question"
									  : std::format("{} asks for your permission{}", asker_name, tool.empty() ? std::string() : " to use " + tool);
	// LIVE AGENTS hears about the editor's own sessions (every engine) even when the plugin does not load
	panels::append_event(v->session().session_id(), files::generic(v->session().cwd()), waiting ? "Notification" : "Stop",
		waiting ? asks : session::shown_title(*r), v->session().engine_id());
	// in the editor: the teammate's mascot says it, unless that session is the one in front
	if (focus_view() != v) {
		const team::Teammate& who = app_.team().who(waiting ? asker : v->session().agent());
		const std::string key_copy = key;
		app_.toast().show_as(app_.team().texture(who.mascot, who.color), Toast::Kind::Info,
			waiting ? std::format("{} ({})", asks, name) : std::format("{} finished in {}", who.name, name), "Open", [this, key_copy] { open_session(key_copy); }, 8.0);
	}
	if (waiting) app_.status("{} ({})", asks, name);
	else app_.status("The agent ({}) finished", name);
	// a desktop notification only when the editor is not in front; it says what Claude said last
	if (!Rwindow_is_active(app_.window())) {
		std::string said;
		const auto& blocks = v->session().conversation().blocks();
		for (size_t i = blocks.size(); i-- > 0 && said.empty();) {
			if (blocks[i].kind == session::Block::Kind::User) break;
			if (blocks[i].kind != session::Block::Kind::Text) continue;
			std::string_view t = blocks[i].text;
			while (!t.empty() && (t.front() == '\n' || t.front() == ' ')) t.remove_prefix(1);
			said = std::string(t.substr(0, t.find('\n')));
		}
		for (char& c : said) {
			if (c == '*' || c == '`') c = ' ';
		}
		if (said.size() > 160) said = session::middle_ellipsis(said, 160);
		// the teammate who speaks for the session: its emoji and name, its mascot where the system shows a picture
		const team::Teammate& who = app_.team().who(waiting ? asker : v->session().agent());
		notify(std::format("{} {} \xC2\xB7 {}", who.emoji, who.name, name), waiting ? asks : said.empty() ? std::string("Finished") : said,
			app_.team().mascot_png(who));
	}
}

// Every engine's own sessions of the workspace (Claude Code's ~/.claude/projects/<folder>/*.jsonl,
// an ACP engine's <config>/acp-sessions/<engine>/<folder>/*.jsonl): at once from the sidecar index
// (session/session_index: no transcript read), then revalidated on a worker (only new or changed
// transcripts are read, at their head and tail).
void Sessions::scan_history() {
	if (app_.workspace().roots().empty()) return;
	// each root and its repository (a project of a monorepo) have folders of their own, per engine
	struct Dir {
		fs::path dir, cwd;
		std::string engine; // "" Claude Code
	};
	std::vector<Dir> dirs;
	auto add = [&](const fs::path& cwd) {
		for (const auto& e : engine::Registry::get().all()) {
			if (!e) continue;
			const std::string id = e->id() == "claude" ? std::string() : e->id();
			if (std::any_of(dirs.begin(), dirs.end(), [&](const Dir& d) { return d.engine == id && files::same_path(d.cwd, cwd); })) continue;
			fs::path dir = e->history().sessions_dir(cwd);
			if (!dir.empty()) dirs.push_back({ std::move(dir), cwd, id });
		}
	};
	for (const WorkspaceRoot& r : app_.workspace().roots().list()) {
		add(session::find_repo_root(r.path));
		add(r.path);
	}
	auto collect = [dirs](bool revalidate) {
		auto found = std::make_shared<std::vector<HistoryEntry>>();
		for (const Dir& d : dirs) {
			// a folder that cannot be read (or named) is skipped: the others are listed
			try {
				session::TranscriptIndex& index = session::TranscriptIndex::shared();
				const std::vector<session::TranscriptMeta> metas = revalidate ? index.scan(d.dir) : index.cached(d.dir);
				const std::string where = files::generic(d.cwd), repo = files::generic(session::find_repo_root(d.cwd));
				for (const session::TranscriptMeta& m : metas) {
					HistoryEntry f;
					f.id = m.id;
					f.engine = d.engine;
					f.transcript = m.path;
					f.cwd = where;
					f.repo = repo;
					f.mtime = m.mtime;
					f.title = m.title;
					f.claude_title = !m.custom_title.empty() ? m.custom_title : m.ai_title;
					found->push_back(std::move(f));
				}
			} catch (...) {
			}
		}
		std::sort(found->begin(), found->end(), [](const HistoryEntry& a, const HistoryEntry& b) { return a.mtime > b.mtime; });
		if (found->size() > 60) found->resize(60);
		return found;
	};
	{
		// stage 1: what the index knows, now (the index files are small; no transcript is touched)
		profile::Scope time("sessions.index (cached)");
		apply_history(*collect(false));
		profile::mark("ai sessions listed (index)");
	}
	const int generation = ++history_generation_;
	run_async([this, alive = std::weak_ptr<bool>(alive_), collect, generation] {
		auto found = collect(true);
		post_ui([this, alive, found, generation] {
			const auto a = alive.lock();
			if (!a || !*a || generation != history_generation_) return;
			apply_history(*found);
			profile::mark("ai sessions listed (revalidated)");
		});
	});
}

void Sessions::apply_history(const std::vector<HistoryEntry>& found) {
	bool changed = false;
	for (const HistoryEntry& f : found) {
		auto it = std::find_if(records_.begin(), records_.end(), [&](const SessionRecord& r) { return r.claude_id == f.id; });
		// a session that went on elsewhere (another engine, Continue fresh, Edit Context): its record keeps
		// the key made from this first id ("h-<id>") with a new id; the old transcript is its past, not a new row
		if (it == records_.end() && session::record_of_engine_id(records_, f.id)) continue;
		if (it != records_.end()) {
			const int64_t updated = std::max(it->updated, f.mtime);
			if ((it->prompt.empty() && !f.title.empty()) || (!f.claude_title.empty() && it->claude_seen != f.claude_title) ||
				(it->transcript.empty() && !f.transcript.empty()) || (it->cwd.empty() && !f.cwd.empty()) || updated != it->updated)
				changed = true;
			if (it->prompt.empty()) it->prompt = f.title;
			// Claude Code named it (a newer name than the one last read: what the editor did since stays otherwise)
			if (!f.claude_title.empty() && f.claude_title != it->claude_seen) {
				it->claude_seen = f.claude_title;
				if (f.claude_title != it->custom_title) it->auto_title = f.claude_title;
			}
			session::refresh_title(*it);
			if (it->transcript.empty()) it->transcript = f.transcript;
			if (it->cwd.empty()) it->cwd = f.cwd;
			it->updated = updated;
			continue;
		}
		SessionRecord r;
		r.key = "h-" + f.id;
		r.repo = f.repo;
		r.cwd = f.cwd;
		r.claude_id = f.id;
		r.prompt = f.title;
		r.auto_title = r.claude_seen = f.claude_title;
		session::refresh_title(r);
		r.transcript = f.transcript;
		r.started = r.updated = f.mtime;
		r.history = true;
		r.engine = f.engine; // "" Claude Code
		records_.push_back(std::move(r));
		changed = true;
	}
	if (!changed) return;
	refresh_list();
	app_.explorer().refresh_session_rows();
}

// ---------------------------------------------------------------------------
//  Terminal sessions (the interactive TUI, followed through the hooks)
// ---------------------------------------------------------------------------

Sessions::Live* Sessions::live_of(const std::string& key) {
	for (auto& l : live_) {
		if (l.key == key && !l.exited) return &l;
	}
	return nullptr;
}

bool Sessions::can_resume_in_terminal(const session::SessionRecord& r) const {
	const std::string id = engine::record_engine(r.engine);
	if (id == "claude") return true; // a new one runs in a terminal too (no id yet)
	const fs::path cwd = r.cwd.empty() ? fs::path(r.repo) : fs::path(r.cwd);
	// an id the CLI does not know yet: a session not started (its tab may have one)
	return !engine::Registry::get().engine(id).resume_command(cwd, r.claude_id.empty() ? std::string("id") : r.claude_id).empty();
}

void Sessions::open_in_terminal(const std::string& key) {
	SessionRecord* r = record(key);
	if (!r) return;
	if (Live* l = live_of(key); l && app_.terminal().alive(l->terminal)) {
		app_.terminal().show(l->terminal);
		return;
	}
	const std::string engine_id = engine::record_engine(r->engine);
	engine::Engine& eng = engine::Registry::get().engine(engine_id);
	if (engine_id != "claude") {
		// another engine: its own CLI resuming the session (`codex resume <id>`), when it has one
		if (r->claude_id.empty()) {
			if (session::AgentView* v = view_of(key)) r->claude_id = v->session().session_id();
		}
		const fs::path cwd = r->cwd.empty() ? fs::path(r->repo) : fs::path(r->cwd);
		const std::vector<std::string> argv = eng.resume_command(cwd, r->claude_id);
		if (argv.empty()) {
			app_.status(r->claude_id.empty() ? std::string("AI: this session has not started yet: nothing to resume in a terminal.")
											 : std::format("{} cannot resume a session in a terminal.", engine::Registry::get().short_name(engine_id)));
			return;
		}
		// one process per session: the tab lets go of it
		if (view_of(key)) close_view(key);
		const Rid terminal = app_.terminal().open(std::format("{} \xC2\xB7 {}", argv.front(), cwd.filename().string()), argv, cwd, {});
		if (terminal == R_INVALID_ID) {
			app_.status("AI: cannot start {}.", argv.front());
			return;
		}
		std::erase_if(live_, [&](const Live& l) { return l.key == key; });
		live_.push_back({ key, terminal, fs::path() }); // no hooks: alive or not, nothing more
		r->history = false;
		r->updated = now_seconds();
		poll_timer_.start(0.25, true, [this] { poll(); });
		save();
		refresh_list();
		return;
	}
	if (session::AgentView* v = view_of(key)) {
		// one process per session: the tab lets go of it
		if (r->claude_id.empty()) r->claude_id = v->session().session_id();
		close_view(key);
	}
	if (!session::prepare_hook_files(dir_)) {
		app_.status("Claude: cannot write the hook files in {}", files::generic(dir_));
		return;
	}
	const fs::path cwd = r->cwd.empty() ? fs::path(r->repo) : fs::path(r->cwd);
	const fs::path status_file = dir_ / "state" / (key + ".status");
	std::error_code error;
	fs::remove(status_file, error);
	const auto argv = session::launch_argv(session::settings_path(dir_), r->claude_id);
	std::vector<std::string> env;
	brand::push_env(env, session::kStatusEnv, files::generic(status_file));
	for (std::string& e : app_.bridge().claude_env(key)) env.push_back(std::move(e)); // Claude's MCP tools reach this window
	const Rid terminal = app_.terminal().open("claude · " + cwd.filename().string(), argv, cwd, env);
	if (terminal == R_INVALID_ID) {
		app_.status("Claude: cannot start Claude Code.");
		return;
	}
	std::erase_if(live_, [&](const Live& l) { return l.key == key; });
	live_.push_back({ key, terminal, status_file });
	r->history = false;
	r->updated = now_seconds();
	poll_timer_.start(0.25, true, [this] { poll(); });
	save();
	refresh_list();
}

void Sessions::poll() {
	bool any_alive = false, changed = false;
	for (Live& l : live_) {
		if (l.exited) continue;
		SessionRecord* r = record(l.key);
		if (!r) {
			l.exited = true;
			continue;
		}
		std::error_code error;
		const auto mtime = fs::last_write_time(l.status_file, error);
		if (!error) {
			const auto size = fs::file_size(l.status_file, error);
			if (!error && (mtime != l.mtime || size != l.size)) {
				l.mtime = mtime;
				l.size = size;
				std::string text;
				session::HookPayload payload;
				if (files::read(l.status_file, text) && session::parse_hook_payload(text, payload)) {
					const Status before = r->status;
					apply(*r, payload);
					changed = true;
					if (r->status == Status::Waiting && before != Status::Waiting && !app_.terminal().showing(l.terminal))
						notify("Claude Code \xC2\xB7 " + files::generic(fs::path(r->repo).filename()), r->message.empty() ? "Claude Code is waiting for your input" : r->message);
				}
			}
		}
		if (!app_.terminal().alive(l.terminal)) {
			l.exited = true;
			r->status = Status::Stopped;
			r->updated = now_seconds();
			changed = true;
			continue;
		}
		any_alive = true;
	}
	if (changed) {
		save();
		refresh_list();
	}
	if (!any_alive) poll_timer_.cancel(); // nothing to watch: no wake-ups
}

void Sessions::apply(SessionRecord& r, const session::HookPayload& p) {
	if (!p.session_id.empty()) r.claude_id = p.session_id;
	if (!p.transcript_path.empty()) r.transcript = files::generic(fs::path(p.transcript_path));
	// Claude edited files: open tabs follow the disk, badges follow git
	const bool edits = (p.event == "PostToolUse" && (session::is_edit_tool(p.tool_name) || p.tool_name == "Bash")) || p.event == "Stop";
	if (edits) {
		app_.docs().reload_changed();
		app_.git().refresh();
		// new files in the tree: one rescan for a burst of tool calls, not one per call
		if (p.tool_name == "Write" || p.tool_name == "Bash") app_.workspace().reindex_soon(2.0);
	}
	Status next;
	if (!session::event_status(p, next)) return;
	if (next == Status::Waiting && !p.message.empty()) r.message = p.message;
	r.status = next;
	r.updated = now_seconds();
}

void Sessions::notify(const std::string& title, const std::string& body, const fs::path& image) {
	if (const char* quiet = brand::env("NO_NOTIFY"); quiet && *quiet) return; // tests
	const auto argv = session::notify_argv(title, body, image);
	run_async([argv] { Process::run(argv, {}); });
}

// ---------------------------------------------------------------------------
//  Panel
// ---------------------------------------------------------------------------

// The status bar counts every running session (one of another project may ask for
// you); the panel counts the open workspace's.
void Sessions::update_status_bar() {
	int working = 0, waiting = 0, open = 0, paused = 0;
	int64_t paused_until = 0;
	int here_open = 0, here_working = 0, here_waiting = 0;
	auto count = [&](const SessionRecord* r, bool is_working, bool is_waiting) {
		++open;
		working += is_working ? 1 : 0;
		waiting += is_waiting ? 1 : 0;
		if (r && belongs(*r)) {
			++here_open;
			here_working += is_working ? 1 : 0;
			here_waiting += is_waiting ? 1 : 0;
		}
	};
	std::set<std::string> engines; // the engines of the open sessions: their name in the status bar
	for (const auto& v : views_) {
		if (!v->valid()) continue;
		engines.insert(v->session().engine_id());
		const auto s = v->session().state();
		// a prompt of a background agent waits even while the main agent works
		const bool asks = s == session::AgentSession::State::Waiting || v->session().pending_approvals() > 0;
		if (v->paused()) {
			++paused;
			if (v->resume_at() > 0 && (paused_until == 0 || v->resume_at() < paused_until)) paused_until = v->resume_at();
		}
		count(record(v->key()), !asks && (s == session::AgentSession::State::Working || s == session::AgentSession::State::Starting), asks);
	}
	for (const Live& l : live_) {
		if (l.exited) continue;
		engines.insert("claude"); // a terminal runs Claude Code
		const SessionRecord* r = record(l.key);
		count(r, r && r->status == Status::Working, r && r->status == Status::Waiting);
	}
	// "Codex idle" when the sessions run on one engine, "AI" when on several
	const std::string who = engines.size() > 1 ? std::string("AI") : engine::Registry::get().short_name(engines.empty() ? std::string() : *engines.begin());
	std::string text;
	if (waiting) text = std::format("✦ {} needs you ({})", who, waiting);
	else if (working) text = std::format("✦ {} working{}", who, working > 1 ? std::format(" ({})", working) : "");
	else if (paused) text = paused_until > 0 ? std::format("\xE2\x8F\xB8 {} paused until {}", who, session::clock_label(paused_until, now_seconds()))
										   : std::format("\xE2\x8F\xB8 {} paused (usage limit)", who);
	else if (open) text = std::format("✦ {} idle", who);
	// no session: the default engine, what new sessions run on (a click switches it: "AI: Switch Engine...")
	else text = "✦ " + engine::Registry::get().short_name(engine::Registry::get().default_id());
	app_.status_bar().set_claude(text);
	if (summary_ != R_INVALID_ID) {
		const int other = open - here_open;
		std::string summary = std::format("{} open · {} working · {} waiting", here_open, here_working, here_waiting);
		if (other > 0) summary += std::format(" · {} in other projects", other);
		set_text(summary_, records_.empty() ? std::format("No session yet: New starts {} in this folder.", engine::Registry::get().engine().name()) : summary);
	}
}

void Sessions::refresh_list() {
	update_status_bar();
	update_working(); // the status dots of the explorer's "Claude" group
	// Terminal (the engine's own CLI, Engine::resume_command): hidden when the selected session's engine has none
	if (panel_ != R_INVALID_ID) {
		const SessionRecord* sel = record(selected_key_);
		set_visible(Rwidget_find(panel_, "claude.terminal.button"), !sel || can_resume_in_terminal(*sel));
	}
	if (list_ == R_INVALID_ID) return;
	if (session::InlineRename::shared().active()) return; // a name being edited in a row: after it
	Rwidget_clear_children(list_);
	row_bindings_.clear();
	row_of_.clear();
	std::vector<SessionRecord*> shown;
	for (auto& r : records_) {
		if (belongs(r, true) || (view_of(r.key) && view_of(r.key)->in_panes())) shown.push_back(&r);
	}
	auto running = [this](const SessionRecord* r) {
		const session::AgentView* v = view_of(r->key);
		return (v && v->valid()) || live_of(r->key) != nullptr;
	};
	// open first, then the most recent
	std::stable_sort(shown.begin(), shown.end(), [&](SessionRecord* a, SessionRecord* b) {
		const bool la = running(a), lb = running(b);
		if (la != lb) return la;
		return a->updated > b->updated;
	});
	for (SessionRecord* r : shown) {
		const bool open = running(r);
		const char* dot_class = !open ? (r->history ? "t-violet" : "dim")
						: r->status == Status::Working ? "t-emerald" : r->status == Status::Waiting ? "t-amber" : "t-cyan";
		const std::string state = open ? (r->status == Status::Working ? "working" : r->status == Status::Waiting ? "needs you" : "open")
									   : (r->history ? "history" : "saved");
		const std::string title = session::shown_title(*r);
		// under it: "project · branch · state · when"
		const std::string detail = session_line(r->key, std::format("{} \xC2\xB7 {}", state, ago(r->updated)));
		// a session on a remote: its host, as a badge (resuming it connects there)
		std::string badge;
		if (const std::optional<remote::Split> at = remote::split_path(fs::path(r->cwd.empty() ? r->repo : r->cwd))) {
			badge = std::format(R"(<Border Class="chip-cyan" Padding="6,0" Slot.VAlign="Center"><Label Class="t-cyan" FontSize="10" Wrap="false">{}</Label></Border>)",
				xml_escape(at->target.label()));
		}
		const std::string xml = std::format(
			R"(<Button Style="Flat" Class="{}"><HBox Spacing="8" Slot.Padding="2,2">
				<Label Class="{}" Slot.VAlign="Center" FontSize="14">●</Label>
				<VBox Slot.Fill="1"><HBox Spacing="6"><Label Name="session.title" FontSize="12" Slot.Fill="1">{}</Label>{}</HBox><Label Class="dim">{}</Label></VBox>
			</HBox></Button>)",
			r->key == selected_key_ ? "active" : "", dot_class, xml_escape(title), badge, xml_escape(detail));
		const Rid row = Rwidget_create_from_xml(xml.c_str(), xml.size());
		if (row == R_INVALID_ID) continue;
		Rwidget_add_child(list_, row);
		row_bindings_.push_back({ this, r->key });
		Rbutton_set_clicked_callback(row, &Sessions::on_row_clicked, &row_bindings_.back());
		Rwidget_set_event_callback(row, &Sessions::on_row_event, &row_bindings_.back());
		row_of_[r->key] = row;
		const std::string tip = (r->cwd.empty() ? r->repo : r->cwd) + (r->claude_id.empty() ? "" : "\nsession " + r->claude_id) +
			"\nclick: open · double-click / F2: rename · right click: more";
		Rwidget_set_tooltip(row, tip.c_str());
	}
}

// a row of the list: double-click or F2 renames it in place, a right click opens its menu
int Sessions::on_row_event(Rid row, const REvent* event, void* user_data) {
	auto* b = static_cast<Binding*>(user_data);
	Sessions* self = b->self;
	const std::string key = b->key;
	const bool rename = (event->type == R_EVENT_MOUSE_DOWN && event->button == R_MOUSE_LEFT && event->clicks == 2) ||
		(event->type == R_EVENT_KEY_DOWN && event->key == R_KEY_F2 && event->modifiers == 0);
	(void)row;
	auto label = [self, key] {
		const auto it = self->row_of_.find(key);
		return it == self->row_of_.end() || !Rwidget_is_valid(it->second) ? R_INVALID_ID : find_widget(it->second, "session.title");
	};
	if (rename) {
		self->rename_inline(key, label);
		return R_TRUE;
	}
	if (event->type == R_EVENT_MOUSE_DOWN && event->button == R_MOUSE_RIGHT) {
		self->session_menu(key, event->x, event->y, [self, key, label] { self->rename_inline(key, label); });
		return R_TRUE;
	}
	return R_FALSE;
}

void Sessions::on_row_clicked(Rid, void* user_data) {
	auto* b = static_cast<Binding*>(user_data);
	Sessions* self = b->self;
	const std::string key = b->key; // the rows are rebuilt
	self->selected_key_ = key;
	post_ui([self, key] {
		if (SessionRecord* r = self->record(key)) self->open_view(*r, false);
	});
}

// ---------------------------------------------------------------------------
//  Sending files to a session
// ---------------------------------------------------------------------------

void Sessions::send_paths(std::vector<fs::path> paths) {
	if (paths.empty()) return;
	std::vector<std::string> keys;
	for (const auto& v : views_) {
		const SessionRecord* r = record(v->key());
		if (v->valid() && r && belongs(*r)) keys.push_back(v->key());
	}
	if (keys.empty()) {
		// none open: a new session where the first path is, with the mention ready
		const int root = app_.workspace().roots().root_of(paths.front());
		const fs::path& folder = root >= 0 ? app_.workspace().roots().list()[static_cast<size_t>(root)].path : app_.workspace().current_root();
		if (folder.empty()) {
			app_.status("AI: open a folder first.");
			return;
		}
		new_session(folder);
		if (!views_.empty()) send_to(views_.back()->key(), paths);
		return;
	}
	if (keys.size() == 1) {
		send_to(keys.front(), paths);
		return;
	}
	// several (monorepo: one per project): which one
	send_pending_ = std::move(paths);
	send_keys_ = std::move(keys);
	if (send_menu_ != R_INVALID_ID) Rwidget_destroy(send_menu_);
	send_menu_ = Rwidget_create(R_WIDGET_MENU);
	for (size_t i = 0; i < send_keys_.size(); ++i) {
		const SessionRecord* r = record(send_keys_[i]);
		if (!r) continue;
		const std::string title = session::middle_ellipsis(session::shown_title(*r), 48);
		const std::string where = fs::path(r->cwd.empty() ? r->repo : r->cwd).filename().string();
		const std::string text = std::format("{}  ·  {}", where, title);
		const Rid item = Rmenu_add_item(send_menu_, text.c_str());
		Rmenu_item_set_clicked_callback(item, &Sessions::on_send_clicked, this);
		Rwidget_set_user_handle(item, reinterpret_cast<void*>(static_cast<uintptr_t>(i + 1)));
	}
	int width = 0, height = 0;
	Rwindow_get_size(app_.window(), &width, &height);
	Rmenu_open(send_menu_, app_.window(), static_cast<float>(width) * 0.5f - 220.0f, 120.0f);
	app_.status("Send to which AI session?");
}

void Sessions::on_send_clicked(Rid item, void* user_data) {
	auto* self = static_cast<Sessions*>(user_data);
	const auto index = reinterpret_cast<uintptr_t>(Rwidget_get_user_handle(item));
	if (index == 0 || index > self->send_keys_.size()) return;
	const std::string key = self->send_keys_[index - 1];
	auto paths = std::move(self->send_pending_);
	self->send_pending_.clear();
	// the menu closes after this: focus the composer on the next frame
	post_ui([self, key, paths = std::move(paths)] { self->send_to(key, paths); });
}

session::AgentView* Sessions::draft_target() {
	session::AgentView* v = context_key_.empty() ? nullptr : view_of(context_key_);
	if (!v) {
		for (const auto& view : views_) {
			const SessionRecord* r = record(view->key());
			if (view->valid() && r && belongs(*r)) {
				v = view.get();
				break;
			}
		}
	}
	return v;
}

bool Sessions::draft(const std::string& text) {
	session::AgentView* v = draft_target();
	if (!v) return false;
	v->show();
	v->insert_mention(text);
	app_.status("A request is in the session's composer: check it and press Enter.");
	return true;
}

void Sessions::send_to(const std::string& key, const std::vector<fs::path>& paths) {
	session::AgentView* v = view_of(key);
	const SessionRecord* r = record(key);
	if (!v || !r) {
		app_.status("That AI session was closed.");
		return;
	}
	// "@src/app/main.cpp @docs/ ": Claude Code reads mentions relative to where it runs
	const fs::path cwd = v->session().cwd();
	std::string text;
	for (const fs::path& path : paths) {
		std::string rel = files::relative_to(path, cwd);
		if (rel.empty() || rel.starts_with("..")) rel = files::generic(path); // outside its folder
		std::error_code error;
		if (fs::is_directory(path, error) && !rel.ends_with('/')) rel += '/';
		if (rel.find(' ') != std::string::npos) rel = '"' + rel + '"';
		text += '@' + rel + ' ';
	}
	v->show();
	v->insert_mention(text);
	app_.status("Added {} to the session's composer", paths.size() == 1 ? paths.front().filename().string() : std::format("{} items", paths.size()));
}

// ---------------------------------------------------------------------------
//  What the sessions work in (the explorer's "Claude" group)
// ---------------------------------------------------------------------------

void Sessions::update_working() {
	auto_add_places();
	std::vector<WorkingProject> out;
	WorkingProject outside;
	outside.name = "Outside git";
	auto busier = [](Status a, Status b) {
		auto rank = [](Status s) { return s == Status::Waiting ? 2 : s == Status::Working ? 1 : 0; };
		return rank(a) >= rank(b) ? a : b;
	};
	// newest sessions first
	std::vector<std::pair<int64_t, session::AgentView*>> order;
	for (const auto& v : views_) {
		const SessionRecord* r = record(v->key());
		if (!r) continue;
		// a session's workspace: that session's places only (another session's work is in its own)
		if (!context_key_.empty()) {
			if (v->key() == context_key_) order.emplace_back(r->updated, v.get());
			continue;
		}
		// a folder's workspace: its sessions, and any session open in a tab (resumed from another project)
		if (belongs(*r) || v->in_panes()) order.emplace_back(r->updated, v.get());
	}
	std::stable_sort(order.begin(), order.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
	for (const auto& [updated, v] : order) {
		const SessionRecord* r = record(v->key());
		const Status status = r ? r->status : Status::Stopped;
		const auto& groups = v->groups();
		for (size_t gi = 0; gi < groups.size(); ++gi) {
			const auto& g = groups[gi];
			// the session's own repository: shown there when it is a folder of the workspace
			if (g.root.empty()) {
				for (const session::ReviewFile& f : g.files) {
					const fs::path p(f.path);
					if (std::none_of(outside.outside.begin(), outside.outside.end(), [&](const fs::path& o) { return files::same_path(o, p); }))
						outside.outside.push_back(p);
				}
				outside.status = busier(outside.status, status);
				if (outside.session.empty()) {
					outside.session = v->key();
					outside.group = gi;
				}
				continue;
			}
			// everything the session touches is listed, inside the workspace's folders too: this
			// section is what to review of the sessions (the explorer shows the folders themselves)
			auto it = std::find_if(out.begin(), out.end(), [&](const WorkingProject& w) { return files::same_path(w.root, g.root); });
			if (it == out.end()) {
				WorkingProject w;
				w.root = g.root;
				w.name = g.name;
				w.branch = g.branch;
				w.repo = g.repo.empty() ? g.name : g.repo;
				w.head = g.head;
				w.base_label = g.base_label;
				w.worktree = g.worktree;
				w.session = v->key();
				w.group = gi;
				out.push_back(std::move(w));
				it = out.end() - 1;
			}
			it->status = busier(it->status, status);
			// counts of the newest session that saw it
			if (it->session == v->key()) {
				it->changed = static_cast<int>(g.files.size());
				it->added = it->removed = 0;
				for (const session::ReviewFile& f : g.files) {
					it->added += std::max(0, f.added);
					it->removed += std::max(0, f.removed);
				}
				const auto [reviewed, listed] = v->reviewed_of(gi);
				it->reviewed = reviewed;
				it->listed = listed;
				// TOUCHED: the files, with Claude's review requests (mark_for_review)
				it->files.clear();
				for (const session::ReviewFile& f : g.files) {
					WorkingProject::File file;
					file.path = f.path;
					file.status = f.status;
					file.added = f.added;
					file.removed = f.removed;
					file.reviewed = v->file_reviewed(gi, f);
					file.by_claude = f.claude_edits > 0;
					it->files.push_back(std::move(file));
				}
				const std::string root = files::generic(g.root);
				for (const ReviewMark& m : reviews_of(v->key())) {
					if (m.path.size() <= root.size() || m.path.compare(0, root.size(), root) != 0 || m.path[root.size()] != '/') continue;
					const std::string rel = m.path.substr(root.size() + 1);
					auto f = std::find_if(it->files.begin(), it->files.end(), [&](const WorkingProject::File& x) { return x.path == rel; });
					if (f == it->files.end()) {
						WorkingProject::File file;
						file.path = rel;
						file.status = ' '; // no change git sees: asked for review anyway
						it->files.push_back(std::move(file));
						f = it->files.end() - 1;
					}
					f->review_requested = true;
					f->note = m.note;
				}
			}
		}
	}
	// Claude's review requests outside every place: under "Outside git"
	for (const auto& [updated, v] : order) {
		for (const ReviewMark& m : reviews_of(v->key())) {
			const bool placed = std::any_of(out.begin(), out.end(), [&](const WorkingProject& w) {
				const std::string root = files::generic(w.root);
				return m.path.size() > root.size() && m.path.compare(0, root.size(), root) == 0 && m.path[root.size()] == '/';
			});
			if (!placed && std::none_of(outside.outside.begin(), outside.outside.end(), [&](const fs::path& o) { return files::same_path(o, m.path); }))
				outside.outside.emplace_back(m.path);
			if (!placed && outside.session.empty()) outside.session = v->key();
		}
	}
	if (!outside.outside.empty()) {
		outside.changed = static_cast<int>(outside.outside.size());
		for (const fs::path& p : outside.outside) {
			WorkingProject::File file;
			file.path = files::generic(p);
			file.status = 'M';
			for (const auto& [updated, v] : order) {
				for (const ReviewMark& m : reviews_of(v->key())) {
					if (files::same_path(m.path, p)) {
						file.review_requested = true;
						file.note = m.note;
					}
				}
			}
			outside.files.push_back(std::move(file));
		}
		out.push_back(std::move(outside));
	}
	// Claude's requests first, then what it edited, then the rest
	for (WorkingProject& w : out) {
		std::stable_sort(w.files.begin(), w.files.end(), [](const WorkingProject::File& a, const WorkingProject::File& b) {
			const int ra = a.review_requested ? 2 : a.by_claude ? 1 : 0, rb = b.review_requested ? 2 : b.by_claude ? 1 : 0;
			return ra > rb;
		});
	}
	// nothing new (the list refreshes many times a second while a session streams)
	auto same = [](const WorkingProject& a, const WorkingProject& b) {
		return a.root == b.root && a.name == b.name && a.branch == b.branch && a.worktree == b.worktree && a.added == b.added &&
			a.repo == b.repo && a.head == b.head && a.base_label == b.base_label && a.reviewed == b.reviewed && a.listed == b.listed &&
			a.removed == b.removed && a.changed == b.changed && a.status == b.status && a.session == b.session && a.group == b.group &&
			a.outside == b.outside &&
			std::equal(a.files.begin(), a.files.end(), b.files.begin(), b.files.end(), [](const WorkingProject::File& x, const WorkingProject::File& y) {
				return x.path == y.path && x.status == y.status && x.added == y.added && x.removed == y.removed && x.reviewed == y.reviewed &&
					x.by_claude == y.by_claude && x.review_requested == y.review_requested && x.note == y.note;
			});
	};
	if (out.size() == working_.size() && std::equal(out.begin(), out.end(), working_.begin(), same)) return;
	working_ = std::move(out);
	std::vector<fs::path> extra;
	for (const WorkingProject& w : working_) {
		if (!w.root.empty()) extra.push_back(w.root);
	}
	app_.workspace().set_claude_roots(std::move(extra));
	app_.explorer().refresh_claude();
	restore_place();
}

namespace {
// PLACES' choice per session / workspace: <config>/place-scope.json {"<owner>": "<folder>"}
fs::path place_scope_file() { return files::config_dir() / "place-scope.json"; }

Json read_place_scopes() {
	std::string text;
	if (files::read(place_scope_file(), text)) {
		if (auto v = Json::parse(text); v && v->is_object()) return std::move(*v);
	}
	return Json::object();
}
} // namespace

std::string Sessions::scope_owner() const {
	if (!context_key_.empty()) return "session:" + context_key_;
	return "workspace:" + files::generic(app_.workspace().key());
}

void Sessions::apply_place(const fs::path& root, bool outside, bool save) {
	selected_place_ = root;
	selected_outside_ = outside;
	for (auto& v : views_) {
		if (v->valid()) v->select_place(selected_place_, selected_outside_);
	}
	// the tree, quick open and search in files follow the place ("Outside git": everything)
	app_.workspace().set_place_scope(outside ? fs::path() : root);
	if (save && !app_.workspace().roots().empty()) {
		Json all = read_place_scopes();
		all.set(scope_owner(), Json(files::generic(outside ? fs::path() : root)));
		files::write(place_scope_file(), all.dump() + "\n");
	}
	app_.explorer().rebuild();
}

void Sessions::select_place(const WorkingProject& project) {
	apply_place(project.root, project.root.empty(), true);
	// the tab of the session that works there comes forward, with its Changes on that place
	if (session::AgentView* v = view_of(project.session); v && v->valid()) v->show();
}

void Sessions::select_all_places() { apply_place({}, false, true); }

std::string Sessions::all_places_label() {
	if (const SessionRecord* r = context_key_.empty() ? nullptr : record(context_key_)) {
		const fs::path where = r->cwd.empty() ? fs::path(r->repo) : fs::path(r->cwd);
		if (!where.filename().empty()) return where.filename().string();
	}
	return app_.workspace().display_name();
}

// the place chosen last time in this session / workspace, once its places are known
void Sessions::restore_place() {
	const std::string owner = scope_owner();
	if (owner == scope_restored_for_ || working_.empty()) return;
	scope_restored_for_ = owner;
	const std::string saved = read_place_scopes()[owner].as_string();
	if (saved.empty()) {
		if (!selected_place_.empty()) apply_place({}, false, false);
		return;
	}
	for (const WorkingProject& w : working_) {
		if (!w.root.empty() && files::same_path(w.root, fs::path(saved))) {
			apply_place(w.root, false, false);
			return;
		}
	}
}

std::vector<Sessions::SessionRow> Sessions::explorer_sessions(size_t max) const {
	std::vector<SessionRow> rows;
	std::vector<std::pair<const SessionRecord*, bool>> shown;
	for (const auto& r : records_) {
		const session::AgentView* v = nullptr;
		for (const auto& view : views_) {
			if (view->key() == r.key) v = view.get();
		}
		const bool live = std::any_of(live_.begin(), live_.end(), [&](const Live& l) { return l.key == r.key && !l.exited; });
		// a session as the context: the others running in the background are listed too (to switch to)
		const bool open = (v && v->valid() && (v->in_panes() || !context_key_.empty())) || live;
		if (open || belongs(r, true)) shown.emplace_back(&r, open);
	}
	std::stable_sort(shown.begin(), shown.end(), [this](const auto& a, const auto& b) {
		const bool ca = a.first->key == context_key_, cb = b.first->key == context_key_;
		if (ca != cb) return ca; // the context's session first
		if (a.second != b.second) return a.second;
		return a.first->updated > b.first->updated;
	});
	for (const auto& [r, open] : shown) {
		if (rows.size() >= max) break;
		SessionRow row;
		row.key = r->key;
		row.title = session::shown_title(*r);
		const fs::path where = r->cwd.empty() ? fs::path(r->repo) : fs::path(r->cwd);
		row.folder = where.filename().string();
		if (const std::optional<remote::Split> at = remote::split_path(where)) row.host = at->target.label(); // a remote session's host
		row.status = r->status;
		row.open = open;
		for (const auto& view : views_) {
			if (view->key() == r->key && view->valid()) {
				row.activity = view->activity_summary();
				row.busy = view->busy();
			}
		}
		rows.push_back(std::move(row));
	}
	return rows;
}

std::string Sessions::front_session() const {
	for (const std::string& k : { context_key_, selected_key_ }) {
		if (k.empty()) continue;
		for (const auto& v : views_)
			if (v && v->valid() && v->key() == k) return k;
	}
	return {};
}

session::AgentView* Sessions::focus_view() {
	if (!context_key_.empty())
		if (session::AgentView* v = view_of(context_key_)) return v;
	return selected_key_.empty() ? nullptr : view_of(selected_key_);
}

void Sessions::open_session(const std::string& key) {
	selected_key_ = key;
	switch_to_session(key);
}

void Sessions::ensure_picker() {
	if (picker_) return;
	session::ResumePicker::Host host;
	host.records = [this] { return records_; };
	host.live_status = [this](const std::string& id) {
		for (const auto& r : records_) {
			if (r.claude_id == id && (view_of(r.key) || live_of(r.key))) return r.status;
		}
		return Status::Stopped;
	};
	host.resume = [this](const session::PastSession& session, bool terminal) { resume_past(session, terminal); };
	host.folders = [this] { return new_session_candidates(); };
	// New Workspace: a workspace with that folder in this window (WORKSPACES), switched to, its first
	// session there; the active one takes the folder when it has none yet
	host.start_new = [this](const fs::path& folder, const std::string& engine) {
		if (picker_ && picker_->mode() == session::ResumePicker::Mode::Workspace && app_.workspaces().ready())
			app_.workspaces().new_workspace(folder, engine, true);
		else new_session(folder, "maestro", engine);
	};
	// a workspace without a session: Open Folder (a new workspace with it, see WorkspacesPanel::route_open)
	host.open_folder = [this] { app_.workspace().choose_folder(); };
	host.back_to_project = [this] { app_.commands().run("context.back_to_project"); };
	host.engine_settings = [this] { app_.commands().run("settings.ai"); };
	picker_ = std::make_unique<session::ResumePicker>(app_, std::move(host));
}

// "New Workspace" and the start screen: one sheet, a new session on the default engine in a
// folder above the past sessions of every engine
void Sessions::show_start_screen() {
	ensure_picker();
	picker_->open(session::ResumePicker::Mode::Workspace);
	if (app_.workspace().has_folder()) app_.status("New workspace: choose its folder; it opens in this window (WORKSPACES) with a first AI session there, or resume a past session");
	else app_.status("Start a session in a folder, or resume one \xC2\xB7 Esc: an empty editor (Mod+Shift+R sessions, Mod+Shift+K open folder)");
}

std::vector<fs::path> Sessions::new_session_candidates() {
	// the current file's folder first, then where recent sessions ran, then the workspace's folders
	std::vector<fs::path> candidates;
	if (app_.workspace().has_folder()) candidates.push_back(app_.workspace().current_root());
	std::vector<const SessionRecord*> recent;
	for (const SessionRecord& r : records_) recent.push_back(&r);
	std::stable_sort(recent.begin(), recent.end(), [](const SessionRecord* a, const SessionRecord* b) { return a->updated > b->updated; });
	// (a record's folder is a string of the editor's: a path that does not convert is left out, never thrown)
	auto add = [&](const std::string& folder) {
		if (folder.empty()) return;
		try {
			candidates.emplace_back(folder);
		} catch (...) {
		}
	};
	for (const SessionRecord* r : recent) {
		add(r->cwd);
		add(r->repo);
	}
	// where the sessions of every engine's history ran (read in the background since startup)
	ensure_picker();
	for (const fs::path& f : picker_->recent_folders()) candidates.push_back(f);
	for (const WorkspaceRoot& root : app_.workspace().roots().list()) candidates.push_back(root.path);
	// never the home folder or a drive's root
	const std::string home = files::generic(files::home());
	std::erase_if(candidates, [&](const fs::path& c) {
		const std::string g = files::generic(c);
		return session::same_folder(g, home) || c == c.root_path() || (g.size() <= 3 && g.find(':') != std::string::npos);
	});
	return candidates;
}

void Sessions::choose_new_session() {
	// a workspace has its folders: the session starts there at once (its primary folder, the others
	// beside it); only a window without a folder asks where, and that folder becomes its workspace
	if (app_.workspace().has_folder()) {
		new_session(app_.workspace().folder());
		return;
	}
	if (!folder_picker_) folder_picker_ = std::make_unique<session::FolderPicker>(app_);
	folder_picker_->open(new_session_candidates(), [this](fs::path folder, std::string engine) { new_session(folder, "maestro", engine); });
}

bool Sessions::belongs(const SessionRecord& r, bool listing) const {
	if (!app_.workspaces().ready()) return in_workspace(r.repo, r.cwd);
	bool by_active = false;
	if (app_.workspaces().workspace_of(r, &by_active) != app_.workspaces().active_id()) return false;
	// no workspace's folder holds it (an older record of another project): in the lists only when
	// open (the callers check), or when the workspace has no folder to go by
	if (listing && by_active && r.workspace.empty()) return !app_.workspace().has_folder();
	return true;
}

std::vector<std::string> Sessions::shown_sessions(std::string& front) const {
	std::vector<std::string> out;
	front.clear();
	const DocumentManager& docs = app_.docs();
	const auto& pane = docs.pane(docs.active_pane());
	const int active = Rtab_view_get_active(pane.tabs);
	const Rid front_tab = active >= 0 ? Rtab_view_get_tab(pane.tabs, active) : R_INVALID_ID;
	for (const auto& v : views_) {
		if (!v || !v->valid() || !v->in_panes()) continue;
		const SessionRecord* r = nullptr;
		for (const auto& rec : records_)
			if (rec.key == v->key()) r = &rec;
		if (!r || !belongs(*r)) continue;
		out.push_back(v->key());
		if (front_tab != R_INVALID_ID && v->root() == front_tab) front = v->key();
	}
	return out;
}

void Sessions::show_sessions(const std::vector<std::string>& keys, const std::string& front) {
	const std::string keep = selected_key_;
	for (const std::string& key : keys) {
		if (key == front) continue;
		SessionRecord* r = record(key);
		if (!r || !belongs(*r)) continue;
		open_view(*r, false);
	}
	if (SessionRecord* r = front.empty() ? nullptr : record(front); r && belongs(*r)) open_view(*r, false);
	else selected_key_ = keep;
	refresh_list();
	app_.explorer().refresh_session_rows();
}

wslist::Activity Sessions::activity_of(const std::string& workspace) const {
	wslist::Activity a;
	if (!app_.workspaces().ready()) return a;
	for (const auto& v : views_) {
		if (!v || !v->valid()) continue;
		const SessionRecord* r = nullptr;
		for (const auto& rec : records_)
			if (rec.key == v->key()) r = &rec;
		if (!r || app_.workspaces().workspace_of(*r) != workspace) continue;
		++a.sessions;
		const auto st = v->session().state();
		if (st == session::AgentSession::State::Waiting || v->session().pending_approvals() > 0 || r->status == Status::Waiting) ++a.waiting;
		else if (v->busy() || st == session::AgentSession::State::Working || r->status == Status::Working) ++a.working;
	}
	return a;
}

void Sessions::close_sessions_of(const std::string& workspace) {
	std::vector<std::string> keys;
	for (const auto& v : views_) {
		const SessionRecord* r = v ? record(v->key()) : nullptr;
		if (r && app_.workspaces().workspace_of(*r) == workspace) keys.push_back(v->key());
	}
	for (const std::string& key : keys) {
		if (session::AgentView* v = view_of(key)) {
			v->session().stop();
			v->detach();
		}
		close_view(key);
	}
	refresh_list();
	app_.explorer().refresh_session_rows();
}

void Sessions::switch_to_session(const std::string& key, bool start) {
	SessionRecord* r = record(key);
	if (!r) return;
	selected_key_ = key;
	// its workspace shown first (WORKSPACES): its folders, its tabs, its other sessions
	if (app_.workspaces().ready()) {
		const std::string ws = app_.workspaces().workspace_of(*r);
		if (!ws.empty() && ws != app_.workspaces().active_id() && !app_.workspaces().activate(ws)) return;
		r = record(key); // (the switch read the history: the records may have moved)
		if (!r) return;
		if (r->workspace != ws) {
			r->workspace = ws;
			save();
		}
	}
	open_view(*r, start);
	app_.workspaces().sessions_changed();
}

// The context's session touched a place that is not one of its folders yet: it joins (unless
// the user removed it from the session before). Places already passed place_rule (the groups).
void Sessions::auto_add_places() {
	if (context_key_.empty() || adding_places_) return;
	session::AgentView* v = view_of(context_key_);
	if (!v) return;
	const Workspace& ws = app_.workspace();
	// only into that session's own workspace: while one session's workspace gives way to
	// another's, the open one is still the previous session's (its places joined it before)
	if (!files::same_path(ws.file(), session::session_workspace_file(context_key_))) return;
	const std::vector<fs::path> removed = session::load_removed(context_key_);
	std::vector<fs::path> join;
	for (const auto& g : v->groups()) {
		if (g.root.empty()) continue;
		const bool in = std::any_of(ws.roots().list().begin(), ws.roots().list().end(), [&](const WorkspaceRoot& r) { return files::same_path(r.path, g.root); });
		const bool out = std::any_of(removed.begin(), removed.end(), [&](const fs::path& r) { return files::same_path(r, g.root); });
		const bool listed = std::any_of(join.begin(), join.end(), [&](const fs::path& j) { return files::same_path(j, g.root); });
		if (!in && !out && !listed) join.push_back(g.root);
	}
	if (join.empty()) return;
	adding_places_ = true;
	const size_t added = app_.workspace().add_folders(join);
	adding_places_ = false;
	// remembered as the editor's: they leave the session when it no longer works there
	if (added) {
		std::vector<fs::path> list = session::load_auto(context_key_).value_or(std::vector<fs::path>{});
		for (const fs::path& p : join) {
			if (std::none_of(list.begin(), list.end(), [&](const fs::path& a) { return files::same_path(a, p); })) list.push_back(p);
		}
		session::save_auto(context_key_, list);
	}
	if (added) app_.status("Session: {} new place{} joined the explorer ({}).", added, added == 1 ? "" : "s", join.front().filename().string());
}

void Sessions::diff_project(const WorkingProject& project) {
	if (session::AgentView* v = view_of(project.session)) v->diff_group(project.group);
}

void Sessions::keep_project(const WorkingProject& project) {
	if (project.root.empty()) return;
	app_.workspace().add_folder(project.root); // a folder of the workspace: out of the group
	update_working();
}

void Sessions::remove_worktree(const WorkingProject& project) {
	if (!project.worktree || project.root.empty()) return;
	if (!confirm(app_.window(), "Remove Worktree", "Remove the worktree " + files::generic(project.root) +
		" (git worktree remove)? Uncommitted changes there make git refuse.")) return;
	const fs::path root = project.root;
	std::weak_ptr<bool> alive = alive_;
	app_.status("Removing worktree {}...", root.filename().string());
	run_async([this, alive, root] {
		const ProcessResult r = Process::run({ "git", "worktree", "remove", files::generic(root) }, root.parent_path());
		post_ui([this, alive, root, r] {
			const auto a = alive.lock();
			if (!a || !*a) return;
			if (r.exit_code != 0) {
				app_.status("git worktree remove: {}", r.err.empty() ? std::string("failed") : r.err.substr(0, r.err.find('\n')));
				return;
			}
			app_.status("Removed worktree {}", root.filename().string());
			working_.erase(std::remove_if(working_.begin(), working_.end(), [&](const WorkingProject& w) { return files::same_path(w.root, root); }), working_.end());
			std::vector<fs::path> extra;
			for (const WorkingProject& w : working_) {
				if (!w.root.empty()) extra.push_back(w.root);
			}
			app_.workspace().set_claude_roots(std::move(extra));
			app_.explorer().refresh_claude();
		});
	});
}

// ---------------------------------------------------------------------------
//  What Claude reports through the editor's MCP tools
// ---------------------------------------------------------------------------

namespace {
fs::path review_file(const std::string& key) {
	fs::path f = session::session_workspace_file(key);
	f.replace_extension(".review.json");
	return f;
}
} // namespace

std::string Sessions::resolve_session(const std::string& key, const fs::path& cwd) const {
	for (const auto& r : records_) {
		if (!key.empty() && r.key == key) return r.key;
	}
	// a Claude started outside the editor: the newest session whose folder holds its folder
	if (!cwd.empty()) {
		const SessionRecord* best = nullptr;
		size_t best_len = 0;
		const std::string c = files::generic(cwd);
		for (const auto& r : records_) {
			for (const std::string& folder : { r.cwd, r.repo }) {
				if (folder.empty()) continue;
				const std::string f = files::generic(fs::path(folder));
				const bool inside = session::same_folder(c, f) || (c.size() > f.size() && c.compare(0, f.size(), f) == 0 && c[f.size()] == '/');
				if (inside && (f.size() > best_len || (f.size() == best_len && best && r.updated > best->updated))) {
					best = &r;
					best_len = f.size();
				}
			}
		}
		if (best) return best->key;
	}
	return context_key_;
}

// ---------------------------------------------------------------------------
//  Session names: the user's, else the engine's, else one from the first prompt
// ---------------------------------------------------------------------------

void Sessions::rename_session(const std::string& key, const std::string& title) {
	SessionRecord* r = record(key);
	if (!r) return;
	const std::string name = session::clean_title(title);
	if (name == r->custom_title) return titles_changed(key);
	const std::string old = r->custom_title;
	r->custom_title = name;
	if (name.empty()) {
		// back to the automatic title (the engine's, else the first prompt's). Claude Code keeps
		// the last name it was given (it takes no empty one): the editor no longer shows it.
		if (r->auto_title == old) r->auto_title.clear();
		app_.status("Session title: automatic");
	} else if (session::AgentView* v = view_of(key); v && v->session().rename(name)) {
		r->claude_seen = name; // Claude Code has it (its transcript's custom-title): not news when read back
		app_.status("Session renamed: {}", name);
	} else {
		app_.status("Session renamed: {}", name); // kept by the editor (sent to Claude Code when it runs)
	}
	session::refresh_title(*r);
	save();
	titles_changed(key);
}

void Sessions::regenerate_title(const std::string& key) {
	SessionRecord* r = record(key);
	if (!r) return;
	session::AgentView* v = view_of(key);
	if (r->prompt.empty() && v) r->prompt = v->session().conversation().first_prompt();
	r->custom_title.clear();
	r->auto_title.clear();
	// what it is about: its first prompt, and the last one when the work moved on
	std::string about = r->prompt;
	if (v) {
		const std::string last = v->session().last_request();
		if (!last.empty() && last != r->prompt) about += "\n\n" + last.substr(0, 2000);
	}
	const bool asked = v && !about.empty() && v->session().generate_title(about, false);
	session::refresh_title(*r);
	save();
	titles_changed(key);
	if (asked) {
		app_.status("Asking {} for a title...", engine::Registry::get().engine(v->session().engine_id()).name());
		return;
	}
	if (about.empty()) {
		app_.status("Session title: from its first prompt");
		return;
	}
	// the engine has no title of its own (or the session is not open): one quick prompt on the
	// session's engine (its cheapest model, no tools, nothing kept); the first prompt's title stays
	// when it cannot answer
	engine::QuickRequest request;
	request.tier = engine::Tier::Cheap;
	request.prompt = "Write a short title (at most 6 words) for this coding session, from what was asked in it. "
					 "Answer with the title only: no quotes, no final period.\n\n---\n\n" +
		about.substr(0, 4000);
	const std::string engine_id = r->engine.empty() ? std::string("claude") : r->engine;
	const engine::QuickCommand command =
		engine::quick_prompt_async(engine_id, request, files::config_dir() / "cache" / "titles", [this, alive = std::weak_ptr<bool>(alive_), key](engine::QuickResult res) {
			const auto a = alive.lock();
			if (!a || !*a) return;
			SessionRecord* rec = record(key);
			std::string line = res.ok ? res.text.substr(0, res.text.find('\n')) : std::string();
			const std::string title = session::clean_title(line);
			if (!rec || title.empty() || !rec->custom_title.empty()) {
				if (!res.ok) app_.status("Session title: from its first prompt ({} could not answer)", res.name);
				return;
			}
			rec->auto_title = title;
			session::refresh_title(*rec);
			save();
			titles_changed(key);
			app_.status("Session title by {}: {}", res.name, title);
		});
	if (!command.error.empty()) app_.status("Session title: from its first prompt");
	else app_.status("Asking {} for a title...", command.name);
}

void Sessions::engine_titled(const std::string& key, const std::string& title, const std::string& source) {
	SessionRecord* r = record(key);
	const std::string name = session::clean_title(title);
	if (!r || name.empty()) return;
	if (source == "custom") {
		// a name Claude Code keeps (given here, or by /rename in another process); one the user took
		// back here (no name now, the same one as last seen) stays away
		if (r->custom_title.empty() && name == r->claude_seen) return;
		r->claude_seen = name;
		if (name == r->custom_title) return;
		r->custom_title = name;
	} else {
		if (source == "ai" && r->custom_title.empty() && r->engine.empty()) r->claude_seen = name;
		if (name == r->auto_title) return;
		r->auto_title = name;
	}
	const std::string before = r->title;
	session::refresh_title(*r);
	save();
	if (r->title != before) titles_changed(key);
}

std::string Sessions::session_line(const std::string& key, const std::string& time) const {
	const SessionRecord* r = nullptr;
	for (const auto& rec : records_) {
		if (rec.key == key) r = &rec;
	}
	if (!r) return time;
	const std::string where = r->cwd.empty() ? r->repo : r->cwd;
	std::string project = fs::path(r->repo.empty() ? where : r->repo).filename().string();
	// a project of a monorepo: its folder too ("app › web")
	if (!r->cwd.empty() && !r->repo.empty() && !files::same_path(fs::path(r->cwd), fs::path(r->repo))) {
		const std::string rel = files::relative_to(fs::path(r->cwd), fs::path(r->repo));
		if (!rel.empty() && !rel.starts_with("..") && !rel.starts_with("/")) project += " \xE2\x80\xBA " + rel;
	}
	// the branch checked out there, read from its .git (kept 20 s: the lists repaint often)
	std::string branch;
	if (!where.empty()) {
		auto& cached = branches_[where];
		const int64_t now = now_seconds();
		if (cached.first == 0 || now - cached.first > 20) cached = { now, session::head_branch(fs::path(where)) };
		branch = cached.second;
	}
	return session::session_subtitle(project, branch, time);
}

void Sessions::rename_inline(const std::string& key, std::function<Rid()> label) {
	post_ui([this, key, label = std::move(label), alive = std::weak_ptr<bool>(alive_)] {
		const auto a = alive.lock();
		const SessionRecord* r = a && *a ? record(key) : nullptr;
		if (!r) return;
		const std::string shown = r->title;
		const bool named = !r->custom_title.empty();
		session::InlineRename::shared().begin(label ? label() : R_INVALID_ID, shown, [this, key, shown, named](std::optional<std::string> text) {
			// unchanged: nothing pinned (an automatic title stays automatic)
			if (text && (named || session::clean_title(*text) != shown)) rename_session(key, *text);
			else titles_changed(key); // the lists waited while the field was open
		});
	});
}

void Sessions::rename_focused() {
	if (session::AgentView* v = focus_view(); v && v->valid()) {
		v->show();
		v->begin_rename();
		return;
	}
	const std::string key = selected_key_.empty() ? context_key_ : selected_key_;
	const SessionRecord* r = record(key);
	if (!r) return app_.status("No session to rename: open one first.");
	// no tab to edit it in: a small dialog
	if (const auto text = prompt_text(app_.window(), "Rename Session", "The session's name (empty: the automatic title)", r->title)) rename_session(key, *text);
}

void Sessions::session_menu(const std::string& key, float x, float y, std::function<void()> rename) {
	menu_key_ = key;
	menu_rename_ = std::move(rename);
	if (session_menu_ != R_INVALID_ID) Rwidget_destroy(session_menu_);
	session_menu_ = Rwidget_create(R_WIDGET_MENU);
	auto add = [this](const char* text, uintptr_t id) {
		const Rid item = Rmenu_add_item(session_menu_, text);
		Rmenu_item_set_clicked_callback(item, &Sessions::on_session_menu, this);
		Rwidget_set_user_handle(item, reinterpret_cast<void*>(id));
		return item;
	};
	add("Open", 1);
	Rmenu_add_separator(session_menu_);
	const Rid rename_item = add("Rename\xE2\x80\xA6", 2);
	Rmenu_item_set_shortcut(rename_item, R_KEY_F2, 0);
	add("Generate Title", 3);
	const SessionRecord* r = record(key);
	if (r && !r->custom_title.empty()) add("Use Automatic Title", 4);
	Rmenu_open(session_menu_, app_.window(), x, y);
}

void Sessions::on_session_menu(Rid item, void* user_data) {
	auto* self = static_cast<Sessions*>(user_data);
	const auto id = reinterpret_cast<uintptr_t>(Rwidget_get_user_handle(item));
	const std::string key = self->menu_key_;
	auto rename = self->menu_rename_;
	// after the menu closed (the field must get the keyboard)
	post_ui([self, id, key, rename] {
		switch (id) {
		case 1: self->open_session(key); break;
		case 2:
			if (rename) rename();
			else if (const SessionRecord* r = self->record(key)) {
				if (const auto text = prompt_text(self->app_.window(), "Rename Session", "The session's name (empty: the automatic title)", r->title))
					self->rename_session(key, *text);
			}
			break;
		case 3: self->regenerate_title(key); break;
		case 4: self->rename_session(key, {}); break;
		default: break;
		}
	});
}

bool Sessions::tab_menu(Rid page, float x, float y) {
	for (const auto& v : views_) {
		if (!v || !v->valid() || v->root() != page) continue;
		const std::string key = v->key();
		session_menu(key, x, y, [this, key] {
			if (session::AgentView* w = view_of(key)) {
				w->show();
				w->begin_rename();
			}
		});
		return true;
	}
	return false;
}

void Sessions::titles_changed(const std::string& key) {
	if (session::AgentView* v = view_of(key)) v->titles_changed();
	if (key == context_key_ && !key.empty()) {
		if (const SessionRecord* r = record(key)) app_.workspace().set_context_label("\xE2\x9C\xA6 " + session::middle_ellipsis(session::shown_title(*r), 48));
	}
	refresh_list();
	app_.explorer().refresh_session_rows();
	activity_changed(); // the inbox, the board
}

std::string Sessions::session_title(const std::string& key) const {
	for (const auto& r : records_) {
		if (r.key == key) return session::shown_title(r);
	}
	return {};
}

fs::path Sessions::session_folder(const std::string& key) const {
	for (const auto& r : records_) {
		if (r.key == key) return fs::path(r.cwd.empty() ? r.repo : r.cwd);
	}
	return {};
}

bool Sessions::add_session_place(const std::string& key, const fs::path& dir, std::string& message) {
	const fs::path place = session::place_of_dir(dir, files::home());
	if (place.empty()) {
		message = files::generic(dir) + " is not a place: a place is a folder with its own .git (a repository or worktree root), never the home folder";
		return false;
	}
	// the context's session: a folder of the workspace now; another session: saved with it
	if (key == context_key_ && !context_key_.empty()) {
		app_.workspace().add_folders({ place });
	} else {
		const fs::path file = session::session_workspace_file(key);
		WorkspaceFile ws;
		if (const auto old = WorkspaceFile::load(file)) ws = *old;
		const bool known = std::any_of(ws.folders.begin(), ws.folders.end(), [&](const fs::path& f) { return files::same_path(f, place); });
		if (!known) {
			ws.folders.push_back(place);
			ws.names.resize(ws.folders.size());
			std::error_code error;
			fs::create_directories(file.parent_path(), error);
			ws.save(file);
		}
	}
	// it was removed by the user before: asked again explicitly, it comes back
	std::vector<fs::path> removed = session::load_removed(key);
	if (std::erase_if(removed, [&](const fs::path& r) { return files::same_path(r, place); }) > 0) session::save_removed(key, removed);
	message = "Added " + files::generic(place) + " to the session's places";
	return true;
}

void Sessions::set_session_status(const std::string& key, AgentStatus status) {
	status.time = now_seconds();
	if (session::AgentView* v = view_of(key)) v->set_agent_status(status.text, status.state);
	const bool waiting = status.state == "waiting";
	statuses_[key] = std::move(status);
	if (waiting) attention(key);
	else activity_changed();
	app_.explorer().refresh_claude();
}

const Sessions::AgentStatus* Sessions::session_status(const std::string& key) const {
	const auto it = statuses_.find(key);
	return it == statuses_.end() ? nullptr : &it->second;
}

std::vector<Sessions::ReviewMark>& Sessions::reviews_of(const std::string& key) const {
	auto it = reviews_.find(key);
	if (it != reviews_.end()) return it->second;
	std::vector<ReviewMark> list;
	std::string text;
	if (files::read(review_file(key), text)) {
		if (const auto v = Json::parse(text); v && v->is_object()) {
			for (const Json& m : (*v)["files"].items()) {
				ReviewMark mark;
				mark.path = m["path"].as_string();
				mark.note = m["note"].as_string();
				mark.time = static_cast<int64_t>(m["time"].as_number());
				if (!mark.path.empty()) list.push_back(std::move(mark));
			}
		}
	}
	return reviews_.emplace(key, std::move(list)).first->second;
}

const std::vector<Sessions::ReviewMark>& Sessions::review_marks(const std::string& key) const { return reviews_of(key); }

void Sessions::mark_for_review(const std::string& key, std::vector<ReviewMark> marks, const std::string& summary) {
	std::vector<ReviewMark>& list = reviews_of(key);
	const int64_t now = now_seconds();
	for (ReviewMark& m : marks) {
		m.time = now;
		// asked again: the newest note, back on top
		std::erase_if(list, [&](const ReviewMark& old) { return files::same_path(old.path, m.path); });
		list.insert(list.begin(), std::move(m));
	}
	// a file asked again leaves the "reviewed" set of its session, so it shows as to review
	if (SessionRecord* r = record(key)) {
		for (const ReviewMark& m : list) {
			if (m.time != now) continue;
			for (auto it = r->reviewed.begin(); it != r->reviewed.end();) {
				const bool same = files::same_path(fs::path(*it), fs::path(m.path)) ||
					(m.path.size() > it->size() && m.path.compare(m.path.size() - it->size(), it->size(), *it) == 0 && m.path[m.path.size() - it->size() - 1] == '/');
				it = same ? r->reviewed.erase(it) : std::next(it);
			}
		}
		save();
	}
	Json files_json = Json::array();
	for (const ReviewMark& m : list) files_json.push(Json::object({ { "path", m.path }, { "note", m.note }, { "time", static_cast<double>(m.time) } }));
	const fs::path file = review_file(key);
	std::error_code error;
	fs::create_directories(file.parent_path(), error);
	files::write(file, Json::object({ { "summary", summary }, { "files", std::move(files_json) } }).dump());
	if (session::AgentView* v = view_of(key)) {
		v->refresh_changes();
		v->update_ai(); // the flags on top of AI CHANGES
	}
	attention(key);
	app_.status("The agent asks you to review {} file{}{}", marks.size(), marks.size() == 1 ? "" : "s", summary.empty() ? std::string() : ": " + summary);
	working_.clear(); // the places' counts are rebuilt
	update_working();
}

void Sessions::review_done(const std::string& key, const std::string& path) {
	std::vector<ReviewMark>& list = reviews_of(key);
	const size_t before = list.size();
	std::erase_if(list, [&](const ReviewMark& m) { return files::same_path(fs::path(m.path), fs::path(path)); });
	if (list.size() == before) return;
	Json files_json = Json::array();
	for (const ReviewMark& m : list) files_json.push(Json::object({ { "path", m.path }, { "note", m.note }, { "time", static_cast<double>(m.time) } }));
	files::write(review_file(key), Json::object({ { "summary", std::string() }, { "files", std::move(files_json) } }).dump());
	if (session::AgentView* v = view_of(key)) v->update_ai();
	activity_changed();
}

bool Sessions::show_session_diff(const std::string& key, const fs::path& file, const fs::path& place, std::string& message) {
	session::AgentView* v = view_of(key);
	if (!v) {
		message = "the session has no tab open in the editor";
		return false;
	}
	v->show();
	const auto& groups = v->groups();
	if (!file.empty()) {
		for (size_t gi = 0; gi < groups.size(); ++gi) {
			const auto& g = groups[gi];
			for (const session::ReviewFile& f : g.files) {
				const fs::path full = g.root.empty() ? fs::path(f.path) : g.root / fs::path(f.path);
				if (files::same_path(full, file)) {
					v->show_diff(gi, f.path);
					message = "Showing the diff of " + files::generic(full);
					return true;
				}
			}
		}
		message = files::generic(file) + " has no change the session knows of";
		return false;
	}
	if (!place.empty()) {
		for (size_t gi = 0; gi < groups.size(); ++gi) {
			if (!groups[gi].root.empty() && files::same_path(groups[gi].root, place)) {
				v->diff_group(gi);
				message = "Showing the diff of " + files::generic(place);
				return true;
			}
		}
		message = files::generic(place) + " is not one of the session's places";
		return false;
	}
	v->show_all_diffs();
	message = "Showing everything the session changed";
	return true;
}

void Sessions::open_touched(const WorkingProject& project, const std::string& path) {
	const fs::path full = project.root.empty() ? fs::path(path) : project.root / fs::path(path);
	const auto file = std::find_if(project.files.begin(), project.files.end(), [&](const WorkingProject::File& f) { return f.path == path; });
	session::AgentView* v = view_of(project.session);
	if (v && !project.root.empty() && file != project.files.end() && file->status != ' ') {
		const auto& groups = v->groups();
		for (size_t gi = 0; gi < groups.size(); ++gi) {
			if (files::same_path(groups[gi].root, project.root)) {
				v->show_diff(gi, path);
				return;
			}
		}
	}
	app_.docs().open(full);
}

} // namespace ed

namespace ed {

session::ClipList* Sessions::clips_of(const std::string& key) {
	if (key.empty()) return nullptr;
	auto& slot = clips_[key];
	if (!slot) {
		slot = std::make_unique<session::ClipList>(session::clips_file(key));
		slot->load();
	}
	return slot.get();
}

void Sessions::clips_changed(const std::string& key) {
	const session::ClipList* list = clips_of(key);
	if (session::AgentView* v = view_of(key)) v->set_clip_count(list ? list->items().size() : 0);
	if (clips_modal_) clips_modal_->refresh(key);
}

void Sessions::save_clip(const std::string& key, int block, const std::string& text, std::string source, std::string emoji) {
	session::ClipList* list = clips_of(key);
	if (!list) return;
	session::Clip c;
	c.text = text;
	c.block = block;
	session::AgentView* v = view_of(key);
	// who said it: the teammate of that message (a report), else the session's main one
	if (source.empty() && v && block >= 0 && static_cast<size_t>(block) < v->session().conversation().size()) {
		const session::Block& b = v->session().conversation().blocks()[static_cast<size_t>(block)];
		if (b.kind == session::Block::Kind::User) source = "You";
		else {
			const team::Teammate& who = app_.team().who(b.agent.empty() ? v->session().agent() : b.agent);
			source = who.name;
			emoji = who.emoji;
		}
		c.block_start = v->block_text(block).substr(0, 64);
	}
	c.source = std::move(source);
	c.emoji = std::move(emoji);
	if (list->add(std::move(c)).empty()) return;
	list->save();
	clips_changed(key);
	app_.toast().show(Toast::Kind::Info, "\xF0\x9F\x93\x8C Saved to the session's clips", "Open", [this, key] { show_clips(key); }, 3.0);
}

void Sessions::save_selection_clip() {
	session::AgentView* v = focus_view();
	const std::string key = v ? v->key() : context_key_;
	if (key.empty()) {
		app_.status("Session clips: open an AI session first.");
		return;
	}
	// the chat's selection first, else the selection of the file in front
	if (v) {
		if (const std::string chat = v->chat_selection(); !chat.empty()) {
			save_clip(key, -1, chat);
			return;
		}
	}
	if (Document* doc = app_.docs().current()) {
		if (const std::string text = doc->selected_text(); !text.empty()) {
			save_clip(key, -1, text, "You", "");
			return;
		}
	}
	app_.status("Session clips: select some text first (in the chat or in a file).");
}

void Sessions::show_clips(const std::string& key) {
	if (!clips_modal_) {
		session::ClipsModal::Host host;
		host.clips = [this](const std::string& k) { return clips_of(k); };
		host.changed = [this](const std::string& k) { clips_changed(k); };
		host.insert = [this](const std::string& k, const std::string& text) {
			if (session::AgentView* view = view_of(k)) view->insert_into_composer(text);
		};
		host.jump = [this](const std::string& k, int block, const std::string& start) {
			session::AgentView* view = view_of(k);
			return view && view->jump_to_block(block, start);
		};
		host.title = [this](const std::string& k) { return session_title(k); };
		clips_modal_ = std::make_unique<session::ClipsModal>(app_, std::move(host));
	}
	clips_modal_->open(key);
}

} // namespace ed

namespace ed {

void Sessions::set_zen(bool on) {
	zen_ = on;
	for (const auto& v : views_) {
		if (v->valid()) v->set_zen(on);
	}
}

// ---------------------------------------------------------------------------
//  What waits for the user (the inbox) and background sessions (routines)
// ---------------------------------------------------------------------------

std::vector<Sessions::Waiting> Sessions::waiting_items() {
	std::vector<Waiting> out;
	for (auto& v : views_) {
		if (!v->valid()) continue;
		const SessionRecord* r = record(v->key());
		Waiting w;
		w.key = v->key();
		w.title = r && !r->title.empty() ? r->title : session::derive_title(v->session().conversation().title());
		if (w.title.empty()) w.title = "New session";
		w.agent = v->session().agent();
		w.folder = files::generic(v->session().cwd());
		const auto& blocks = v->session().conversation().blocks();
		for (size_t i = 0; i < blocks.size(); ++i) {
			const session::Block& b = blocks[i];
			if (b.kind != session::Block::Kind::Approval || b.answer != session::Block::Answer::Pending) continue;
			if (!b.forward_key.empty()) continue; // another session's prompt: listed as that session's
			Waiting::Prompt p;
			p.block = i;
			p.tool = b.tool_name;
			p.arg = b.tool_arg;
			p.why = b.text;
			p.agent = b.agent;
			p.elicitation = b.request_kind == "elicitation";
			p.question = b.tool_name == session::kAskTool;
			p.when = b.when;
			w.prompts.push_back(std::move(p));
		}
		w.stall = v->stalled();
		if (v->paused()) {
			w.paused = v->paused_label();
			std::string quoted = "> " + v->resume_text();
			for (size_t at = quoted.find('\n'); at != std::string::npos; at = quoted.find('\n', at + 1)) quoted.insert(at + 1, "> ");
			w.paused_detail = v->resume_at() > 0
				? std::format("A usage limit stopped it. It resumes by itself at {} and is told:\n\n{}", session::clock_label(v->resume_at(), now_seconds()), quoted)
				: std::string("A usage limit stopped it; it does not resume by itself. **Resume now** once the limit has reset.");
			w.paused_since = v->paused_since();
		}
		if (const AgentStatus* st = session_status(v->key()); st && st->state == "waiting") {
			w.status = st->text;
			w.status_time = st->time;
		}
		w.reviews = review_marks(v->key());
		for (const auto& g : v->groups()) {
			if (g.conflicts > 0) w.conflicts.emplace_back(files::generic(g.root), g.conflicts);
		}
		if (w.prompts.empty() && w.stall.empty() && w.paused.empty() && w.status.empty() && w.reviews.empty() && w.conflicts.empty()) continue;
		out.push_back(std::move(w));
	}
	return out;
}

void Sessions::answer_prompt(const std::string& key, size_t block, bool allow) {
	session::AgentView* v = view_of(key);
	if (!v) return;
	const auto& blocks = v->session().conversation().blocks();
	if (block >= blocks.size() || blocks[block].kind != session::Block::Kind::Approval) return;
	if (blocks[block].tool_name == session::kAskTool && allow) {
		open_session(key); // a question: answered in its chat
		return;
	}
	v->session().answer(block, allow ? session::Block::Answer::Allowed : session::Block::Answer::Denied);
	activity_changed();
}

void Sessions::stalled_action(const std::string& key, bool stop) {
	if (session::AgentView* v = view_of(key)) stop ? v->stop_stalled() : v->resume_stalled();
}

void Sessions::paused_action(const std::string& key, const std::string& action) {
	session::AgentView* v = view_of(key);
	if (!v) return;
	if (action == "resume") v->resume_after_limit(false);
	else if (action == "cancel") v->cancel_auto_resume();
	else if (action == "edit") v->edit_resume_message();
	activity_changed();
}

void Sessions::notify_resumed(const std::string& key) {
	session::AgentView* v = view_of(key);
	const SessionRecord* r = record(key);
	if (!v) return;
	const team::Teammate& who = app_.team().who(v->session().agent());
	const std::string name = r ? session::shown_title(*r) : std::string();
	const std::string text = std::format("{} resumed after the usage limit", who.name);
	app_.toast().show_as(app_.team().texture(who.mascot, who.color), Toast::Kind::Info, name.empty() ? text : std::format("{} ({})", text, name), "Open",
		[this, key] { open_session(key); }, 10.0);
	app_.status("{}", text);
	if (!Rwindow_is_active(app_.window())) notify(std::format("{} {}{}", who.emoji, who.name, name.empty() ? "" : " \xC2\xB7 " + name), text, app_.team().mascot_png(who));
}

bool Sessions::session_busy(const std::string& key) {
	session::AgentView* v = view_of(key);
	if (!v) return false;
	const auto st = v->session().state();
	return st == session::AgentSession::State::Working || st == session::AgentSession::State::Waiting || st == session::AgentSession::State::Starting;
}

std::string Sessions::start_background(const fs::path& cwd, const std::string& prompt, const Background& how,
	std::function<void(const std::string&, const std::string&, bool)> done) {
	if (cwd.empty() || prompt.empty()) return {};
	const fs::path root = session::find_repo_root(cwd);
	SessionRecord fresh;
	fresh.key = std::format("{}-{}", now_seconds(), ++counter_);
	fresh.repo = files::generic(root.empty() ? cwd : root);
	fresh.cwd = files::generic(cwd);
	fresh.started = fresh.updated = now_seconds();
	fresh.agent = how.agent;
	fresh.auto_title = how.title; // the routine's name for it (the user can rename it)
	fresh.prompt = prompt.substr(0, 2000);
	session::refresh_title(fresh);
	fresh.mode = how.mode.empty() || how.mode == "bypassPermissions" ? std::string("default") : how.mode;
	if (const std::string& id = engine::Registry::get().engine(engine_for(how.agent, how.engine)).id(); id != "claude") fresh.engine = id;
	if (!how.model.empty()) fresh.model = how.model;
	else if (const engine::EngineProfile* p = engine::Registry::get().engine(fresh.engine.empty() ? std::string("claude") : fresh.engine).profile_of(); p && !p->model.empty())
		fresh.model = p->model;
	records_.insert(records_.begin(), std::move(fresh));
	const std::string key = records_.front().key;
	quiet_.insert(key);
	origins_[key] = how.origin.empty() ? std::string("background") : how.origin;
	if (how.draft && approvals_) approvals_->set_draft(key, true);
	// its view, not shown: its tab opens from AI SESSIONS or the inbox
	{
		const std::string keep_selected = selected_key_;
		session::AgentView* v = open_view(records_.front(), false, false);
		selected_key_ = keep_selected;
		if (!v) {
			quiet_.erase(key);
			return {};
		}
		v->set_background(true);
		std::weak_ptr<bool> alive = alive_;
		auto previous = v->session().on_turn_finished;
		v->session().on_turn_finished = [this, alive, key, previous, done]() {
			if (previous) previous();
			const auto a = alive.lock();
			if (!a || !*a) return;
			session::AgentView* view = view_of(key);
			if (!view) return;
			const session::Conversation& conv = view->session().conversation();
			std::string said;
			bool failed = conv.last_turn().error;
			for (size_t i = conv.size(); i-- > 0;) {
				const session::Block& b = conv.blocks()[i];
				if (b.kind == session::Block::Kind::User) break;
				if (b.kind == session::Block::Kind::Text && b.agent.empty()) said = said.empty() ? b.text : b.text + "\n\n" + said;
				if (b.kind == session::Block::Kind::Error) failed = true;
			}
			if (done) done(key, said, failed);
		};
		v->session().send(prompt);
	}
	save();
	refresh_list();
	app_.explorer().refresh_session_rows();
	return key;
}

// ---- the Agents Board ----

std::vector<session::AgentView*> Sessions::open_views() {
	std::vector<session::AgentView*> out;
	for (auto& v : views_) {
		if (v->valid()) out.push_back(v.get());
	}
	return out;
}

const SessionRecord* Sessions::find_record(const std::string& id) const {
	if (id.empty()) return nullptr;
	for (const auto& r : records_) {
		if (r.key == id) return &r;
	}
	return session::record_of_engine_id(const_cast<std::vector<SessionRecord>&>(records_), id);
}

void Sessions::set_reviewed(const std::string& key, const std::string& path, bool reviewed) {
	SessionRecord* r = record(key);
	if (!r) return;
	// GIT CHANGES keys a file of the session's own repository by its path in it, any other by its absolute path
	const std::string absolute = files::generic(fs::path(path));
	std::string relative;
	if (!r->repo.empty()) {
		const std::string root = files::generic(fs::path(r->repo));
		if (absolute.size() > root.size() + 1 && absolute.starts_with(root) && absolute[root.size()] == '/') relative = absolute.substr(root.size() + 1);
	}
	if (reviewed) r->reviewed.insert(relative.empty() ? absolute : relative);
	else {
		r->reviewed.erase(absolute);
		if (!relative.empty()) r->reviewed.erase(relative);
	}
	save();
	if (reviewed) review_done(key, absolute);
	if (session::AgentView* v = view_of(key)) v->refresh_changes();
	activity_changed();
}

} // namespace ed
