#include "board/board.hpp"
#include "flow/flow_center.hpp"
#include "agentmsg/agentmsg_center.hpp"

#include "app/editor_app.hpp"
#include "analytics/usage_window.hpp"
#include "board/board_index.hpp"
#include "session/activity.hpp"
#include "session/agent_protocol.hpp"
#include "session/agent_view.hpp"
#include "session/ai_changes.hpp"
#include "session/chat_view.hpp"
#include "session/session_model.hpp"
#include "session/sessions.hpp"
#include "session/resume_picker.hpp"
#include "session/usage_limit.hpp"
#include "core/crash.hpp"
#include "core/files.hpp"
#include "core/modal_panel.hpp"
#include "core/rich_list.hpp"
#include "core/toast.hpp"
#include "editor/document_manager.hpp"
#include "engine/engine.hpp"
#include "git/diff_view.hpp"
#include "git/git.hpp"
#include "remote/target.hpp"
#include "team/team.hpp"

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <format>
#include <set>

namespace ed {

using board::Kind;
using board::Outcome;
using board::Task;

namespace {

int64_t now_seconds() {
	return std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count();
}

// the buttons of the sheet, by name (their user handle: the index)
const char* const kButtons[] = { "board.view.board", "board.view.timeline", "board.view.flow", "board.view.queue", "board.f.range", "board.f.project", "board.f.agent", "board.f.engine",
	"board.f.outcome", "board.csv", "board.d.tab.summary", "board.d.tab.files", "board.d.tab.steps", "board.d.copy", "board.d.rerun",
	"board.d.continue", "board.d.open", "board.usage" };

const char* const kRanges[] = { "Today", "Last 7 days", "Last 30 days", "All time" };
const char* const kRangeCaptions[] = { "DONE \xC2\xB7 TODAY", "DONE \xC2\xB7 7 DAYS", "DONE \xC2\xB7 30 DAYS", "DONE" };

std::string one_line(std::string s, size_t max = 140) {
	for (char& c : s) {
		if (c == '\n' || c == '\r' || c == '\t') c = ' ';
	}
	if (s.size() > max) {
		size_t n = max;
		while (n > 0 && (static_cast<unsigned char>(s[n]) & 0xC0) == 0x80) --n;
		s = s.substr(0, n) + "\xE2\x80\xA6";
	}
	return s;
}

RichList::Seg seg(std::string text, RichList::Tone tone = RichList::Tone::Text) {
	RichList::Seg s;
	s.text = std::move(text);
	s.tone = tone;
	return s;
}

RichList::Tone outcome_tone(Outcome o) {
	switch (o) {
	case Outcome::Done: return RichList::Tone::Success;
	case Outcome::Failed: return RichList::Tone::Danger;
	case Outcome::Stopped: return RichList::Tone::Dim;
	case Outcome::Limit: return RichList::Tone::Warning;
	default: return RichList::Tone::Info;
	}
}

RichList::Icon outcome_icon(Outcome o) {
	switch (o) {
	case Outcome::Done: return RichList::Icon::Passed;
	case Outcome::Failed: return RichList::Icon::Failed;
	case Outcome::Stopped: return RichList::Icon::Canceled;
	case Outcome::Limit: return RichList::Icon::Manual;
	default: return RichList::Icon::Running;
	}
}

bool is_failure(Outcome o) { return o == Outcome::Failed || o == Outcome::Stopped || o == Outcome::Limit; }

std::string kind_word(Kind k) { return k == Kind::Subagent ? "subagent" : k == Kind::Background ? "background command" : "main agent"; }

// the detail's text: its final words first, then what it left behind (paths relative to its folder)
std::string detail_markdown(const Task& t) {
	auto rel = [&](const std::string& path) {
		if (!t.cwd.empty() && path.size() > t.cwd.size() + 1 && path.starts_with(t.cwd) && path[t.cwd.size()] == '/') return path.substr(t.cwd.size() + 1);
		return path;
	};
	std::string md = !t.summary.empty() ? t.summary + "\n"
		: t.outcome == Outcome::Running ? std::string("*Still at work.*\n")
										: std::string("*No final words: the task ended without a report.*\n");
	if (!t.files.empty()) {
		md += std::format("\n**Files changed** \u00b7 +{} \u2212{}\n\n", t.added(), t.removed());
		for (size_t i = 0; i < t.files.size() && i < 12; ++i)
			md += std::format("- `{}` +{} \u2212{}{}\n", rel(t.files[i].path), t.files[i].added, t.files[i].removed, t.files[i].created ? " (new)" : "");
		if (t.files.size() > 12) md += std::format("- \u2026 and {} more (Files tab)\n", t.files.size() - 12);
	}
	if (!t.commits.empty()) {
		md += "\n**Commits**\n\n";
		for (const board::Commit& c : t.commits) md += std::format("- `{}` {}{}\n", c.hash, c.subject, c.pushed ? " \u00b7 pushed" : "");
	}
	if (!t.checks.empty()) {
		md += "\n**Builds & tests**\n\n";
		for (const board::Check& c : t.checks) {
			const char* mark = c.state == board::Check::State::Passed ? "\u2713" : c.state == board::Check::State::Failed ? "\u2715" : "\u25a0";
			md += std::format("- {} `{}`\n", mark, c.label);
		}
	}
	if (!t.pipelines.empty()) {
		md += "\n**Pipelines**\n\n";
		for (const board::Pipeline& p : t.pipelines)
			md += std::format("- {} `{}`{}\n", p.starts ? "started by" : "watched with", p.command, p.url.empty() ? std::string() : " \u00b7 " + p.url);
	}
	if (!t.mrs.empty()) {
		md += "\n**Merge requests**\n\n";
		for (const board::MergeRequest& m : t.mrs) md += "- " + m.url + "\n";
	}
	if (t.kind == Kind::Main && !t.prompt.empty() && t.prompt != t.title) md += "\n**Prompt**\n\n> " + one_line(t.prompt, 600) + "\n";
	return md;
}

} // namespace

Board::Board(EditorApp& app) : Module(app), index_(std::make_shared<board::BoardIndex>(files::config_dir() / "board")) {}

Board::~Board() { *alive_ = false; }

Rid Board::w(const char* name) {
	if (const auto it = w_.find(name); it != w_.end()) return it->second;
	const Rid id = root_ == R_INVALID_ID ? R_INVALID_ID : find_widget(root_, name);
	w_[name] = id;
	return id;
}

void Board::init() {
	auto& c = app_.commands();
	c.add("board.show", "Bots Board... (what every bot does now, every task done)", "Mod+Alt+B", [this] { open(); });
	c.add("board.export_csv", "Bots Board: Export History as CSV...", "", [this] {
		open();
		export_csv({});
	});
	// what the sessions do changed: the live part again (coalesced), the costs of turns that ended
	app_.sessions().on_activity([this, alive = std::weak_ptr<bool>(alive_)] {
		const auto a = alive.lock();
		if (!a || !*a) return;
		note_costs();
		if (is_open()) schedule_live();
	});
}

void Board::shutdown() {
	*alive_ = false;
	live_timer_.cancel();
	tick_timer_.cancel();
	search_timer_.cancel();
	open_timer_.cancel();
}

bool Board::is_open() const { return modal_ && modal_->visible(); }

// a turn that ended in an open session: its cost kept (transcripts carry none)
void Board::note_costs() {
	for (session::AgentView* v : app_.sessions().open_views()) {
		const session::TurnStats& s = v->session().conversation().last_turn();
		if (s.cost_usd <= 0.0) continue;
		auto& seen = turn_seen_[v->key()];
		if (seen.first == s.seconds && seen.second == s.cost_usd) continue;
		const bool first = seen.first == 0.0 && seen.second == 0.0;
		seen = { s.seconds, s.cost_usd };
		// the first look at a session restored from its transcript: its last turn is no new one
		if (first && !v->session().running()) continue;
		const std::string id = v->session().session_id();
		if (id.empty()) continue;
		auto index = index_;
		const int64_t when = now_seconds();
		const double usd = s.cost_usd;
		run_async([index, id, when, usd] { index->add_cost(id, when, usd); });
	}
}

void Board::open() {
	if (!build()) return;
	collect_live();
	modal_->open();
	reindex(true);
	refilter();
	update_tick();
}

bool Board::build() {
	if (modal_) return root_ != R_INVALID_ID;
	const Rid find = app_.widget("findwidget");
	const Rid overlay = find != R_INVALID_ID ? Rwidget_get_parent(find) : R_INVALID_ID;
	if (overlay == R_INVALID_ID) return false;
	modal_ = std::make_unique<ModalPanel>(overlay, files::generic(app_.ui_dir()), "Bots Board", "grid", "board.content");
	modal_->set_size_policy("board", 0.94f, 0.9f);
	root_ = Rwidget_create_from_xml_file(files::generic(app_.ui_dir() / "panels" / "board.xml").c_str());
	if (root_ == R_INVALID_ID) return false;
	Rwidget_add_child(modal_->content(), root_);
	Rslot_set_fill(root_, 1.0f);
	for (size_t i = 0; i < std::size(kButtons); ++i) {
		const Rid b = w(kButtons[i]);
		if (b == R_INVALID_ID) continue;
		Rwidget_set_user_handle(b, reinterpret_cast<void*>(static_cast<uintptr_t>(i)));
		Rbutton_set_clicked_callback(b, &Board::on_button, this);
	}
	search_ = w("board.search");
	if (search_ != R_INVALID_ID) Rtext_input_set_changed_callback(search_, &Board::on_search, this);
	auto make_list = [this](std::unique_ptr<RichList>& list, const char* box, const char* empty, bool cards) {
		list = std::make_unique<RichList>();
		list->set_cards(cards);
		list->set_empty_text(empty);
		if (const Rid b = w(box); b != R_INVALID_ID) {
			Rwidget_add_child(b, list->widget());
			Rslot_set_fill(list->widget(), 1.0f);
		}
	};
	const char* const empties[] = { "No bot is working.", "Nothing waits for you.", "No task done in this range.", "Nothing failed or stopped." };
	for (int i = 0; i < 4; ++i) {
		const std::string box = std::format("board.col.{}", i);
		make_list(columns_[i], box.c_str(), empties[i], true);
		RichList* list = columns_[i].get();
		list->on_select = [this, i, list](int) {
			if (const RichList::Row* r = list->selected_row()) select(r->key, i);
		};
		list->on_activate = [this, list](int) {
			const RichList::Row* r = list->selected_row();
			if (!r) return;
			if (const Task* t = task(r->key)) open_task(*t, {});
			else if (r->key.starts_with("live:") || r->key.starts_with("prompt:")) act_live(r->key, "open");
		};
		list->on_action = [this, list](int index, const std::string& action) {
			if (index < 0 || static_cast<size_t>(index) >= list->rows().size()) return;
			const std::string id = list->rows()[static_cast<size_t>(index)].key;
			post_ui([this, id, action] { act_live(id, action); });
		};
	}
	make_list(timeline_, "board.timeline", "No task in this range.", false);
	timeline_->on_select = [this](int) {
		if (const RichList::Row* r = timeline_->selected_row(); r && !r->header) select(r->key, 4);
	};
	timeline_->on_activate = [this](int) {
		const RichList::Row* r = timeline_->selected_row();
		if (!r || r->header) return;
		if (const Task* t = task(r->key)) open_task(*t, {});
		else act_live(r->key, "open");
	};
	timeline_->on_action = [this](int index, const std::string& action) {
		if (index < 0 || static_cast<size_t>(index) >= timeline_->rows().size()) return;
		const std::string id = timeline_->rows()[static_cast<size_t>(index)].key;
		post_ui([this, id, action] { act_live(id, action); });
	};
	make_list(files_, "board.d.files", "This task changed no file.", false);
	files_->on_action = [this](int index, const std::string& action) {
		if (index < 0 || static_cast<size_t>(index) >= files_->rows().size()) return;
		const std::string path = files_->rows()[static_cast<size_t>(index)].key;
		post_ui([this, path, action] { file_action(path, action); });
	};
	files_->on_activate = [this](int index) {
		if (index < 0 || static_cast<size_t>(index) >= files_->rows().size()) return;
		const std::string path = files_->rows()[static_cast<size_t>(index)].key;
		post_ui([this, path] { file_action(path, "diff"); });
	};
	make_list(steps_list_, "board.d.steps", "No step.", false);
	conv_ = std::make_unique<session::Conversation>();
	summary_ = std::make_unique<session::ChatView>(Rfont_get_default(), app_.code_font(), app_.config().font_size);
	summary_->set_conversation(conv_.get());
	summary_->fold_steps = false;
	summary_->document = true;
	summary_->on_open_location = [this](const fs::path& path, int line, int column, int, bool) {
		app_.docs().open_at(path, { std::max(0, line - 1), std::max(0, column - 1) });
		modal_->close();
	};
	if (const Rid box = w("board.d.summary"); box != R_INVALID_ID) {
		Rwidget_add_child(box, summary_->widget());
		Rslot_set_fill(summary_->widget(), 1.0f);
	}
	modal_->on_open = [this] {
		if (view_ == View::Timeline) timeline_->focus();
		else columns_[0]->focus();
	};
	modal_->on_close = [this] { tick_timer_.cancel(); };
	return true;
}

void Board::on_button(Rid button, void* user_data) {
	auto* self = static_cast<Board*>(user_data);
	const size_t i = reinterpret_cast<uintptr_t>(Rwidget_get_user_handle(button));
	if (i >= std::size(kButtons)) return;
	const std::string name = kButtons[i];
	post_ui([self, name] {
		const Task* t = self->task(self->selected_);
		if (name == "board.view.board") self->set_view(View::Board);
		else if (name == "board.view.timeline") self->set_view(View::Timeline);
		else if (name == "board.view.flow") self->show_flow();
		else if (name == "board.view.queue") self->show_queue();
		else if (name == "board.f.range") self->open_filter_menu(0);
		else if (name == "board.f.project") self->open_filter_menu(1);
		else if (name == "board.f.agent") self->open_filter_menu(2);
		else if (name == "board.f.engine") self->open_filter_menu(3);
		else if (name == "board.f.outcome") self->open_filter_menu(4);
		else if (name == "board.csv") self->export_csv({});
		else if (name == "board.usage") { // what the bots spent: AI: Token Usage
			self->modal_->close();
			self->app_.usage().open();
		}
		else if (name == "board.d.tab.summary") self->show_tab(Tab::Summary);
		else if (name == "board.d.tab.files") self->show_tab(Tab::Files);
		else if (name == "board.d.tab.steps") self->show_tab(Tab::Steps);
		else if (name == "board.d.copy") {
			if (!t) return;
			Rclipboard_set_text(board::task_markdown(*t, self->who_of(*t)).c_str());
			self->app_.status("Task copied as Markdown: {}", one_line(t->title, 60));
		} else if (name == "board.d.rerun") {
			if (!t) return;
			self->modal_->close();
			self->app_.sessions().prompt_in(t->cwd.empty() ? fs::current_path() : fs::path(t->cwd), t->prompt.empty() ? t->title : t->prompt);
		} else if (name == "board.d.continue") {
			if (!t) return;
			std::string draft = std::format("Continue this task: \"{}\".", one_line(t->title, 160));
			if (!t->summary.empty()) draft += "\n\nWhere it stood: " + one_line(t->summary, 400);
			self->open_task(*t, draft);
		} else if (name == "board.d.open") {
			if (t) self->open_task(*t, {});
			else if (!self->selected_.empty()) self->act_live(self->selected_, "open");
		}
	});
}

void Board::on_search(Rid input, const char* text, void* user_data) {
	(void)input;
	auto* self = static_cast<Board*>(user_data);
	self->filter_.text = text ? text : "";
	self->search_timer_.start(0.2, false, [self] { self->refilter(); });
}

// ---------------------------------------------------------------------------
// data

void Board::reindex(bool full) {
	if (indexing_) {
		index_again_ = index_again_ || full;
		return;
	}
	indexing_ = true;
	set_text(w("board.indexing"), history_.empty() ? "Reading the history\xE2\x80\xA6" : "");
	// the sessions whose process runs: their last task runs too
	std::set<std::string> live;
	std::vector<std::pair<fs::path, bool>> live_files;
	for (session::AgentView* v : app_.sessions().open_views()) {
		const std::string id = v->session().session_id();
		if (id.empty()) continue;
		const bool running = v->session().running();
		if (running) live.insert(id);
		const fs::path transcript = v->transcript_path();
		if (!transcript.empty() && !files::is_remote(transcript)) live_files.emplace_back(transcript, running);
	}
	auto index = index_;
	auto alive = std::weak_ptr<bool>(alive_);
	// every engine's history root (Claude Code's projects folder, each ACP engine's transcripts the
	// editor keeps), each once: the board's history is every engine's
	history_roots_.clear();
	for (session::HistoryRoot& r : session::history_roots())
		if (!files::is_remote(r.root)) history_roots_.emplace_back(engine::record_engine(r.engine), r.root);
	std::vector<fs::path> roots;
	for (const auto& [engine, root] : history_roots_) roots.push_back(root);
	run_async([this, index, alive, roots, live, live_files, full] {
		index->load();
		// what was kept shows at once, the reading goes on
		post_ui([this, alive] {
			const auto a = alive.lock();
			if (!a || !*a || index_revision_ == index_->revision()) return;
			index_revision_ = index_->revision();
			history_ = index_->tasks();
			refilter();
		});
		const int64_t now = now_seconds();
		if (full) {
			std::vector<fs::path> folders;
			for (const fs::path& root : roots) {
				std::vector<fs::path> some = board::BoardIndex::history_folders(root);
				folders.insert(folders.end(), some.begin(), some.end());
			}
			index->update(folders, now, live);
		}
		else {
			for (const auto& [file, running] : live_files) index->update_one(file, now, running);
		}
		post_ui([this, alive] {
			const auto a = alive.lock();
			if (!a || !*a) return;
			indexing_ = false;
			set_text(w("board.indexing"), "");
			if (index_revision_ != index_->revision()) {
				index_revision_ = index_->revision();
				history_ = index_->tasks();
				refilter();
			}
			if (index_again_) {
				const bool again_full = index_again_;
				index_again_ = false;
				reindex(again_full);
			}
		});
	});
}

void Board::schedule_live() {
	if (live_timer_.active()) return;
	live_timer_.start(0.4, false, [this] {
		if (!is_open()) return;
		collect_live();
		// the live transcripts' new lines (tokens, files, commits so far): at most every few seconds
		const double now = session::Activity::now();
		if (now - last_live_index_ > 4.0) {
			last_live_index_ = now;
			reindex(false);
		}
		fill();
		update_tick();
	});
}

void Board::collect_live() {
	live_.clear();
	Sessions& sessions = app_.sessions();
	const double now = session::Activity::now();
	std::map<std::string, const Task*> running_task; // session id -> its running Main task
	for (const Task& t : history_) {
		if (t.kind == Kind::Main && t.outcome == Outcome::Running && !running_task.count(t.session)) running_task[t.session] = &t;
	}
	for (session::AgentView* v : sessions.open_views()) {
		session::AgentSession& s = v->session();
		const session::Conversation& conv = s.conversation();
		const session::Activity& act = conv.activity();
		const session::SessionRecord* rec = sessions.find_record(v->key());
		Live base;
		base.key = v->key();
		base.session = s.session_id();
		base.title = rec && !rec->title.empty() ? rec->title : conv.title();
		if (base.title.empty()) base.title = "New session";
		base.cwd = files::generic(s.cwd());
		if (const auto at = remote::split_path(s.cwd())) {
			base.host = at->target.label();
			base.project = fs::path(at->path).filename().string();
		} else {
			base.project = s.cwd().filename().string();
		}
		base.engine = engine::record_engine(s.engine_id());
		base.routine = sessions.is_background(v->key());
		const team::Teammate& face = app_.team().who(s.agent());
		base.who = s.agent().empty() ? std::string("Agent") : face.name;
		base.emoji = face.emoji;
		base.mascot = face.mascot;
		base.color = face.color;
		if (const auto it = running_task.find(base.session); it != running_task.end()) base.tokens = it->second->tokens();
		// what waits for the user: each prompt its own card (Allow / Deny on it)
		const auto& blocks = conv.blocks();
		for (size_t i = 0; i < blocks.size(); ++i) {
			const session::Block& b = blocks[i];
			if (b.kind != session::Block::Kind::Approval || b.answer != session::Block::Answer::Pending) continue;
			if (!b.forward_key.empty()) continue; // another session's prompt: that session's card
			Live p = base;
			p.id = std::format("prompt:{}:{}", v->key(), i);
			p.state = Live::State::Waiting;
			p.block = i;
			p.prompt_question = b.tool_name == session::kAskTool;
			p.step = p.prompt_question ? "asks a question" : std::format("wants to {} {}", b.tool_name == "Bash" ? "run" : "use", one_line(b.tool_name == "Bash" ? b.tool_arg : b.tool_name + (b.tool_arg.empty() ? "" : " " + b.tool_arg), 90));
			if (!b.agent.empty()) {
				const team::Teammate& who = app_.team().who(b.agent);
				p.who = app_.team().find(b.agent) ? who.name : b.agent;
				p.emoji = who.emoji;
				p.kind = Kind::Subagent;
			}
			p.since = b.when > 0 ? now - static_cast<double>(now_seconds() - b.when) : now;
			live_.push_back(std::move(p));
		}
		Live main = base;
		main.id = "live:" + v->key();
		main.since = act.turn_since() > 0.0 ? act.turn_since() : act.phase_since();
		bool show = false;
		if (v->paused()) {
			main.state = Live::State::Paused;
			main.paused_until = v->resume_at();
			main.step = v->resume_at() > 0 ? "paused until " + session::clock_label(v->resume_at(), now_seconds()) : std::string("paused by a usage limit");
			main.since = now - static_cast<double>(now_seconds() - v->paused_since());
			show = true;
		} else if (const std::string stall = v->stalled(); !stall.empty()) {
			main.state = Live::State::Stalled;
			main.step = stall;
			show = true;
		} else if (const auto* st = sessions.session_status(v->key()); st && st->state == "waiting" && act.phase() == session::Activity::Phase::Idle) {
			main.state = Live::State::Waiting;
			main.step = "waits: " + one_line(st->text, 100);
			show = true;
		} else if (act.phase() != session::Activity::Phase::Idle && act.phase() != session::Activity::Phase::Permission) {
			main.state = Live::State::Working;
			main.step = act.label(now);
			if (const std::string plan = act.plan_line(); !plan.empty()) main.step += " \xC2\xB7 " + plan;
			show = true;
		}
		if (show) live_.push_back(std::move(main));
		// its subagents and background commands that still run
		std::set<std::string> sides; // a task the activity knows twice (by its call and by its task id): one card
		for (const session::SideTask& t : act.tasks()) {
			if (t.state != session::SideTask::State::Running) continue;
			const bool seen = (!t.tool_use_id.empty() && sides.count(t.tool_use_id)) || (!t.task_id.empty() && sides.count(t.task_id)) ||
				(!t.agent_id.empty() && sides.count(t.agent_id)) || (!t.description.empty() && sides.count("d:" + t.description));
			for (const std::string& k : { t.tool_use_id, t.task_id, t.agent_id, t.description.empty() ? std::string() : "d:" + t.description }) {
				if (!k.empty()) sides.insert(k);
			}
			if (seen) continue;
			Live side = base;
			side.id = std::format("live:{}:{}", v->key(), t.tool_use_id.empty() ? t.task_id : t.tool_use_id);
			side.task_tool = t.tool_use_id.empty() ? t.task_id : t.tool_use_id;
			side.kind = t.kind == session::SideTask::Kind::Agent ? Kind::Subagent : Kind::Background;
			side.title = !t.description.empty() ? t.description : !t.command.empty() ? session::compact_step(t.command) : std::string("Background task");
			side.step = t.doing.empty() ? (t.kind == session::SideTask::Kind::Agent ? std::string("working") : one_line(t.command, 100)) : t.doing;
			side.since = t.started > 0.0 ? t.started : now;
			side.tokens = t.tokens;
			if (t.kind == session::SideTask::Kind::Agent) {
				const team::Teammate& who = app_.team().who(t.agent_type);
				side.who = app_.team().find(t.agent_type) ? who.name : (t.agent_type.empty() ? std::string("agent") : t.agent_type);
				side.emoji = who.emoji;
				side.mascot = who.mascot;
				side.color = who.color;
			} else {
				side.who = "Shell";
				side.emoji = "\xE2\x8C\xA8";
			}
			live_.push_back(std::move(side));
		}
	}
}

std::string Board::who_of(const Task& t) const {
	if (t.kind == Kind::Background) return "Shell";
	if (t.kind == Kind::Subagent) {
		if (const team::Teammate* m = app_.team().find(t.agent)) return m->name;
		const std::string named = session::agent_display_name(t.agent);
		return named.empty() ? t.agent : named;
	}
	const session::SessionRecord* rec = app_.sessions().find_record(t.session);
	if (rec && !rec->agent.empty()) return app_.team().who(rec->agent).name;
	if (session::AgentView* v = view_of_session(t.session); v && !v->session().agent().empty()) return app_.team().who(v->session().agent()).name;
	return "Agent";
}

std::string Board::engine_of(const Task& t) const {
	if (const session::SessionRecord* rec = app_.sessions().find_record(t.session)) return engine::record_engine(rec->engine);
	// no record (a session run outside the editor, or forgotten): the engine whose history holds its transcript
	if (!t.transcript.empty()) {
		const std::string transcript = files::generic(fs::path(t.transcript));
		for (const auto& [engine, root] : history_roots_) {
			const std::string r = files::generic(root);
			if (!r.empty() && transcript.size() > r.size() && transcript.compare(0, r.size(), r) == 0 && transcript[r.size()] == '/') return engine;
		}
	}
	return engine::record_engine({}); // a transcript of no known root: Claude Code's (as a record without an engine)
}

const Task* Board::task(const std::string& id) const {
	if (id.empty()) return nullptr;
	for (const Task& t : history_) {
		if (t.id == id) return &t;
	}
	return nullptr;
}

const Board::Live* Board::live(const std::string& id) const {
	for (const Live& l : live_) {
		if (l.id == id) return &l;
	}
	return nullptr;
}

session::AgentView* Board::view_of_session(const std::string& claude_id) const {
	if (claude_id.empty()) return nullptr;
	for (session::AgentView* v : app_.sessions().open_views()) {
		if (v->session().session_id() == claude_id) return v;
		const session::SessionRecord* r = app_.sessions().find_record(v->key());
		if (r && r->claude_id == claude_id) return v;
	}
	return nullptr;
}

void Board::refilter() {
	const int64_t now = now_seconds();
	const int64_t today = board::local_midnight(now);
	board::Filter f = filter_;
	switch (range_) {
	case 0: f.from = today; break;
	case 1: f.from = board::local_midnight(now - 6 * 86400); break;
	case 2: f.from = board::local_midnight(now - 29 * 86400); break;
	default: f.from = 0; break;
	}
	board::Filter undated = f;
	undated.from = 0;
	shown_.clear();
	std::vector<const Task*> all;
	for (const Task& t : history_) {
		const std::string engine = engine_of(t);
		if (!agent_filter_.empty() && who_of(t) != agent_filter_) continue;
		if (!board::matches(t, undated, engine)) continue;
		all.push_back(&t);
		if (board::matches(t, f, engine)) shown_.push_back(&t);
	}
	fill_stats(shown_, all);
	fill();
}

void Board::fill_stats(const std::vector<const Task*>& shown, const std::vector<const Task*>& undated) {
	if (root_ == R_INVALID_ID) return;
	const int64_t now = now_seconds();
	const board::Stats week = board::stats_of(undated, board::local_midnight(now), board::local_week_start(now));
	const board::Stats s = board::stats_of(shown, board::local_midnight(now), board::local_week_start(now));
	set_text(w("board.stat.today"), std::to_string(week.today));
	set_text(w("board.stat.week"), std::to_string(week.week));
	const int pct = s.success_percent();
	set_text(w("board.stat.success"), pct < 0 ? std::string("\xE2\x80\x94") : std::format("{}%", pct));
	set_text(w("board.stat.success.caption"), pct < 0 ? std::string("success") : std::format("success \xC2\xB7 {} of {}", s.done, s.done + s.failed));
	set_text(w("board.stat.tokens"), board::tokens_label(s.tokens));
	// a cost only where the editor saw it (its own sessions' results): never estimated
	set_text(w("board.stat.cost"), s.with_cost == 0 ? std::string("tokens") : std::format("tokens \xC2\xB7 ${:.2f} ({} of {} tasks)", s.cost, s.with_cost, shown.size()));
	set_text(w("board.stat.lines"), std::format("+{} \xE2\x88\x92{}", s.added, s.removed));
	set_text(w("board.stat.commits"), std::format("{} commit{}", s.commits, s.commits == 1 ? "" : "s"));
	std::string agents;
	for (size_t i = 0; i < s.per_agent.size() && i < 6; ++i) {
		// per_agent counts by subagent type ("" the main agents): named as the board names them
		std::string name = s.per_agent[i].first.empty() ? std::string("main agents") : s.per_agent[i].first;
		if (const team::Teammate* m = s.per_agent[i].first.empty() ? nullptr : app_.team().find(s.per_agent[i].first)) name = m->name;
		agents += (agents.empty() ? "" : "  \xC2\xB7  ") + std::format("{} {}", name, s.per_agent[i].second);
	}
	set_text(w("board.stat.agents"), agents.empty() ? std::string("No task in this range.") : agents);
}

// ---------------------------------------------------------------------------
// rows

RichList::Row Board::live_row(const Live& l, double now) const {
	RichList::Row r;
	r.key = l.id;
	const bool prompt = l.id.starts_with("prompt:");
	RichList::Seg who = seg((l.emoji.empty() ? std::string() : l.emoji + " ") + l.who, RichList::Tone::Accent);
	who.bold = true;
	r.line1.push_back(who);
	if (!l.host.empty()) {
		RichList::Seg h = seg(l.host, RichList::Tone::Info);
		h.chip = true;
		h.size = -1.0f;
		r.line1.push_back(h);
	}
	if (l.routine) {
		RichList::Seg h = seg("routine", RichList::Tone::Accent);
		h.chip = true;
		h.size = -1.0f;
		r.line1.push_back(h);
	}
	// a prompt says what it asks; the rest their task
	RichList::Seg title = seg(one_line(prompt ? l.step : l.title, 120));
	title.fill = true;
	r.line1.push_back(title);
	RichList::Seg el = seg(l.state == Live::State::Paused && l.paused_until > 0 ? "until " + board::clock_of(l.paused_until) : session::Activity::elapsed(std::max(0.0, now - l.since)),
		RichList::Tone::Dim);
	el.right = true;
	el.size = -1.0f;
	r.line1.push_back(el);
	// line 2: the state when the column does not say it, the step (a prompt: its session), the actions
	if (l.state == Live::State::Paused || l.state == Live::State::Stalled) {
		RichList::Seg st = seg(l.state == Live::State::Paused ? "paused" : "stalled", l.state == Live::State::Stalled ? RichList::Tone::Danger : RichList::Tone::Warning);
		st.chip = true;
		st.size = -1.0f;
		r.line2.push_back(st);
	}
	if (l.kind != Kind::Main) {
		RichList::Seg k = seg(l.kind == Kind::Subagent ? "subagent" : "shell", RichList::Tone::Dim);
		k.chip = true;
		k.size = -1.0f;
		r.line2.push_back(k);
	}
	std::string text = prompt ? one_line(l.title, 100) : one_line(l.step, 140);
	if (!prompt && l.tokens > 0) text += " \xC2\xB7 " + board::tokens_label(l.tokens) + " tok";
	if (!l.project.empty()) text += " \xC2\xB7 " + l.project;
	RichList::Seg sg = seg(text, RichList::Tone::Dim);
	sg.fill = true;
	sg.size = -1.0f;
	r.line2.push_back(sg);
	std::vector<std::pair<std::string, std::string>> actions; // the primary last (rightmost)
	if (prompt) {
		if (l.prompt_question) actions = { { "open", "Answer" } };
		else actions = { { "deny", "Deny" }, { "allow", "Allow" } };
	} else if (l.state == Live::State::Paused) actions = { { "open", "Open" }, { "resume", "Resume" } };
	else if (l.state == Live::State::Stalled) actions = { { "stop", "Stop" }, { "resume", "Resume" } };
	else actions = { { "stop", "Stop" }, { "open", "Open" } };
	for (size_t i = 0; i < actions.size(); ++i) {
		RichList::Seg b = seg(actions[i].second, i + 1 == actions.size() ? RichList::Tone::Accent : RichList::Tone::Dim);
		b.action = actions[i].first;
		b.right = true;
		b.chip = true;
		b.size = -1.0f;
		r.line2.push_back(b);
	}
	return r;
}

RichList::Row Board::task_row(const Task& t, int64_t now, bool timeline) const {
	(void)now;
	RichList::Row r;
	r.key = t.id;
	RichList::Seg icon;
	icon.icon = outcome_icon(t.outcome);
	icon.tip = board::outcome_label(t.outcome);
	r.line1.push_back(icon);
	if (timeline) {
		RichList::Seg time = seg(board::clock_of(t.start), RichList::Tone::Dim);
		time.width = 44.0f;
		r.line1.push_back(time);
	}
	RichList::Seg who = seg(who_of(t), RichList::Tone::Accent);
	if (timeline) r.line1.push_back(who);
	RichList::Seg title = seg(one_line(t.title, 160));
	title.fill = true;
	r.line1.push_back(title);
	if (!timeline) {
		RichList::Seg time = seg(board::clock_of(t.end ? t.end : t.start), RichList::Tone::Dim);
		time.right = true;
		time.size = -1.0f;
		r.line1.push_back(time);
	}
	std::vector<std::string> bits;
	if (const std::string p = board::project_of(t); !p.empty()) bits.push_back(t.branch.empty() ? p : p + " \xE2\x8E\x87 " + t.branch);
	if (t.duration() > 0) bits.push_back(board::duration_label(t.duration()));
	if (!t.files.empty()) bits.push_back(std::format("{} file{} +{} \xE2\x88\x92{}", t.files.size(), t.files.size() == 1 ? "" : "s", t.added(), t.removed()));
	if (!t.commits.empty()) bits.push_back(std::format("{} commit{}", t.commits.size(), t.commits.size() == 1 ? "" : "s"));
	size_t failed_checks = 0;
	for (const board::Check& c : t.checks) failed_checks += c.state == board::Check::State::Failed ? 1 : 0;
	if (!t.checks.empty())
		bits.push_back(failed_checks ? std::format("{} build/test \xE2\x9C\x95{}", t.checks.size(), failed_checks) : std::format("{} build/test \xE2\x9C\x93", t.checks.size()));
	if (!t.mrs.empty()) bits.push_back(std::format("{} MR", t.mrs.size()));
	if (t.tokens() > 0) bits.push_back(board::tokens_label(t.tokens()) + " tok");
	if (t.cost >= 0.0) bits.push_back(std::format("${:.2f}", t.cost));
	std::string meta;
	for (const std::string& b : bits) meta += (meta.empty() ? "" : " \xC2\xB7 ") + b;
	if (!timeline) {
		who.size = -1.0f;
		r.line2.push_back(who);
	}
	if (t.kind != Kind::Main) {
		RichList::Seg k = seg(t.kind == Kind::Subagent ? "subagent" : "shell", RichList::Tone::Dim);
		k.chip = true;
		k.size = -1.0f;
		r.line2.push_back(k);
	}
	if (is_failure(t.outcome)) {
		RichList::Seg o = seg(board::outcome_label(t.outcome), outcome_tone(t.outcome));
		o.size = -1.0f;
		r.line2.push_back(o);
	}
	RichList::Seg m = seg(meta, RichList::Tone::Dim);
	m.fill = true;
	m.size = -1.0f;
	r.line2.push_back(m);
	if (timeline) r.indent = 6.0f;
	return r;
}

void Board::fill() {
	if (root_ == R_INVALID_ID) return;
	const double now = session::Activity::now();
	const int64_t wall = now_seconds();
	std::vector<RichList::Row> cols[4];
	auto live_ok = [this](const Live& l) {
		if (!filter_.project.empty() && l.project != filter_.project) return false;
		if (!filter_.engine.empty() && l.engine != filter_.engine) return false;
		if (!agent_filter_.empty() && l.who != agent_filter_) return false;
		if (!filter_.text.empty()) {
			std::string hay = l.title + " " + l.step + " " + l.who + " " + l.project;
			std::string q = filter_.text;
			for (char& c : hay) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
			for (char& c : q) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
			if (hay.find(q) == std::string::npos) return false;
		}
		return filter_.outcome < 0 || filter_.outcome == static_cast<int>(Outcome::Running);
	};
	for (const Live& l : live_) {
		if (!live_ok(l)) continue;
		cols[l.state == Live::State::Working ? 0 : 1].push_back(live_row(l, now));
	}
	std::set<std::string> live_sessions;
	for (const Live& l : live_) live_sessions.insert(l.session);
	for (session::AgentView* v : app_.sessions().open_views()) live_sessions.insert(v->session().session_id());
	for (const Task* t : shown_) {
		if (t->outcome == Outcome::Running) {
			// a running task without its live card (a session of another editor, a terminal): Running
			// (a session of this editor that does not run is no running work: its end was not written)
			if (!live_sessions.count(t->session) && !app_.sessions().find_record(t->session) && !view_of_session(t->session))
				cols[0].push_back(task_row(*t, wall, false));
			continue;
		}
		cols[is_failure(t->outcome) ? 3 : 2].push_back(task_row(*t, wall, false));
	}
	for (int i = 0; i < 4; ++i) {
		set_text(w(std::format("board.col.{}.count", i).c_str()), cols[i].empty() ? std::string() : std::to_string(cols[i].size()));
		columns_[i]->set_rows(std::move(cols[i]));
	}
	set_text(w("board.col.2.caption"), kRangeCaptions[std::clamp(range_, 0, 3)]);
	// the timeline: what runs now on top, then a header per day
	std::vector<RichList::Row> rows;
	size_t live_n = 0;
	for (const Live& l : live_) live_n += live_ok(l) ? 1 : 0;
	if (live_n) {
		RichList::Row h;
		h.key = "hdr:now";
		h.header = true;
		h.line1.push_back(seg(std::format("NOW \xC2\xB7 {}", live_n), RichList::Tone::Dim));
		rows.push_back(std::move(h));
		for (const Live& l : live_) {
			if (live_ok(l)) rows.push_back(live_row(l, now));
		}
	}
	const int64_t today = board::local_midnight(wall);
	int64_t day = -1;
	size_t header_at = 0, in_day = 0;
	auto close_day = [&] {
		if (day >= 0 && header_at < rows.size())
			rows[header_at].line1.back().text = std::format("{} \xC2\xB7 {} task{}", board::day_label(day, today), in_day, in_day == 1 ? "" : "s");
	};
	for (const Task* t : shown_) {
		// what runs in an open session is in NOW already
		if (t->outcome == Outcome::Running && live_sessions.count(t->session)) continue;
		const int64_t d = board::local_midnight(t->start ? t->start : t->end);
		if (d != day) {
			close_day();
			day = d;
			in_day = 0;
			RichList::Row h;
			h.key = std::format("hdr:{}", d);
			h.header = true;
			h.line1.push_back(seg("", RichList::Tone::Dim));
			header_at = rows.size();
			rows.push_back(std::move(h));
		}
		++in_day;
		rows.push_back(task_row(*t, wall, true));
	}
	close_day();
	timeline_->set_rows(std::move(rows));
	size_t running = 0, waiting = 0;
	for (const Live& l : live_) (l.state == Live::State::Working ? running : waiting)++;
	set_text(w("board.count"), std::format("{} task{} shown \xC2\xB7 {} running \xC2\xB7 {} waiting for you \xC2\xB7 {} transcripts indexed", shown_.size(),
		shown_.size() == 1 ? "" : "s", running, waiting, index_->transcripts()));
	modal_->set_badge(waiting ? std::format("{} waiting", waiting) : running ? std::format("{} running", running) : std::string());
	// the selection: kept, else the first card
	bool found = !selected_.empty() && (task(selected_) || live(selected_));
	if (!found) {
		selected_.clear();
		for (int i = 0; i < 4 && selected_.empty(); ++i) {
			if (!columns_[i]->rows().empty()) selected_ = columns_[i]->rows().front().key;
		}
	}
	for (int i = 0; i < 4; ++i) {
		columns_[i]->select_key(selected_);
		const RichList::Row* r = columns_[i]->selected_row();
		if (!r || r->key != selected_) columns_[i]->select(-1);
	}
	timeline_->select_key(selected_);
	show_selected();
}

void Board::select(const std::string& id, int list) {
	selected_ = id;
	for (int i = 0; i < 4; ++i) {
		if (i != list) columns_[i]->select(-1);
	}
	show_selected();
}

void Board::close() {
	if (modal_) modal_->close();
}

void Board::show_flow() {
	if (!is_open()) open();
	if (view_ != View::Flow) {
		set_view(View::Flow);
		app_.flows().show_session({});
	}
}

void Board::show_queue() {
	if (!is_open()) open();
	if (view_ != View::Queue) set_view(View::Queue);
}

void Board::set_view(View view) {
	view_ = view;
	set_class(w("board.view.board"), "active", view == View::Board);
	set_class(w("board.view.timeline"), "active", view == View::Timeline);
	set_visible(w("board.columns"), view == View::Board);
	set_visible(w("board.timeline"), view == View::Timeline);
	set_class(w("board.view.flow"), "active", view == View::Flow);
	set_visible(w("board.flow"), view == View::Flow);
	set_class(w("board.view.queue"), "active", view == View::Queue);
	set_visible(w("board.queue"), view == View::Queue);
	set_visible(w("board.detail"), view != View::Flow && view != View::Queue);
	set_visible(w("board.detail.sep"), view != View::Flow && view != View::Queue);
	if (view == View::Flow) app_.flows().build_view(w("board.flow"));
	if (view == View::Queue) app_.agentmsg().build_view(w("board.queue"));
	if (view == View::Timeline) {
		timeline_->select_key(selected_);
		timeline_->focus();
	}
}

// ---------------------------------------------------------------------------
// the selected task

void Board::show_selected() {
	if (root_ == R_INVALID_ID) return;
	const Task* t = task(selected_);
	const Live* l = t ? nullptr : live(selected_);
	// a live session's card shows its running task when the transcript has it
	if (l && l->kind == Kind::Main) {
		for (const Task& x : history_) {
			if (x.session == l->session && x.kind == Kind::Main && x.outcome == Outcome::Running) {
				t = &x;
				break;
			}
		}
	}
	std::string mascot = "maestro", color = "#a78bfa";
	std::string md;
	if (t) {
		set_text(w("board.d.title"), one_line(t->title, 200));
		const Outcome o = l ? Outcome::Running : t->outcome;
		set_text(w("board.d.state"), board::outcome_label(o));
		const Rid box = w("board.d.state.box"), label = w("board.d.state");
		set_class(box, "chip-emerald", o == Outcome::Done);
		set_class(box, "chip-red", o == Outcome::Failed);
		set_class(box, "chip-amber", o == Outcome::Limit || o == Outcome::Stopped);
		set_class(box, "chip-cyan", o == Outcome::Running);
		set_class(label, "t-emerald", o == Outcome::Done);
		set_class(label, "t-red", o == Outcome::Failed);
		set_class(label, "t-amber", o == Outcome::Limit || o == Outcome::Stopped);
		set_class(label, "t-cyan", o == Outcome::Running);
		set_text(w("board.d.kind"), kind_word(t->kind));
		const std::string who = who_of(*t);
		set_text(w("board.d.who"), who + (t->kind == Kind::Subagent && !t->agent.empty() && t->agent != who ? " (" + t->agent + ")" : std::string()));
		std::vector<std::string> meta;
		if (!t->cwd.empty()) meta.push_back(t->cwd + (t->branch.empty() ? std::string() : " \xE2\x8E\x87 " + t->branch));
		if (t->start) {
			std::string when = board::day_label(board::local_midnight(t->start), board::local_midnight(now_seconds())) + " " + board::clock_of(t->start);
			if (t->end > t->start) when += " \xE2\x86\x92 " + board::clock_of(t->end) + " \xC2\xB7 " + board::duration_label(t->duration());
			meta.push_back(when);
		}
		if (t->tokens() > 0) meta.push_back(std::format("{} in / {} out tokens", board::tokens_label(t->tokens_in), board::tokens_label(t->tokens_out)));
		if (t->cost >= 0.0) meta.push_back(std::format("${:.4f}", t->cost));
		if (t->tool_uses) meta.push_back(std::format("{} tool call{}", t->tool_uses, t->tool_uses == 1 ? "" : "s"));
		std::string m;
		for (const std::string& s : meta) m += (m.empty() ? "" : "  \xC2\xB7  ") + s;
		set_text(w("board.d.meta"), m);
		const team::Teammate* face = nullptr;
		if (t->kind == Kind::Subagent) face = app_.team().find(t->agent);
		else if (const session::SessionRecord* rec = app_.sessions().find_record(t->session); rec && !rec->agent.empty()) face = &app_.team().who(rec->agent);
		if (face) {
			mascot = face->mascot;
			color = face->color;
		}
		// the summary: what it said at the end, then what it left behind
		md = detail_markdown(*t);
		if (l) {
			md = "**Now:** " + l->step + "\n\n" + md;
			set_text(w("board.d.who"), (l->emoji.empty() ? "" : l->emoji + " ") + l->who);
			if (!l->mascot.empty()) {
				mascot = l->mascot;
				color = l->color;
			}
		}
	} else if (l) {
		set_text(w("board.d.title"), one_line(l->title, 200));
		set_text(w("board.d.state"), l->state == Live::State::Working ? "\xE2\x97\x8F working" : l->state == Live::State::Paused ? "\xE2\x8F\xB8 paused" : l->state == Live::State::Stalled ? "\xE2\x9A\xA0 stalled" : "\xE2\x97\x86 waiting for you");
		const Rid box = w("board.d.state.box"), label = w("board.d.state");
		const bool working = l->state == Live::State::Working, bad = l->state == Live::State::Stalled;
		set_class(box, "chip-emerald", false);
		set_class(box, "chip-red", bad);
		set_class(box, "chip-amber", !working && !bad);
		set_class(box, "chip-cyan", working);
		set_class(label, "t-emerald", false);
		set_class(label, "t-red", bad);
		set_class(label, "t-amber", !working && !bad);
		set_class(label, "t-cyan", working);
		set_text(w("board.d.kind"), kind_word(l->kind));
		set_text(w("board.d.who"), (l->emoji.empty() ? "" : l->emoji + " ") + l->who);
		set_text(w("board.d.meta"), l->cwd + "  \xC2\xB7  " + engine::Registry::get().short_name(l->engine) + (l->routine ? "  \xC2\xB7  routine run" : ""));
		if (!l->mascot.empty()) {
			mascot = l->mascot;
			color = l->color;
		}
		md = "**Now:** " + l->step + "\n\nIn session *" + one_line(l->title, 120) + "*.";
		if (l->kind != Kind::Main) md += "\n\nIts history (steps, files, report) shows here once the board has read it from the transcript.";
	} else {
		set_text(w("board.d.title"), shown_.empty() && live_.empty() ? "No task yet" : "Select a task");
		set_text(w("board.d.state"), "");
		set_text(w("board.d.kind"), "");
		set_text(w("board.d.who"), "");
		set_text(w("board.d.meta"), "");
		md = history_.empty() ? "The board lists what your bots do now and every task they did, read from their sessions' transcripts."
							  : "Pick a card on the left: what the task did, its files (with their review boxes and diffs) and its steps show here.";
	}
	const std::string host = l ? l->host : std::string();
	set_visible(w("board.d.host.box"), !host.empty());
	set_text(w("board.d.host"), host);
	set_visible(w("board.d.state.box"), t || l);
	set_visible(w("board.d.kind.box"), t || l);
	if (const Rid face = w("board.d.face"); face != R_INVALID_ID) Rimage_set_texture(face, app_.team().texture(mascot, color));
	conv_->clear();
	Json content = Json::array();
	content.push(Json::object({ { "type", "text" }, { "text", md } }));
	conv_->apply(Json::object({ { "type", "assistant" }, { "message", Json::object({ { "id", "board" }, { "role", "assistant" }, { "content", std::move(content) } }) } }));
	conv_->settle();
	for (size_t i = 0; i < conv_->size(); ++i) conv_->block(i).revision = ++revision_;
	if (t && !t->cwd.empty()) summary_->set_link_roots({ fs::path(t->cwd) });
	summary_->refresh();
	summary_->scroll_to_top();
	Rwidget_set_enabled(w("board.d.copy"), t ? R_TRUE : R_FALSE);
	Rwidget_set_enabled(w("board.d.rerun"), t && !t->prompt.empty() ? R_TRUE : R_FALSE);
	Rwidget_set_enabled(w("board.d.continue"), t ? R_TRUE : R_FALSE);
	Rwidget_set_enabled(w("board.d.open"), t || l ? R_TRUE : R_FALSE);
	set_text(w("board.d.tab.files"), t && !t->files.empty() ? std::format("Files \xC2\xB7 {}", t->files.size()) : std::string("Files"));
	set_text(w("board.d.tab.steps"), t && t->tool_uses ? std::format("Steps \xC2\xB7 {}", t->tool_uses) : std::string("Steps"));
	fill_files();
	if (tab_ == Tab::Steps) fill_steps();
}

void Board::show_tab(Tab tab) {
	tab_ = tab;
	set_class(w("board.d.tab.summary"), "active", tab == Tab::Summary);
	set_class(w("board.d.tab.files"), "active", tab == Tab::Files);
	set_class(w("board.d.tab.steps"), "active", tab == Tab::Steps);
	set_visible(w("board.d.summary"), tab == Tab::Summary);
	set_visible(w("board.d.files"), tab == Tab::Files);
	set_visible(w("board.d.steps"), tab == Tab::Steps);
	if (tab == Tab::Steps) fill_steps();
	if (tab == Tab::Files) fill_files();
}

void Board::fill_files() {
	const Task* t = task(selected_);
	if (!t) {
		if (const Live* l = live(selected_); l && l->kind == Kind::Main) {
			for (const Task& x : history_) {
				if (x.session == l->session && x.kind == Kind::Main && x.outcome == Outcome::Running) t = &x;
			}
		}
	}
	std::vector<RichList::Row> rows;
	if (t) {
		const session::SessionRecord* rec = app_.sessions().find_record(t->session);
		std::vector<Sessions::ReviewMark> marks;
		if (rec) marks = app_.sessions().review_marks(rec->key);
		const std::string root = rec ? files::generic(fs::path(rec->repo)) : std::string();
		for (const board::FileChange& f : t->files) {
			std::string relative;
			if (!root.empty() && f.path.size() > root.size() + 1 && f.path.starts_with(root) && f.path[root.size()] == '/') relative = f.path.substr(root.size() + 1);
			const bool reviewed = rec && (rec->reviewed.count(f.path) || (!relative.empty() && rec->reviewed.count(relative)));
			const bool requested = std::any_of(marks.begin(), marks.end(), [&](const auto& m) { return files::same_path(fs::path(m.path), fs::path(f.path)); });
			RichList::Row r;
			r.key = f.path;
			RichList::Seg box = seg(reviewed ? "\xE2\x98\x91" : "\xE2\x98\x90", reviewed ? RichList::Tone::Success : RichList::Tone::Dim);
			box.action = rec ? "review" : "";
			box.tip = rec ? (reviewed ? "Reviewed: click to undo" : "Mark reviewed (the session's GIT CHANGES box)") : "The session is not one of the editor's: no review state";
			box.width = 20.0f;
			r.line1.push_back(box);
			std::string shown = relative.empty() ? f.path : relative;
			if (!relative.empty()) {
			} else if (!t->cwd.empty() && f.path.starts_with(t->cwd + "/")) shown = f.path.substr(t->cwd.size() + 1);
			RichList::Seg name = seg(shown);
			name.fill = true;
			r.line1.push_back(name);
			if (requested) {
				RichList::Seg flag = seg("\xE2\x9A\x91 review", RichList::Tone::Warning);
				flag.chip = true;
				flag.size = -1.0f;
				flag.tip = "The bot asked you to review it";
				r.line1.push_back(flag);
			}
			if (f.created) {
				RichList::Seg n = seg("new", RichList::Tone::Success);
				n.size = -1.0f;
				r.line1.push_back(n);
			}
			RichList::Seg plus = seg(std::format("+{}", f.added), RichList::Tone::Success);
			plus.size = -1.0f;
			r.line1.push_back(plus);
			RichList::Seg minus = seg(std::format("\xE2\x88\x92{}", f.removed), RichList::Tone::Danger);
			minus.size = -1.0f;
			r.line1.push_back(minus);
			RichList::Seg diff = seg("Diff", RichList::Tone::Accent);
			diff.action = "diff";
			diff.chip = true;
			diff.size = -1.0f;
			diff.right = true;
			r.line1.push_back(diff);
			rows.push_back(std::move(r));
		}
	}
	files_->set_rows(std::move(rows));
}

void Board::load_steps(const Task& t) {
	if (steps_loading_ == t.id || t.transcript.empty()) return;
	steps_loading_ = t.id;
	const std::string id = t.id, path = t.transcript;
	auto alive = std::weak_ptr<bool>(alive_);
	run_async([this, alive, id, path] {
		auto found = std::make_shared<std::map<std::string, std::vector<board::Step>>>();
		for (Task& x : board::extract_session(path, now_seconds(), true)) (*found)[x.id] = std::move(x.steps);
		post_ui([this, alive, id, found] {
			const auto a = alive.lock();
			if (!a || !*a) return;
			if (steps_.size() > 400) steps_.clear();
			for (auto& [k, v] : *found) steps_[k] = std::move(v);
			if (!steps_.count(id)) steps_[id] = {};
			steps_loading_.clear();
			if (selected_ == id || (task(selected_) && task(selected_)->transcript == task(id)->transcript)) fill_steps();
		});
	});
}

void Board::fill_steps() {
	const Task* t = task(selected_);
	std::vector<RichList::Row> rows;
	if (!t) {
		steps_list_->set_empty_text("Its steps show once the task is in the history.");
		steps_list_->set_rows({});
		return;
	}
	const auto it = steps_.find(t->id);
	if (it == steps_.end()) {
		steps_list_->set_empty_text("Reading the steps\xE2\x80\xA6");
		steps_list_->set_rows({});
		load_steps(*t);
		return;
	}
	steps_list_->set_empty_text("No step: the task only talked.");
	for (size_t i = 0; i < it->second.size(); ++i) {
		const board::Step& s = it->second[i];
		RichList::Row r;
		r.key = std::to_string(i);
		RichList::Seg time = seg(board::clock_of(s.when), RichList::Tone::Faint);
		time.width = 44.0f;
		time.size = -1.0f;
		r.line1.push_back(time);
		RichList::Seg tool = seg(s.tool, s.failed ? RichList::Tone::Danger : RichList::Tone::Accent);
		tool.width = 74.0f;
		tool.size = -1.0f;
		r.line1.push_back(tool);
		RichList::Seg label = seg(one_line(s.label, 200), s.failed ? RichList::Tone::Danger : RichList::Tone::Text);
		label.fill = true;
		r.line1.push_back(label);
		if (s.failed) {
			RichList::Seg x = seg("\xE2\x9C\x95", RichList::Tone::Danger);
			x.right = true;
			r.line1.push_back(x);
		}
		rows.push_back(std::move(r));
	}
	steps_list_->set_rows(std::move(rows));
}

// ---------------------------------------------------------------------------
// actions

void Board::file_action(const std::string& path, const std::string& action) {
	const Task* t = task(selected_);
	if (!t) {
		if (const Live* l = live(selected_)) {
			for (const Task& x : history_) {
				if (x.session == l->session && x.kind == Kind::Main && x.outcome == Outcome::Running) t = &x;
			}
		}
	}
	if (!t) return;
	const session::SessionRecord* rec = app_.sessions().find_record(t->session);
	if (action == "review") {
		if (!rec) return;
		const std::string root = files::generic(fs::path(rec->repo));
		std::string relative;
		if (!root.empty() && path.size() > root.size() + 1 && path.starts_with(root) && path[root.size()] == '/') relative = path.substr(root.size() + 1);
		const bool reviewed = rec->reviewed.count(path) || (!relative.empty() && rec->reviewed.count(relative));
		app_.sessions().set_reviewed(rec->key, path, !reviewed);
		fill_files();
		return;
	}
	if (action != "diff") return;
	// the session's tab is open: its own diff (the baseline it knows)
	if (session::AgentView* v = view_of_session(t->session)) {
		v->show_ai_diff(path);
		modal_->close();
		return;
	}
	// else Claude's own steps on that file, from the transcript
	const std::string transcript = t->transcript, shown = fs::path(path).filename().string();
	auto alive = std::weak_ptr<bool>(alive_);
	run_async([this, alive, transcript, path, shown] {
		session::AiChangeLog log;
		log.read_session(fs::path(transcript));
		auto text = std::make_shared<std::string>();
		for (const session::AiFile& f : log.files()) {
			if (f.path == path || files::same_path(fs::path(f.path), fs::path(path))) *text = session::ai_steps_diff(f, shown);
		}
		post_ui([this, alive, text, path, shown] {
			const auto a = alive.lock();
			if (a && *a) show_transcript_diff(path, shown, *text);
		});
	});
}

// out of the nested lambdas above: MSVC 14.5x crashes (C1001) compiling this body inside them
void Board::show_transcript_diff(const std::string& path, const std::string& shown, const std::string& text) {
	if (text.empty()) {
		std::error_code error;
		if (fs::exists(fs::path(path), error)) app_.docs().open(fs::path(path));
		app_.toast().show(Toast::Kind::Info, "No diff in the transcript for this file: opened the file.");
		return;
	}
	modal_->close();
	app_.git().diffs().show("board:" + path, "\xCE\x94 " + shown + " \xE2\x9C\xA6 task", text, fs::path(path).parent_path());
}

void Board::act_live(const std::string& id, const std::string& action) {
	const Live* found = live(id);
	if (!found) {
		if (const Task* t = task(id); t && action == "open") open_task(*t, {});
		return;
	}
	const Live l = *found;
	Sessions& sessions = app_.sessions();
	session::AgentView* v = sessions.session_view(l.key);
	if (action == "open") {
		if (!v) return;
		modal_->close();
		sessions.open_session(l.key);
		v->show();
		return;
	}
	if (action == "allow" || action == "deny") {
		sessions.answer_prompt(l.key, l.block, action == "allow");
		app_.status("{} {}", action == "allow" ? "Allowed" : "Denied", one_line(l.step, 80));
	} else if (action == "resume") {
		if (l.state == Live::State::Paused) sessions.paused_action(l.key, "resume");
		else sessions.stalled_action(l.key, false);
	} else if (action == "stop") {
		if (!v) return;
		if (!l.task_tool.empty()) v->stop_task(l.task_tool);
		else if (l.state == Live::State::Stalled) sessions.stalled_action(l.key, true);
		else v->session().interrupt();
	}
	collect_live();
	fill();
}

void Board::open_task(const Task& t, const std::string& draft) {
	const std::string session = t.session, tool = t.tool_use_id;
	// a subagent / command: the main task that started it is where its card is
	std::string prompt = t.prompt;
	if (t.kind != Kind::Main) {
		if (const Task* p = task(t.parent)) prompt = p->prompt;
	}
	prompt = prompt.substr(0, std::min<size_t>(prompt.size(), 60));
	modal_->close();
	if (session::AgentView* v = view_of_session(session)) {
		app_.sessions().open_session(v->key());
		v->show();
	} else {
		app_.sessions().focus_session(session, t.cwd.empty() ? fs::current_path() : fs::path(t.cwd));
	}
	// the tab comes (resumed from its transcript when it was not open): the chat at the task
	open_tries_ = 0;
	open_timer_.start(0.3, true, [this, session, prompt, tool, draft] {
		session::AgentView* v = view_of_session(session);
		if (!v) {
			if (++open_tries_ > 30) open_timer_.cancel();
			return;
		}
		const auto& blocks = v->session().conversation().blocks();
		int at = -1;
		for (size_t i = 0; i < blocks.size(); ++i) {
			const session::Block& b = blocks[i];
			if (!tool.empty() && b.tool_id == tool) at = static_cast<int>(i);
			else if (tool.empty() && !prompt.empty() && b.kind == session::Block::Kind::User && b.text.starts_with(prompt)) at = static_cast<int>(i);
		}
		if (at < 0 && ++open_tries_ <= 30) return; // its transcript may still be on its way
		open_timer_.cancel();
		if (at >= 0) v->jump_to_block(at, {});
		if (!draft.empty()) {
			v->set_composer_text(draft);
			v->focus_composer();
		}
	});
}

void Board::open_menu(Rid anchor, std::vector<std::pair<std::string, std::function<void()>>> items) {
	if (menu_ != R_INVALID_ID && Rwidget_is_valid(menu_)) Rwidget_destroy(menu_);
	menu_ = Rwidget_create(R_WIDGET_MENU);
	menu_actions_.clear();
	for (auto& [label, fn] : items) {
		if (label.empty()) {
			Rmenu_add_separator(menu_);
			continue;
		}
		const Rid item = Rmenu_add_item(menu_, label.c_str());
		menu_actions_.push_back(std::move(fn));
		Rwidget_set_user_handle(item, reinterpret_cast<void*>(static_cast<uintptr_t>(menu_actions_.size())));
		Rmenu_item_set_clicked_callback(item, &Board::on_menu_item, this);
	}
	float x = 0, y = 0, width = 0, height = 0;
	if (anchor != R_INVALID_ID) Rwidget_get_rect(anchor, &x, &y, &width, &height);
	Rmenu_open(menu_, app_.window(), x, y + height + 4.0f);
}

void Board::on_menu_item(Rid item, void* user_data) {
	auto* self = static_cast<Board*>(user_data);
	const size_t i = static_cast<size_t>(reinterpret_cast<uintptr_t>(Rwidget_get_user_handle(item)));
	if (i == 0 || i > self->menu_actions_.size()) return;
	std::function<void()> fn = self->menu_actions_[i - 1];
	post_ui([fn] {
		if (fn) fn();
	});
}

void Board::open_filter_menu(int which) {
	std::vector<std::pair<std::string, std::function<void()>>> items;
	const char* const buttons[] = { "board.f.range", "board.f.project", "board.f.agent", "board.f.engine", "board.f.outcome" };
	const Rid anchor = w(buttons[which]);
	auto pick = [this, anchor](std::string label, std::function<void()> apply) {
		return std::pair<std::string, std::function<void()>>(label, [this, anchor, label, apply] {
			apply();
			set_text(anchor, label + " \xE2\x96\xBE");
			refilter();
		});
	};
	// distinct values, the most used first
	auto ranked = [](std::map<std::string, size_t> counts) {
		std::vector<std::pair<std::string, size_t>> v(counts.begin(), counts.end());
		std::stable_sort(v.begin(), v.end(), [](const auto& a, const auto& b) { return a.second > b.second; });
		if (v.size() > 30) v.resize(30);
		return v;
	};
	if (which == 0) {
		for (int i = 0; i < 4; ++i) items.push_back(pick(kRanges[i], [this, i] { range_ = i; }));
	} else if (which == 1) {
		std::map<std::string, size_t> counts;
		for (const Task& t : history_) {
			if (const std::string p = board::project_of(t); !p.empty()) ++counts[p];
		}
		for (const Live& l : live_) ++counts[l.project];
		items.push_back(pick("All projects", [this] { filter_.project.clear(); }));
		items.emplace_back("", nullptr);
		for (const auto& [p, n] : ranked(counts)) items.push_back(pick(p, [this, p] { filter_.project = p; }));
	} else if (which == 2) {
		std::map<std::string, size_t> counts;
		for (const Task& t : history_) ++counts[who_of(t)];
		for (const Live& l : live_) ++counts[l.who];
		items.push_back(pick("All bots", [this] { agent_filter_.clear(); }));
		items.emplace_back("", nullptr);
		for (const auto& [a, n] : ranked(counts)) items.push_back(pick(a, [this, a] { agent_filter_ = a; }));
	} else if (which == 3) {
		// the default engine, then every engine a task or a live session ran on
		std::set<std::string> engines = { engine::Registry::get().default_id() };
		for (const Task& t : history_) engines.insert(engine_of(t));
		for (const Live& l : live_)
			if (!l.engine.empty()) engines.insert(l.engine);
		items.push_back(pick("All engines", [this] { filter_.engine.clear(); }));
		items.emplace_back("", nullptr);
		for (const std::string& e : engines) items.push_back(pick(engine::Registry::get().short_name(e), [this, e] { filter_.engine = e; }));
	} else {
		items.push_back(pick("Any outcome", [this] { filter_.outcome = -1; }));
		items.emplace_back("", nullptr);
		items.push_back(pick("\xE2\x9C\x93 Done", [this] { filter_.outcome = static_cast<int>(Outcome::Done); }));
		items.push_back(pick("\xE2\x9C\x95 Failed / stopped / limit", [this] { filter_.outcome = 10; }));
		items.push_back(pick("\xE2\x97\x8F Running", [this] { filter_.outcome = static_cast<int>(Outcome::Running); }));
	}
	open_menu(anchor, std::move(items));
}

void Board::export_csv(const std::string& to) {
	std::string path = to;
	if (path.empty()) {
		static const RFileFilter filter{ "CSV", "*.csv" };
		RFileDialogDesc desc{};
		desc.parent = app_.window();
		desc.title = "Export Bots Board History";
		desc.file_name = "bots-board.csv";
		desc.default_extension = "csv";
		desc.filters = &filter;
		desc.filter_count = 1;
		const crash::UiWait ui_wait; // a native modal: no hang report while it is open
		const char* chosen = Rfile_dialog_save(&desc);
		if (!chosen) return;
		path = chosen;
	}
	if (files::write(fs::path(path), board::history_csv(shown_))) app_.status("Exported {} tasks to {}", shown_.size(), path);
	else app_.status("Cannot write {}", path);
}

void Board::update_tick() {
	// the elapsed times move only while the sheet is open and something runs
	if (!is_open() || live_.empty()) {
		tick_timer_.cancel();
		return;
	}
	if (tick_timer_.active()) return;
	tick_timer_.start(1.0, true, [this] {
		if (!is_open() || live_.empty()) {
			tick_timer_.cancel();
			return;
		}
		const double now = session::Activity::now();
		for (int i = 0; i < 2; ++i) {
			std::vector<RichList::Row> rows = columns_[i]->rows();
			for (RichList::Row& r : rows) {
				if (const Live* l = live(r.key)) r = live_row(*l, now);
			}
			columns_[i]->set_rows(std::move(rows));
		}
		if (view_ == View::Timeline) {
			std::vector<RichList::Row> rows = timeline_->rows();
			for (RichList::Row& r : rows) {
				if (const Live* l = live(r.key)) r = live_row(*l, now);
			}
			timeline_->set_rows(std::move(rows));
		}
	});
}

void Board::test(const std::string& what) {
	if (!is_open()) open();
	if (what == "view:timeline") set_view(View::Timeline);
	else if (what == "view:board") set_view(View::Board);
	else if (what == "view:flow") show_flow();
	else if (what == "view:queue") show_queue();
	else if (what.starts_with("range:")) {
		const std::string r = what.substr(6);
		range_ = r == "today" ? 0 : r == "week" ? 1 : r == "month" ? 2 : 3;
		set_text(w("board.f.range"), std::string(kRanges[range_]) + " \xE2\x96\xBE");
		refilter();
	} else if (what.starts_with("select:")) {
		// select:<n>: the n-th task of the history shown
		const size_t n = static_cast<size_t>(std::atoi(what.c_str() + 7));
		if (n < shown_.size()) {
			selected_ = shown_[n]->id;
			fill();
		}
	} else if (what.starts_with("search:")) {
		filter_.text = what.substr(7);
		if (search_ != R_INVALID_ID) Rtext_input_set_text(search_, filter_.text.c_str());
		refilter();
	} else if (what == "tab:files") show_tab(Tab::Files);
	else if (what == "tab:steps") show_tab(Tab::Steps);
	else if (what == "tab:summary") show_tab(Tab::Summary);
	else if (what.starts_with("csv:")) export_csv(what.substr(4));
	else if (what == "dump") {
		std::fprintf(stderr, "board: %zu tasks, %zu shown, %zu live\n", history_.size(), shown_.size(), live_.size());
		for (const Task* t : shown_)
			std::fprintf(stderr, "board task %s %s %s files=%zu commits=%zu checks=%zu mrs=%zu tokens=%lld | %s\n", board::kind_key(t->kind),
				board::outcome_key(t->outcome), who_of(*t).c_str(), t->files.size(), t->commits.size(), t->checks.size(), t->mrs.size(),
				static_cast<long long>(t->tokens()), t->title.c_str());
	}
}

} // namespace ed
