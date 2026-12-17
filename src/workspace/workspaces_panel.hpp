// WORKSPACES, the sidebar section beside AI SESSIONS: this window's workspaces (workspace/
// workspace_list). A workspace is a set of folders with its own editor tabs and its own AI
// sessions; the window shows one at a time. A click on another row switches the window to it in
// place (Workspace::switch_to): its folders become the explorer's roots, its tabs come back, its
// AI session tabs show and AI SESSIONS lists its sessions. The panels stay as they are. The
// sessions of the other workspaces go on running in the background: their row shows how many
// are open and whether one works or needs the user.
//
// Double-click / F2: rename in place; right click: Switch To, Rename…, Add Folder…, Remove
// Folder…, Close Workspace. "+": New Workspace (its folder, then a first AI session there).
//
// The list and the active workspace are kept in <config>/workspaces.json (by the first window:
// another Odin window running at the same time keeps its own list for its life, not written).
#pragma once

#include "app/module.hpp"
#include "core/raven.hpp"
#include "workspace/workspace_list.hpp"

#include <deque>
#include <filesystem>
#include <map>
#include <memory>
#include <string>
#include <vector>

namespace ed {

namespace session {
struct SessionRecord;
}
class WorkspaceRoots;

namespace fs = std::filesystem;

class WorkspacesPanel : public Module {
public:
	explicit WorkspacesPanel(EditorApp& app);
	~WorkspacesPanel() override;
	void init() override;
	void shutdown() override;

	bool ready() const { return started_; }
	const wslist::List& list() const { return list_; }
	const std::string& active_id() const { return list_.active; }
	// the active workspace's name ("" none yet), and whether the user gave it
	std::string name() const;
	bool custom_name() const;

	// Workspace::set_roots, about to open other folders without being asked by WORKSPACES (Open
	// Folder, a recent, Back to Project, a remote folder): the workspace with these folders is
	// switched to, else the active one takes them when it has none, else a new one is made. True
	// when it took care of it (the roots changed through activate), false: go on as usual.
	bool route_open(const WorkspaceRoots& roots, const fs::path& file);
	// the window switches to that workspace: false when it is not there or the user cancelled
	// (unsaved work in the tabs being closed)
	bool activate(const std::string& id);
	// at start (no arguments): the last active workspace, its tabs and AI session tabs; false when
	// there is none to restore (the start screen shows)
	bool restore();

	// the workspace a session belongs to: the one its record names, else the one whose folders hold
	// it, else the active one (`by_active` then)
	std::string workspace_of(const session::SessionRecord& record, bool* by_active = nullptr) const;
	// the workspace a session in `folder` goes in: the one holding it; the active one when it has no
	// folder yet (it takes `folder`); else a new one with it when `create`, else the active one
	std::string workspace_for_folder(const fs::path& folder, bool create);
	// New Workspace: a workspace with `folder` (the active one takes it when it has none), switched
	// to, its first AI session started there (on `engine`, "" the default one) when `with_session`
	void new_workspace(const fs::path& folder, const std::string& engine, bool with_session = true);

	void rename(const std::string& id, const std::string& text);
	// its sessions stopped (asked first when some are open), its entry gone; the active one: the
	// window switches to another first (none left: no folder)
	void close(const std::string& id);
	void add_folder(const std::string& id);
	void remove_folder(const std::string& id, float x, float y);
	// a session opened, closed, or its state changed: the rows and the saved list follow
	void sessions_changed();
	void rebuild_rows();

	// EDITOR_RUN "workspaces:dump", "rename:<name>", "click:<n>", "menu:<n>", "new:<folder>",
	// "add:<folder>", "close:<n>", "rename-row:<n>"
	void test(const std::string& what);

private:
	void load();
	void save() const;
	void save_soon();
	void workspace_changed(bool switched);
	// the active workspace's session tabs as they are now (before it is left / saved)
	void capture();
	void refresh_repos();
	void update_activity();
	void open_menu(size_t index, float x, float y);
	void rename_row(size_t index, bool inline_field);
	static void on_row_clicked(Rid button, void* user_data);
	static int on_row_event(Rid row, const REvent* event, void* user_data);

	wslist::List list_;
	bool applied_ = false;   // the active workspace's folders are the window's (set by activate)
	bool owner_ = false;     // this window keeps workspaces.json (no other running window does)
	bool started_ = false;
	std::map<std::string, std::vector<std::string>> repos_; // a workspace's folders' repositories
	std::map<std::string, wslist::Activity> activity_;      // its open AI sessions, now
	Rid list_box_ = R_INVALID_ID;
	struct RowBinding {
		WorkspacesPanel* self;
		size_t index;
	};
	std::deque<RowBinding> bindings_;
	std::vector<Rid> rows_;
	Rid menu_ = R_INVALID_ID;
	size_t menu_index_ = 0;
	Timer save_timer_, activity_timer_;
	std::shared_ptr<bool> alive_ = std::make_shared<bool>(true);
};

} // namespace ed
