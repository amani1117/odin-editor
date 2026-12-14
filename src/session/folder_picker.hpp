// Where a new AI session runs: a modal with the recent repositories and worktrees (the current
// file's first), filtered as you type, plus Browse... for any folder and Clone... for a git URL.
// The session runs on the default engine ([ai] engine), shown at the top, never chosen here
// ("AI: Switch Engine…" changes it). The chosen folder and engine are handed back; the session
// then opens as its own context.
//
// FolderList and default_engine_line() are the pieces "New Workspace" (session/resume_picker)
// shows too: the same folders, the same engine line, above the sessions to resume.
#pragma once

#include "engine/engine_picker.hpp"

#include <Raven.h>

#include <filesystem>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace ed {

class EditorApp;
class ModalPanel;

namespace session {

namespace fs = std::filesystem;

// The folders a new session can run in, as a list view shows them ("git-crab   ·   ~/dev")
class FolderList {
public:
	// most relevant first: empty ones, missing ones (local only: a remote one is kept) and
	// duplicates dropped
	void set(const std::vector<fs::path>& candidates);
	// the list filled with the ones `query` matches (all when empty), the first selected
	void fill(Rid list, const std::string& query);
	// the one selected in `list` (nullptr: none)
	const fs::path* selected(Rid list) const;
	// what the path line says of the selection ("~/dev/git-crab", "No folder matches.")
	std::string describe(Rid list) const;
	size_t shown() const { return shown_.size(); }
	size_t size() const { return candidates_.size(); }
	const std::vector<fs::path>& candidates() const { return candidates_; }

private:
	static const char* on_item_text(Rid list, int index, void* user_data);
	std::vector<fs::path> candidates_;
	std::vector<size_t> shown_;
	std::vector<std::string> texts_;
};

// the default engine as the sheets show it: "Claude Code  ·  ✓ 2.1.3" (+ "  ·  log in: …" when it
// needs a step first: `warn`)
struct EngineLine {
	std::string id, name, text;
	bool warn = false;
};
EngineLine default_engine_line();

class FolderPicker {
public:
	explicit FolderPicker(EditorApp& app);
	~FolderPicker();
	FolderPicker(const FolderPicker&) = delete;
	FolderPicker& operator=(const FolderPicker&) = delete;

	// candidates: most relevant first (duplicates and missing folders dropped here); the session
	// runs on the default engine (shown, not chosen)
	void open(std::vector<fs::path> candidates, std::function<void(fs::path, std::string)> chosen);
	// the engine the session will run on (tests, screenshots)
	std::string engine() const { return engine_.id; }

private:
	bool build();
	void fill();
	void move(int delta);
	void accept();
	void choose(const fs::path& folder);
	void show_selected();
	void show_engine(); // the default engine and what is found of it
	EngineLine engine_;
	std::shared_ptr<bool> alive_ = std::make_shared<bool>(true);
	static int on_filter_event(Rid input, const REvent* event, void* user_data);
	static void on_filter_changed(Rid input, const char* text, void* user_data);
	static void on_activated(Rid list, int index, void* user_data);
	static void on_selection(Rid list, int index, void* user_data);
	static void on_browse(Rid button, void* user_data);
	static void on_clone(Rid button, void* user_data);

	EditorApp& app_;
	std::unique_ptr<ModalPanel> panel_;
	Rid filter_ = R_INVALID_ID, list_ = R_INVALID_ID, path_ = R_INVALID_ID, browse_ = R_INVALID_ID;
	Rid engine_status_ = R_INVALID_ID;
	FolderList folders_;
	std::function<void(fs::path, std::string)> chosen_;
};

} // namespace session
} // namespace ed
