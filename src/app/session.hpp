// Restores the workspace, open files, cursors, panes and panel layout of the last run.
#pragma once

#include "app/module.hpp"

#include <filesystem>

namespace ed {

namespace fs = std::filesystem;

class Session : public Module {
public:
	using Module::Module;
	// reopen: the last workspace and its tabs; else only the settings (keymap) and the last
	// project, for "Back to Project" (the start screen shows the sessions instead)
	void restore(bool reopen = true);
	void save();

	// the tabs of one workspace (config/workspaces/<hash>.txt): saved when it is
	// left, reopened when it is opened again
	// (WORKSPACES: under the workspace's id, Workspace::tabs_key). `layout`: the explorer's sections
	// and visibility saved with them come back too (a switch between workspaces keeps the window's).
	void save_tabs(const fs::path& folder);
	bool restore_tabs(const fs::path& folder, bool layout = true);
	bool has_tabs(const fs::path& folder) const;
	bool restoring() const { return restoring_; }

private:
	bool restoring_ = false;
};

} // namespace ed
