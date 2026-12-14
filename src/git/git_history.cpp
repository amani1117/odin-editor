#include "git/git_history.hpp"

#include "app/editor_app.hpp"
#include "app/layout.hpp"
#include "session/changes_tree.hpp"
#include "core/avatar.hpp"
#include "git/diff_preview.hpp"
#include "core/raven.hpp"
#include "core/ui_kit.hpp"
#include "editor/document_manager.hpp"
#include "git/diff_view.hpp"
#include "git/git.hpp"

#include <format>
#include <set>

namespace ed {

namespace {

constexpr int kPage = 200;

const char* view_action(int index) {
	static const char* const names[] = { "git.view.history", "git.view.stashes", "git.view.tags" };
	return names[index];
}

std::string first_line(const ProcessResult& r) {
	std::string text = r.err.empty() ? r.out : r.err;
	if (const size_t nl = text.find('\n'); nl != std::string::npos) text.resize(nl);
	return text;
}

} // namespace

GitHistory::GitHistory(EditorApp& app, Git& git) : app_(app), git_(git) {}
GitHistory::~GitHistory() = default;

void GitHistory::init() {
	views_ = app_.widget("git.views");
	tabs_[0] = app_.widget("git.tab.history");
	tabs_[1] = app_.widget("git.tab.stashes");
	tabs_[2] = app_.widget("git.tab.tags");
	commit_title_ = app_.widget("git.commit.title");
	commit_meta_ = app_.widget("git.commit.meta");
	// the selected commit's files as a folder tree, the selected file's diff beside it
	if (const Rid tree = app_.widget("git.commit.tree"); tree != R_INVALID_ID) {
		commit_tree_ = std::make_unique<session::ChangesTree>(app_, tree);
		auto index_of = [](const session::ChangesTree::Target& t) {
			return t.kind == session::ChangesTree::Target::Kind::File && !t.files.empty() ? std::atoi(t.files.front()->id.c_str()) : -1;
		};
		commit_tree_->on_open = [this, index_of](const session::ChangesTree::Target& t) { open_commit_file(index_of(t)); };
		commit_tree_->on_select = [this] {
			const auto sel = commit_tree_->selection();
			if (sel.size() == 1 && sel.front().kind == session::ChangesTree::Target::Kind::File && !sel.front().files.empty())
				preview_commit_file(std::atoi(sel.front().files.front()->id.c_str()));
		};
		commit_tree_->on_menu = [this, index_of](const session::ChangesTree::Target& t, Rid menu) {
			const int index = index_of(t);
			if (index < 0) return;
			const Rid open = Rmenu_add_item(menu, "Open Diff");
			Rmenu_item_set_clicked_callback(open, [](Rid, void* u) {
				auto* self = static_cast<GitHistory*>(u);
				const auto sel = self->commit_tree_->selection();
				if (!sel.empty() && !sel.front().files.empty()) self->open_commit_file(std::atoi(sel.front().files.front()->id.c_str()));
			}, this);
			Rmenu_add_separator(menu);
			Rwidget_set_action(Rmenu_add_item(menu, "Show Commit"), "git.graph.show");
		};
	}
	if (const Rid host = app_.widget("git.commit.preview"); host != R_INVALID_ID) {
		commit_preview_ = std::make_unique<DiffPreview>(app_);
		Rwidget_add_child(host, commit_preview_->widget());
		Rslot_set_fill(commit_preview_->widget(), 1.0f);
		commit_preview_->message("Select a commit, then a file");
		commit_preview_->on_open = [this] {
			for (size_t i = 0; i < files_.size(); ++i) {
				if (files_[i].path == commit_preview_->path()) open_commit_file(static_cast<int>(i));
			}
		};
	}
	stash_list_ = app_.widget("git.stashes");
	tag_list_ = app_.widget("git.tags");

	if (const Rid host = app_.widget("git.graph.host"); host != R_INVALID_ID) {
		graph_ = std::make_unique<CommitGraphView>();
		Rwidget_add_child(host, graph_->widget());
		Rslot_set_fill(graph_->widget(), 1.0f);
		graph_->on_select = [this](const gitmodel::GraphCommit& c) { select_commit(c); };
		graph_->on_open = [this](const gitmodel::GraphCommit& c) { open_commit(c.hash); };
		graph_->on_context = [this](float x, float y) { open_graph_menu(x, y); };
		graph_->on_more = [this] {
			limit_ += kPage;
			load_history();
		};
	}
	if (stash_list_ != R_INVALID_ID) Rlist_view_set_activated_callback(stash_list_, &GitHistory::on_stash_activated, this);
	if (tag_list_ != R_INVALID_ID) Rlist_view_set_activated_callback(tag_list_, &GitHistory::on_tag_activated, this);

	auto& c = app_.commands();
	auto repo = [this] { return git_.in_repo(); };
	for (int i = 0; i < 3; ++i) c.add(view_action(i), "", "", [this, i] { show_view(i); });
	c.add("git.history", "Git: Show History", "", [this] {
		app_.layout().open_panel(ToolPanel::Git);
		show_view(0);
		if (!graph_) return;
		Rwidget_focus(graph_->widget());
		if (!graph_->selected() && !graph_->commits().empty()) graph_->select_row(0); // the newest commit
	}, repo);
	c.add("git.stash", "Git: Stash Changes...", "", [this] { stash_push(); }, repo);
	c.add("git.stash_apply", "Git: Apply Stash", "", [this] { stash_apply(false); }, repo);
	c.add("git.stash_pop", "Git: Pop Stash", "", [this] { stash_apply(true); }, repo);
	c.add("git.stash_drop", "Git: Drop Stash...", "", [this] { stash_drop(); }, repo);
	c.add("git.stash_show", "Git: Show Stash Diff", "", [this] { stash_show(); }, repo);
	c.add("git.tag_create", "Git: Create Tag...", "", [this] { tag_create(); }, repo);
	c.add("git.tag_delete", "Git: Delete Tag...", "", [this] { tag_delete(); }, repo);
	c.add("git.tag_checkout", "Git: Checkout Tag", "", [this] { tag_checkout(); }, repo);
	c.add("git.push_tags", "Git: Push Tags", "", [this] { push_tags(); }, repo);
	c.add("git.graph.show", "", "", [this] {
		if (const auto* sel = graph_ ? graph_->selected() : nullptr) open_commit(sel->hash);
	});
	c.add("git.graph.copy_hash", "", "", [this] {
		if (const auto* sel = graph_ ? graph_->selected() : nullptr) {
			Rclipboard_set_text(sel->hash.c_str());
			app_.status("Copied {}", sel->hash);
		}
	});
	c.add("git.graph.checkout", "", "", [this] {
		const auto* sel = graph_ ? graph_->selected() : nullptr;
		if (!sel) return;
		if (app_.docs().any_modified() && !confirm(app_.window(), "Checkout", "Some files have unsaved changes. Check out anyway?")) return;
		git_.run_mutation({ "switch", "--detach", sel->hash }, "checkout " + sel->short_hash);
	});
	c.add("git.graph.branch", "", "", [this] {
		const auto* sel = graph_ ? graph_->selected() : nullptr;
		if (!sel) return;
		const std::string hash = sel->hash, short_hash = sel->short_hash;
		const auto name = prompt_text(app_.window(), "Create branch", "Branch name, at " + short_hash, "");
		if (!name || name->empty()) return;
		git_.run_mutation({ "branch", *name, hash }, "branch " + *name);
	});
	c.add("git.graph.revert", "", "", [this] {
		const auto* sel = graph_ ? graph_->selected() : nullptr;
		if (!sel) return;
		if (!confirm(app_.window(), "Revert commit", "Create a commit that reverts " + sel->short_hash + " \"" + sel->subject + "\"?")) return;
		git_.run_mutation({ "revert", "--no-edit", sel->hash }, "revert " + sel->short_hash);
	});
	// the history page ready under "Changes" (the Git Studio opens on the changes)
	if (views_ != R_INVALID_ID) Rswitcher_set_index(views_, 0);
}

void GitHistory::show_view(int index) {
	if (views_ != R_INVALID_ID) Rswitcher_set_index(views_, index);
	for (int i = 0; i < 3; ++i) set_class(tabs_[i], "active", i == index);
	// the Git Studio's sidebar: this source shown, "Changes" not
	if (const Rid main = app_.widget("git.main"); main != R_INVALID_ID) Rswitcher_set_index(main, 1);
	set_class(app_.widget("git.src.changes"), "active", false);
}

// ---------------------------------------------------------------------------
//  Loading: only when the refs changed
// ---------------------------------------------------------------------------

void GitHistory::reset() {
	signature_.clear();
	limit_ = kPage;
	++generation_;
	files_for_.clear();
	files_.clear();
	stashes_.clear();
	stash_lines_.clear();
	tags_.clear();
	tag_lines_.clear();
	if (graph_) graph_->set_commits({}, false);
	show_commit_files();
	if (stash_list_ != R_INVALID_ID) Rlist_view_set_virtual_items(stash_list_, 0, &GitHistory::stash_text, this);
	if (tag_list_ != R_INVALID_ID) Rlist_view_set_virtual_items(tag_list_, 0, &GitHistory::tag_text, this);
	set_text(commit_title_, "Select a commit");
	set_text(commit_meta_, "");
	set_visible(app_.widget("git.commit.avatar"), false);
	set_visible(app_.widget("git.commit.hash.box"), false);
}

void GitHistory::on_status() {
	if (!git_.in_repo()) {
		if (!signature_.empty()) reset();
		if (graph_) graph_->set_empty_text("Not a git repository");
		return;
	}
	if (checking_) {
		check_again_ = true;
		return;
	}
	checking_ = true;
	// HEAD and every ref (branches, remotes, tags, the stash): one cheap command
	git_.run({ "show-ref", "--head" }, [this](const ProcessResult& r) {
		checking_ = false;
		if (r.out != signature_ || signature_.empty()) {
			signature_ = r.out.empty() ? std::string("(empty)") : r.out;
			reload_all();
		}
		if (check_again_) {
			check_again_ = false;
			on_status();
		}
	});
}

void GitHistory::reload_all() {
	// the branches checked out in other worktrees: their own pill in the graph
	git_.run({ "worktree", "list", "--porcelain" }, [this](const ProcessResult& r) {
		if (!graph_) return;
		std::set<std::string> branches;
		std::string_view out = r.out;
		bool first = true; // the main worktree is the first entry
		while (!out.empty()) {
			const size_t nl = out.find('\n');
			std::string_view line = out.substr(0, nl);
			out = nl == std::string_view::npos ? std::string_view() : out.substr(nl + 1);
			if (line.empty()) first = false;
			else if (line.starts_with("branch refs/heads/") && !first) branches.insert(std::string(line.substr(18)));
		}
		graph_->set_worktree_branches(std::move(branches));
	});
	git_.run({ "remote" }, [this](const ProcessResult& r) {
		if (!graph_ || r.exit_code != 0) return;
		std::set<std::string> names;
		std::string_view out = r.out;
		while (!out.empty()) {
			const size_t nl = out.find('\n');
			std::string_view line = out.substr(0, nl);
			out = nl == std::string_view::npos ? std::string_view() : out.substr(nl + 1);
			while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) line.remove_suffix(1);
			if (!line.empty()) names.insert(std::string(line));
		}
		graph_->set_remotes(std::move(names));
	});
	load_history();
	load_stashes();
	load_tags();
}

