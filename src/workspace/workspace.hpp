// The open folder, its file index and the recent files.
//
// The index is built on a worker thread and handed to the UI thread in batches,
// breadth-first (the top-level folders first), so a large tree never blocks a
// frame and fills in while it is scanned. The last index of a workspace is
// cached on disk and shown at once when it is opened again. A generation number
// drops the result of a scan made for a folder that is no longer open.
#pragma once

#include "app/module.hpp"
#include "core/raven.hpp"
#include "workspace/file_index.hpp"
#include "workspace/search_scope.hpp"
#include "workspace/workspace_roots.hpp"

#include <array>
#include <atomic>
#include <chrono>
#include <memory>
#include <filesystem>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

namespace ed {

namespace fs = std::filesystem;

class Workspace : public Module {
public:
	// the default of [performance] max_index_entries
	static constexpr size_t kMaxEntries = 300000;
	static constexpr size_t kMaxRecents = 50;

	using Module::Module;
	void init() override;
	void shutdown() override; // a scan still running delivers nothing after this

	// a folder alone, or a .ced-workspace file: replaces the workspace (its tabs
	// are kept for later, the new one's reopen; every module follows)
	void open_folder(const fs::path& path);
	void open_workspace_file(const fs::path& file);
	// WORKSPACES (workspace/workspaces_panel) switching the window to one of its workspaces: these
	// folders (and .ced-workspace file) become the roots; the tabs saved under `tabs_key` come back
	// (the ones of the workspace left are saved under its key first). `restore_layout`: the explorer's
	// sections and visibility saved with the tabs too (startup); a switch keeps the window's as they are.
	// False when it did not happen (unsaved work, and the user cancelled).
	bool switch_to(const std::vector<fs::path>& folders, const fs::path& file, const std::string& tabs_key, bool restore_layout);
	// what the tabs of the open workspace are saved under (config/workspaces/): its WORKSPACES id
	// once it has one, else its key()
	fs::path tabs_key() const { return tabs_key_.empty() ? key() : fs::path("odin-workspace:" + tabs_key_); }
	// several roots in the same workspace
	void add_folder(const fs::path& path);
	// several at once (one rescan); the ones already in are skipped. Returns how many joined.
	size_t add_folders(const std::vector<fs::path>& paths);
	// A Claude session as the context: the header shows its name instead of the folders'.
	// Cleared when a project (folder / workspace file that is not a session's) opens.
	void set_context_label(std::string label);
	const std::string& context_label() const { return context_label_; }
	// the last project (a folder or a .ced-workspace that is not a session's) left for a
	// session: "Back to Project" opens it again
	const fs::path& last_project() const { return last_project_; }
	void set_last_project(fs::path project) { last_project_ = std::move(project); }
	bool back_to_project();
	void remove_folder(size_t index);
	bool save_workspace_as(const fs::path& file);
	// asks for a folder / a workspace file (system dialogs) and opens it
	void choose_folder();
	// asks for a folder (the system dialog) and gives it to `done` (nothing when cancelled)
	void choose_folder_then(std::function<void(const fs::path&)> done);

	// the folder of a remote target (ssh://host/path, wsl://distro/path: docs/remote.md): files go
	// through its Host, local tools (git, LSP, Claude, run) stay off
	bool remote() const;
	// no folder (a remote one closed when its connection is closed)
	void close_folder();
	// the target `key` (re)connected: a remote workspace there is watched and indexed again
	void remote_connected(const std::string& key);

	const WorkspaceRoots& roots() const { return roots_; }
	// the first root (a single-folder workspace: its folder)
	const fs::path& folder() const { return roots_.primary(); }
	bool has_folder() const { return !roots_.empty(); }
	// the root of the current file (else the first): where new terminals, Claude
	// sessions and git look first
	const fs::path& current_root() const;
	// the .ced-workspace file, empty for a plain folder (or roots not saved yet)
	const fs::path& file() const { return file_; }
	// "git-crab", "monorepo (3 folders)"
	std::string display_name() const;
	// identifies the workspace (tabs, sessions): its file, else its first folder
	fs::path key() const { return file_.empty() ? folder() : file_; }

	// the shown path of a file (see WorkspaceRoots), and back
	std::string relative(const fs::path& path) const { return roots_.relative(path); }
	fs::path absolute(std::string_view relative_path) const { return roots_.absolute(relative_path); }

	// The repositories / worktrees Claude sessions work in outside the roots (the
	// explorer's AI SESSIONS). Indexed too; their entries have absolute paths and root -1.
	void set_claude_roots(std::vector<fs::path> roots);
	const std::vector<fs::path>& claude_roots() const { return claude_roots_; }

	// What quick open, search in files, references and go to definition look in
	// (files()): one switch per scope, the explorer's "Search" checkboxes.
	// The workspace's folders are in by default, Claude's projects out.
	enum class Scope { Folders, Claude, Count };
	void set_searched(Scope scope, bool included);
	bool searched(Scope scope) const { return searched_[static_cast<size_t>(scope)]; }
	bool searches_anything() const;
	// for search UIs when nothing is included
	static constexpr const char* kNothingSearched = "No folders included in search: check \"Search\" in the Explorer";

