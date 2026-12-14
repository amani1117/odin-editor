// "Session Clips…" (Mod+Shift+Y): the clips of a Claude session in a modal. Filter as you type,
// Up / Down, Enter copies, Delete removes; Insert puts a clip in the message box, Jump to message
// scrolls the chat to where it was said, Edit / Add clip… open a small editor.
#pragma once

#include "session/clips.hpp"

#include <Raven.h>

#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace ed {

class EditorApp;
class ModalPanel;

namespace session {

class ClipsModal {
public:
	struct Host {
		std::function<ClipList*(const std::string& key)> clips; // the session's list (loaded)
		std::function<void(const std::string& key)> changed;    // saved: counts follow
		std::function<void(const std::string& key, const std::string& text)> insert;
		std::function<bool(const std::string& key, int block, const std::string& start)> jump;
		std::function<std::string(const std::string& key)> title;
	};
	ClipsModal(EditorApp& app, Host host);
	~ClipsModal();
	ClipsModal(const ClipsModal&) = delete;
	ClipsModal& operator=(const ClipsModal&) = delete;

	void open(const std::string& key);
	// the list changed elsewhere (a clip saved while it is open)
	void refresh(const std::string& key);
	bool is_open() const;

private:
	bool build();
	void fill();
	void show_preview();
	const Clip* selected() const;
	void copy_selected();
	void remove_selected();
	void start_edit(bool fresh);
	void finish_edit(bool save);
	void after_change();

	static int on_key(Rid widget, const REvent* event, void* user_data);
	static void on_filter(Rid input, const char* text, void* user_data);
	static void on_selected(Rid list, int index, void* user_data);
	static void on_activated(Rid list, int index, void* user_data);
	static void on_button(Rid button, void* user_data);

	EditorApp& app_;
	Host host_;
	std::unique_ptr<ModalPanel> modal_;
	std::string key_;
	Rid root_ = R_INVALID_ID, filter_ = R_INVALID_ID, list_ = R_INVALID_ID, preview_ = R_INVALID_ID, count_ = R_INVALID_ID,
		empty_ = R_INVALID_ID;
	Rid edit_box_ = R_INVALID_ID, edit_label_ = R_INVALID_ID, edit_text_ = R_INVALID_ID;
	std::vector<std::pair<Rid, int>> buttons_; // button, what it does
	std::vector<std::string> shown_;           // the ids in the list, in order
	std::string editing_;                       // the id being edited ("" = a new clip)
	bool edit_open_ = false;
};

} // namespace session
} // namespace ed
