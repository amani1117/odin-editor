// The lower part of Git Studio: History (commit graph + files of the selected
// commit), Stashes and Tags, with their commands. Lists reload only when the
// refs of the repository change (a cheap `for-each-ref` signature check).
#pragma once

#include "git/commit_graph.hpp"
#include "git/git_model.hpp"

#include <Raven.h>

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

class GitHistory {
public:
	GitHistory(EditorApp& app, Git& git);
	~GitHistory();
	void init();

	void on_status();        // after every refresh of Git: reload what changed
	void reset();            // another repository: forget everything

	void show_view(int index); // 0 history, 1 stashes, 2 tags
	void open_commit(const std::string& hash); // `git show` in a diff tab

	// stashes
	void stash_push();
	void stash_apply(bool pop);
	void stash_drop();
	void stash_show();
	// tags
	void tag_create();
	void tag_delete();
	void tag_checkout();
	void push_tags();

private:
	struct ChangedFile {
		char status = 'M';
		std::string path, old_path;
	};

	void reload_all();
	void load_history();
	void load_stashes();
	void load_tags();
	void select_commit(const gitmodel::GraphCommit& commit);
	void open_commit_file(int index);
	void preview_commit_file(int index);
	void show_commit_files();
	void open_graph_menu(float x, float y);
	std::string selected_stash() const;
	const gitmodel::Tag* selected_tag() const;

	static const char* stash_text(Rid list, int index, void* user_data);
	static const char* tag_text(Rid list, int index, void* user_data);
	static void on_stash_activated(Rid list, int index, void* user_data);
	static void on_tag_activated(Rid list, int index, void* user_data);

	EditorApp& app_;
	Git& git_;
	std::unique_ptr<CommitGraphView> graph_;
	Rid views_ = R_INVALID_ID, tabs_[3] = { R_INVALID_ID, R_INVALID_ID, R_INVALID_ID };
	Rid commit_title_ = R_INVALID_ID, commit_meta_ = R_INVALID_ID;
	std::unique_ptr<session::ChangesTree> commit_tree_;
	std::unique_ptr<DiffPreview> commit_preview_;
	int preview_generation_ = 0;
	Rid stash_list_ = R_INVALID_ID, tag_list_ = R_INVALID_ID, graph_menu_ = R_INVALID_ID;

	std::string signature_;       // refs + HEAD at the last load
	bool checking_ = false, check_again_ = false;
	int limit_ = 200;             // commits loaded (pages of 200)
	int generation_ = 0;          // results of an older load are dropped
	std::string files_for_;       // hash whose files are shown
	std::vector<ChangedFile> files_;
	std::vector<gitmodel::Stash> stashes_;
	std::vector<std::string> stash_lines_;
	std::vector<gitmodel::Tag> tags_;
	std::vector<std::string> tag_lines_;
};

} // namespace ed
