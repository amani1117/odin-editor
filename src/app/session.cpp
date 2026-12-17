// session.txt in the config folder, one "key=value" per line:
//   folder=/path/to/workspace
//   keymap=vim
//   file=0|12|4|/path/to/file.c      (pane | line | column | path)
//   active=/path/to/file.c
#include "app/session.hpp"
#include "remote/remote_ui.hpp"
#include "remote/target.hpp"

#include "app/editor_app.hpp"
#include "app/layout.hpp"
#include "session/session_workspace.hpp"
#include "core/files.hpp"
#include "editor/document_manager.hpp"
#include "editor/keymap.hpp"
#include "workspace/explorer.hpp"
#include "workspace/workspace.hpp"

#include <format>
#include <sstream>

namespace ed {

namespace {
fs::path session_file() { return files::config_dir() / "session.txt"; }

fs::path tabs_file(const fs::path& folder) {
	return files::config_dir() / "workspaces" / std::format("{:016x}.txt", std::hash<std::string>{}(files::generic(folder)));
}

std::string tabs_of(EditorApp& app) {
	std::string out;
	for (const auto& doc : app.docs().all()) {
		if (doc->untitled()) continue;
		const TextPos pos = doc->cursor();
		out += std::format("file={}|{}|{}|{}\n", doc->pane(), pos.line, pos.column, files::generic(doc->path()));
	}
	if (Document* doc = app.docs().current(); doc && !doc->untitled()) out += "active=" + files::generic(doc->path()) + "\n";
	return out;
}

// file= / active= lines: opens them; true when there was any
bool open_tabs(EditorApp& app, const std::string& text) {
	std::istringstream in(text);
	std::string line, active;
	std::error_code error;
	bool any = false;
	while (std::getline(in, line)) {
		const size_t eq = line.find('=');
		if (eq == std::string::npos) continue;
		const std::string key = line.substr(0, eq), value = line.substr(eq + 1);
		if (key == "file") {
			int pane = 0, l = 0, c = 0;
			char path[4096] = {};
			if (std::sscanf(value.c_str(), "%d|%d|%d|%4095[^\n]", &pane, &l, &c, path) == 4 && (remote::is_uri(path) || fs::exists(path, error))) {
				if (remote::is_uri(path)) { // read through its Host: the tab opens when the text arrives
					app.docs().open_at(path, { l, c });
					any = true;
					continue;
				}
				// the second pane is not restored yet: everything opens in the first
				if (Document* doc = app.docs().open(path)) {
					doc->set_cursor({ l, c });
					doc->scroll_to_line(l);
					any = true;
				}
			}
		} else if (key == "active") {
			active = value;
		}
	}
	if (!active.empty() && !remote::is_uri(active) && fs::exists(active, error)) app.docs().open(active);
	return any;
}
} // namespace

void Session::save() {
	std::string out;
	Workspace& ws = app_.workspace();
	if (ws.has_folder()) {
		if (!ws.file().empty()) {
			out += "workspace=" + files::generic(ws.file()) + "\n";
		} else {
			// a plain folder, or roots not saved in a file yet: all of them
			for (const WorkspaceRoot& r : ws.roots().list()) out += "folder=" + files::generic(r.path) + "\n";
		}
		save_tabs(ws.tabs_key());
	}
	// the last project (a session as the context keeps it for "Back to Project")
	if (!ws.last_project().empty()) out += "project=" + files::generic(ws.last_project()) + "\n";
	const KeymapMode mode = app_.keymap().mode();
	out += std::format("keymap={}\n", mode == KeymapMode::Vim ? "vim" : mode == KeymapMode::Emacs ? "emacs" : "default");
	out += tabs_of(app_); // files without a workspace
	files::write(session_file(), out);
}

void Session::save_tabs(const fs::path& folder) {
	if (folder.empty()) return;
	std::error_code error;
	fs::create_directories(tabs_file(folder).parent_path(), error);
	std::string text = tabs_of(app_);
	// the explorer's "Claude" group: are its projects in quick open / search
	// the explorer's "Search" checkboxes: folders, Claude's projects
	text += std::format("searched={},{}\n", app_.workspace().searched(Workspace::Scope::Folders) ? 1 : 0,
		app_.workspace().searched(Workspace::Scope::Claude) ? 1 : 0);
	// the explorer's sections: collapsed, sizes
	text += "explorer_sections=" + app_.explorer().sections_state() + "\n";
	// the explorer panel: shown or folded (Mod+B)
	text += std::format("explorer_visible={}\n", app_.layout().explorer_wanted() ? 1 : 0);
	files::write(tabs_file(folder), text);
}

bool Session::has_tabs(const fs::path& folder) const {
	std::error_code error;
	return !folder.empty() && fs::exists(tabs_file(folder), error);
}

bool Session::restore_tabs(const fs::path& folder, bool layout) {
	std::string text;
	if (folder.empty() || !files::read(tabs_file(folder), text)) return false;
	restoring_ = true;
	if (!layout) {
		// the explorer as the window has it (the same panels whichever workspace is shown)
		for (const std::string key : { "explorer_sections=", "explorer_visible=" }) {
			const size_t at = text.find(key);
			if (at == std::string::npos || (at > 0 && text[at - 1] != '\n')) continue;
			const size_t end = text.find('\n', at);
			text.erase(at, end == std::string::npos ? std::string::npos : end - at + 1);
		}
	}
	if (const size_t at = text.find("searched="); at != std::string::npos && at + 11 < text.size()) {
		app_.workspace().set_searched(Workspace::Scope::Folders, text[at + 9] == '1');
		app_.workspace().set_searched(Workspace::Scope::Claude, text[at + 11] == '1');
	} else {
		app_.workspace().set_searched(Workspace::Scope::Claude, text.find("claude_search=1") != std::string::npos); // older files
	}
	if (const size_t at = text.find("explorer_sections="); at != std::string::npos) {
		const size_t end = text.find('\n', at);
		app_.explorer().apply_sections_state(std::string_view(text).substr(at + 18, end == std::string::npos ? std::string::npos : end - at - 18));
	}
	if (const size_t at = text.find("explorer_visible="); at != std::string::npos && at + 17 < text.size()) {
		app_.layout().show_explorer(text[at + 17] == '1');
	}
	const bool any = open_tabs(app_, text);
	restoring_ = false;
	return any;
}

void Session::restore(bool reopen) {
	std::string text;
	if (!files::read(session_file(), text)) return;
	if (!reopen) {
		// the start screen: the keymap, and the last project for "Back to Project"
		std::istringstream lines(text);
		std::string line;
		std::error_code error;
		fs::path project;
		while (std::getline(lines, line)) {
			const size_t eq = line.find('=');
			if (eq == std::string::npos) continue;
			const std::string key = line.substr(0, eq), value = line.substr(eq + 1);
			if (key == "keymap") {
				app_.keymap().set_mode(value == "vim" ? KeymapMode::Vim : value == "emacs" ? KeymapMode::Emacs : KeymapMode::Default);
			} else if ((key == "project" || key == "workspace" || key == "folder") && project.empty() && fs::exists(value, error) &&
				!session::is_session_workspace(value)) {
				project = value;
			}
		}
		app_.workspace().set_last_project(project);
		return;
	}
	std::istringstream in(text);
	std::string line;
	std::error_code error;
	bool folder = false;
	while (std::getline(in, line)) {
		const size_t eq = line.find('=');
		if (eq == std::string::npos) continue;
		const std::string key = line.substr(0, eq), value = line.substr(eq + 1);
		if (key == "workspace" && fs::exists(value, error)) {
			app_.workspace().open_workspace_file(value); // reopens that workspace's tabs
			folder = app_.workspace().has_folder();
		} else if (key == "folder" && remote::is_uri(value) && !folder) {
			// a remote folder: connected again, then opened (its tabs come back with it)
			app_.remote().open_folder(value);
			folder = true;
		} else if (key == "folder" && fs::is_directory(value, error)) {
			// the first one opens the workspace, the next ones are added to it
			if (!folder) app_.workspace().open_folder(value);
			else app_.workspace().add_folder(value);
			folder = app_.workspace().has_folder();
		} else if (key == "keymap") {
			app_.keymap().set_mode(value == "vim" ? KeymapMode::Vim : value == "emacs" ? KeymapMode::Emacs : KeymapMode::Default);
		}
	}
	// no workspace, or one saved before tabs were kept per workspace: the list in session.txt
	if (!folder || app_.docs().all().empty()) open_tabs(app_, text);
}

} // namespace ed