void GitHistory::load_history() {
	const int generation = generation_;
	const int limit = limit_;
	// every branch, remote and tag, not the stash's internal commits
	git_.run({ "log", "--branches", "--remotes", "--tags", "HEAD", "--date-order", "-n", std::to_string(limit + 1),
				 "--pretty=format:%H%x1f%P%x1f%h%x1f%D%x1f%an%x1f%ar%x1f%s%x1e" },
		[this, generation, limit](const ProcessResult& r) {
			if (generation != generation_ || !graph_) return;
			auto commits = gitmodel::parse_graph_log(r.out);
			const bool more = static_cast<int>(commits.size()) > limit;
			if (more) commits.resize(static_cast<size_t>(limit));
			graph_->set_empty_text(r.exit_code == 0 ? "No commits yet" : first_line(r));
			graph_->set_commits(std::move(commits), more);
		});
}

void GitHistory::load_stashes() {
	const int generation = generation_;
	git_.run({ "stash", "list", "--format=%gd%x1f%gs%x1f%cr" }, [this, generation](const ProcessResult& r) {
		if (generation != generation_ || stash_list_ == R_INVALID_ID) return;
		stashes_ = gitmodel::parse_stashes(r.out);
		stash_lines_.clear();
		for (const auto& s : stashes_) stash_lines_.push_back(std::format("{}   {}   · {}", s.ref, s.message, s.when));
		if (stash_lines_.empty()) stash_lines_.emplace_back("No stashes");
		Rlist_view_set_virtual_items(stash_list_, static_cast<int>(stash_lines_.size()), &GitHistory::stash_text, this);
		// the count beside the sidebar's "Stashes" (the button keeps its icon)
		set_text(app_.widget("git.stash.count"), stashes_.empty() ? std::string() : std::to_string(stashes_.size()));
	});
}

