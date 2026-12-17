#include "app/status_bar.hpp"
#include "workspace/workspaces_panel.hpp"
#include "engine/engine.hpp"
#include "engine/engine_usage.hpp"

#include "app/editor_app.hpp"
#include "remote/remote_ui.hpp"
#include "session/agent_view.hpp"
#include "session/sessions.hpp"
#include "core/profile.hpp"
#include "core/files.hpp"
#include "core/power.hpp"
#include "core/raven.hpp"
#include "editor/document_manager.hpp"
#include "editor/keymap.hpp"
#include "features/find_widget.hpp"
#include "features/outline.hpp"
#include "git/git.hpp"
#include "lsp/lsp_manager.hpp"
#include "workspace/workspace.hpp"

#include <format>

namespace ed {

void StatusBar::init() {
	header_crumbs_ = app_.widget("header.crumbs");
	header_file_ = app_.widget("header.file");
	badge_lsp_ = app_.widget("badge.lsp");
	tb_folder_ = app_.widget("tb.folder");
	tb_file_ = app_.widget("tb.file");
	tb_dirty_ = app_.widget("tb.dirty");
	tb_symbol_ = app_.widget("tb.symbol");
	branch_ = app_.widget("status.branch");
	position_ = app_.widget("status.position");
	lsp_ = app_.widget("status.lsp");
	message_ = app_.widget("status.message");
	claude_ = app_.widget("status.claude");
	// a session reported its usage, or a file read found it: shown at once
	engine::UsageStore::get().on_changed([this] { post_ui([this] { show_claude(); }); });
	usage_timer_.start(60.0, true, [this] { show_claude(); });
	language_ = app_.widget("status.language");
	indent_ = app_.widget("status.indent");
	// ☕ while the computer is kept awake for a working session (core/power)
	const Rid awake = app_.widget("status.awake");
	power::set_on_changed([awake] { set_visible(awake, power::holding()); });
	// (the keys shown on buttons: EditorApp::refresh_shortcut_hints, they follow keybindings.json)
}

void StatusBar::set_message(const std::string& text) { set_text(message_, text); }

void StatusBar::set_lsp(const std::string& text, bool ok) {
	set_text(lsp_, text);
	// the header badge only has room for the server name ("clangd: Connected" -> "clangd")
	std::string badge = text.substr(0, text.find(':'));
	if (badge.size() > 16) badge = badge.substr(0, 15) + "…";
	set_text(badge_lsp_, (ok ? "● " : "○ ") + badge);
}

void StatusBar::set_claude(const std::string& text) {
	claude_text_ = text;
	show_claude();
}

void StatusBar::show_claude() {
	const std::string& id = engine::Registry::get().default_id();
	const std::optional<engine::Usage> usage = engine::UsageStore::get().of(id);
	std::string text = claude_text_;
	std::string tip = "The AI sessions' state and the default engine (" + engine::Registry::get().engine(id).name() + ")";
	const double percent = usage ? usage->percent : -1;
	if (usage) {
		text += (text.empty() ? "" : "  \xC2\xB7  ") + engine::usage_label(*usage);
		tip += "\n" + engine::Registry::get().short_name(id) + ": " + engine::usage_detail(*usage);
	}
	// the session in front: how full its context window is (its header's meter)
	if (session::AgentView* v = started_ ? app_.sessions().focus_view() : nullptr; v && v->valid()) {
		if (const std::string ctx = v->context_text(); !ctx.empty()) tip += "\nContext of the session in front: " + ctx;
	}
	tip += "\nClick to switch the engine new sessions run on (Mod+Alt+E); what every engine spent: AI: Token Usage\xE2\x80\xA6";
	set_text(claude_, text);
	Rwidget_set_tooltip(claude_, tip.c_str());
	set_class(claude_, "t-red", percent >= 95);
	set_class(claude_, "t-amber", percent >= 80 && percent < 95);
	set_class(claude_, "t-violet", percent < 80);
	started_ = true;
}

void StatusBar::refresh() {
	profile::Scope time("statusbar.refresh");
	DocumentManager& docs = app_.docs();
	Document* doc = docs.current();
	const fs::path& folder = app_.workspace().folder();

	// header: folder › dirs › file
	// the workspace's name (WORKSPACES: the one shown), then its folders
	const std::string ws_name = app_.workspaces().name();
	if (folder.empty()) set_text(header_crumbs_, ws_name.empty() ? std::string(EditorApp::kName) : ws_name);
	else set_text(header_crumbs_, ws_name.empty() ? app_.workspace().display_name() : ws_name + "  \xE2\x80\xBA  " + app_.workspace().display_name());
	{
		// the branch as a pill beside the project (macOS toolbar)
		const std::string b = app_.git().branch();
		set_text(app_.widget("header.branch"), b);
		set_visible(app_.widget("header.branch.box"), !b.empty());
	}
	if (doc && !doc->untitled()) {
		// at most the last three parts (a file outside the workspace has an absolute path)
		std::string relative = app_.workspace().relative(doc->path());
		size_t cut = relative.size();
		for (int parts = 0; parts < 3 && cut != std::string::npos && cut > 0; ++parts) cut = relative.rfind('/', cut - 1);
		if (cut != std::string::npos && cut > 0) relative = "…" + relative.substr(cut);
		std::string crumbs;
		for (char c : relative) {
			if (c == '/') crumbs += " › ";
			else crumbs += c;
		}
		set_text(header_file_, "/  " + crumbs);
	} else {
		set_text(header_file_, doc ? "/  " + doc->title() : "");
	}

	// toolbar chips
	set_text(tb_folder_, folder.empty() ? "no folder" : app_.workspace().display_name());
	set_text(tb_file_, doc ? doc->name() : "no file");
	set_text(tb_dirty_, doc && doc->modified() ? "●" : "");

	// window title
	// the window's target in its title: several windows, each on its own host
	const remote::Target& target = app_.remote().target();
	const std::string where = target.local() ? std::string() : " [" + target.label() + "]";
	// and its workspace (WORKSPACES: the one shown)
	const std::string named = ws_name.empty() ? std::string() : ws_name + " - ";
	const std::string title = (doc ? doc->title() + where + " - " : (where.empty() ? std::string() : where.substr(1) + " - ")) + named + EditorApp::kName;
	Rwindow_set_title(app_.window(), title.c_str());

	// status bar
	const std::string language = doc ? doc->language() : "";
	set_text(language_, doc ? (language.empty() ? "Plain Text" : language) : "");
	const Config& c = app_.config();
	set_text(indent_, doc ? std::format("{}: {}", c.use_spaces ? "Spaces" : "Tabs", c.tab_size) : "");
	const std::string branch = app_.git().branch();
	set_text(branch_, branch.empty() ? "no repo" : branch);

	// keymap badge and pane states
	for (int i = 0; i < DocumentManager::kPanes; ++i) {
		const Pane& pane = docs.pane(i);
		const int count = Rtab_view_get_tab_count(pane.tabs);
		set_text(pane.info, std::format("{} file{}", count, count == 1 ? "" : "s"));
		set_text(pane.mode, app_.keymap().footer_label());
		set_class(pane.box, "active", i == docs.active_pane());
	}
	// the toolbar says it for the pane in front
	{
		const int count = Rtab_view_get_tab_count(docs.pane(docs.active_pane()).tabs);
		set_text(app_.widget("tb.info"), std::format("{} file{}", count, count == 1 ? "" : "s"));
		set_text(app_.widget("tb.mode"), app_.keymap().footer_label());
	}
	last_editor_ = R_INVALID_ID;
	refresh_position();
	app_.lsp().refresh_status(); // the server of the document in front
	app_.git().follow_current(); // its repository, with several roots
	app_.find().refresh_highlights(); // another tab in front: its matches
}

void StatusBar::refresh_position() {
	Document* doc = app_.docs().current();
	if (!doc) {
		if (last_editor_ != R_INVALID_ID) set_text(position_, "");
		last_editor_ = R_INVALID_ID;
		return;
	}
	const TextPos pos = doc->cursor();
	if (doc->editor() == last_editor_ && pos.line == last_line_ && pos.column == last_column_) return;
	last_editor_ = doc->editor();
	last_line_ = pos.line;
	last_column_ = pos.column;
	set_text(position_, std::format("Ln {}, Col {} (UTF-8)", pos.line + 1, pos.column + 1));
	const std::string symbol = app_.outline().symbol_at_line(pos.line);
	set_text(tb_symbol_, symbol.empty() ? "" : ":: " + symbol);
}

} // namespace ed
