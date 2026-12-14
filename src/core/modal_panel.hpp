// A tool view (Search, Git Studio, Debugger, Claude sessions) shown as a modal
// over the editor panes instead of a docked sidebar page.
//
// Opened by a command (the palette, a shortcut); Esc or a click outside closes
// it. The pin button keeps it floating over the editor while you work: a
// pinned panel ignores clicks outside, is moved by its header (core/draggable)
// and resized from its bottom-right corner. Only one unpinned panel is open
// at a time; pinned ones stay. Position, size and pin are remembered while
// the application runs. Modules fill content() as they filled their sidebar page.
#pragma once

#include <Raven.h>

#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace ed {

class Draggable;

class ModalPanel {
public:
	// overlay: where it floats (the Overlay over the editor panes); content_name:
	// the name of its content box, so app.widget(content_name) finds it
	ModalPanel(Rid overlay, const std::string& ui_dir, const std::string& title, const std::string& icon,
		const std::string& content_name);
	~ModalPanel();
	ModalPanel(const ModalPanel&) = delete;
	ModalPanel& operator=(const ModalPanel&) = delete;

	Rid content() const { return content_; }
	bool visible() const { return visible_; }
	// the header's title (shown in capitals)
	void set_title(const std::string& title);
	bool pinned() const { return pinned_; }
	// a drawer (macOS inspector) instead of a centered sheet: the window's right edge, its whole
	// height, a caption over a big title, a blurred backdrop, its width dragged from its left edge
	void set_drawer(bool on);
	bool drawer() const { return drawer_; }
	// a pill beside the title ("2 pending"); empty hides it
	void set_badge(const std::string& text);
	// muted text after the badge (what the sheet is about: "create_commit"); empty hides it
	void set_subtitle(const std::string& text);

	void open(bool pin = false);
	void close();
	void toggle();
	void set_pinned(bool pinned);
	// its first size: these fractions of the window (most of it: a modal with a lot in it), and the
	// size the user gives it by its corner kept under `key` in <config>/modal-sizes.json
	void set_size_policy(const std::string& key, float width_fraction, float height_fraction);

	// after it is shown (focus a field, refresh what it shows)
	std::function<void()> on_open;
	// after it was closed (Esc, a click outside, its close button)
	std::function<void()> on_close;

	// from the window event hook: resize drags, Esc, clicks outside; R_TRUE when taken
	static bool on_window_event(Rid window, const REvent& event);
	static bool any_visible();
	// Mod+W: closes the floating layer in front (a drawer of a view, the panel with the keyboard, else
	// the last one raised, pinned or not); false when none is open (the tab closes then)
	static bool close_front(Rid window);
	// other floating layers (the changes drawer) that Esc closes before any panel: return true when closed
	static void add_escape_hook(const void* owner, std::function<bool()> hook);
	static void remove_escape_hook(const void* owner);

private:
	bool contains(Rid widget) const;
	void raise();
	static void update_backdrop();
	void apply_size();
	void center_in_window();
	static void on_button(Rid button, void* user_data);
	static int on_grip_event(Rid grip, const REvent* event, void* user_data);

	Rid overlay_ = R_INVALID_ID, box_ = R_INVALID_ID, content_ = R_INVALID_ID;
	Rid badge_ = R_INVALID_ID, badge_box_ = R_INVALID_ID, lgrip_ = R_INVALID_ID;
	bool drawer_ = false;
	std::string title_text_, upper_title_;
	Rid pin_ = R_INVALID_ID, close_ = R_INVALID_ID, grip_ = R_INVALID_ID, title_ = R_INVALID_ID;
	std::unique_ptr<Draggable> drag_;
	bool visible_ = false, pinned_ = false, sized_ = false;
	float width_ = 0.0f, height_ = 0.0f;
	std::string size_key_;
	float width_fraction_ = 0.0f, height_fraction_ = 0.0f;
	void save_size() const;
	Rid focus_back_ = R_INVALID_ID;

	// the resize in progress
	float grab_x_ = 0.0f, grab_y_ = 0.0f, start_w_ = 0.0f, start_h_ = 0.0f;

	static std::vector<ModalPanel*> all_;
	static unsigned long long opened_seq_;
	unsigned long long opened_at_ = 0; // the order panels were opened in (Mod+W closes the last)
	static std::vector<std::pair<const void*, std::function<bool()>>> escape_hooks_;
	static ModalPanel* resizing_;
	static Rid backdrop_;
};

} // namespace ed
