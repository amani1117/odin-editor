// The Git Studio sidebar page: sections Unmerged / Staged / Modified / Untracked in a
// (virtualized) tree, actions on the selection, commit box, recent commits, branch picker.
#pragma once

#include "git/git_model.hpp"

#include "core/draggable.hpp"

#include <Raven.h>

#include <map>
#include <memory>
#include <string>
#include <vector>

namespace ed {

class EditorApp;
class Git;
class DiffPreview;
namespace session {
class ChangesTree;
}

class GitStudio {
public:
	GitStudio(EditorApp& app, Git& git);
	~GitStudio();
	void init();

	void update(); // the status of Git changed
	std::string message() const;
	// the commit composer's switches
	bool amend() const;
	bool signoff() const;
	// the sidebar's "Changes" source (the history / stashes / tags are git_history's)
	void show_changes();
	void clear_message();
	void set_output(const std::string& text);
	// the toolbar's New MR (after a push)
	void show_new_mr(bool show);
	// the operation in progress: its banner (line "" hides it)
	void set_operation(const std::string& line, const gitmodel::Operation& op, int conflicts);

	void stage_selection();
	void unstage_selection();
	void discard_selection();
	void diff_selection(); // a conflict opens the resolver
	void open_branch_picker();

private:
	enum class Section { Unmerged, Staged, Modified, Untracked };
	struct Row {
		Section section;
		std::string path;
	};

	std::vector<Row> selection() const;
	void activate(const Row& row);
	// the selected file's diff in the pane at the right (one file selected)
	void preview();
	void show_hoverbar(bool show, float top, float height);
	void hover_action(const char* what);
	void fill_branches();
	void choose_branch(int index);

	static void on_branch_filter(Rid input, const char* text, void* user_data);
	static void on_branch_activated(Rid list, int index, void* user_data);

	EditorApp& app_;
	Git& git_;
	Rid root_ = R_INVALID_ID, tree_ = R_INVALID_ID, message_ = R_INVALID_ID, description_ = R_INVALID_ID;
	Rid hoverbar_ = R_INVALID_ID;
	std::vector<Row> hovered_; // the row under the pointer (its folder: every file in it)
	bool hovered_file_ = false;
	std::unique_ptr<session::ChangesTree> files_;
	std::unique_ptr<DiffPreview> preview_;
	std::string previewed_; // section + path shown in the preview
	int preview_generation_ = 0;
	std::string shown_sig_; // the status the tree shows
	// an untracked folder ("net/"): its files (git ls-files --others), read once per status
	std::map<std::string, std::vector<std::string>> untracked_files_;
	std::string untracked_for_; // the status signature they were read for
	bool untracked_reading_ = false;
	Rid repo_ = R_INVALID_ID, branch_ = R_INVALID_ID, staged_ = R_INVALID_ID, output_ = R_INVALID_ID, new_mr_ = R_INVALID_ID;
	Rid conflicts_chip_ = R_INVALID_ID, conflicts_ = R_INVALID_ID, mergebar_ = R_INVALID_ID, menu_ = R_INVALID_ID;
	Rid branches_popup_ = R_INVALID_ID, branches_filter_ = R_INVALID_ID, branches_list_ = R_INVALID_ID;
	std::unique_ptr<Draggable> branches_drag_; // by its frame and title
	struct BranchRow {
		std::string name;
		bool remote, current;
	};
	std::vector<BranchRow> branches_, shown_branches_;
};

} // namespace ed
