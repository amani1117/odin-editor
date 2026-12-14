// "@" in the composer of an agent tab: a list of the workspace's files and
// folders, filtered fuzzily as the user types ("@agvw" finds
// src/session/agent_view.cpp), shown above the composer. Up / Down move, Enter
// or Tab writes "@path " in place of what was typed, Esc closes; a click
// chooses too. Paths are relative to the session's folder (what Claude Code
// reads); files outside it are not offered.
//
// Raven's own proposals list keeps only words that start with what was typed
// and stops at '/', so this one is the editor's.
#pragma once

#include <Raven.h>

#include <filesystem>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <vector>

namespace ed {

class EditorApp;
namespace fs = std::filesystem;

class MentionPicker {
public:
	// list: a ListView; box: what is shown / hidden around it; cwd: the session's folder
	MentionPicker(EditorApp& app, Rid composer, Rid box, Rid list, fs::path cwd);
	MentionPicker(const MentionPicker&) = delete;
	MentionPicker& operator=(const MentionPicker&) = delete;

	// the composer's text changed: open, filter or close
	void update();
	// keys while open (Up, Down, PgUp, PgDn, Enter, Tab, Esc); R_TRUE when taken
	bool handle_key(const REvent& event);
	bool visible() const { return visible_; }
	void hide();
	// reads a folder's files on a worker into extra_files_[key] (relative: paths relative to it)
	void scan(const fs::path& root, const std::string& key, bool relative);
	// the repositories / worktrees the session works in outside the workspace: offered
	// too (absolute paths), whether or not they are in the workspace's search
	void set_extra_roots(std::vector<fs::path> roots);

private:
	struct Token {
		int line = 0, from = 0, to = 0; // from: the '@'; to: the caret (bytes)
		std::string query;
	};
	bool token_at_caret(Token& token) const;
	void fill(const std::string& query);
	void accept(int index);
	static void on_activated(Rid list, int index, void* user_data);

	EditorApp& app_;
	Rid composer_, box_, list_;
	fs::path cwd_;
	bool visible_ = false;
	Token token_;
	std::vector<std::string> shown_; // paths relative to cwd_ ('/' at the end of folders)
	int generation_ = 0;
	std::vector<fs::path> extra_roots_;
	// the workspace's paths relative to the session's folder, for the index they were made from
	std::shared_ptr<const std::vector<std::string>> ws_paths_;
	const void* ws_paths_data_ = nullptr;
	size_t ws_paths_count_ = 0;
	std::string ws_paths_prefix_;
	std::string ws_paths_scope_; // the search scope the list was built with (workspace/search_scope)
	// their files ('/' paths, folders end with '/'), scanned once per root on a worker
	std::map<std::string, std::shared_ptr<const std::vector<std::string>>> extra_files_;
	std::set<std::string> scanning_;
	std::shared_ptr<bool> alive_ = std::make_shared<bool>(true);
};

} // namespace ed
