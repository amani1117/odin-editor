#include "git/git_studio.hpp"
#include "workspace/file_kind_ui.hpp"

#include "app/editor_app.hpp"
#include "session/changes_tree.hpp"
#include "editor/document_manager.hpp"
#include "git/diff_preview.hpp"
#include "git/diff_view.hpp"
#include "session/sessions.hpp"
#include "core/files.hpp"
#include "core/raven.hpp"
#include "git/git.hpp"
#include "workspace/workspace.hpp"

#include <algorithm>
#include <cstdio>
#include <cctype>
#include <format>
#include <sstream>

namespace ed {

namespace {

constexpr size_t kMaxRowsPerSection = 2000;

bool contains_ci(std::string_view haystack, std::string_view needle) {
	const auto it = std::search(haystack.begin(), haystack.end(), needle.begin(), needle.end(),
		[](char a, char b) { return std::tolower(static_cast<unsigned char>(a)) == std::tolower(static_cast<unsigned char>(b)); });
	return needle.empty() || it != haystack.end();
}

} // namespace

GitStudio::GitStudio(EditorApp& app, Git& git) : app_(app), git_(git) {}
GitStudio::~GitStudio() = default;

namespace {

const char* section_key(int s) {
	static const char* const keys[] = { "unmerged", "staged", "unstaged", "untracked" };
	return keys[s];
}

} // namespace

void GitStudio::init() {
	const Rid page = app_.widget("sb.git");
	const std::string path = files::generic(app_.ui_dir() / "panels" / "git_studio.xml");
	root_ = Rwidget_create_from_xml_file(path.c_str());
	if (page == R_INVALID_ID || root_ == R_INVALID_ID) return;
	Rwidget_add_child(page, root_);
	Rslot_set_fill(root_, 1.0f);
	tree_ = find_widget(root_, "git.tree");
	message_ = find_widget(root_, "git.message");
	description_ = find_widget(root_, "git.description");
	repo_ = find_widget(root_, "git.repo");
	branch_ = find_widget(root_, "git.branch");
	staged_ = find_widget(root_, "git.staged");
	output_ = find_widget(root_, "git.output");
	new_mr_ = find_widget(root_, "git.new_mr");
	conflicts_chip_ = find_widget(root_, "git.conflicts.chip");
	conflicts_ = find_widget(root_, "git.conflicts");
	mergebar_ = find_widget(root_, "git.mergebar");
	hoverbar_ = find_widget(root_, "git.hoverbar");
	Rtree_view_set_multi_select(tree_, R_TRUE);
	Rtext_input_set_placeholder(message_, ("Summary (" + CommandRegistry::display("Mod+Enter") + " commits)").c_str());
	if (description_ != R_INVALID_ID) {
		Rtext_editor_set_line_numbers(description_, R_FALSE);
		Rtext_editor_set_placeholder(description_, "Description (optional)");
	}

	// the files as folder trees, one top row per section
	files_ = std::make_unique<session::ChangesTree>(app_, tree_);
	files_->on_open = [this](const session::ChangesTree::Target& t) {
		if (t.files.empty()) return;
		const auto* f = t.files.front();
		for (int s = 0; s < 4; ++s) {
			if (t.group == section_key(s)) activate({ static_cast<Section>(s), f->id });
		}
	};
	files_->on_select = [this] { preview(); };
	files_->on_key = [this](const REvent& event) {
		if (event.modifiers & (R_MOD_CTRL | R_MOD_SUPER | R_MOD_ALT)) return false;
		switch (event.key) {
		case R_KEY_S: stage_selection(); return true;
		case R_KEY_U: unstage_selection(); return true;
		case R_KEY_X: discard_selection(); return true;
		case R_KEY_D: diff_selection(); return true;
		default: return false;
		}
	};
	files_->on_menu = [this](const session::ChangesTree::Target& t, Rid menu) {
		// the row clicked: its files (a folder, a section: every file in it)
		hovered_.clear();
		for (int s = 0; s < 4; ++s) {
			if (t.group != section_key(s)) continue;
			for (const auto* f : t.files) hovered_.push_back({ static_cast<Section>(s), f->id });
		}
		auto add = [&](const char* text, RMenuItemClickedCallback cb, bool on = true) {
			const Rid item = Rmenu_add_item(menu, text);
			Rmenu_item_set_clicked_callback(item, cb, this);
			if (!on) Rwidget_set_enabled(item, R_FALSE);
		};
		const bool staged = t.group == section_key(1);
		const bool file = t.kind == session::ChangesTree::Target::Kind::File;
		add("Open Diff  (D)", [](Rid, void* u) { static_cast<GitStudio*>(u)->hover_action("diff"); }, file);
		if (file && t.group != section_key(3)) {
			const Rid item = Rmenu_add_item(menu, "Open File");
			Rmenu_item_set_clicked_callback(item, [](Rid, void* u) { static_cast<GitStudio*>(u)->hover_action("open"); }, this);
		}
		Rmenu_add_separator(menu);
		add("Stage  (S)", [](Rid, void* u) { static_cast<GitStudio*>(u)->hover_action("stage"); }, !staged);
		add("Unstage  (U)", [](Rid, void* u) { static_cast<GitStudio*>(u)->hover_action("unstage"); }, staged);
		Rmenu_add_separator(menu);
		add("Discard Changes...  (X)", [](Rid, void* u) { static_cast<GitStudio*>(u)->hover_action("discard"); }, !staged && t.group != section_key(0));
		add("Copy Path", [](Rid, void* u) { static_cast<GitStudio*>(u)->hover_action("copy"); }, file);
	};
	// the hovered row's actions (stage / unstage / discard / diff), at its right end
	files_->on_hover = [this](const session::ChangesTree::Target* t, float top, float height) {
		if (!t) {
			// the pointer went onto the bar itself: it stays
			if (hoverbar_ != R_INVALID_ID && Rwidget_is_hovered(hoverbar_)) return;
			show_hoverbar(false, 0, 0);
			return;
		}
		hovered_.clear();
		hovered_file_ = t->kind == session::ChangesTree::Target::Kind::File;
		for (int s = 0; s < 4; ++s) {
			if (t->group != section_key(s)) continue;
			for (const auto* f : t->files) hovered_.push_back({ static_cast<Section>(s), f->id });
		}
		show_hoverbar(!hovered_.empty(), top, height);
	};
	auto hook = [this](const char* name, RButtonClickedCallback cb) {
		if (const Rid b = find_widget(root_, name); b != R_INVALID_ID) Rbutton_set_clicked_callback(b, cb, this);
	};
	hook("git.hover.stage", [](Rid, void* u) { static_cast<GitStudio*>(u)->hover_action("stage"); });
	hook("git.hover.unstage", [](Rid, void* u) { static_cast<GitStudio*>(u)->hover_action("unstage"); });
	hook("git.hover.discard", [](Rid, void* u) { static_cast<GitStudio*>(u)->hover_action("discard"); });
	hook("git.hover.diff", [](Rid, void* u) { static_cast<GitStudio*>(u)->hover_action("diff"); });
	if (hoverbar_ != R_INVALID_ID) {
		Rwidget_set_event_callback(hoverbar_, [](Rid, const REvent* e, void* u) -> int {
			if (e->type == R_EVENT_MOUSE_LEAVE) static_cast<GitStudio*>(u)->show_hoverbar(false, 0, 0);
			return R_FALSE;
		}, this);
	}

	// Amend lets Commit go with nothing staged
	if (const Rid amend_box = find_widget(root_, "git.amend"); amend_box != R_INVALID_ID)
		Rcheckbox_set_changed_callback(amend_box, [](Rid, int, void* u) { static_cast<GitStudio*>(u)->update(); }, this);
	// the selected file's diff at the right
	if (const Rid host = find_widget(root_, "git.preview.host"); host != R_INVALID_ID) {
		preview_ = std::make_unique<DiffPreview>(app_);
		Rwidget_add_child(host, preview_->widget());
		Rslot_set_fill(preview_->widget(), 1.0f);
		preview_->on_open = [this] { diff_selection(); };
	}
	update();
}

void GitStudio::show_hoverbar(bool show, float top, float height) {
	if (hoverbar_ == R_INVALID_ID) return;
	if (show) {
		bool staged = false, unstaged = false, conflict = false;
		for (const Row& r : hovered_) {
			staged |= r.section == Section::Staged;
			unstaged |= r.section == Section::Modified || r.section == Section::Untracked;
			conflict |= r.section == Section::Unmerged;
		}
		set_visible(find_widget(root_, "git.hover.stage"), unstaged || conflict);
		set_visible(find_widget(root_, "git.hover.unstage"), staged);
		set_visible(find_widget(root_, "git.hover.discard"), unstaged);
		set_visible(find_widget(root_, "git.hover.diff"), hovered_file_ && hovered_.size() == 1); // a folder: no diff of its own
		// centered on the row (the bar is ~22 units)
		Rslot_set_padding(hoverbar_, 0.0f, std::max(0.0f, top + (height - 22.0f) * 0.5f), 40.0f, 0.0f);
	}
	set_visible(hoverbar_, show);
}

void GitStudio::hover_action(const char* what) {
	const std::string w = what;
	const std::vector<Row> rows = hovered_;
	if (rows.empty()) return;
	if (w == "diff" || w == "open" || w == "copy") {
		const Row& r = rows.front();
		if (w == "diff") activate(r);
		else if (w == "open") app_.docs().open(git_.absolute(r.path));
		else {
			Rclipboard_set_text(r.path.c_str());
			app_.status("Copied {}", r.path);
		}
		return;
	}
	std::vector<std::string> paths, untracked;
	for (const Row& r : rows) {
		if (w == "stage" && r.section != Section::Staged) paths.push_back(r.path);
		else if (w == "unstage" && r.section == Section::Staged) paths.push_back(r.path);
		else if (w == "discard" && r.section == Section::Modified) paths.push_back(r.path);
		else if (w == "discard" && r.section == Section::Untracked) untracked.push_back(r.path);
	}
	show_hoverbar(false, 0, 0);
	if (w == "stage") git_.stage(std::move(paths));
	else if (w == "unstage") git_.unstage(std::move(paths));
	else if (w == "discard") git_.discard(std::move(paths), std::move(untracked));
}

void GitStudio::preview() {
	if (!preview_) return;
	const auto rows = selection();
	if (rows.size() != 1) {
		previewed_.clear();
		preview_->message(rows.empty() ? "Select a file to see its changes" : std::format("{} files selected", rows.size()));
		return;
	}
	const Row r = rows.front();
	const std::string key = std::string(section_key(static_cast<int>(r.section))) + "\x1f" + r.path;
	previewed_ = key;
	const int generation = ++preview_generation_;
	auto deliver = [this, key, generation, r](std::string text, std::string note) {
		if (generation != preview_generation_ || key != previewed_ || !preview_) return;
		preview_->show(text, r.path, note);
	};
	switch (r.section) {
	case Section::Untracked:
		if (!r.path.empty() && r.path.back() == '/') {
			preview_->message(r.path + " is a new folder: stage it, or open its files");
			return;
		}
		run_async([file = git_.absolute(r.path), path = r.path, deliver] {
			std::string content;
			std::string text;
			if (files::read(file, content)) text = content.size() > 2'000'000 ? std::string() : untracked_diff_text(path, content);
			post_ui([deliver, text = std::move(text)] { deliver(text, "new file"); });
		});
		break;
	case Section::Unmerged:
		git_.run({ "diff", "--no-ext-diff", "--", r.path }, [deliver](const ProcessResult& p) { deliver(p.out, "conflict \xC2\xB7 Enter resolves"); });
		break;
	case Section::Staged:
		git_.run({ "diff", "--no-ext-diff", "--cached", "--", r.path }, [deliver](const ProcessResult& p) { deliver(p.out, "staged"); });
		break;
	case Section::Modified:
		git_.run({ "diff", "--no-ext-diff", "--", r.path }, [deliver](const ProcessResult& p) { deliver(p.out, "unstaged"); });
		break;
	}
}

bool GitStudio::amend() const {
	const Rid c = root_ != R_INVALID_ID ? Rwidget_find(root_, "git.amend") : R_INVALID_ID;
	return c != R_INVALID_ID && Rcheckbox_is_checked(c);
}

bool GitStudio::signoff() const {
	const Rid c = root_ != R_INVALID_ID ? Rwidget_find(root_, "git.signoff") : R_INVALID_ID;
	return c != R_INVALID_ID && Rcheckbox_is_checked(c);
}

void GitStudio::show_changes() {
	if (root_ == R_INVALID_ID) return;
	Rswitcher_set_index(find_widget(root_, "git.main"), 0);
	set_class(find_widget(root_, "git.src.changes"), "active", true);
	for (const char* tab : { "git.tab.history", "git.tab.stashes", "git.tab.tags" }) set_class(find_widget(root_, tab), "active", false);
}

std::string GitStudio::message() const {
	// the summary, a blank line, the description (git's shape)
	const char* text = message_ != R_INVALID_ID ? Rtext_input_get_text(message_) : nullptr;
	std::string summary = text ? text : "";
	const char* more = description_ != R_INVALID_ID ? Rtext_editor_get_text(description_) : nullptr;
	std::string body = more ? more : "";
	while (!body.empty() && (body.back() == '\n' || body.back() == ' ' || body.back() == '\r')) body.pop_back();
	if (body.find_first_not_of(" \t\r\n") == std::string::npos) return summary;
	return summary + "\n\n" + body;
}

void GitStudio::clear_message() {
	Rtext_input_set_text(message_, "");
	if (description_ != R_INVALID_ID) Rtext_editor_set_text(description_, "");
}
void GitStudio::set_output(const std::string& text) { set_text(output_, text); }

void GitStudio::show_new_mr(bool show) { set_visible(new_mr_, show); }

void GitStudio::set_operation(const std::string& line, const gitmodel::Operation& op, int conflicts) {
	set_visible(mergebar_, !line.empty());
	if (line.empty()) return;
	set_text(find_widget(root_, "git.op.line"), line);
	set_visible(find_widget(root_, "git.op.resolve"), conflicts > 0);
	set_visible(find_widget(root_, "git.op.claude"), conflicts > 0 && app_.sessions().can_draft()); // only with a session to ask
	using Kind = gitmodel::Operation::Kind;
	const char* verb = op.kind == Kind::None ? "merge" : gitmodel::operation_verb(op.kind);
	std::string go = std::string("Continue ") + verb;
	if (op.kind == Kind::Rebase && op.total > 0) go += std::format(" ({}/{})", op.step, op.total);
	const Rid cont = find_widget(root_, "git.op.continue");
	Rbutton_set_text(cont, go.c_str());
	Rwidget_set_enabled(cont, conflicts == 0 ? R_TRUE : R_FALSE);
	set_class(cont, "t-emerald", conflicts == 0);
	Rbutton_set_text(find_widget(root_, "git.op.abort"), (std::string("Abort ") + verb).c_str());
	// conflicts without an operation (git stash pop / apply): nothing to continue or abort, resolve and stage
	set_visible(cont, op.active());
	set_visible(find_widget(root_, "git.op.abort"), op.active());
	// everything resolved in a merge: git's prepared message in the box, ready to commit
	if (conflicts == 0 && op.kind == Kind::Merge && !op.message.empty() && message().find_first_not_of(" \t\r\n") == std::string::npos) {
		std::string msg;
		std::istringstream in(op.message);
		for (std::string l; std::getline(in, l);) {
			if (!l.empty() && l.front() == '#') continue; // git's comments
			msg += l + "\n";
		}
		while (!msg.empty() && (msg.back() == '\n' || msg.back() == ' ')) msg.pop_back();
		const size_t nl = msg.find('\n');
		Rtext_input_set_text(message_, msg.substr(0, nl).c_str());
		if (description_ != R_INVALID_ID && nl != std::string::npos) {
			std::string rest = msg.substr(nl + 1);
			while (!rest.empty() && rest.front() == '\n') rest.erase(0, 1);
			Rtext_editor_set_text(description_, rest.c_str());
		}
	}
}

// ---------------------------------------------------------------------------
//  Filling
// ---------------------------------------------------------------------------

void GitStudio::update() {
	if (root_ == R_INVALID_ID) return;
	const gitmodel::RepoStatus& st = git_.status();
	if (!git_.in_repo()) {
		set_text(repo_, app_.workspace().has_folder() ? "Not a git repository" : "No folder open");
		Rbutton_set_text(branch_, "—");
	} else {
		set_text(repo_, git_.repo_root().filename().string());
		Rbutton_set_text(branch_, ((st.branch.empty() ? std::string("—") : st.branch) + "  \xE2\x96\xBE").c_str());
		// ahead / behind its upstream, as a pill beside the branch
		set_visible(find_widget(root_, "git.sync.box"), st.ahead || st.behind);
		set_text(find_widget(root_, "git.sync"), std::format("\xE2\x86\x91{}  \xE2\x86\x93{}", st.ahead, st.behind));
	}
	set_visible(find_widget(root_, "git.repo.pick"), app_.workspace().roots().multi());
	const int conflicts = st.count_conflicts();
	set_visible(conflicts_chip_, conflicts > 0);
	set_text(conflicts_, std::format("{} Conflict{}", conflicts, conflicts == 1 ? "" : "s"));
	const int staged = st.count_staged();
	set_text(staged_, std::format("{} staged", staged));
	set_text(find_widget(root_, "git.src.count"), st.entries.empty() ? std::string() : std::to_string(st.entries.size()));
	{
		// "Commit 3 Files": the count on the button, off with nothing staged (an amend may go without)
		const Rid commit = find_widget(root_, "git.commit.button");
		Rbutton_set_text(commit, staged > 0 ? std::format("Commit {} File{}", staged, staged == 1 ? "" : "s").c_str() : "Commit");
		Rwidget_set_enabled(commit, staged > 0 || amend() ? R_TRUE : R_FALSE);
		Rwidget_set_enabled(find_widget(root_, "git.commit.push"), staged > 0 || amend() ? R_TRUE : R_FALSE);
	}

	// the sections as folder trees (session/changes_tree): a top row per section, Finder folders,
	// the state as a colored pill; the selection is kept by section + path
	if (!files_) return;
	// unchanged status: the tree, its selection, the hover bar and the preview stay
	{
		std::string sig = git_.repo_root().generic_string();
		for (const auto& e : st.entries) sig += e.path + '\x1f' + e.index + e.worktree + e.orig_path + '\x1e';
		if (sig == shown_sig_ && !files_->empty()) {
			preview(); // a file's lines may have changed (the pane keeps its place when they did not)
			return;
		}
		// untracked folders ("net/"): their files first (one git ls-files for all), then the tree
		std::vector<std::string> dirs;
		for (const auto& e : st.entries) {
			std::error_code ec;
			if (!e.untracked() || e.path.empty()) continue;
			// a remote repository: git names an untracked folder with its '/' (no local look)
			if (is_remote_cwd(git_.repo_root())) {
				if (e.path.back() == '/') dirs.push_back(e.path);
			} else if (fs::is_directory(git_.absolute(e.path), ec)) {
				dirs.push_back(e.path + "/");
			}
		}
		if (!dirs.empty() && untracked_for_ != sig) {
			if (untracked_reading_) return;
			untracked_reading_ = true;
			std::vector<std::string> args = { "ls-files", "--others", "--exclude-standard", "-z", "--" };
			args.insert(args.end(), dirs.begin(), dirs.end());
			git_.run(std::move(args), [this, sig, dirs](const ProcessResult& r) {
				untracked_reading_ = false;
				untracked_files_.clear();
				size_t count = 0;
				std::string_view out = r.out;
				while (!out.empty() && count < 5000) {
					const size_t end = out.find('\0');
					const std::string_view path = out.substr(0, end);
					out = end == std::string_view::npos ? std::string_view() : out.substr(end + 1);
					for (const std::string& d : dirs) {
						if (path.starts_with(d)) {
							untracked_files_[d].emplace_back(path);
							++count;
							break;
						}
					}
				}
				untracked_for_ = sig;
				shown_sig_.clear();
				update();
			});
			return;
		}
		shown_sig_ = std::move(sig);
	}
	std::vector<std::string> selected;
	for (const auto& t : files_->selection()) {
		if (t.kind == session::ChangesTree::Target::Kind::File && !t.files.empty()) selected.push_back(t.group + "\x1f" + t.files.front()->id);
	}
	std::vector<session::ChangesTree::Group> groups;
	std::vector<session::ChangesTree::File> files;
	struct SectionInfo {
		Section section;
		const char* title;
	};
	const SectionInfo sections[] = { { Section::Unmerged, "Conflicts" }, { Section::Staged, "Staged" },
		{ Section::Modified, "Unstaged" }, { Section::Untracked, "Untracked" } };
	for (const auto& info : sections) {
		const int si = static_cast<int>(info.section);
		size_t count = 0;
		for (const auto& e : st.entries) {
			const bool in = (info.section == Section::Unmerged && e.conflicted()) || (info.section == Section::Staged && e.staged()) ||
				(info.section == Section::Modified && e.modified()) || (info.section == Section::Untracked && e.untracked());
			if (!in || ++count > kMaxRowsPerSection) continue;
			// an untracked folder: its files, in their folders
			if (info.section == Section::Untracked) {
				const auto it = untracked_files_.find(e.path + "/");
				if (it != untracked_files_.end() && !it->second.empty()) {
					for (const std::string& path : it->second) {
						session::ChangesTree::File f;
						f.group = section_key(si);
						f.id = path;
						f.rel = path;
						f.state = 'A';
						f.pill = "U";
						f.pill_light = 0x007AFF;
						f.pill_dark = 0x0A84FF;
						files.push_back(std::move(f));
					}
					count += it->second.size() - 1;
					continue;
				}
			}
			char letter = e.badge();
			if (info.section == Section::Staged) letter = e.index == 'A' ? 'A' : e.index == 'D' ? 'D' : e.index == 'R' ? 'R' : 'M';
			else if (info.section == Section::Modified) letter = e.worktree == 'D' ? 'D' : 'M';
			else if (info.section == Section::Untracked) letter = 'U';
			else letter = '!';
			session::ChangesTree::File f;
			f.group = section_key(si);
			f.id = e.path;
			f.rel = e.path;
			while (!f.rel.empty() && f.rel.back() == '/') f.rel.pop_back(); // an untracked folder
			f.state = letter == 'U' ? 'A' : letter == '!' ? 'M' : letter;
			// the pill: Modified amber, Added green, Deleted red, Renamed violet, Untracked blue, conflict red
			const char* word = letter == 'A' ? "A" : letter == 'D' ? "D" : letter == 'R' ? "R" : letter == 'U' ? "U" : letter == '!' ? "!" : "M";
			f.pill = word;
			switch (letter) {
			case 'A': f.pill_light = 0x248A3D; f.pill_dark = 0x30D158; break;
			case 'D': case '!': f.pill_light = 0xD70015; f.pill_dark = 0xFF6961; break;
			case 'R': f.pill_light = 0xAF52DE; f.pill_dark = 0xBF5AF2; break;
			case 'U': f.pill_light = 0x007AFF; f.pill_dark = 0x0A84FF; break;
			default: f.pill_light = 0xC76A00; f.pill_dark = 0xFFB340; break;
			}
			if (!e.orig_path.empty()) f.hint = "\xE2\x86\x90 " + e.orig_path;
			if (info.section == Section::Unmerged) f.hint = gitmodel::conflict_kind(e);
			if (e.path.back() == '/') f.hint = "folder";
			files.push_back(std::move(f));
		}
		if (count == 0) continue;
		session::ChangesTree::Group g;
		g.key = section_key(si);
		g.title = info.title;
		g.index = si;
		if (count > kMaxRowsPerSection) g.detail = std::format("first {} shown", kMaxRowsPerSection);
		groups.push_back(std::move(g));
	}
	files_->set(std::move(groups), std::move(files));
	files_->select_ids(selected);
	if (files_->empty() && git_.in_repo()) Rtree_view_add_item(tree_, R_INVALID_ID, "Working tree clean \xE2\x9C\x93");
	show_hoverbar(false, 0, 0);
	// the preview follows (the file's diff may have changed)
	previewed_.clear();
	preview();
}

// ---------------------------------------------------------------------------
//  Selection and actions
// ---------------------------------------------------------------------------

std::vector<GitStudio::Row> GitStudio::selection() const {
	std::vector<Row> rows;
	if (!files_) return rows;
	for (const auto& t : files_->selection()) {
		for (int s = 0; s < 4; ++s) {
			if (t.group != section_key(s)) continue;
			// a folder or a section stands for every file in it
			for (const auto* f : t.files) {
				const Row r{ static_cast<Section>(s), f->id };
				if (std::none_of(rows.begin(), rows.end(), [&](const Row& x) { return x.section == r.section && x.path == r.path; })) rows.push_back(r);
			}
		}
	}
	return rows;
}

void GitStudio::stage_selection() {
	std::vector<std::string> paths;
	for (const Row& row : selection()) {
		const Row* r = &row;
		if (r->section != Section::Staged) paths.push_back(r->path);
	}
	git_.stage(std::move(paths));
}

void GitStudio::unstage_selection() {
	std::vector<std::string> paths;
	for (const Row& row : selection()) {
		const Row* r = &row;
		if (r->section == Section::Staged) paths.push_back(r->path);
	}
	git_.unstage(std::move(paths));
}

void GitStudio::discard_selection() {
	std::vector<std::string> tracked, untracked;
	for (const Row& row : selection()) {
		const Row* r = &row;
		if (r->section == Section::Modified) tracked.push_back(r->path);
		else if (r->section == Section::Untracked) untracked.push_back(r->path);
	}
	git_.discard(std::move(tracked), std::move(untracked));
}

void GitStudio::activate(const Row& row) {
	switch (row.section) {
	case Section::Unmerged: git_.resolve(row.path); break; // Git Studio steps aside for the resolver
	case Section::Staged: git_.open_diff(row.path, true, false); break;
	case Section::Modified: git_.open_diff(row.path, false, false); break;
	case Section::Untracked: git_.open_diff(row.path, false, true); break;
	}
}

void GitStudio::diff_selection() {
	const auto rows = selection();
	if (!rows.empty()) activate(rows.front());
}

// ---------------------------------------------------------------------------
//  Branch picker
// ---------------------------------------------------------------------------

void GitStudio::open_branch_picker() {
	if (!git_.in_repo()) return;
	if (branches_popup_ == R_INVALID_ID) {
		const std::string path = files::generic(app_.ui_dir() / "panels" / "git_branches.xml");
		branches_popup_ = Rwidget_create_from_xml_file(path.c_str());
		if (branches_popup_ == R_INVALID_ID) return;
		branches_filter_ = find_widget(branches_popup_, "git.branches.filter");
		branches_list_ = find_widget(branches_popup_, "git.branches.list");
		Rtext_input_set_changed_callback(branches_filter_, &GitStudio::on_branch_filter, this);
		Rlist_view_set_activated_callback(branches_list_, &GitStudio::on_branch_activated, this);
		branches_drag_ = std::make_unique<Draggable>(Draggable::Kind::Popup, branches_popup_, std::initializer_list<Rid>{ branches_popup_ });
		app_.commands().add("git.branches.choose", "", "", [this] {
			const int selected = Rlist_view_get_selected(branches_list_);
			choose_branch(selected >= 0 ? selected : 0);
		});
	}
	Rtext_input_set_text(branches_filter_, "");
	branches_.clear();
	fill_branches();
	git_.load_branches([this](std::vector<gitmodel::Branch> list) {
		branches_.clear();
		for (auto& b : list) branches_.push_back({ std::move(b.name), b.remote, b.current });
		fill_branches();
	});
	int width = 0, height = 0;
	Rwindow_get_size(app_.window(), &width, &height);
	Rpopup_open(app_.window(), branches_popup_, static_cast<float>(width) * 0.5f - 180.0f, 90.0f, nullptr, nullptr);
	branches_drag_->reset();
	Rwidget_focus(branches_filter_);
}

void GitStudio::fill_branches() {
	const char* text = Rtext_input_get_text(branches_filter_);
	const std::string filter = text ? text : "";
	shown_branches_.clear();
	Rlist_view_clear_items(branches_list_);
	for (const auto& b : branches_) {
		if (!contains_ci(b.name, filter)) continue;
		shown_branches_.push_back(b);
		const std::string label = std::format("{}{}{}", b.current ? "● " : "   ", b.name, b.remote ? "   (remote)" : "");
		Rlist_view_add_item(branches_list_, label.c_str());
	}
	if (!shown_branches_.empty()) Rlist_view_set_selected(branches_list_, 0);
}

void GitStudio::choose_branch(int index) {
	if (index < 0 || index >= static_cast<int>(shown_branches_.size())) return;
	const BranchRow b = shown_branches_[static_cast<size_t>(index)];
	Rpopup_close(branches_popup_, 1);
	if (b.current) return;
	git_.checkout(b.name, b.remote);
}

void GitStudio::on_branch_filter(Rid, const char*, void* user_data) { static_cast<GitStudio*>(user_data)->fill_branches(); }

void GitStudio::on_branch_activated(Rid, int index, void* user_data) { static_cast<GitStudio*>(user_data)->choose_branch(index); }

} // namespace ed
