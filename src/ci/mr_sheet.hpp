// "New Merge Request": a sheet to open a merge request (GitLab, glab) / pull request (GitHub, gh)
// of a branch. Source and target (the default branch or the closest base), the title (the first
// commit / the branch, a ticket prefix kept), the description (Markdown, a live preview drawn as the
// chat draws it, the repository's templates, "Write with AI" by Claude haiku on click), reviewers,
// assignees, labels and a milestone read from the forge (kept a while), Draft / delete the source
// branch / squash, the commits and the changed files. It warns before creating (not pushed: Push &
// Create; nothing ahead; an MR already open: Open It). The CLI runs on the slow worker lane; on
// success the MR opens in Pipelines & MRs and its pipeline is watched. Creation is the user's click
// only: no MCP tool creates a merge request. The pure side: ci/mr_new.hpp.
#pragma once

#include "ci/ci_center.hpp"
#include "ci/mr_new.hpp"
#include "core/raven.hpp"

#include <Raven.h>

#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace ed {

class EditorApp;
class ModalPanel;

namespace session {
class ChangesTree;
class ChatView;
class Conversation;
} // namespace session

class NewMrSheet {
public:
	NewMrSheet(EditorApp& app, CiCenter& ci);
	~NewMrSheet();
	NewMrSheet(const NewMrSheet&) = delete;
	NewMrSheet& operator=(const NewMrSheet&) = delete;

	// the sheet for `repo`'s current branch (the same branch again: what was typed is kept)
	void open(const CiCenter::Repo& repo, bool draft = false);
	bool visible() const;
	// tests / screenshots: "ai", "send", "create", "push", "preview", "write", "files", "commits",
	// "reviewer:login", "label:name", "target:branch", "title:text", "desc:text" (~ a newline), "dump"
	void test_action(const std::string& what);

private:
	enum Kind { kSource, kTarget, kReviewers, kAssignees, kLabels, kKinds };
	struct Picker {
		NewMrSheet* self = nullptr;
		Kind kind = kSource;
		Rid input = R_INVALID_ID, list = R_INVALID_ID, chips = R_INVALID_ID;
		std::vector<std::string> values, texts; // what the list shows
	};
	struct ChipCtx {
		NewMrSheet* self = nullptr;
		Kind kind = kReviewers;
		std::string value;
	};

	bool build();
	void reset_for(const CiCenter::Repo& repo, bool draft);
	void load_git();
	void load_diff();
	void load_forge(bool lists);
	void update_warnings();
	void update_create_button();
	void fill_picker(Picker& p, bool show);
	void hide_pickers(const Picker* except = nullptr);
	void pick(Picker& p, int index);
	void accept_branch(Kind kind, const std::string& name);
	void render_chips(Kind kind);
	std::vector<std::string>& selected(Kind kind);
	void apply_template(int index);
	void set_desc_tab(bool preview);
	void set_side_tab(bool files);
	void show_preview();
	std::string field(Rid input) const;
	std::string description() const;
	void set_description(const std::string& text);
	ci::NewMr collect() const;
	void create(bool push_first);
	void write_with_ai();
	void send_to_agent();
	void show_error(const std::string& text);
	void set_status(const std::string& text);

	static void on_button(Rid button, void* user_data);
	static void on_input_changed(Rid input, const char* text, void* user_data);
	static int on_input_event(Rid input, const REvent* event, void* user_data);
	static void on_list_activated(Rid list, int index, void* user_data);
	static const char* item_text(Rid list, int index, void* user_data);
	static const char* commit_text(Rid list, int index, void* user_data);
	static void on_template(Rid combo, int index, void* user_data);
	static void on_title_changed(Rid input, const char* text, void* user_data);
	static void on_draft(Rid checkbox, int checked, void* user_data);
	static void on_chip_remove(Rid button, void* user_data);

	EditorApp& app_;
	CiCenter& ci_;
	std::unique_ptr<ModalPanel> modal_;
	Rid root_ = R_INVALID_ID;
	Picker pickers_[kKinds];
	Kind branch_active_ = kSource; // the field the branch list is for
	Rid title_ = R_INVALID_ID, desc_ = R_INVALID_ID, template_ = R_INVALID_ID, milestone_ = R_INVALID_ID;
	Rid draft_ = R_INVALID_ID, remove_ = R_INVALID_ID, squash_ = R_INVALID_ID, create_ = R_INVALID_ID, cancel_ = R_INVALID_ID;
	Rid ai_ = R_INVALID_ID, send_ = R_INVALID_ID, tab_write_ = R_INVALID_ID, tab_preview_ = R_INVALID_ID, tab_commits_ = R_INVALID_ID, tab_files_ = R_INVALID_ID;
	Rid warn_box_ = R_INVALID_ID, warn_ = R_INVALID_ID, warn_push_ = R_INVALID_ID, warn_open_ = R_INVALID_ID;
	Rid error_box_ = R_INVALID_ID, error_ = R_INVALID_ID, status_ = R_INVALID_ID, where_ = R_INVALID_ID, stat_ = R_INVALID_ID;
	Rid commits_ = R_INVALID_ID, files_ = R_INVALID_ID, desc_box_ = R_INVALID_ID, preview_box_ = R_INVALID_ID, branch_pick_ = R_INVALID_ID;
	std::unique_ptr<session::ChangesTree> tree_;
	std::unique_ptr<session::Conversation> conv_;
	std::unique_ptr<session::ChatView> view_;
	uint32_t revision_ = 0;
	std::vector<std::unique_ptr<ChipCtx>> chip_ctx_[kKinds];

	// what is being made
	CiCenter::Repo repo_;
	std::string opened_for_; // repository + branch the fields belong to
	bool created_ = false;
	uint64_t gen_ = 0;       // the answers of the workers for this opening / this pair of branches
	std::vector<std::string> branches_;
	std::string default_branch_;
	std::vector<ci::BaseCandidate> bases_;
	std::vector<ci::MrTemplate> templates_;
	std::string template_text_; // what the chosen template put in the description (unchanged: replaced freely)
	std::vector<std::string> commit_rows_;
	std::string commits_text_, diffstat_, first_subject_;
	int ahead_ = -1, unpushed_ = 0;
	bool remote_branch_ = true, git_read_ = false, title_touched_ = false, filling_ = false;
	std::optional<ci::MergeRequest> existing_;
	std::vector<ci::Person> people_;
	std::vector<std::string> labels_, milestones_;
	std::vector<std::string> reviewers_, assignees_, labels_sel_;
	bool creating_ = false, ai_running_ = false, preview_ = false;
	std::shared_ptr<bool> alive_ = std::make_shared<bool>(true);
};

} // namespace ed