void GitHistory::load_tags() {
	const int generation = generation_;
	git_.run({ "for-each-ref", "refs/tags", "--sort=-creatordate",
				 "--format=%(refname:short)%1f%(objecttype)%1f%(subject)%1f%(creatordate:relative)" },
		[this, generation](const ProcessResult& r) {
			if (generation != generation_ || tag_list_ == R_INVALID_ID) return;
			tags_ = gitmodel::parse_tags(r.out);
			tag_lines_.clear();
			for (const auto& t : tags_) {
				tag_lines_.push_back(t.annotated ? std::format("◆ {}   {}   · {}", t.name, t.subject, t.when) : std::format("◇ {}   · {}", t.name, t.when));
			}
			set_text(app_.widget("git.tag.count"), tags_.empty() ? std::string() : std::to_string(tags_.size()));
			if (tag_lines_.empty()) tag_lines_.emplace_back("No tags");
			Rlist_view_set_virtual_items(tag_list_, static_cast<int>(tag_lines_.size()), &GitHistory::tag_text, this);
		});
}

// ---------------------------------------------------------------------------
//  History
// ---------------------------------------------------------------------------

void GitHistory::select_commit(const gitmodel::GraphCommit& commit) {
	set_text(commit_title_, commit.subject);
	set_text(commit_meta_, std::format("{} \xC2\xB7 {}{}", commit.author, commit.when, commit.parents.size() > 1 ? " \xC2\xB7 merge" : ""));
	const Rid av = app_.widget("git.commit.avatar");
	avatar::apply(av, app_.widget("git.commit.initials"), commit.author, 30.0f);
	set_visible(av, true);
	set_text(app_.widget("git.commit.hash"), commit.short_hash);
	set_visible(app_.widget("git.commit.hash.box"), true);
	if (files_for_ == commit.hash) return;
	files_for_ = commit.hash;
	const std::string hash = commit.hash;
	// against the first parent (merges included); -z: paths as they are
	git_.run({ "show", "-m", "--first-parent", "--name-status", "-z", "--format=", hash }, [this, hash](const ProcessResult& r) {
		if (hash != files_for_) return;
		files_.clear();
		std::string_view out = r.out;
		auto next = [&out]() {
			const size_t end = out.find('\0');
			std::string_view piece = out.substr(0, end);
			out = end == std::string_view::npos ? std::string_view() : out.substr(end + 1);
			while (!piece.empty() && (piece.front() == '\n' || piece.front() == '\r')) piece.remove_prefix(1);
			return piece;
		};
		while (!out.empty()) {
			const std::string_view status = next();
			if (status.empty()) continue;
			ChangedFile f;
			f.status = status.front();
			if (f.status == 'R' || f.status == 'C') {
				f.old_path = std::string(next());
				f.path = std::string(next());
			} else {
				f.path = std::string(next());
			}
			if (f.path.empty()) continue;
			files_.push_back(std::move(f));
		}
		show_commit_files();
		// the first file's diff right away
		if (!files_.empty()) preview_commit_file(0);
		else if (commit_preview_) commit_preview_->message("No file changes");
	});
}

