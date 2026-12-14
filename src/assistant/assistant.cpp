#include "assistant/assistant.hpp"

#include "app/editor_app.hpp"
#include "app/editor_bridge.hpp"
#include "assistant/assistant_model.hpp"
#include "session/agent_session.hpp"
#include "session/chat_view.hpp"
#include "core/files.hpp"
#include "core/log.hpp"
#include "core/modal_panel.hpp"
#include "core/ui_kit.hpp"
#include "editor/document_manager.hpp"
#include "engine/engine.hpp"
#include "git/git.hpp"
#include "panels/claude_integration.hpp"
#include "workspace/workspace.hpp"

#include <algorithm>
#include <cstdio>
#include <format>

namespace ed {

using session::AgentSession;
using session::Block;
using session::ChatView;

namespace {

std::string escape_xml(std::string_view text) {
	std::string out;
	for (char c : text) {
		if (c == '<') out += "&lt;";
		else if (c == '>') out += "&gt;";
		else if (c == '&') out += "&amp;";
		else if (c == '"') out += "&quot;";
		else out += c;
	}
	return out;
}

std::string trim(std::string s) {
	while (!s.empty() && (s.back() == '\n' || s.back() == ' ' || s.back() == '\r' || s.back() == '\t')) s.pop_back();
	size_t i = 0;
	while (i < s.size() && (s[i] == '\n' || s[i] == ' ' || s[i] == '\r' || s[i] == '\t')) ++i;
	return s.substr(i);
}

constexpr size_t kMaxCards = 4; // the newest; older ones are in the chat's tool cards

} // namespace

Assistant::Assistant(EditorApp& app) : Module(app) {}
Assistant::~Assistant() = default;

void Assistant::init() {
	auto& c = app_.commands();
	// Mod+Shift+A is Show Open Tabs: the assistant takes Mod+Alt+A
	c.add("assistant.open", "Ask Odin\xE2\x80\xA6 (the Odin Assistant: a chat about the app that acts in it)", "Mod+Alt+A", [this] { toggle(); });
	c.add("assistant.new", "Odin Assistant: New Conversation", "", [this] {
		reset();
		open();
	});
	c.add("assistant.send", "", "", [this] { send(); });
	// another workspace: the next message starts a session there (its folder, its repositories)
	app_.workspace().on_changed([this](bool switched) {
		if (switched && session_ && session_->state() != AgentSession::State::Working) reset();
	});
}

void Assistant::shutdown() {
	*alive_ = false;
	if (chat_) chat_->set_conversation(nullptr);
	session_.reset(); // its process stops
}

bool Assistant::build() {
	if (modal_) return root_ != R_INVALID_ID;
	const Rid find = app_.widget("findwidget");
	const Rid overlay = find != R_INVALID_ID ? Rwidget_get_parent(find) : R_INVALID_ID;
	if (overlay == R_INVALID_ID) return false;
	modal_ = std::make_unique<ModalPanel>(overlay, files::generic(app_.ui_dir()), "Odin Assistant", "sparkle", "assistant.content");
	modal_->set_drawer(true);
	modal_->set_size_policy("drawer.assistant", 0.34f, 1.0f);
	modal_->set_subtitle("Ask about the app · it acts through Odin's tools");
	modal_->on_open = [this] {
		if (composer_ != R_INVALID_ID) Rwidget_focus(composer_);
	};
	root_ = Rwidget_create_from_xml_file(files::generic(app_.ui_dir() / "panels" / "assistant.xml").c_str());
	if (root_ == R_INVALID_ID) return false;
	Rwidget_add_child(modal_->content(), root_);
	Rslot_set_fill(root_, 1.0f);
	actions_box_ = find_widget(root_, "as.actions");

	chat_ = std::make_unique<ChatView>(Rfont_get_default(), app_.code_font(), app_.config().font_size);
	Rwidget_add_child(find_widget(root_, "as.chat"), chat_->widget());
	Rslot_set_fill(chat_->widget(), 1.0f);
	chat_->set_placeholder("Ask about Odin: \"filtra no file explorer só as pastas da apuração\", \"abre o git merge da branch feature/x\", "
						   "\"where do I set the default engine?\"");
	chat_->speaker = [this] {
		// its own face: Odin's valknut on a violet disc, drawn from a 256 px texture (sharp at 32 pt on 2x screens)
		const Rid face = app_.icons().get("odin-avatar");
		ChatView::Speaker s{ face != R_INVALID_ID ? face : app_.icons().get("sparkle"), "Odin", "Assistant" };
		s.r = 0.69f; // violet, as the assistant's sparkle
		s.g = 0.32f;
		s.b = 0.87f;
		return s;
	};
	chat_->on_answer = [this](size_t block, Block::Answer answer) {
		if (session_) session_->answer(block, answer);
	};
	chat_->on_answer_questions = [this](size_t block, std::vector<std::pair<std::string, std::string>> answers) {
		if (!session_) return;
		const session::Conversation& c = session_->conversation();
		if (block >= c.size() || c.blocks()[block].answer != Block::Answer::Pending) return;
		session_->answer_questions(block, answers);
		chat_->refresh();
	};
	chat_->on_open_path = [this](const std::string& path) {
		fs::path p(path);
		if (p.is_relative() && session_) p = session_->cwd() / p;
		app_.docs().open(p);
	};
	chat_->on_open_location = [this](const fs::path& path, int line, int column, int, bool) {
		app_.docs().open_at(path, { std::max(0, line - 1), std::max(0, column - 1) });
	};

	composer_ = Rtext_editor_create(nullptr);
	Rtext_editor_set_line_numbers(composer_, R_FALSE);
	Rtext_editor_set_word_wrap(composer_, R_TRUE);
	Rtext_editor_set_completion(composer_, R_FALSE);
	Rtext_editor_set_auto_pairs(composer_, R_FALSE);
	Rwidget_set_metric(composer_, R_METRIC_BORDER_WIDTH, 0.0f);
	Rwidget_set_color(composer_, R_COLOR_ROW_HOVERED, 0.0f, 0.0f, 0.0f, 0.0f);
	Rwidget_set_color(composer_, R_COLOR_INPUT, 0.0f, 0.0f, 0.0f, 0.0f);
	Rtext_editor_set_font(composer_, Rfont_get_default(), app_.config().font_size + 1.0f);
	Rtext_editor_set_placeholder(composer_, "Ask Odin\xE2\x80\xA6 (Enter sends, Shift+Enter new line)");
	Rwidget_set_event_callback(composer_, &Assistant::on_composer_event, this);
	Rwidget_add_child(find_widget(root_, "as.composer"), composer_);
	Rslot_set_fill(composer_, 1.0f);
	return true;
}

std::string Assistant::prompt() const {
	const Workspace& ws = app_.workspace();
	assistant::PromptContext c;
	if (ws.has_folder()) c.workspace = files::generic(ws.folder());
	for (const WorkspaceRoot& r : ws.roots().list()) c.roots.push_back(files::generic(r.path));
	c.top_folders = ws.top_folders().size();
	c.scope = ws.search_scope().chip_text();
	c.engine = engine::Registry::get().engine(engine::Registry::get().default_id()).name();
	std::vector<std::pair<std::string, std::string>> repos;
	for (const auto& [key, snap] : app_.git().repo_statuses()) {
		if (snap) repos.emplace_back(snap->repo.root.filename().string(), snap->status.branch);
	}
	std::sort(repos.begin(), repos.end());
	for (const auto& [name, branch] : repos) c.repos.push_back(branch.empty() ? name : std::format("{} ({})", name, branch));
	return assistant::system_prompt(c);
}

void Assistant::ensure_session() {
	// one session until reset() (a workspace the user switched to while it was idle, New
	// Conversation): a workspace its own tools opened keeps the conversation going
	if (session_) return;
	const Workspace& ws = app_.workspace();
	const fs::path cwd = ws.has_folder() && !ws.remote() ? ws.folder() : files::home();
	if (chat_) chat_->set_conversation(nullptr);
	key_ = std::format("{}-{}", assistant::kKeyPrefix, ++serial_);
	tool_check_.clear();
	std::erase_if(actions_, [](const Action& a) { return a.warning; });
	// the user's default engine (Settings › AI)
	session_ = std::make_unique<AgentSession>(key_, cwd, std::string());
	const std::vector<std::string> env = app_.bridge().claude_env(key_);
	session_->set_extra_env(env);
	session_->set_permission_mode("default");
	session_->set_system_prompt(prompt());
	// ALWAYS the running editor's own MCP server (this program, this editor's IPC endpoint, this
	// session's key), as "odin-assistant": the plugin's server, when installed, may be another copy
	// of Odin (another build, an older version) without the app's tools; its tools are hidden here
	// (the same names twice, the older ones answering wrong)
	session_->set_mcp_config(panels::mcp_json(files::executable_path(), assistant::kServerName, env));
	session_->set_disallowed_tools({ panels::kPluginToolsPrefix });
	std::weak_ptr<bool> alive = alive_;
	session_->on_changed = [this] {
		if (chat_) chat_->refresh();
	};
	session_->on_state = [this] { update_header(); };
	session_->on_approval = [this] {
		if (!is_open()) open(); // a card waits for the user: where they see it
	};
	session_->on_mcp = [this] { check_tools(); };
	if (chat_) chat_->set_conversation(&session_->conversation());
	update_header();
	// the self-check at once: the process starts (no turn, no tokens) and says its MCP servers and tools
	session_->mcp_refresh();
}

void Assistant::check_tools() {
	if (!session_) return;
	std::vector<assistant::ServerReport> servers;
	for (const engine::McpServerState& m : session_->mcp_servers()) servers.push_back({ m.name, m.status, m.error, m.tools, m.tool_count });
	const assistant::ToolCheck check = assistant::check_tools(servers, session_->mcp_reported());
	if (check.state == assistant::ToolCheck::State::Pending) return;
	const std::string verdict = check.state == assistant::ToolCheck::State::Ok ? std::string("ok") : check.text;
	if (verdict == tool_check_) return;
	tool_check_ = verdict;
	std::string names;
	for (const assistant::ServerReport& s : servers) {
		if (s.name != check.server) continue;
		for (const std::string& t : s.tools) names += (names.empty() ? "" : " ") + t;
	}
	log::info(std::format("assistant: tool check {} (server {}: {})", verdict, check.server.empty() ? std::string("none") : check.server, names));
	std::erase_if(actions_, [](const Action& a) { return a.warning; });
	if (check.state == assistant::ToolCheck::State::Missing) {
		Action a;
		a.id = next_action_++;
		a.text = check.text;
		a.ok = false;
		a.warning = true;
		actions_.push_front(std::move(a));
	}
	fill_actions();
}

void Assistant::reconnect() {
	if (!session_) return;
	// its server listed: reconnected (the init line / mcp_status checks again); else a new session
	for (const engine::McpServerState& m : session_->mcp_servers()) {
		if (m.name == assistant::kServerName) {
			tool_check_.clear();
			session_->mcp_reconnect(m.name);
			session_->mcp_refresh();
			return;
		}
	}
	reset();
}

void Assistant::update_header() {
	if (root_ == R_INVALID_ID) return;
	const std::string engine = session_ ? engine::Registry::get().engine(session_->engine_id()).name()
										: engine::Registry::get().engine(engine::Registry::get().default_id()).name();
	set_text(find_widget(root_, "as.engine"), engine);
	std::string state;
	if (session_) {
		switch (session_->state()) {
		case AgentSession::State::Starting: state = "starting\xE2\x80\xA6"; break;
		case AgentSession::State::Working: state = "working\xE2\x80\xA6"; break;
		case AgentSession::State::Waiting: state = "waiting for you"; break;
		case AgentSession::State::Exited: state = "stopped"; break;
		default: break;
		}
	}
	const Workspace& ws = app_.workspace();
	const std::string where = ws.has_folder() ? ws.display_name() : std::string("no folder");
	set_text(find_widget(root_, "as.state"), state.empty() ? "in " + where : state + " \xC2\xB7 in " + where);
}

bool Assistant::is_open() const { return modal_ && modal_->visible(); }

void Assistant::open() {
	if (!build()) return;
	ensure_session();
	fill_actions();
	modal_->open();
	if (composer_ != R_INVALID_ID) Rwidget_focus(composer_);
}

void Assistant::toggle() {
	if (is_open()) modal_->close();
	else open();
}

void Assistant::reset() {
	if (chat_) chat_->set_conversation(nullptr);
	session_.reset();
	key_.clear();
	actions_.clear();
	if (modal_) {
		ensure_session();
		fill_actions();
	}
}

void Assistant::ask(const std::string& text) {
	if (!build()) return;
	ensure_session();
	if (!is_open()) open();
	if (!text.empty()) session_->send(text);
}

void Assistant::send() {
	if (composer_ == R_INVALID_ID) return;
	const char* raw = Rtext_editor_get_text(composer_);
	const std::string text = trim(raw ? raw : "");
	if (text.empty()) return;
	ensure_session();
	if (session_->state() == AgentSession::State::Working) app_.status("The assistant is busy: the message goes after this turn.");
	if (!session_->send(text)) return;
	Rtext_editor_set_text(composer_, "");
}

int Assistant::on_composer_event(Rid, const REvent* event, void* user_data) {
	auto* self = static_cast<Assistant*>(user_data);
	if (event->type != R_EVENT_KEY_DOWN) return R_FALSE;
	const bool shift = (event->modifiers & R_MOD_SHIFT) != 0;
	if ((event->key == R_KEY_ENTER || event->key == R_KEY_KP_ENTER) && !shift && !Rtext_editor_is_completing(self->composer_)) {
		self->send();
		return R_TRUE;
	}
	if (event->key == R_KEY_ESCAPE && self->session_ &&
		(self->session_->state() == AgentSession::State::Working || self->session_->state() == AgentSession::State::Waiting)) {
		self->session_->interrupt();
		return R_TRUE;
	}
	return R_FALSE;
}

// ---------------------------------------------------------------------------
//  Action cards
// ---------------------------------------------------------------------------

void Assistant::record(const std::string& session, std::string text, std::optional<scope::SearchScope> undo, bool ok) {
	if (!is_session(session)) return;
	Action a;
	a.id = next_action_++;
	a.text = std::move(text);
	a.ok = ok;
	a.undo = std::move(undo);
	actions_.push_back(std::move(a));
	while (actions_.size() > kMaxCards && !actions_.front().confirm && !actions_.front().warning) actions_.pop_front();
	fill_actions();
}

void Assistant::record_change(const std::string& session, std::string text, std::function<void()> undo, std::vector<std::string> detail) {
	if (!is_session(session)) return;
	Action a;
	a.id = next_action_++;
	a.text = std::move(text);
	a.undo_change = std::move(undo);
	a.detail = std::move(detail);
	actions_.push_back(std::move(a));
	while (actions_.size() > kMaxCards && !actions_.front().confirm && !actions_.front().warning) actions_.pop_front();
	fill_actions();
}

bool Assistant::confirm(const std::string& session, const std::string& what, std::function<void(bool)> done, std::vector<std::string> detail, std::string yes) {
	if (!is_session(session) || !build()) return false;
	Action a;
	a.id = next_action_++;
	a.text = what;
	a.confirm = std::move(done);
	a.detail = std::move(detail);
	a.yes = std::move(yes);
	actions_.push_back(std::move(a));
	if (!is_open()) open();
	fill_actions();
	return true;
}

void Assistant::fill_actions() {
	if (actions_box_ == R_INVALID_ID) return;
	while (Rwidget_get_child_count(actions_box_) > 0) Rwidget_destroy(Rwidget_get_child(actions_box_, 0));
	card_buttons_.clear();
	set_visible(actions_box_, !actions_.empty());
	for (const Action& a : actions_) {
		const bool pending = static_cast<bool>(a.confirm);
		const char* mark = pending || a.warning ? "\xE2\x9A\xA0" : a.undone ? "\xE2\x86\xBA" : a.ok ? "\xE2\x9C\x93" : "\xE2\x9C\x95"; // ⚠ ↺ ✓ ✕
		const char* tone = pending || a.warning ? "amber" : a.undone ? "violet" : a.ok ? "emerald" : "red";
		std::string buttons;
		if (a.warning) {
			buttons = R"(<Button Name="c.reconnect" Style="Primary" Slot.VAlign="Center">Reconnect</Button>)";
		} else if (pending) {
			buttons = std::format(R"(<Button Name="c.cancel" Style="Flat" Slot.VAlign="Center">Cancel</Button><Button Name="c.run" Style="Primary" Slot.VAlign="Center">{}</Button>)",
				escape_xml(a.yes));
		} else if ((a.undo || a.undo_change) && !a.undone) {
			buttons = R"(<Label Class="dim" FontSize="11" Slot.VAlign="Center">·</Label><Button Name="c.undo" Style="Flat" Slot.VAlign="Center"><Label Class="t-cyan" FontSize="11">Undo</Label></Button>)";
		}
		// a change's diff: one line each under the card's line
		std::string detail;
		for (const std::string& line : a.detail)
			detail += std::format(R"(<Label{} FontSize="11" Wrap="true">{}</Label>)", a.undone ? R"( Class="dim")" : "", escape_xml(line));
		if (!detail.empty()) detail = R"(<VBox Spacing="1" Slot.Padding="18,2,0,2">)" + detail + "</VBox>";
		const std::string xml = std::format(
			R"(<Border Class="chip-{0}" Padding="10,4"><VBox Spacing="0"><HBox Spacing="6"><Label Class="t-{0}" FontSize="12" Slot.VAlign="Center">{1}</Label><Label FontSize="12" Slot.Fill="1" Slot.VAlign="Center" Wrap="true">{2}</Label>{3}</HBox>{4}</VBox></Border>)",
			tone, mark, escape_xml(a.undone ? a.text + " (undone)" : a.text), buttons, detail);
		const Rid card = Rwidget_create_from_xml(xml.c_str(), xml.size());
		if (card == R_INVALID_ID) continue;
		Rwidget_add_child(actions_box_, card);
		for (const auto& [name, what] : { std::pair<const char*, int>{ "c.undo", 0 }, { "c.run", 1 }, { "c.cancel", 2 }, { "c.reconnect", 3 } }) {
			const Rid b = Rwidget_find(card, name);
			if (b == R_INVALID_ID) continue;
			card_buttons_.push_back({ this, a.id, what });
			Rbutton_set_clicked_callback(b, &Assistant::on_card_button, &card_buttons_.back());
		}
	}
}

void Assistant::on_card_button(Rid, void* user_data) {
	const auto binding = *static_cast<const CardButton*>(user_data);
	// the cards are made again below: after this click
	post_ui([binding] {
		Assistant* self = binding.self;
		auto it = std::find_if(self->actions_.begin(), self->actions_.end(), [&](const Action& a) { return a.id == binding.id; });
		if (it == self->actions_.end()) return;
		if (binding.what == 3) {
			self->actions_.erase(it);
			self->reconnect();
		} else {
			self->press(*it, binding.what);
		}
		self->fill_actions();
	});
}

void Assistant::press(Action& a, int what) {
	if (what == 0 && !a.undone && (a.undo || a.undo_change)) {
		a.undone = true;
		if (a.undo_change) a.undo_change();
		else self_scope_undo(*a.undo);
	} else if ((what == 1 || what == 2) && a.confirm) {
		auto done = std::move(a.confirm);
		a.confirm = nullptr;
		a.ok = what == 1;
		const int id = a.id;
		const bool replaced = what == 1 && a.yes == "Apply"; // the change's own card (with Undo) takes its place
		a.text += what == 1 ? (replaced ? " \xE2\x80\x94 applying\xE2\x80\xA6" : " \xE2\x80\x94 run") : " \xE2\x80\x94 cancelled";
		if (what == 2) a.detail.clear();
		if (done) done(what == 1); // `a` may move: the deque grows
		if (replaced) std::erase_if(actions_, [id](const Action& x) { return x.id == id; });
	}
}

void Assistant::self_scope_undo(const scope::SearchScope& before) { app_.workspace().set_search_scope(before); }

void Assistant::test(const std::string& command) {
	if (command == "dump") {
		for (const Action& a : actions_) {
			std::fprintf(stderr, "[ascard] %d %s%s%s\n", a.id, a.confirm ? "pending " : a.undone ? "undone " : (a.undo || a.undo_change) ? "undoable " : "", a.text.c_str(),
				a.yes != "Run" && a.confirm ? (" [" + a.yes + "]").c_str() : "");
			for (const std::string& line : a.detail) std::fprintf(stderr, "[ascard]    %s\n", line.c_str());
		}
		return;
	}
	const int what = command == "undo" ? 0 : command == "apply" || command == "run" ? 1 : command == "cancel" ? 2 : -1;
	if (what < 0) return;
	// the newest card the button is on
	for (auto it = actions_.rbegin(); it != actions_.rend(); ++it) {
		const bool fits = what == 0 ? (it->undo || it->undo_change) && !it->undone : static_cast<bool>(it->confirm);
		if (!fits) continue;
		press(*it, what);
		fill_actions();
		return;
	}
	std::fprintf(stderr, "[ascard] no card for %s\n", command.c_str());
}

} // namespace ed
