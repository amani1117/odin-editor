// The changes of a session as a folder tree (macOS inspector): one top row per place
// (repository, worktree, "Outside git"), its files under their folders (Finder folders,
// single-child chains compacted "src/core"), counts and +/- rolled up per folder, the
// reviewed ones dimmed with a check. A Raven TreeView: rows are virtualized, 700+ files
// stay smooth. The owner gives the rows and does the actions.
#pragma once

#include <Raven.h>

#include <functional>
#include <set>
#include <string>
#include <vector>

namespace ed {

class EditorApp;

namespace session {

class ChangesTree {
public:
	struct Group {
		std::string key;    // its id (the repository's root, "" outside git)
		std::string title;  // "main"
		std::string detail; // "c_custom_editor · main checkout"
		int index = 0;      // the owner's own index
	};
	struct File {
		std::string group;   // Group::key
		std::string rel;     // its path in the group ('/'), the tree is made of it
		std::string id;      // the owner's id of the file (a path, a review key)
		int added = 0, removed = 0;
		char state = 'M';    // 'M' 'A' 'D' '?' 'U' 'R'... (the name's color)
		bool reviewed = false;
		bool flagged = false; // asked for a review (amber)
		std::string note;     // its tooltip line (the reason it is flagged)
		// a status pill in place of the +/- counts ("M", "A", "U"; Git Studio), its color per theme
		std::string pill;
		uint32_t pill_light = 0, pill_dark = 0;
		std::string hint;     // a dim note before the badge (a rename's origin, a conflict's kind)
	};
	// what a row is: a group, a folder of a group (its rel prefix), a file
	struct Target {
		enum class Kind { Group, Folder, File } kind = Kind::File;
		std::string group, folder;     // group key; a folder's rel path ("src/core")
		std::vector<const File*> files; // the files it holds (a file: itself)
		const Group* g = nullptr;
	};

	ChangesTree(EditorApp& app, Rid tree);
	ChangesTree(const ChangesTree&) = delete;
	ChangesTree& operator=(const ChangesTree&) = delete;

	// the rows again (the open folders stay open); a filter keeps the matching files and their folders
	void set(std::vector<Group> groups, std::vector<File> files);

	// double click / Enter on a file
	std::function<void(const Target&)> on_open;
	// its menu ("Diff", "Open File", "Mark Reviewed", "Revert..."...): the owner fills it
	std::function<void(const Target&, Rid menu)> on_menu;
	// Space: reviewed on / off (a folder or a group: every file in it)
	std::function<void(const Target&, bool reviewed)> on_review;

	// the keys first (true: taken), before Space
	std::function<bool(const REvent&)> on_key;
	// the selection changed (a click, the arrows)
	std::function<void()> on_select;
	// the pointer is over a row (nullptr: over none, or it left): the row's top and height in the tree
	std::function<void(const Target* target, float top, float height)> on_hover;
	// what is selected (several with multi-select), in the tree's order
	std::vector<Target> selection() const;
	// the file rows by their id, selected again (after a rebuild)
	void select_ids(const std::vector<std::string>& ids);

	Rid widget() const { return tree_; }
	bool empty() const { return nodes_.empty(); }
	// every folder open (tests, screenshots; the user's "Expand All")
	void expand_all();

private:
	struct Node {
		Target target;
		Rid item = R_INVALID_ID;
		std::string key; // group + "/" + folder (expanded state)
	};
	Target* target_of(Rid item);
	const Target* target_of(Rid item) const;
	static void on_selected(Rid tree, Rid item, void* user_data);
	void build();
	static void on_activated(Rid tree, Rid item, void* user_data);
	static void on_context(Rid tree, Rid item, float x, float y, void* user_data);
	static int on_event(Rid tree, const REvent* event, void* user_data);

	EditorApp& app_;
	Rid tree_ = R_INVALID_ID;
	Rid menu_ = R_INVALID_ID;
	std::vector<Group> groups_;
	std::vector<File> files_;
	std::vector<Node> nodes_;
	std::set<std::string> collapsed_; // folders and groups closed by the user
	std::set<std::string> opened_;    // folders opened by the user (folded by default in big groups)
	Target menu_target_;
};

} // namespace session
} // namespace ed