void GitHistory::show_commit_files() {
	if (!commit_tree_) return;
	std::vector<session::ChangesTree::Group> groups;
	std::vector<session::ChangesTree::File> files;
	if (!files_.empty()) {
		session::ChangesTree::Group g;
		g.key = "commit";
		g.title = std::format("{} file{} changed", files_.size(), files_.size() == 1 ? "" : "s");
		groups.push_back(std::move(g));
	}
	for (size_t i = 0; i < files_.size(); ++i) {
		const ChangedFile& c = files_[i];
		session::ChangesTree::File f;
		f.group = "commit";
		f.rel = c.path;
		f.id = std::to_string(i);
		f.state = c.status == 'R' || c.status == 'C' ? 'M' : c.status;
		f.pill = std::string(1, c.status);
		switch (c.status) {
		case 'A': f.pill_light = 0x248A3D; f.pill_dark = 0x30D158; break;
		case 'D': f.pill_light = 0xD70015; f.pill_dark = 0xFF6961; break;
		case 'R': case 'C': f.pill_light = 0xAF52DE; f.pill_dark = 0xBF5AF2; break;
		default: f.pill_light = 0xC76A00; f.pill_dark = 0xFFB340; break;
		}
		if (!c.old_path.empty()) f.hint = "\xE2\x86\x90 " + c.old_path;
		files.push_back(std::move(f));
	}
	commit_tree_->set(std::move(groups), std::move(files));
	if (files_.empty() && commit_preview_) commit_preview_->message(files_for_.empty() ? "Select a commit, then a file" : "No file changes");
}