	// The explorer's PLACES: the tree, quick open and search in files limited to one folder
	// (a root, a folder inside one, or a Claude project outside them); empty: everything.
	void set_place_scope(const fs::path& folder);
	const fs::path& place_scope() const { return place_scope_; }
	// the scope as an index path: "" everything, "api" (a root of several), "/abs/worktree" (outside the roots)
	const std::string& place_scope_key() const { return place_scope_key_; }
	bool in_place_scope(const IndexEntry& e) const { return place_in_scope(place_scope_key_, e.path); }
	static bool place_in_scope(std::string_view key, std::string_view path) { return ed::place_in_scope(key, path); }

	// The search scope (workspace/search_scope): the folders searched, chosen in the explorer
	// (each folder's checkbox), kept per workspace. Out-of-scope folders are not even walked by
	// the scan; a change re-reads only the folders that came back in (no full rescan).
	const scope::SearchScope& search_scope() const { return scope_; }
	void set_search_scope(scope::SearchScope next);
	// an entry of the index quick open, search in files, mentions and the filter look in
	bool in_search_scope(const IndexEntry& e) const { return e.root < 0 || !scope_.active() || scope_.in_scope(e.path); }
	// the folders of the index (index paths; the Claude group's left out): what scope patterns match
	std::vector<std::string> index_folders() const;
	// the folders at the top of the tree (the roots' children; several roots: the roots)
	std::vector<std::string> top_folders() const;
	// told after the scope changed (headers, chips, the tree)
	void on_scope_changed(std::function<void()> listener) { scope_listeners_.push_back(std::move(listener)); }

	// after the workspace changed (another project, or a root added / removed);
	// switched: another project (the tabs were replaced)
	void on_changed(std::function<void(bool switched)> listener) { changed_listeners_.push_back(std::move(listener)); }

	// rescans in the background; listeners run on the UI thread when it is ready
	void reindex();
	// a rescan coalesced with others asked within `seconds` (Claude's tool calls)
	void reindex_soon(double seconds = 1.5);
	bool indexing() const { return indexing_; }
	size_t max_entries() const;
	// folders and files, breadth-first (each folder: folders before files); skipped folders not descended
	const std::vector<IndexEntry>& entries() const { return entries_; }
	// changes when entries() is replaced, not when it grows (a new buffer can reuse the old address)
	uint64_t index_revision() const { return index_revision_; }
	// the files searched (quick open, search in files): the scopes checked in the explorer
	const std::vector<const IndexEntry*>& files() const { return files_; }
	void on_indexed(std::function<void()> listener) { listeners_.push_back(std::move(listener)); }

	// folders never descended (.git, node_modules, build...)
	static bool skipped_dir(std::string_view name);

	void touch_recent(const fs::path& path);
	const std::vector<std::string>& recents() const { return recents_; }

	// the system's folder / file dialog (async on macOS); done runs on the UI thread with the choice
	enum class Ask { Folder, OpenFile, SaveFile };
	void ask_path(Ask kind, const std::string& prompt, std::function<void(fs::path)> done);
private:
	void set_roots(WorkspaceRoots roots, fs::path file, bool switching);
	void reindex_remote(int generation, const fs::path& cache, bool try_cache);
	// the remote root's changes, pushed by its server (no polling)
	void watch_remote();
	void on_remote_changes(std::vector<std::pair<std::string, int>> changes);
	uint64_t remote_watch_ = 0;
	std::string remote_watch_key_;
	std::shared_ptr<void> remote_op_; // the remote index in progress (cancelled by a newer one)
	void load_recents();
	void save_recents() const;
	void switch_to_recent();

	WorkspaceRoots roots_;
	fs::path file_;
	std::string tabs_key_;          // the WORKSPACES id of the open workspace ("" none yet)
	const std::string* switching_to_ = nullptr; // set by switch_to: the id the tabs go under
	bool restore_layout_ = true;
	bool switched_ = false; // switch_to's set_roots got through
	std::string context_label_;
	fs::path last_project_;
	std::vector<fs::path> claude_roots_;
	fs::path place_scope_;
	std::string place_scope_key_;
	uint64_t index_revision_ = 0;
	std::array<bool, static_cast<size_t>(Scope::Count)> searched_{ true, false };
	scope::SearchScope scope_;
	std::string scope_key_; // the workspace key scope_ was loaded for
	std::vector<std::function<void()>> scope_listeners_;
	int scope_scans_ = 0; // folders that came back in, being read
	void load_scope();
	// the subtrees of `folders` (index paths, just back in scope) read and appended to the index
	void scan_subtrees(std::vector<std::string> folders);
	void rebuild_files(); // files() from entries() and the scopes searched
	void append_files(size_t first); // files() of the entries from `first` on
	void apply_index(std::vector<IndexEntry> entries, bool replace, bool partial);
	// the generation of the scan that may still deliver (read by its worker)
	std::shared_ptr<std::atomic<int>> generation_alive_ = std::make_shared<std::atomic<int>>(0);
	std::vector<std::function<void(bool)>> changed_listeners_;
	std::vector<IndexEntry> entries_;
	std::vector<const IndexEntry*> files_;
	std::vector<std::function<void()>> listeners_;
	std::vector<std::string> recents_;
	int generation_ = 0;
	// the index on screen came from the disk cache: the scan replaces it at its end, not batch by batch
	bool showing_cache_ = false;
	std::chrono::steady_clock::time_point index_started_{};
	bool first_batch_logged_ = false;
	Timer reindex_timer_;
	Rid menu_ = R_INVALID_ID;
	bool indexing_ = false;
};

} // namespace ed
