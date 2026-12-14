// The open documents and the two editor panes (each a TabView in documents mode).
#pragma once

#include "app/module.hpp"
#include "core/raven.hpp"
#include "editor/document.hpp"

#include <array>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace ed::session {
class ImagePreview;
}

namespace ed {

struct Pane {
	Rid box = R_INVALID_ID, tabs = R_INVALID_ID, state = R_INVALID_ID;
	Rid info = R_INVALID_ID, cursors = R_INVALID_ID, mode = R_INVALID_ID;
};

class DocumentManager : public Module {
public:
	static constexpr int kPanes = 2;

	using Module::Module;
	void init() override;

	Document* current() const;
	Document* find_path(const fs::path& path) const;
	Document* find_editor(Rid editor) const;
	const std::vector<std::unique_ptr<Document>>& all() const { return docs_; }

	Document* create_untitled();
	Document* open(const fs::path& path);
	// opens with the cursor at pos, selecting `length` bytes of the line when > 0
	Document* open_at(const fs::path& path, TextPos pos, int length = 0);
	// called when a file is opened or a document gets a path (save as)
	// every input event of the window: Mod held over a word underlines it as a link
	void link_hover(const REvent& event);
	// every tab of both panes (documents, agent sessions, diffs), most recently used first
	const std::vector<Rid>& tabs_by_recency();
	int pane_of_tab(Rid content) const; // -1: not a tab
	void show_tab(Rid content);
	bool close_tab(Rid content); // false: kept (unsaved edits, cancelled)
	// the code font chosen in Settings (else the application's)
	Rid code_font() const { return code_font_; }
	void set_code_font(Rid font) {
		code_font_ = font;
		apply_options();
	}
	void on_opened(std::function<void(Document&)> listener) { opened_listeners_.push_back(std::move(listener)); }
	bool save(Document* doc, bool ask);
	bool save_all();
	bool close(Document* doc);
	bool close_all();
	bool any_modified() const;
	void reload_from_disk(Document& doc);
	// files edited by other programs (Claude, git, a build): re-reads the
	// unmodified ones, warns about the ones with unsaved edits
	void reload_changed();

	void cycle_tabs(int step);
	// a tab of the pane in front by its position (0-based; -1: the last one)
	void go_to_tab(int index);
	void focus_pane(int pane);
	void toggle_split();
	int active_pane() const { return active_pane_; }
	bool split_visible() const { return split_visible_; }
	const Pane& pane(int index) const { return panes_[static_cast<size_t>(index)]; }

	// the editor options (numbers, wrap, tabs, font, zoom) on every document
	void apply_options();
	void apply_options(Document& doc);
	void update_title(Document& doc);
	// the tabs' kind words again (the theme changed: light or dark shades)
	void restyle_tabs();
	// a path changed in the explorer (to == nullptr: deleted)
	void path_renamed(const fs::path& from, const fs::path* to);

	// an image file: shown in a modal (false: not an image)
	bool open_image(const fs::path& path);

	// A file of a remote target (docs/remote.md): read through its Host off the UI thread; the tab
	// opens when the text arrives, at `pos` (selecting `length`) when given. open() / open_at() of
	// a ssh:// or wsl:// path come here (they return the tab only when it was open already).
	void open_remote(const fs::path& path, std::optional<TextPos> pos = std::nullopt, int length = 0);
	// another program changed or deleted an open remote file (the workspace's watch): unmodified
	// tabs are reloaded, edited ones warned about
	void remote_file_changed(const fs::path& path, bool deleted);

private:
	bool save_remote(Document* doc, const fs::path& target);
	void reload_remote(Document& doc);
	std::vector<std::string> remote_opening_; // reads in flight (one per path)
	std::unique_ptr<session::ImagePreview> image_preview_;
	std::shared_ptr<bool> alive_ = std::make_shared<bool>(true);
	void notify_opened(Document& doc);
	std::vector<std::function<void(Document&)>> opened_listeners_;
	Rid jump_click_ = R_INVALID_ID; // the editor a Mod+click started in
	// the pointer over an editor (window units) and the link shown, for link_hover
	Rid hover_editor_ = R_INVALID_ID, link_editor_ = R_INVALID_ID;
	float hover_x_ = 0, hover_y_ = 0;
	void show_link(bool mod_down);
	void open_context_menu(Document& doc, const REvent& event);
	void clean_before_save(Document& doc);
	bool formatting_before_save_ = false, format_requested_ = false;
	Rid code_font_ = R_INVALID_ID;
	// most recently used tab contents, most recent first (Ctrl+Tab)
	void touch_mru(Rid content);
	void switch_recent_tab(int direction);
	std::vector<Rid> mru_;
	int mru_index_ = 0;
	bool mru_walking_ = false;
	Timer mru_timer_;
	Rid context_menu_ = R_INVALID_ID;
	Document* create(int pane, std::string_view text, int untitled_number = 0);
	void show(Document& doc);
	bool confirm_close(Document& doc);
	void forget(Document& doc);
	void after_typing();
	void delete_line();
	void move_lines(int direction);
	void zoom(float factor);
	void open_dialog();

	static void on_changed(Rid editor, void* user_data);
	static int on_editor_event(Rid editor, const REvent* event, void* user_data);
	// a right click on a tab: a session's tab gets its menu (Rename…, Generate Title)
	static int on_tabs_event(Rid tabs, const REvent* event, void* user_data);
	static void on_zoom(Rid editor, float zoom, void* user_data);
	static int on_tab_close(Rid tab_view, int index, Rid content, void* user_data);
	static void on_tab_changed(Rid tab_view, int index, void* user_data);

	std::vector<std::unique_ptr<Document>> docs_;
	std::array<Pane, kPanes> panes_{};
	int active_pane_ = 0;
	bool split_visible_ = false;
	int untitled_counter_ = 0;
	int loading_ = 0;     // > 0 while the program changes editors itself
	Timer typing_timer_;  // debounced work after typing (outline, LSP)
};

} // namespace ed