void GitHistory::preview_commit_file(int index) {
	if (!commit_preview_ || index < 0 || index >= static_cast<int>(files_.size()) || files_for_.empty()) return;
	const ChangedFile& f = files_[static_cast<size_t>(index)];
	const std::string hash = files_for_, path = f.path;
	std::vector<std::string> args = { "show", "-m", "--first-parent", "--format=", hash, "--" };
	if (!f.old_path.empty()) args.push_back(f.old_path);
	args.push_back(path);
	const int generation = ++preview_generation_;
	git_.run(std::move(args), [this, hash, path, generation](const ProcessResult& r) {
		if (generation != preview_generation_ || hash != files_for_ || !commit_preview_) return;
		commit_preview_->show(r.out, path, "@" + hash.substr(0, 7));
	});
}

void GitHistory::open_commit(const std::string& hash) {
	git_.run({ "show", "--stat", "--patch", "-m", "--first-parent", "--format=commit %H%nAuthor: %an <%ae>%nDate:   %ad%n%n%w(0,4,4)%B", hash },
		[this, hash](const ProcessResult& r) {
			const std::string title = hash.substr(0, 8) + " Δ";
			git_.diffs().show("commit:" + hash, title, r.exit_code == 0 ? r.out : first_line(r));
		});
}

void GitHistory::open_commit_file(int index) {
	if (index < 0 || index >= static_cast<int>(files_.size()) || files_for_.empty()) return;
	const ChangedFile& f = files_[static_cast<size_t>(index)];
	const std::string hash = files_for_, path = f.path;
	std::vector<std::string> args = { "show", "-m", "--first-parent", "--format=", hash, "--" };
	if (!f.old_path.empty()) args.push_back(f.old_path);
	args.push_back(path);
	git_.run(std::move(args), [this, hash, path](const ProcessResult& r) {
		const std::string title = fs::path(path).filename().string() + " @" + hash.substr(0, 7) + " Δ";
		git_.diffs().show("commit:" + hash + ":" + path, title, r.out.empty() ? first_line(r) : r.out);
	});
}

void GitHistory::open_graph_menu(float x, float y) {
	if (graph_menu_ == R_INVALID_ID) {
		graph_menu_ = Rwidget_create(R_WIDGET_MENU);
		auto add = [this](const char* text, const char* action) { Rwidget_set_action(Rmenu_add_item(graph_menu_, text), action); };
		add("Show Commit  (Enter)", "git.graph.show");
		add("Copy Hash", "git.graph.copy_hash");
		Rmenu_add_separator(graph_menu_);
		add("Create Branch Here...", "git.graph.branch");
		add("Create Tag Here...", "git.tag_create");
		add("Checkout (detached)", "git.graph.checkout");
		Rmenu_add_separator(graph_menu_);
		add("Revert Commit...", "git.graph.revert");
	}
	Rmenu_open(graph_menu_, app_.window(), x, y);
}

// ---------------------------------------------------------------------------
//  Stashes
// ---------------------------------------------------------------------------

std::string GitHistory::selected_stash() const {
	if (stashes_.empty()) return {};
	const int index = stash_list_ != R_INVALID_ID ? Rlist_view_get_selected(stash_list_) : -1;
	return index >= 0 && index < static_cast<int>(stashes_.size()) ? stashes_[static_cast<size_t>(index)].ref : stashes_.front().ref;
}

void GitHistory::stash_push() {
	if (git_.status().entries.empty()) {
		app_.status("Nothing to stash.");
		return;
	}
	const auto message = prompt_text(app_.window(), "Stash changes", "Message (optional); untracked files are included", "");
	if (!message) return;
	std::vector<std::string> args = { "stash", "push", "--include-untracked" };
	if (!message->empty()) args.insert(args.end(), { "-m", *message });
	git_.run_mutation(std::move(args), "stash");
	show_view(1);
}

void GitHistory::stash_apply(bool pop) {
	const std::string ref = selected_stash();
	if (ref.empty()) {
		app_.status("No stash.");
		return;
	}
	git_.run_mutation({ "stash", pop ? "pop" : "apply", ref }, (pop ? "stash pop " : "stash apply ") + ref);
}

