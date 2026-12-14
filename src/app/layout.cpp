#include "app/layout.hpp"
#include "session/sessions.hpp"

#include "app/editor_app.hpp"
#include "terminal/terminal_panel.hpp"
#include "core/draggable.hpp"
#include "core/files.hpp"
#include "core/raven.hpp"
#include "features/global_search.hpp"
#include "git/git.hpp"

namespace ed {

Layout::Layout(EditorApp& app) : Module(app) {}
Layout::~Layout() = default;

void Layout::init() {
	sidebar_box_ = app_.widget("sidebar.box");
	outline_panel_ = app_.widget("outline.panel");
	bottom_ = app_.widget("bottom");
	bottom_tabs_ = app_.widget("bottom.tabs");
	bottom_panel_.attach(bottom_tabs_, [this](bool visible) { show_bottom(visible); });
	if (bottom_tabs_ != R_INVALID_ID) {
		Rtab_view_set_trailing_space(bottom_tabs_, 76.0f); // the Maximize / Hide buttons
		Rwidget_set_event_callback(bottom_tabs_, &Layout::on_bottom_event, this);
	}
	Rwindow_set_resize_callback(app_.window(), &Layout::on_resize, this);

	// the tool views float over the editor panes, in the overlay of the find widget.
	// Built before the other modules start: they fill app.widget("sb.git") etc.
	const Rid find = app_.widget("findwidget");
	const Rid overlay = find != R_INVALID_ID ? Rwidget_get_parent(find) : R_INVALID_ID;
	const std::string ui = files::generic(app_.ui_dir());
	panels_[0] = std::make_unique<ModalPanel>(overlay, ui, "Search in Files", "search", "sb.search");
	panels_[1] = std::make_unique<ModalPanel>(overlay, ui, "Git Studio", "git", "sb.git");
	panels_[1]->set_size_policy("git.studio", 0.78f, 0.86f); // a full source-control window
	panels_[2] = std::make_unique<ModalPanel>(overlay, ui, "Debugger", "bug", "sb.debug");
	panels_[3] = std::make_unique<ModalPanel>(overlay, ui, "AI Sessions", "sparkle", "sb.claude");
	panels_[3]->set_drawer(true); // the sessions at a glance
	panels_[3]->set_size_policy("drawer.sessions", 0.36f, 1.0f);
	const std::string search_xml = files::generic(app_.ui_dir() / "panels" / "search.xml");
	if (const Rid page = Rwidget_create_from_xml_file(search_xml.c_str()); page != R_INVALID_ID) {
		Rwidget_add_child(panel(ToolPanel::Search).content(), page);
		Rslot_set_fill(page, 1.0f);
	}
	panel(ToolPanel::Search).on_open = [this] { app_.global_search().focus(); };
	panel(ToolPanel::Git).on_open = [this] { app_.git().refresh(); };
	settings_ = std::make_unique<SettingsModal>(app_, overlay);
	open_tabs_ = std::make_unique<OpenTabs>(app_, overlay);
	if (app_.config().ui_scale != 1.0f) Rset_ui_scale(app_.config().ui_scale);

	auto& c = app_.commands();
	c.add("search.show", "Search in Files", "Mod+Shift+F", [this] { open_panel(ToolPanel::Search); });
	c.add("git.studio", "Git Studio", "Mod+Shift+G", [this] { toggle_panel(ToolPanel::Git); });
	c.add("debug.show", "Debugger", "Mod+Shift+D", [this] { toggle_panel(ToolPanel::Debug); });
	c.add("claude.sessions", "AI Sessions", "Mod+Shift+C", [this] { toggle_panel(ToolPanel::Claude); });
	c.add("tabs.show", "Show Open Tabs...", "Mod+Shift+A", [this] { open_tabs(); });
	c.add("view.sidebar", "Toggle Explorer", "Mod+B", [this] { toggle_explorer(); });
	c.add("explorer.show", "Show Explorer", "Mod+;", [this] { show_explorer(true); });
	c.add("view.outline", "Toggle Outline Panel", "Mod+Alt+O", [this] { show_outline(!outline_wanted_); });
	c.add("view.bottom", "Toggle Bottom Panel", "Mod+J", [this] { toggle_bottom(); });
	c.add("view.bottom_hide", "Hide Bottom Panel", "", [this] { show_bottom(false); });
	c.add("view.bottom_maximize", "Maximize Bottom Panel", "", [this] { toggle_bottom_maximized(); });
	// the tabs of the bottom panel (also its tab menu)
	c.add("bottom.close", "Panel: Close Tab", "", [this] {
		const Rid page = bottom_menu_page_ != R_INVALID_ID && bottom_panel_.shown(bottom_menu_page_) ? bottom_menu_page_ : bottom_panel_.active();
		bottom_menu_page_ = R_INVALID_ID;
		bottom_panel_.close(page);
	});
	c.add("bottom.close_others", "Panel: Close Other Tabs", "", [this] {
		const Rid page = bottom_menu_page_ != R_INVALID_ID && bottom_panel_.shown(bottom_menu_page_) ? bottom_menu_page_ : bottom_panel_.active();
		bottom_menu_page_ = R_INVALID_ID;
		if (page != R_INVALID_ID) bottom_panel_.close_others(page);
	});
	c.add("bottom.close_all", "Panel: Close All Tabs", "", [this] {
		bottom_menu_page_ = R_INVALID_ID;
		bottom_panel_.close_all();
	});
	c.add("view.zen", "Toggle Zen Mode", "Mod+Alt+Z", [this] { toggle_zen(); });
	c.add("view.theme", "Choose Theme...", "", [this] { open_settings(); });
	c.add("settings.shortcuts", "Keyboard Shortcuts...", "", [this] { open_settings(SettingsModal::kShortcutsSection); });
	// the engines: the default one, what is installed, commands, models (Codex, Gemini CLI...)
	c.add("settings.ai", "Settings: AI Engines...", "", [this] { open_settings(SettingsModal::kAiSection); });
	// the old ids (keymaps, buttons, muscle memory): not listed in the palette (no title)
	c.add("sidebar.explorer", "", "", [this] { show_explorer(true); });
	c.add("sidebar.search", "", "", [this] { open_panel(ToolPanel::Search); });
	c.add("sidebar.git", "", "", [this] { open_panel(ToolPanel::Git); });
	c.add("sidebar.debug", "", "", [this] { open_panel(ToolPanel::Debug); });
	c.add("sidebar.claude", "", "", [this] { open_panel(ToolPanel::Claude); });
}

void Layout::open_panel(ToolPanel which, bool pin) { panel(which).open(pin); }

void Layout::open_settings(int section) {
	if (settings_) settings_->open(section);
}

void Layout::open_tabs() {
	if (open_tabs_) open_tabs_->open();
}

void Layout::toggle_panel(ToolPanel which) {
	ModalPanel& p = panel(which);
	if (p.visible()) p.close();
	else p.open();
}

void Layout::show_explorer(bool visible) {
	explorer_wanted_ = visible;
	apply_responsive();
}

void Layout::show_outline(bool visible) {
	outline_wanted_ = visible;
	apply_responsive();
}

void Layout::show_bottom(bool visible) {
	if (!visible && bottom_maximized_) set_bottom_maximized(false);
	bottom_visible_ = visible;
	set_visible(bottom_, visible);
}

void Layout::toggle_bottom() {
	if (bottom_visible_) {
		show_bottom(false);
		return;
	}
	// nothing to show: a terminal, as Ctrl+` does
	if (bottom_panel_.count() == 0) {
		app_.terminal().toggle();
		return;
	}
	show_bottom(true);
	if (const Rid page = bottom_panel_.active(); page != R_INVALID_ID) Rwidget_focus(page);
}

void Layout::toggle_bottom_maximized() {
	if (!bottom_visible_) {
		if (bottom_panel_.count() == 0) return;
		show_bottom(true);
	}
	set_bottom_maximized(!bottom_maximized_);
}

// maximized: the editor area folds in the vertical splitter, the panel takes its height
void Layout::set_bottom_maximized(bool maximized) {
	bottom_maximized_ = maximized;
	const Rid panes = app_.widget("panes");
	if (const Rid editor = panes != R_INVALID_ID ? Rwidget_get_parent(panes) : R_INVALID_ID; editor != R_INVALID_ID) set_visible(editor, !maximized);
	if (const Rid icon = app_.widget("bottom.max.icon"); icon != R_INVALID_ID) {
		if (const Rid texture = app_.icons().get(maximized ? "down" : "up"); texture != R_INVALID_ID) Rimage_set_texture(icon, texture);
	}
	if (const Rid button = app_.widget("bottom.max"); button != R_INVALID_ID) Rwidget_set_tooltip(button, maximized ? "Restore Panel Size" : "Maximize Panel");
}

// a right click on a tab of the bottom panel: Close, Close Others, Close All
int Layout::on_bottom_event(Rid widget, const REvent* event, void* user_data) {
	auto* self = static_cast<Layout*>(user_data);
	if (event->type != R_EVENT_MOUSE_DOWN || event->button != R_MOUSE_RIGHT) return R_FALSE;
	const int index = Rtab_view_tab_at(widget, event->local_x, event->local_y);
	if (index < 0) return R_FALSE;
	self->bottom_menu_page_ = Rtab_view_get_tab(widget, index);
	if (self->bottom_menu_ == R_INVALID_ID) {
		self->bottom_menu_ = Rwidget_create(R_WIDGET_MENU);
		auto add = [self](const char* text, const char* action) { Rwidget_set_action(Rmenu_add_item(self->bottom_menu_, text), action); };
		add("Close", "bottom.close");
		add("Close Others", "bottom.close_others");
		Rmenu_add_separator(self->bottom_menu_);
		add("Close All", "bottom.close_all");
	}
	Rmenu_open(self->bottom_menu_, self->app_.window(), event->x, event->y);
	return R_TRUE;
}

void Layout::apply_responsive() {
	int width = 0, height = 0;
	Rwindow_get_size(app_.window(), &width, &height);
	const bool outline = outline_wanted_ && width >= kOutlineMinWidth;
	const bool explorer = explorer_wanted_ && width >= kSidebarMinWidth;
	if (outline != outline_visible_) {
		outline_visible_ = outline;
		set_visible(outline_panel_, outline);
	}
	if (explorer != explorer_visible_) {
		explorer_visible_ = explorer;
		// collapsed in its splitter: the editor takes the width, and gets it back when shown
		set_visible(sidebar_box_, explorer);
	}
	set_class(app_.widget("header.explorer"), "active", explorer_wanted_);
}

void Layout::toggle_zen() {
	zen_ = !zen_;
	const Rid pane1 = app_.widget("pane1");
	if (zen_) {
		zen_saved_ = { explorer_wanted_, outline_wanted_, bottom_visible_, pane1 != R_INVALID_ID && Rwidget_get_visibility(pane1) == R_VISIBLE };
		explorer_wanted_ = false;
		outline_wanted_ = false;
		apply_responsive();
		show_bottom(false);
	} else {
		explorer_wanted_ = zen_saved_.explorer;
		outline_wanted_ = zen_saved_.outline;
		apply_responsive();
		show_bottom(zen_saved_.bottom);
	}
	// the chrome around the text: hidden in Zen mode
	for (const char* name : { "toolbar", "statusbar", "pane0.status", "pane1.status" }) {
		if (const Rid w = app_.widget(name); w != R_INVALID_ID) set_visible(w, !zen_);
	}
	// one pane only: the other split pane comes back as it was
	if (pane1 != R_INVALID_ID && zen_saved_.pane1) set_visible(pane1, !zen_);
	app_.sessions().set_zen(zen_);
	fit_zen();
	app_.status(zen_ ? "Zen mode (Mod+Alt+Z to leave)" : "");
}

// the text in the middle of the window at [zen] max_width columns of the code font
void Layout::fit_zen() {
	const Rid center = app_.widget("center");
	if (center == R_INVALID_ID) return;
	float side = 0.0f;
	if (zen_) {
		int width = 0, height = 0;
		Rwindow_get_size(app_.window(), &width, &height);
		float w = 0.0f, h = 0.0f;
		Rfont_measure_text(app_.code_font(), app_.config().font_size, "MMMMMMMMMM", &w, &h);
		const float text = w / 10.0f * static_cast<float>(app_.config().zen_max_width) + 80.0f; // + gutter, scrollbar
		side = std::max(0.0f, (static_cast<float>(width) - text) * 0.5f);
	}
	// out of Zen: the padding the layout has (workspace.xml: 12,12,6,8)
	if (zen_) Rslot_set_padding(center, side, 12.0f, side, 8.0f);
	else Rslot_set_padding(center, 12.0f, 12.0f, 6.0f, 8.0f);
}

void Layout::on_resize(Rid, int, int, void* user_data) {
	static_cast<Layout*>(user_data)->apply_responsive();
	static_cast<Layout*>(user_data)->fit_zen();
	// moved panels stay inside the window (after the layout of the new size)
	post_ui([] { Draggable::clamp_all(); });
}

} // namespace ed