void GitHistory::stash_drop() {
	const std::string ref = selected_stash();
	if (ref.empty()) return;
	if (!confirm(app_.window(), "Drop stash", "Delete " + ref + "? This cannot be undone.")) return;
	git_.run_mutation({ "stash", "drop", ref }, "stash drop " + ref);
}

void GitHistory::stash_show() {
	const std::string ref = selected_stash();
	if (ref.empty()) return;
	git_.run({ "stash", "show", "-p", "--include-untracked", ref }, [this, ref](const ProcessResult& r) {
		if (r.exit_code == 0) {
			git_.diffs().show("stash:" + ref, ref + " Δ", r.out.empty() ? std::string("Empty stash.") : r.out);
			return;
		}
		// git < 2.32 has no --include-untracked for show
		git_.run({ "stash", "show", "-p", ref }, [this, ref](const ProcessResult& again) {
			git_.diffs().show("stash:" + ref, ref + " Δ", again.out.empty() ? first_line(again) : again.out);
		});
	});
}

// ---------------------------------------------------------------------------
//  Tags
// ---------------------------------------------------------------------------

const gitmodel::Tag* GitHistory::selected_tag() const {
	const int index = tag_list_ != R_INVALID_ID ? Rlist_view_get_selected(tag_list_) : -1;
	return index >= 0 && index < static_cast<int>(tags_.size()) ? &tags_[static_cast<size_t>(index)] : nullptr;
}

void GitHistory::tag_create() {
	// the commit selected in History, else HEAD
	std::string target = "HEAD", label = "HEAD";
	if (views_ != R_INVALID_ID && Rswitcher_get_index(views_) == 0 && graph_ && graph_->selected()) {
		target = graph_->selected()->hash;
		label = graph_->selected()->short_hash;
	}
	const auto name = prompt_text(app_.window(), "Create tag", "Tag name, at " + label, "");
	if (!name || name->empty()) return;
	const auto message = prompt_text(app_.window(), "Tag message", "Message for an annotated tag (empty: lightweight tag)", "");
	if (!message) return;
	if (message->empty()) git_.run_mutation({ "tag", *name, target }, "tag " + *name);
	else git_.run_mutation({ "tag", "-a", *name, "-m", *message, target }, "tag " + *name);
}

void GitHistory::tag_delete() {
	const gitmodel::Tag* tag = selected_tag();
	if (!tag) {
		app_.status("Select a tag first.");
		return;
	}
	const std::string name = tag->name;
	if (!confirm(app_.window(), "Delete tag", "Delete the local tag " + name + "?")) return;
	git_.run_mutation({ "tag", "-d", name }, "delete tag " + name);
}

void GitHistory::tag_checkout() {
	const gitmodel::Tag* tag = selected_tag();
	if (!tag) {
		app_.status("Select a tag first.");
		return;
	}
	const std::string name = tag->name;
	if (app_.docs().any_modified() && !confirm(app_.window(), "Checkout tag", "Some files have unsaved changes. Check out anyway?")) return;
	git_.run_mutation({ "switch", "--detach", name }, "checkout " + name);
}

void GitHistory::push_tags() {
	app_.status("git push --tags...");
	git_.run_mutation({ "push", "--tags" }, "push tags");
}

// ---------------------------------------------------------------------------
//  Lists
// ---------------------------------------------------------------------------

const char* GitHistory::stash_text(Rid, int index, void* user_data) {
	const auto& lines = static_cast<const GitHistory*>(user_data)->stash_lines_;
	return index >= 0 && index < static_cast<int>(lines.size()) ? lines[static_cast<size_t>(index)].c_str() : "";
}

const char* GitHistory::tag_text(Rid, int index, void* user_data) {
	const auto& lines = static_cast<const GitHistory*>(user_data)->tag_lines_;
	return index >= 0 && index < static_cast<int>(lines.size()) ? lines[static_cast<size_t>(index)].c_str() : "";
}


void GitHistory::on_stash_activated(Rid, int, void* user_data) { static_cast<GitHistory*>(user_data)->stash_show(); }

void GitHistory::on_tag_activated(Rid, int index, void* user_data) {
	auto* self = static_cast<GitHistory*>(user_data);
	if (index >= 0 && index < static_cast<int>(self->tags_.size())) self->open_commit(self->tags_[static_cast<size_t>(index)].name);
}

} // namespace ed
