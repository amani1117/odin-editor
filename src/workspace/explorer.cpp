#include "workspace/explorer.hpp"
#include "remote/host.hpp"
#include "session/activity.hpp"
#include "session/inline_rename.hpp"
#include "session/text_fit.hpp"

#include "app/editor_app.hpp"
#include "app/layout.hpp"
#include "app/session.hpp"
#include "app/settings_modal.hpp"
#include "session/sessions.hpp"
#include "core/profile.hpp"
#include "core/config.hpp"
#include "core/files.hpp"
#include "core/process.hpp"
#include "core/toml_edit.hpp"
#include "core/ui_kit.hpp"
#include "editor/document_manager.hpp"
#include "features/global_search.hpp"
#include "features/outline.hpp"
#include "git/git.hpp"
#include "lsp/lsp_manager.hpp"
#include "panels/panels.hpp"
#include "team/team.hpp"
#include "terminal/terminal_panel.hpp"
#include "workspace/workspace.hpp"
#include "workspace/workspaces_panel.hpp"

#include <algorithm>
#include <cstring>
#include <cmath>
#include <cctype>
#include <cstdlib>
#include <format>

namespace ed {

namespace {

std::string parent_of(const std::string& path) {
	const size_t slash = path.rfind('/');
	return slash == std::string::npos ? std::string() : path.substr(0, slash);
}

std::string leaf_of(const std::string& path) {
	const size_t slash = path.rfind('/');
	return slash == std::string::npos ? path : path.substr(slash + 1);
}

bool contains_ci(std::string_view haystack, std::string_view needle) {
	if (needle.empty()) return true;
	const auto it = std::search(haystack.begin(), haystack.end(), needle.begin(), needle.end(),
		[](char a, char b) { return std::tolower(static_cast<unsigned char>(a)) == std::tolower(static_cast<unsigned char>(b)); });
	return it != haystack.end();
}

} // namespace

// ---------------------------------------------------------------------------
//  FILE EXPLORER: the workspace's folders, from the file index
// ---------------------------------------------------------------------------

class Explorer::WorkspaceSource : public TreeSource {
public:
	WorkspaceSource(EditorApp& app, const Explorer& explorer) : app_(app), explorer_(explorer) {}

	// folder (shown path) -> entry indexes; the Claude group's entries (root -1) left out
	// incremental while a scan appends batches to the same index; from scratch when it was replaced
	void index(bool force = false) {
		profile::Scope t("explorer.index");
		const auto& entries = app_.workspace().entries();
		size_t first = indexed_;
		const uint64_t revision = app_.workspace().index_revision();
		if (force || revision != indexed_revision_ || entries.data() != indexed_data_ || entries.size() < indexed_) {
			children_.clear();
			first = 0;
		}
		for (size_t i = first; i < entries.size(); ++i) {
			const IndexEntry& e = entries[i];
			// Claude's projects too (absolute paths): never under "", shown when one is the place chosen
			children_[parent_of(e.path)].push_back(static_cast<int>(i));
		}
		indexed_data_ = entries.data();
		indexed_ = entries.size();
		indexed_revision_ = revision;
	}

	std::vector<TreeRow> roots() override {
		if (!explorer_.filter_text_.empty()) return filtered();
		// a place chosen in PLACES: its folder's content
		return children_of(app_.workspace().place_scope_key());
	}
	std::vector<TreeRow> children(const TreeRow& parent) override { return children_of(parent.key); }

	// the top folders: how many files they hold (from the index, counted once per index revision)
	std::string hint(const TreeRow& row) const override {
		if (!row.is_dir || !explorer_.filter_text_.empty()) return {};
		const std::string base = app_.workspace().place_scope_key();
		const std::string prefix = base.empty() ? std::string() : base + "/";
		if (row.key.size() <= prefix.size() || row.key.compare(0, prefix.size(), prefix) != 0) return {};
		const std::string_view below = std::string_view(row.key).substr(prefix.size());
		if (below.find('/') != std::string_view::npos) return {}; // not a top folder (a merged "a/b" row is not counted)
		const uint64_t revision = app_.workspace().index_revision();
		if (revision != counted_revision_ || base != counted_base_ || app_.workspace().entries().size() != counted_size_) {
			counts_.clear();
			for (const IndexEntry& e : app_.workspace().entries()) {
				if (e.is_dir || e.root < 0 || e.path.size() <= prefix.size() || e.path.compare(0, prefix.size(), prefix) != 0) continue;
				const size_t slash = e.path.find('/', prefix.size());
				if (slash != std::string::npos) ++counts_[e.path.substr(0, slash)];
			}
			counted_revision_ = revision;
			counted_base_ = base;
			counted_size_ = app_.workspace().entries().size();
		}
		const auto it = counts_.find(row.key);
		return it == counts_.end() ? std::string() : std::to_string(it->second);
	}

	char badge(const TreeRow& row) const override {
		const auto& git = explorer_.git_;
		if (const auto it = git.find(row.key); it != git.end()) return it->second;
		if (!row.is_dir) return 0;
		// a folder takes the color of a changed file inside it (no letter)
		return explorer_.git_dirs_.count(row.key) ? 'M' : 0;
	}

private:
	mutable std::unordered_map<std::string, size_t> counts_;
	mutable uint64_t counted_revision_ = 0;
	mutable std::string counted_base_;
	mutable size_t counted_size_ = 0;

	TreeRow row_for(const IndexEntry& e) const {
		TreeRow row;
		row.key = e.path;
		row.label = leaf_of(e.path);
		row.is_dir = e.is_dir;
		row.path = app_.workspace().absolute(e.path);
		row.kind = e.root; // < 0: a Claude project's (no search scope checkbox)
		// a root of a multi-folder workspace: its own row, never merged with its child
		const bool root = app_.workspace().roots().multi() && e.path.find('/') == std::string::npos;
		if (e.is_dir && !root && !Workspace::skipped_dir(row.label)) {
			// a folder whose only child is a folder: one row, "a/b/c"
			const auto& entries = app_.workspace().entries();
			for (;;) {
				const auto it = children_.find(row.key);
				if (it == children_.end() || it->second.size() != 1) break;
				const IndexEntry& only = entries[static_cast<size_t>(it->second.front())];
				if (!only.is_dir || Workspace::skipped_dir(leaf_of(only.path))) break;
				row.key = only.path;
				row.label += "/" + leaf_of(only.path);
			}
			row.path = app_.workspace().absolute(row.key);
		}
		if (e.is_dir) {
			const auto it = children_.find(row.key);
			row.lazy = it != children_.end() && !it->second.empty();
		}
		explorer_.scope_look(row);
		return row;
	}

	std::vector<TreeRow> children_of(const std::string& folder) const {
		std::vector<TreeRow> rows;
		const auto it = children_.find(folder);
		if (it == children_.end()) return rows;
		const auto& entries = app_.workspace().entries();
		rows.reserve(it->second.size());
		for (int index : it->second) rows.push_back(row_for(entries[static_cast<size_t>(index)]));
		return rows;
	}

	// the filter: matching files (name or path) under their folders, shown open
	std::vector<TreeRow> filtered() const {
		constexpr size_t kMaxMatches = 2000;
		std::vector<TreeRow> top;
		size_t matches = 0;
		for (const IndexEntry& entry : app_.workspace().entries()) {
			const IndexEntry* e = &entry; // every file of the folders, searched or not
			const std::string& scope = app_.workspace().place_scope_key();
			if (e->is_dir || (e->root < 0 && scope.empty()) || !Workspace::place_in_scope(scope, e->path) ||
				!app_.workspace().in_search_scope(*e) || !contains_ci(e->path, explorer_.filter_text_))
				continue;
			std::vector<TreeRow>* level = &top;
			size_t start = scope.empty() ? 0 : scope.size() + 1; // the folders below the place
			for (size_t slash; (slash = e->path.find('/', start)) != std::string::npos; start = slash + 1) {
				const std::string so_far = e->path.substr(0, slash);
				auto it = std::find_if(level->begin(), level->end(), [&](const TreeRow& r) { return r.key == so_far; });
				if (it == level->end()) {
					TreeRow folder;
					folder.key = so_far;
					folder.label = leaf_of(so_far);
					folder.is_dir = true;
					folder.path = app_.workspace().absolute(so_far);
					level->push_back(std::move(folder));
					it = level->end() - 1;
				}
				level = &it->children;
			}
			TreeRow file;
			file.key = e->path;
			file.label = leaf_of(e->path);
			file.path = app_.workspace().absolute(e->path);
			level->push_back(std::move(file));
			if (++matches >= kMaxMatches) break;
		}
		return top;
	}

	EditorApp& app_;
	const Explorer& explorer_;
	std::unordered_map<std::string, std::vector<int>> children_;
	const IndexEntry* indexed_data_ = nullptr;
	uint64_t indexed_revision_ = UINT64_MAX;
	size_t indexed_ = 0;
};

// ---------------------------------------------------------------------------
//  Setup
// ---------------------------------------------------------------------------

Explorer::Explorer(EditorApp& app) : Module(app) {}
Explorer::~Explorer() = default;

void Explorer::init() {
	filter_ = app_.widget("explorer.filter");
	root_label_ = app_.widget("explorer.root");
	branch_label_ = app_.widget("explorer.branch");
	Rtext_input_set_changed_callback(filter_, &Explorer::on_filter_changed, this);

	files_source_ = std::make_unique<WorkspaceSource>(app_, *this);
	files_ = std::make_unique<FileTreeView>(app_, app_.widget("explorer"), *files_source_);
	places_list_ = app_.widget("places.list");
	sessions_list_ = app_.widget("ai.list");
	files_->on_open = [this](const TreeRow& row) {
		if (!row.path.empty()) app_.docs().open(row.path);
	};
	files_->on_select = [this] { last_focus_ = files_.get(); };
	// the search scope: several folders selected (Mod+click, Shift+click), each one's checkbox, Space
	files_->set_multi_select(true);
	files_->on_check = [this](const TreeRow& row) {
		if (row.is_dir && row.kind >= 0) scope_op(ScopeOp::Toggle, { row.key });
	};
	files_->on_key = [this](const REvent& event) {
		if (event.key != R_KEY_SPACE || event.modifiers != 0) return false;
		std::vector<std::string> folders = selected_folders();
		if (folders.empty()) return false;
		scope_op(ScopeOp::Toggle, std::move(folders));
		return true;
	};
	scope_box_ = app_.widget("explorer.scope.box");
	scope_label_ = app_.widget("explorer.scope");
	scope_all_ = app_.widget("explorer.scope.all");
	app_.workspace().on_scope_changed([this] { scope_changed(); });
	files_->on_context = [this](const TreeRow*, float x, float y) {
		last_focus_ = files_.get();
		open_context_menu(x, y);
	};
	build_sections();
	apply_layout();
	app_.workspace().on_indexed([this] { rebuild(); });

	auto& c = app_.commands();
	c.add("explorer.new_file", "New File in Explorer...", "", [this] { new_entry(false); });
	c.add("explorer.new_folder", "New Directory...", "", [this] { new_entry(true); });
	c.add("explorer.rename", "Rename File...", "", [this] { rename_selected(); });
	c.add("explorer.delete", "Delete File...", "", [this] { delete_selected(); });
	c.add("explorer.refresh", "Refresh Explorer", "", [this] { app_.workspace().reindex(); });
	c.add("explorer.collapse", "Collapse Folders", "", [this] { files_->collapse_all(); });
	c.add("explorer.copy_path", "Copy Path of Selection", "", [this] {
		if (const TreeRow* r = selected(); r && !r->path.empty()) Rclipboard_set_text(files::generic(r->path).c_str());
	});
	c.add("explorer.claude_here", "AI: New Session in Selected Folder (default engine)", "", [this] {
		if (const TreeRow* r = selected(); r && !r->path.empty()) {
			std::error_code error;
			app_.sessions().new_session(fs::is_directory(r->path, error) ? r->path : r->path.parent_path());
		}
	});
	c.add("explorer.send_to_claude", "Send Selection to the AI Session", "", [this] {
		if (const TreeRow* r = selected(); r && !r->path.empty()) app_.sessions().send_paths({ r->path });
	});
	c.add("explorer.copy_relative", "Copy Relative Path", "", [this] {
		if (const TreeRow* r = selected()) Rclipboard_set_text(r->key.c_str());
	});
	c.add("explorer.reveal", "Reveal Current File in Explorer", "", [this] {
		if (Document* doc = app_.docs().current(); doc && !doc->untitled()) {
			app_.layout().show_explorer(true);
			set_collapsed(kFiles, false, true);
			reveal(app_.workspace().relative(doc->path()));
		}
	});
	c.add("explorer.search_here", "Search in Folder", "", [this] { app_.commands().run("search.show"); });
	// the search scope (docs/features.md "Search scope"): what the selection's folders do
	c.add("explorer.scope.include", "Search Scope: Include Selected Folders in Search", "", [this] { scope_op(ScopeOp::Include, selected_folders()); });
	c.add("explorer.scope.exclude", "Search Scope: Exclude Selected Folders from Search", "", [this] { scope_op(ScopeOp::Exclude, selected_folders()); });
	c.add("explorer.scope.only", "Search Scope: Only the Selected Folders (exclude everything else)", "", [this] { scope_op(ScopeOp::Only, selected_folders()); });
	c.add("explorer.scope.search_only_here", "Search Scope: Search Only Here", "", [this] {
		std::vector<std::string> folders = selected_folders();
		if (folders.size() > 1) folders.resize(1);
		scope_op(ScopeOp::Only, std::move(folders));
	});
	c.add("explorer.scope.include_all", "Search Scope: Include All Folders (clear the scope)", "", [this] { scope_op(ScopeOp::IncludeAll, {}); });

	// sections
	c.add("explorer.section.files", "Explorer: Toggle File Explorer Section", "", [this] { set_collapsed(kFiles, !sections_[kFiles].collapsed, true); });
	c.add("explorer.section.places", "Explorer: Toggle Session Places", "", [this] { set_collapsed(kPlaces, !sections_[kPlaces].collapsed, true); });
	c.add("explorer.section.ai", "Explorer: Toggle AI Sessions Section", "", [this] { set_collapsed(kAi, !sections_[kAi].collapsed, true); });
	c.add("explorer.section.outline", "Explorer: Toggle Outline Section", "", [this] {
		set_collapsed(kOutline, !sections_[kOutline].collapsed, true);
	});
	c.add("explorer.ai_search", "Places: Include in Search", "", [this] {
		set_searched(1, !app_.workspace().searched(Workspace::Scope::Claude));
	});
	c.add("explorer.files_search", "File Explorer: Include in Search", "", [this] {
		set_searched(0, !app_.workspace().searched(Workspace::Scope::Folders));
	});

	// PLACES: the place right-clicked
	auto project = [this]() -> const Sessions::WorkingProject* {
		const auto& list = app_.sessions().working_projects();
		return ai_target_ >= 0 && static_cast<size_t>(ai_target_) < list.size() ? &list[static_cast<size_t>(ai_target_)] : nullptr;
	};
	c.add("explorer.ai_terminal", "Places: Open in Terminal", "", [this, project] {
		if (const auto* p = project(); p && !p->root.empty()) app_.terminal().open(p->name, {}, p->root);
	});
	c.add("explorer.ai_reveal", "Places: Reveal", "", [project] {
		const auto* p = project();
		if (!p) return;
		const fs::path target = p->root.empty() ? (p->outside.empty() ? fs::path() : p->outside.front()) : p->root;
		if (target.empty()) return;
#ifdef __APPLE__
		std::vector<std::string> argv = { "open", "-R", files::generic(target) };
#elif defined(_WIN32)
		std::vector<std::string> argv = { "explorer", "/select," + target.string() };
#else
		std::vector<std::string> argv = { "xdg-open", files::generic(target.parent_path()) };
#endif
		run_async([argv] { Process::run(argv, {}); });
	});
	c.add("explorer.ai_diff", "Places: Diff All", "", [this, project] {
		if (const auto* p = project(); p && !p->root.empty()) app_.sessions().diff_project(*p);
	});
	c.add("explorer.ai_keep", "Places: Keep in Workspace", "", [this, project] {
		if (const auto* p = project(); p && !p->root.empty()) app_.sessions().keep_project(*p);
	});
	// tests and screenshots (EDITOR_RUN): a SESSION PLACES row clicked; "all" the scope back
	for (size_t i = 0; i < 9; ++i) {
		c.add(std::format("explorer.places.select.{}", i + 1), "", "", [this, i] {
			static RowBinding b;
			b = { this, i, {} };
			on_place_clicked(R_INVALID_ID, &b);
		});
	}
	c.add("explorer.places.select.all", "", "", [this] {
		static RowBinding b;
		b = { this, kAllPlaces, {} };
		on_place_clicked(R_INVALID_ID, &b);
	});
	c.add("explorer.ai_forget", "Places: Forget Place", "", [this, project] {
		const auto* p = project();
		if (!p || p->root.empty()) return;
		const auto& roots = app_.workspace().roots().list();
		for (size_t i = 0; i < roots.size(); ++i) {
			if (files::same_path(roots[i].path, p->root)) {
				if (roots.size() < 2) break;
				const size_t at = i;
				post_ui([this, at] { app_.workspace().remove_folder(at); });
				return;
			}
		}
		app_.status("This place is not one of the workspace's folders (its session's own place).");
	});
	c.add("explorer.ai_remove_worktree", "Places: Remove Worktree...", "", [this, project] {
		if (const auto* p = project(); p && p->worktree) app_.sessions().remove_worktree(*p);
	});
}

// ---------------------------------------------------------------------------
//  Sections
// ---------------------------------------------------------------------------

void Explorer::build_sections() {
	splitter_ = app_.widget("explorer.sections");
	strip_ = app_.widget("explorer.strip");
	for (SectionUi& s : sections_) {
		s.pane = app_.widget(std::format("sec.{}", s.id).c_str());
		s.head = app_.widget(std::format("sec.{}.bar", s.id).c_str());
		s.strip_head = app_.widget(std::format("sec.{}.strip", s.id).c_str());
	}
	// a section's "Search" checkboxes (its header, its strip row) switch its scope
	for (SectionUi& s : sections_) {
		if (s.scope < 0) continue;
		s.search = app_.widget(std::format("sec.{}.search", s.id).c_str());
		s.strip_search = app_.widget(std::format("sec.{}.search2", s.id).c_str());
		for (Rid box : { s.search, s.strip_search }) {
			if (box == R_INVALID_ID) continue;
			Rwidget_set_user_handle(box, &s);
			Rcheckbox_set_changed_callback(box, [](Rid box_id, int checked, void* user_data) {
				auto* self = static_cast<Explorer*>(user_data);
				const auto* section = static_cast<const SectionUi*>(Rwidget_get_user_handle(box_id));
				if (section) self->set_searched(section->scope, checked != 0);
			}, this);
		}
	}
	// a right click on a header: hide it, show a hidden one, Settings › Sidebar
	for (const SectionUi& s : sections_) {
		bind_header(s.head, s.id);
		bind_header(s.strip_head, s.id);
	}
	team_pane_ = app_.widget("sec.team");
	bind_header(team_pane_, sidebar::kTeam);
	hidden_row_ = app_.widget("sidebar.hidden");
	hidden_label_ = app_.widget("sidebar.hidden.label");
	auto& c = app_.commands();
	c.add("sidebar.settings", "Sidebar: Panels... (show, hide, reorder)", "", [this] { app_.layout().open_settings(SettingsModal::kSidebarSection); });
	c.add("sidebar.reset", "Sidebar: Reset Panels to Default", "", [this] { reset_layout(); });
	c.add("sidebar.hidden_menu", "Sidebar: Show a Hidden Panel...", "", [this] {
		float x = 0, y = 0, w = 0, h = 0;
		const Rid at = app_.widget("sidebar.hidden.button");
		if (at != R_INVALID_ID && Rwidget_get_visibility(hidden_row_) == R_VISIBLE) Rwidget_get_rect(at, &x, &y, &w, &h);
		else Rwidget_get_rect(splitter_, &x, &y, &w, &h);
		open_panel_menu({}, x + 8.0f, y + h);
	});
	// AI SESSIONS starts closed until a session works somewhere (SESSION PLACES shows once there are two)
	sections_[kAi].collapsed = true;
	update_headers();
}

void Explorer::set_collapsed(Section section, bool collapsed, bool by_user) {
	SectionUi& s = sections_[section];
	if (by_user) s.touched = true;
	if (s.collapsed == collapsed) return;
	s.collapsed = collapsed;
	update_headers();
	if (by_user && app_.workspace().has_folder()) app_.session().save_tabs(app_.workspace().tabs_key());
}

// Opening a pane: once the splitter was dragged its weights are heights in logical units,
// and a reopened pane would keep its old small weight (almost no height, headers piled up).
// So every visible pane gets its current height as weight, and the opening one the average.
void Explorer::open_pane_fairly(Rid pane) {
	if (splitter_ == R_INVALID_ID || pane == R_INVALID_ID || Rwidget_get_visibility(pane) == R_VISIBLE) return;
	float total = 0.0f;
	int open = 0;
	for (int i = 0; i < Rwidget_get_child_count(splitter_); ++i) {
		const Rid child = Rwidget_get_child(splitter_, i);
		if (child == pane || Rwidget_get_visibility(child) != R_VISIBLE) continue;
		float x = 0, y = 0, w = 0, h = 0;
		Rwidget_get_rect(child, &x, &y, &w, &h);
		if (h <= 1.0f) continue;
		Rslot_set_fill(child, h);
		total += h;
		++open;
	}
	Rslot_set_fill(pane, open > 0 ? std::max(120.0f, total / static_cast<float>(open + 1)) : 1.0f);
}

// No open section may be squeezed to (almost) nothing — its header would land on the next
// one. The splitter's weights become heights in logical units once dragged, so whenever an
// open pane is under 40 units (just opened, or kept a stale small weight), every open pane
// gets its height as weight and the squeezed ones a fair default. Checked again once laid out.
void Explorer::balance_panes() {
	if (splitter_ == R_INVALID_ID || Rwidget_get_visibility(splitter_) != R_VISIBLE) return;
	struct Pane {
		Rid id;
		float h;
	};
	std::vector<Pane> open;
	bool squeezed = false, laid_out = false;
	for (int i = 0; i < Rwidget_get_child_count(splitter_); ++i) {
		const Rid child = Rwidget_get_child(splitter_, i);
		if (Rwidget_get_visibility(child) != R_VISIBLE) continue;
		float x = 0, y = 0, w = 0, h = 0;
		Rwidget_get_rect(child, &x, &y, &w, &h);
		open.push_back({ child, h });
		squeezed = squeezed || h < 40.0f;
		laid_out = laid_out || h > 1.0f;
	}
	if (!squeezed || open.empty()) return;
	float total = 0.0f;
	int sized = 0;
	for (const Pane& p : open) {
		if (p.h >= 40.0f) {
			total += p.h;
			++sized;
		}
	}
	const float fair = sized > 0 ? std::max(140.0f, total / static_cast<float>(sized + 1)) : 200.0f;
	for (const Pane& p : open) Rslot_set_fill(p.id, p.h >= 40.0f ? p.h : fair);
	// not laid out yet (first frame, or just shown): look again after the next layout
	if (!laid_out && !balance_pending_) {
		balance_pending_ = true;
		post_ui([this] {
			balance_pending_ = false;
			balance_panes();
		});
	}
}

void Explorer::update_headers() {
	const bool ai_enabled = app_.config().claude_show_in_explorer;
	sections_[kFiles].count = std::to_string(app_.workspace().files().size());
	sections_[kPlaces].count = std::to_string(places_count_);
	sections_[kAi].count = std::to_string(sessions_count_);
	sections_[kOutline].count.clear();
	bool any_open = false;
	for (int i = 0; i < kSections; ++i) {
		SectionUi& s = sections_[static_cast<size_t>(i)];
		if (i == kPlaces) {
			// SESSION PLACES: a group at the top of the FILE EXPLORER (not a panel of its own), with
			// two places or more (one is the tree itself); collapsed, its header alone
			const bool shown = ai_enabled && places_count_ >= 2;
			set_visible(s.pane, shown);
			set_visible(app_.widget("places.scroll"), shown && !s.collapsed);
			set_text(app_.widget("sec.places.label"), std::format("{}  {}", s.collapsed ? "\xE2\x96\xB8" : "\xE2\x96\xBE", s.title));
			const Rid label = app_.widget("sec.places.count");
			set_text(label, s.count);
			if (label != R_INVALID_ID) set_visible(Rwidget_get_parent(label), !s.count.empty());
			continue;
		}
		const bool hidden = (i == kAi && !ai_enabled) || layout_.is_hidden(s.id);
		const bool open = !hidden && !s.collapsed;
		any_open = any_open || open;
		set_visible(s.pane, open);
		set_visible(s.strip_head, !hidden && s.collapsed);
		set_text(app_.widget(std::format("sec.{}.label", s.id).c_str()), std::format("\xE2\x96\xBE  {}", s.title));  // ▾
		set_text(app_.widget(std::format("sec.{}.label2", s.id).c_str()), std::format("\xE2\x96\xB8  {}", s.title)); // ▸
		// the count as a pill (none when empty)
		for (const char* suffix : { "count", "count2" }) {
			const Rid label = app_.widget(std::format("sec.{}.{}", s.id, suffix).c_str());
			set_text(label, s.count);
			if (label != R_INVALID_ID) set_visible(Rwidget_get_parent(label), !s.count.empty());
		}
	}
	for (ExtraSection& x : extras_) {
		const bool off = layout_.is_hidden(x.id);
		any_open = any_open || (!off && !x.collapsed);
		set_visible(x.pane, !off && !x.collapsed);
		set_visible(x.strip_head, !off && x.collapsed);
		set_text(x.label, std::format("\xE2\x96\xBE  {}", x.title));
		set_text(x.label2, std::format("\xE2\x96\xB8  {}", x.title));
		set_text(x.count_label, x.count);
		set_text(x.count_label2, x.count);
		if (x.count_label != R_INVALID_ID) set_visible(Rwidget_get_parent(x.count_label), !x.count.empty());
		if (x.count_label2 != R_INVALID_ID) set_visible(Rwidget_get_parent(x.count_label2), !x.count.empty());
	}
	// TEAM & AGENTS: open, or hidden by the user
	const bool team = !layout_.is_hidden(sidebar::kTeam);
	set_visible(team_pane_, team);
	any_open = any_open || team;
	// the panels the user hid: "+ Panels… (n hidden)" brings them back
	size_t hidden_count = 0;
	for (const std::string& id : panel_ids()) hidden_count += layout_.is_hidden(id) ? 1 : 0;
	set_visible(hidden_row_, hidden_count > 0);
	set_text(hidden_label_, std::format("+  Panels\xE2\x80\xA6  ({} hidden)", hidden_count));
	// every section collapsed: the strip of headers is all there is
	set_visible(splitter_, any_open);
	balance_panes();
	for (const SectionUi& s : sections_) {
		if (s.scope < 0) continue;
		const int on = app_.workspace().searched(static_cast<Workspace::Scope>(s.scope)) ? R_TRUE : R_FALSE;
		for (Rid box : { s.search, s.strip_search }) {
			if (box != R_INVALID_ID && Rcheckbox_is_checked(box) != on) Rcheckbox_set_checked(box, on);
		}
	}
}

// ---------------------------------------------------------------------------
//  The search scope (workspace/search_scope)
// ---------------------------------------------------------------------------

void Explorer::scope_look(TreeRow& row) const {
	const scope::SearchScope& sc = app_.workspace().search_scope();
	if (!row.is_dir || row.kind < 0 || !app_.workspace().has_folder()) {
		row.check = -1;
		row.dim = false;
		row.pill.clear();
		return;
	}
	const scope::State st = sc.state(row.key);
	row.check = st == scope::State::In ? 1 : st == scope::State::Partial ? 2 : 0;
	row.dim = st == scope::State::Out;
	row.pill = st == scope::State::Out ? "excluded" : std::string();
}

std::vector<std::string> Explorer::selected_folders() const {
	std::vector<std::string> folders;
	for (const TreeRow* r : files_->selection()) {
		if (r->kind < 0) continue; // a Claude project's row
		if (r->is_dir) folders.push_back(r->key);
		else if (const std::string parent = parent_of(r->key); !parent.empty()) folders.push_back(parent);
	}
	return scope::selection_targets(std::move(folders));
}

void Explorer::scope_op(ScopeOp op, std::vector<std::string> folders) {
	Workspace& ws = app_.workspace();
	if (!ws.has_folder()) return;
	if (op != ScopeOp::IncludeAll && folders.empty()) {
		app_.status("Select one or more folders in the File Explorer first.");
		return;
	}
	scope::SearchScope next = ws.search_scope();
	switch (op) {
	case ScopeOp::Toggle: next.toggle(folders); break;
	case ScopeOp::Include: next.include(folders); break;
	case ScopeOp::Exclude: next.exclude(folders); break;
	case ScopeOp::Only: next.only(folders); break;
	case ScopeOp::IncludeAll: next.reset(); break;
	}
	ws.set_search_scope(std::move(next));
}

void Explorer::scope_changed() {
	if (files_) files_->update_rows([this](TreeRow& row) { scope_look(row); });
	const Workspace& ws = app_.workspace();
	const std::vector<std::string> tops = ws.top_folders();
	const scope::SearchScope& sc = ws.search_scope();
	set_visible(scope_box_, ws.has_folder() && (sc.active() || tops.size() > 1));
	set_visible(scope_all_, sc.active());
	set_text(scope_label_, sc.active() ? std::format("{} of {} folders in scope", sc.count_in(tops), tops.size())
									   : std::format("All {} folders in scope", tops.size()));
	update_headers();
}

void Explorer::set_searched(int scope, bool included) {
	Workspace& ws = app_.workspace();
	const auto which = static_cast<Workspace::Scope>(scope);
	if (ws.searched(which) == included) return;
	ws.set_searched(which, included);
	if (ws.has_folder()) app_.session().save_tabs(ws.tabs_key());
	update_headers();
	const std::string message = ws.searches_anything()
		? std::format("{} {} search.", sections_[static_cast<size_t>(scope == 0 ? kFiles : kPlaces)].title, included ? "is in" : "is out of")
		: std::string(Workspace::kNothingSearched);
	app_.status("{}", message);
}

Explorer::ExtraSection* Explorer::extra(const std::string& id) {
	for (ExtraSection& x : extras_) {
		if (x.id == id) return &x;
	}
	return nullptr;
}

void Explorer::add_section(const std::string& id, const std::string& title, Rid content, const std::string& toggle_command, Rid header_extra) {
	if (splitter_ == R_INVALID_ID || strip_ == R_INVALID_ID || extra(id)) return;
	auto escape = [](const std::string& text) {
		std::string out;
		for (char c : text) {
			if (c == '&') out += "&amp;";
			else if (c == '<') out += "&lt;";
			else if (c == '>') out += "&gt;";
			else if (c == '"') out += "&quot;";
			else out += c;
		}
		return out;
	};
	const std::string command = escape(toggle_command);
	const std::string pane_xml = std::format(
		R"(<VBox Slot.Fill="2">
			<HBox Spacing="4" Slot.Padding="6,6,10,2">
				<Button Style="Flat" OnClicked="{}" Slot.Fill="1" Tooltip="Collapse / expand"><Label Name="x.label" Class="section"/></Button>
				<Border Class="chip" Padding="6,0" Slot.VAlign="Center"><Label Name="x.count" Class="muted" FontSize="10"/></Border>
			</HBox>
		</VBox>)", command);
	const std::string strip_xml = std::format(
		R"(<HBox Spacing="4" Slot.Padding="6,1,10,1" Visibility="Collapsed">
			<Button Style="Flat" OnClicked="{}" Slot.Fill="1" Tooltip="Expand"><Label Name="x.label" Class="section"/></Button>
			<Border Class="chip" Padding="6,0" Slot.VAlign="Center"><Label Name="x.count" Class="muted" FontSize="10"/></Border>
		</HBox>)", command);
	ExtraSection x;
	x.id = id;
	x.title = title;
	x.pane = Rwidget_create_from_xml(pane_xml.c_str(), pane_xml.size());
	x.strip_head = Rwidget_create_from_xml(strip_xml.c_str(), strip_xml.size());
	if (x.pane == R_INVALID_ID || x.strip_head == R_INVALID_ID) return;
	x.label = Rwidget_find(x.pane, "x.label");
	x.count_label = Rwidget_find(x.pane, "x.count");
	x.label2 = Rwidget_find(x.strip_head, "x.label");
	x.count_label2 = Rwidget_find(x.strip_head, "x.count");
	if (header_extra != R_INVALID_ID) {
		// the header row: the toggle button's parent
		if (const Rid head = Rwidget_get_parent(Rwidget_get_parent(x.label)); head != R_INVALID_ID) {
			Rwidget_add_child(head, header_extra);
			Rslot_set_auto(header_extra);
			Rslot_set_valign(header_extra, R_VALIGN_CENTER);
		}
	}
	Rwidget_add_child(x.pane, content);
	Rslot_set_fill(content, 1.0f);
	Rwidget_set_clipping(x.pane, R_TRUE); // its rows stay inside its height (as the XML's sections: Clip)
	// above OUTLINE / SYMBOLS, after the other panels
	const int outline_index = [&] {
		for (int i = 0; i < Rwidget_get_child_count(splitter_); ++i) {
			if (Rwidget_get_child(splitter_, i) == sections_[kOutline].pane) return i;
		}
		return Rwidget_get_child_count(splitter_);
	}();
	Rwidget_insert_child(splitter_, x.pane, outline_index);
	// a slot belongs to the parent: the XML's Slot.Fill of a pane made on its own is not kept,
	// and a splitter pane of weight 0 gets no height (its header then lands on the next one)
	Rslot_set_fill(x.pane, 2.0f);
	// hidden until update_headers opens it: it then gets a fair share like any reopened pane
	set_visible(x.pane, false);
	const int strip_index = [&] {
		for (int i = 0; i < Rwidget_get_child_count(strip_); ++i) {
			if (Rwidget_get_child(strip_, i) == sections_[kOutline].strip_head) return i;
		}
		return Rwidget_get_child_count(strip_);
	}();
	Rwidget_insert_child(strip_, x.strip_head, strip_index);
	Rslot_set_auto(x.strip_head); // its own height (a fill of 0 left it none: the collapsed panel's header vanished)
	bind_header(Rwidget_get_parent(Rwidget_get_parent(x.label)), id); // the header row (its button's parent)
	bind_header(x.strip_head, id);
	extras_.push_back(std::move(x));
	arrange_panes(); // where the user put it
	update_headers();
}

void Explorer::remove_section(const std::string& id) {
	for (auto it = extras_.begin(); it != extras_.end(); ++it) {
		if (it->id != id) continue;
		if (Rwidget_is_valid(it->pane)) Rwidget_destroy(it->pane);
		if (Rwidget_is_valid(it->strip_head)) Rwidget_destroy(it->strip_head);
		extras_.erase(it);
		update_headers();
		return;
	}
}

void Explorer::set_section_count(const std::string& id, const std::string& count) {
	if (ExtraSection* x = extra(id); x && x->count != count) {
		x->count = count;
		set_text(x->count_label, count);
		set_text(x->count_label2, count);
		if (x->count_label != R_INVALID_ID) set_visible(Rwidget_get_parent(x->count_label), !count.empty());
		if (x->count_label2 != R_INVALID_ID) set_visible(Rwidget_get_parent(x->count_label2), !count.empty());
	}
}

void Explorer::set_section_collapsed(const std::string& id, bool collapsed) {
	if (ExtraSection* x = extra(id); x && x->collapsed != collapsed) {
		x->collapsed = collapsed;
		update_headers();
	}
}

const Explorer::ExtraSection* Explorer::extra(const std::string& id) const {
	for (const ExtraSection& x : extras_) {
		if (x.id == id) return &x;
	}
	return nullptr;
}

bool Explorer::section_collapsed(const std::string& id) const {
	for (const ExtraSection& x : extras_) {
		if (x.id == id) return x.collapsed;
	}
	return true;
}

std::string Explorer::sections_state() const {
	std::string out;
	for (const SectionUi& s : sections_) {
		float x = 0, y = 0, w = 0, h = 0;
		if (s.pane != R_INVALID_ID) Rwidget_get_rect(s.pane, &x, &y, &w, &h);
		if (!out.empty()) out += ';';
		out += std::format("{},{},{}", s.collapsed ? 1 : 0, s.touched ? 1 : 0, static_cast<int>(h));
	}
	return out;
}

void Explorer::apply_sections_state(std::string_view state) {
	size_t i = 0;
	while (!state.empty() && i < sections_.size()) {
		const size_t semi = state.find(';');
		const std::string part(state.substr(0, semi));
		state = semi == std::string_view::npos ? std::string_view() : state.substr(semi + 1);
		int collapsed = 0, touched = 0, height = 0;
		if (std::sscanf(part.c_str(), "%d,%d,%d", &collapsed, &touched, &height) >= 2) {
			SectionUi& s = sections_[i];
			s.collapsed = collapsed != 0;
			s.touched = touched != 0;
			if (i == kPlaces) {
				// SESSION PLACES, a group inside FILE EXPLORER (the PLACES panel before): open unless
				// the user closed it; never a splitter weight (it would take the tree's height)
				s.collapsed = s.collapsed && s.touched;
				++i;
				continue;
			}
			// the splitter's weights are pane sizes in logical units once it was dragged: the same here
			if (height > 20 && s.pane != R_INVALID_ID) Rslot_set_fill(s.pane, static_cast<float>(height));
		}
		++i;
	}
	update_headers();
}

// ---------------------------------------------------------------------------
//  The sidebar's layout (Settings › Sidebar)
// ---------------------------------------------------------------------------

std::vector<std::string> Explorer::panel_ids() const {
	std::vector<std::string> externals;
	for (const ExtraSection& x : extras_) {
		if (x.id != sidebar::kLive) externals.push_back(x.id);
	}
	std::vector<std::string> ids = sidebar::default_order(externals);
	// LIVE AGENTS is there only with its panel on ([claude] integration_panel)
	if (!extra(sidebar::kLive)) std::erase(ids, std::string(sidebar::kLive));
	return ids;
}

std::string Explorer::panel_title(const std::string& id) const {
	if (const sidebar::PanelInfo* p = sidebar::builtin(id)) return p->title;
	if (id.starts_with("panel.")) {
		const std::string own = id.substr(6);
		for (const PanelConfig& p : app_.config().panels) {
			if (p.id == own) return p.title.empty() ? p.id : p.title;
		}
		return own;
	}
	return id;
}

bool Explorer::panel_shown(std::string_view id) const {
	if (layout_.is_hidden(id)) return false;
	return id != sidebar::kLive || extra(sidebar::kLive) != nullptr;
}

void Explorer::bind_header(Rid widget, const std::string& id) {
	if (widget == R_INVALID_ID) return;
	header_bindings_.push_back({ this, id });
	Rwidget_set_event_callback(widget, &Explorer::on_header_event, &header_bindings_.back());
}

int Explorer::on_header_event(Rid, const REvent* event, void* user_data) {
	if (event->type != R_EVENT_MOUSE_DOWN || event->button != R_MOUSE_RIGHT) return R_FALSE;
	const auto* b = static_cast<const HeaderBinding*>(user_data);
	Explorer* self = b->self;
	const std::string id = b->id;
	const float x = event->x, y = event->y;
	post_ui([self, id, x, y] { self->open_panel_menu(id, x, y); });
	return R_TRUE;
}

// a header's menu: hide this panel; the hidden ones to show again; Settings › Sidebar
void Explorer::open_panel_menu(const std::string& id, float x, float y) {
	if (panel_menu_ != R_INVALID_ID) Rwidget_destroy(panel_menu_);
	menu_bindings_.clear();
	panel_menu_ = Rwidget_create(R_WIDGET_MENU);
	auto item = [this](const std::string& text, const std::string& target, bool show) {
		const Rid it = Rmenu_add_item(panel_menu_, text.c_str());
		menu_bindings_.push_back({ this, (show ? "+" : "-") + target });
		Rmenu_item_set_clicked_callback(it, [](Rid, void* user_data) {
			const auto* b = static_cast<const HeaderBinding*>(user_data);
			Explorer* self = b->self;
			const std::string what = b->id;
			post_ui([self, what] { self->set_panel_hidden(what.substr(1), what.front() == '-'); });
		}, &menu_bindings_.back());
	};
	if (!id.empty()) item("Hide " + panel_title(id), id, false);
	bool any = false;
	for (const std::string& other : panel_ids()) {
		if (!layout_.is_hidden(other)) continue;
		if (!any && !id.empty()) Rmenu_add_separator(panel_menu_);
		any = true;
		item("Show " + panel_title(other), other, true);
	}
	if (!id.empty() || any) Rmenu_add_separator(panel_menu_);
	Rwidget_set_action(Rmenu_add_item(panel_menu_, "Panels\xE2\x80\xA6"), "sidebar.settings");
	Rmenu_open(panel_menu_, app_.window(), x, y);
}

// the panes in the user's order: the splitter's and the strip's children moved (their slots,
// weights included, belong to them and move along)
void Explorer::arrange_panes() {
	if (splitter_ == R_INVALID_ID || strip_ == R_INVALID_ID) return;
	int pane_at = 0, strip_at = 0;
	for (const std::string& id : layout_.arrange(panel_ids())) {
		Rid pane = R_INVALID_ID, head = R_INVALID_ID;
		if (id == sidebar::kTeam) pane = team_pane_;
		else if (const ExtraSection* x = extra(id)) {
			pane = x->pane;
			head = x->strip_head;
		} else {
			for (const SectionUi& s : sections_) {
				if (s.id == id) {
					pane = s.pane;
					head = s.strip_head;
				}
			}
		}
		if (pane != R_INVALID_ID) {
			if (Rwidget_get_child(splitter_, pane_at) != pane) Rwidget_insert_child(splitter_, pane, pane_at);
			++pane_at;
		}
		if (head != R_INVALID_ID) {
			if (Rwidget_get_child(strip_, strip_at) != head) Rwidget_insert_child(strip_, head, strip_at);
			++strip_at;
		}
	}
}

void Explorer::apply_layout() {
	const Config& c = app_.config();
	sidebar::Layout next = sidebar::normalized(c.sidebar_order, c.sidebar_hidden);
	const sidebar::Layout before = layout_;
	const bool first = !layout_applied_;
	layout_applied_ = true;
	layout_ = std::move(next);
	arrange_panes();
	update_headers();
	// what a panel shown again needs (its lists built), what a hidden one stops (its watch)
	if (!first) {
		for (const std::string& id : panel_ids()) {
			const bool was = !before.is_hidden(id), now = !layout_.is_hidden(id);
			if (was != now) panel_visibility_changed(id, now);
		}
	}
	if (on_layout_changed) on_layout_changed();
}

void Explorer::panel_visibility_changed(const std::string& id, bool shown) {
	if (id == sidebar::kFiles) {
		if (shown) rebuild(); // (its SESSION PLACES too: rebuild refreshes them)
	} else if (id == sidebar::kAi) {
		if (shown) refresh_claude();
	} else if (id == sidebar::kTeam) {
		if (shown) app_.team().refresh_strip();
	} else if (id == sidebar::kOutline) {
		if (shown) app_.outline().rebuild_mini();
	} else if (id == sidebar::kWorkspaces) {
		if (shown) app_.workspaces().rebuild_rows();
	} else {
		app_.panels().set_active(id, shown); // LIVE AGENTS, an external panel: its file watched or not
	}
}

void Explorer::commit_layout(sidebar::Layout next) {
	Config& c = app_.config();
	c.sidebar_order = next.order;
	c.sidebar_hidden = next.hidden;
	// the user's editor.toml (comments and other keys kept)
	const fs::path path = Config::user_file();
	Config::write_default(c);
	std::string text;
	files::read(path, text);
	text = toml_edit::set(std::move(text), "sidebar", "order", toml_edit::string_array(next.order));
	text = toml_edit::set(std::move(text), "sidebar", "hidden", toml_edit::string_array(next.hidden));
	files::write(path, text);
	apply_layout();
}

void Explorer::set_panel_hidden(const std::string& id, bool hidden) {
	sidebar::Layout next = layout_;
	if (!next.set_hidden(id, hidden)) return;
	commit_layout(std::move(next));
	if (hidden) app_.status("{} hidden \xE2\x80\x94 right-click a panel's header, or Settings \xE2\x80\xBA Sidebar, to show it again.", panel_title(id));
	else app_.layout().show_explorer(true);
}

void Explorer::move_panel(const std::string& id, size_t to) {
	sidebar::Layout next = layout_;
	if (next.move(panel_ids(), id, to)) commit_layout(std::move(next));
}

void Explorer::reset_layout() {
	if (layout_.is_default()) return;
	commit_layout({});
	app_.status("Sidebar: the default panels, in the default order.");
}

// ---------------------------------------------------------------------------
//  Trees
// ---------------------------------------------------------------------------

void Explorer::rebuild() {
	profile::Scope time("explorer.rebuild");
	Workspace& ws = app_.workspace();
	set_text(root_label_, ws.display_name());
	set_text(branch_label_, app_.git().branch());
	// FILE EXPLORER hidden: no tree (built when it shows again)
	if (panel_shown(sidebar::kFiles)) {
		files_source_->index();
		// several roots: each one starts open
		std::vector<std::string> open;
		if (ws.roots().multi() && filter_text_.empty()) {
			for (const WorkspaceRoot& r : ws.roots().list()) open.push_back(r.name);
		}
		profile::Scope t("explorer.tree");
		files_->rebuild(open);
		mark_active(); // the open file's folders in the accent (its path is known once the workspace is)
	}
	scope_changed(); // "N of M folders in scope" (the top folders may have changed)
	profile::Scope t("explorer.refresh_claude");
	refresh_claude();
}

void Explorer::refresh_claude() {
	refresh_places();
	refresh_sessions();
	// a session started working somewhere: the sections open, unless the user closed them (closed while empty)
	if (!sections_[kAi].touched) sections_[kAi].collapsed = sessions_count_ == 0;
	// a Claude session's workspace: what it touched on top, its places' full tree closed below
	// (one click away); an ordinary folder keeps its tree open
	const bool session = !app_.sessions().context_session().empty();
	SectionUi& tree = sections_[kFiles];
	if (!tree.touched && session != tree.session_default) {
		tree.session_default = session;
		tree.collapsed = session;
	}
	update_headers();
}

namespace {
std::string escape_xml(std::string_view text) {
	std::string out;
	for (char c : text) {
		if (c == '&') out += "&amp;";
		else if (c == '<') out += "&lt;";
		else if (c == '>') out += "&gt;";
		else if (c == '"') out += "&quot;";
		else out += c;
	}
	return out;
}
} // namespace

// PLACES: one row per checkout / worktree, named by its branch; "<repo> · worktree · vs base" under
// it; counts and "x/y reviewed" on the right; the selected one (shown in Changes) highlighted
void Explorer::refresh_places() {
	if (places_list_ == R_INVALID_ID || !panel_shown(sidebar::kFiles)) return;
	Rwidget_clear_children(places_list_);
	place_bindings_.clear();
	file_bindings_.clear();
	const auto& projects = app_.sessions().working_projects();
	places_count_ = projects.size();
	touched_count_ = 0;
	for (const auto& p : projects) touched_count_ += p.files.size();
	// the room of a row's second line: the list's width less the dot, the counts column and padding
	float lx = 0, ly = 0, lw = 0, lh = 0;
	Rwidget_get_rect(places_list_, &lx, &ly, &lw, &lh);
	places_width_ = lw;
	{
		float sx = 0, sy = 0, sh = 0;
		Rwidget_get_rect(splitter_, &sx, &sy, &places_outer_width_, &sh);
	}
	auto measure10 = [](std::string_view text) {
		float w = 0, h = 0;
		Rfont_measure_text(Rfont_get_default(), 10.0f, std::string(text).c_str(), &w, &h);
		return w;
	};
	const float detail_width = lw > 0 ? std::max(60.0f, lw - 16.0f - measure10("0/00 reviewed") - 40.0f) : 220.0f;
	const fs::path& selected = app_.sessions().selected_place();
	const bool outside_selected = app_.sessions().selected_outside();
	// the first row: everything (the session's folder), the tree's default
	if (places_count_ >= 2) {
		int added = 0, removed = 0;
		for (const auto& p : projects) {
			added += p.added;
			removed += p.removed;
		}
		const bool all_active = selected.empty() && !outside_selected;
		const std::string xml = std::format(
			R"(<Button Style="Flat" Class="{}" Tooltip="Every place: the tree, Changes, quick open and search over all of them, the search scope as it was"><HBox Spacing="6" Slot.Padding="2,2">
				<Label Class="dim" FontSize="11" Slot.VAlign="Center" MinWidth="10">◉</Label>
				<Label FontSize="12" Wrap="false" Slot.Fill="1" Slot.VAlign="Center">All places</Label>
				<Label Class="dim" FontSize="10" Slot.VAlign="Center">+{} −{}</Label>
			</HBox></Button>)",
			all_active ? "active" : "", added, removed);
		if (const Rid row = Rwidget_create_from_xml(xml.c_str(), xml.size()); row != R_INVALID_ID) {
			Rwidget_add_child(places_list_, row);
			place_bindings_.push_back({ this, kAllPlaces, {} });
			Rbutton_set_clicked_callback(row, &Explorer::on_place_clicked, &place_bindings_.back());
		}
	}
	for (size_t i = 0; i < projects.size(); ++i) {
		const auto& p = projects[i];
		const bool outside = p.root.empty();
		session::PlaceLabel label = outside ? session::PlaceLabel{ "Outside git", std::format("{} file{} outside any repository", p.outside.size(), p.outside.size() == 1 ? "" : "s"), false }
			: session::place_label(p.branch, p.head, p.repo, p.worktree, p.base_label, 30);
		// the second line fitted to the row: the base is never cut, the repository's name shrinks first
		if (!outside) label.detail = session::fit_place_detail(p.repo, p.worktree, p.base_label, detail_width, measure10);
		// the first line (branch + "principal" chip) must leave room for the counts column on the right
		if (!outside && lw > 0) {
			auto measure = [](float size, std::string_view text) {
				float w = 0, h = 0;
				Rfont_measure_text(Rfont_get_default(), size, std::string(text).c_str(), &w, &h);
				return w;
			};
			const std::string counts_text = std::format("+{} \xE2\x88\x92{}", p.added, p.removed);
			const std::string reviewed_text = std::format("{}/{} reviewed", p.reviewed, p.listed);
			const float right = std::max(measure(10.0f, counts_text), measure(10.0f, reviewed_text));
			const float chip = label.main_checkout ? measure(9.0f, "principal") + 16.0f : 0.0f;
			const float room = std::max(40.0f, lw - 16.0f - 18.0f - right - 14.0f - chip);
			for (size_t chars = label.title.size(); chars > 6 && measure(12.0f, label.title) > room; --chars) {
				label.title = session::middle_ellipsis(p.branch.empty() ? label.title : p.branch, chars);
			}
		}
		const bool active = outside ? outside_selected : (!outside_selected && !selected.empty() && files::same_path(selected, p.root));
		// a session busy in it: a dot (working), a diamond (waiting for you)
		std::string dot;
		const char* dot_class = "dim";
		if (p.status == session::Status::Working) {
			dot = "\xE2\x97\x8F";
			dot_class = "t-cyan";
		} else if (p.status == session::Status::Waiting) {
			dot = "\xE2\x97\x86";
			dot_class = "t-amber";
		}
		const std::string counts = outside ? std::string() : std::format("+{} \xE2\x88\x92{}", p.added, p.removed);
		const std::string reviewed = outside ? std::string() : std::format("{}/{} reviewed", p.reviewed, p.listed);
		const std::string tip = outside ? std::string("Files the sessions edited outside any git repository")
			: files::generic(p.root) + "\nclick: show it in Changes · right click: more";
		const std::string xml = std::format(
			R"(<Button Style="Flat" Class="{}" Tooltip="{}"><HBox Spacing="6" Slot.Padding="2,2">
				<Label Class="{}" FontSize="11" Slot.VAlign="Center" MinWidth="10">{}</Label>
				<VBox Slot.Fill="1" Spacing="0">
					<HBox Spacing="6">
						<Label FontSize="12" Slot.VAlign="Center">{}</Label>
						<Border Class="chip-cyan" Padding="5,0" Slot.VAlign="Center" Visibility="{}"><Label Class="t-cyan" FontSize="9">principal</Label></Border>
					</HBox>
					<Label Class="dim" FontSize="10">{}</Label>
				</VBox>
				<VBox Spacing="0" Slot.VAlign="Center">
					<Label Class="dim" FontSize="10" Slot.HAlign="Right">{}</Label>
					<Label Class="dim" FontSize="10" Slot.HAlign="Right">{}</Label>
				</VBox>
			</HBox></Button>)",
			active ? "active" : "", escape_xml(tip), dot_class, dot, escape_xml(label.title), !outside && label.main_checkout ? "Visible" : "Collapsed",
			escape_xml(label.detail), counts, reviewed);
		const Rid row = Rwidget_create_from_xml(xml.c_str(), xml.size());
		if (row == R_INVALID_ID) continue;
		Rwidget_add_child(places_list_, row);
		place_bindings_.push_back({ this, i, {} });
		Rbutton_set_clicked_callback(row, &Explorer::on_place_clicked, &place_bindings_.back());
		Rwidget_set_event_callback(row, &Explorer::on_place_event, &place_bindings_.back());
		// the files are in the session's AI CHANGES / GIT CHANGES: here, the places only
	}
	// a quarter of the section at most (the tree keeps the rest), never more than its rows: a
	// short section scrolls the places instead of pushing the tree out of it
	// (measured once laid out: the rows just made have no size yet)
	post_ui([this] { cap_places(); });
}

void Explorer::cap_places() {
	const Rid scroll = app_.widget("places.scroll");
	if (places_list_ == R_INVALID_ID || scroll == R_INVALID_ID) return;
	float dw = 0.0f, rows_h = 0.0f;
	Rwidget_get_desired_size(places_list_, &dw, &rows_h);
	if (rows_h <= 1.0f) rows_h = static_cast<float>(places_count_ + 1) * 44.0f; // not measured yet: about a row each
	// its rows, at most 45 % of the room it shares with the tree (the tree keeps the rest) and a row at
	// least: a short section scrolls the places, never pushes the tree out of it
	// (the room the tree and the places share: the tree's height and the places' own now)
	float x = 0.0f, y = 0.0f, w = 0.0f, tree_h = 0.0f, scroll_h = 0.0f;
	Rwidget_get_rect(app_.widget("explorer"), &x, &y, &w, &tree_h);
	Rwidget_get_rect(scroll, &x, &y, &w, &scroll_h);
	const float shared = tree_h + (Rwidget_get_visibility(scroll) == R_VISIBLE ? scroll_h : 0.0f);
	const float room = shared > 1.0f ? shared * 0.45f : 172.0f;
	const float h = std::round(std::min(rows_h + 2.0f, std::max(46.0f, room)));
	if (std::fabs(h - places_h_) < 1.0f) return;
	places_h_ = h;
	Rwidget_set_size(scroll, -1.0f, h);
}

void Explorer::on_touched_file_clicked(Rid, void* user_data) {
	auto* b = static_cast<RowBinding*>(user_data);
	Explorer* self = b->self;
	const size_t index = b->index;
	const std::string path = b->key;
	post_ui([self, index, path] {
		const auto& list = self->app_.sessions().working_projects();
		if (index < list.size()) self->app_.sessions().open_touched(list[index], path);
	});
}

void Explorer::refit() {
	// the sidebar's width, not a list's: a list's changes with its scroll bar, which a rebuild
	// shows or hides (a rebuild every frame, a busy CPU)
	float x = 0, y = 0, w = 0, h = 0;
	Rwidget_get_rect(splitter_, &x, &y, &w, &h);
	if (w <= 0) return;
	if (places_list_ != R_INVALID_ID && places_count_ > 0 && std::fabs(w - places_outer_width_) > 4.0f) refresh_places();
	if (places_count_ >= 2) cap_places(); // the section's height changed (the splitter dragged, the window)
	// AI SESSIONS: its lines fitted again when the sidebar's width changed
	if (sessions_list_ != R_INVALID_ID && std::fabs(w - sessions_outer_width_) > 4.0f) {
		sessions_outer_width_ = w;
		refresh_sessions();
	}
}

// AI SESSIONS: the sessions only (their places are under PLACES)
void Explorer::refresh_sessions() {
	if (sessions_list_ == R_INVALID_ID || !panel_shown(sidebar::kAi)) return;
	if (session::InlineRename::shared().active()) return; // a name being edited in a row: after it
	Rwidget_clear_children(sessions_list_);
	session_bindings_.clear();
	session_rows_.clear();
	busy_dots_.clear();
	const auto rows = app_.sessions().explorer_sessions();
	sessions_count_ = rows.size();
	for (size_t i = 0; i < rows.size(); ++i) {
		const auto& r = rows[i];
		const char* dot_class = !r.open ? "dim" : r.status == session::Status::Working ? "t-emerald" : r.status == session::Status::Waiting ? "t-amber" : "t-cyan";
		// the delegated / queued sessions' marks off the title ("⇶ Revi · ☰ Task q14 from Maestro (your
		// queue) — thread q14" reads "Revi · Task q14 from Maestro"): no raw symbol glyphs in the row
		const std::string clean = [&] {
			std::string t = r.title;
			for (const char* mark : { "\xE2\x87\xB6 ", "\xE2\x98\xB0 ", "\xE2\x89\xA1 " }) // ⇶ ☰ ≡
				for (size_t at; (at = t.find(mark)) != std::string::npos;) t.erase(at, std::strlen(mark));
			if (const size_t q = t.find(" (your queue)"); q != std::string::npos) t.erase(q);
			return t.empty() ? r.title : t;
		}();
		std::string title = clean;
		if (title.size() > 60) {
			size_t cut = 58;
			while (cut > 0 && (static_cast<unsigned char>(title[cut]) & 0xC0) == 0x80) --cut;
			title = title.substr(0, cut) + "\xE2\x80\xA6";
		}
		std::string state = !r.open ? "saved" : r.status == session::Status::Working ? "working" : r.status == session::Status::Waiting ? "needs you" : "open";
		// what it does now: its step and the agents it started (session/activity)
		if (!r.activity.empty()) {
			state = r.activity;
			dot_class = r.activity == "needs you" ? "t-amber" : "t-emerald";
		}
		// what Claude reported (set_status): its words too
		if (const auto* st = app_.sessions().session_status(r.key); st && !st->text.empty()) {
			state = r.activity.empty() ? session::middle_ellipsis(st->text, 48) : r.activity + " \xC2\xB7 " + session::middle_ellipsis(st->text, 36);
			if (r.activity.empty()) {
				if (st->state == "waiting") dot_class = "t-amber";
				else if (st->state == "error") dot_class = "t-red";
				else if (st->state == "done") dot_class = "t-cyan";
			}
		}
		// both lines fitted to the list's width with an ellipsis (a label alone just clips)
		{
			float lx = 0, ly = 0, lw = 0, lh = 0;
			Rwidget_get_rect(sessions_list_, &lx, &ly, &lw, &lh);
			sessions_width_ = lw;
			if (lw > 0.0f) {
				const float room = std::max(40.0f, lw - 12.0f - 6.0f - 4.0f - 16.0f);
				auto fit = [&](const std::string& text, float size) {
					const session::Measure measure = [size](std::string_view piece) {
						float pw = 0, ph = 0;
						// the labels' own font (Segoe UI on Windows): measured with another, the cut misses
						const Rid font = Rtheme_get_font() != R_INVALID_ID ? Rtheme_get_font() : Rfont_get_default();
						Rfont_measure_text(font, size, std::string(piece).c_str(), &pw, &ph);
						return pw;
					};
					return session::ellipsize_end(text, room, measure);
				};
				title = fit(clean, 12.0f);
				// under its name: "project · branch · what it does / when"
				state = fit(session::compact_step(app_.sessions().session_line(r.key, state)), 10.0f);
			}
		}
		// a session on a remote host: its badge (opening it connects there)
		const std::string badge = r.host.empty() ? std::string()
			: std::format(R"(<Border Class="chip-cyan" Padding="5,0" Slot.VAlign="Center"><Label Class="t-cyan" FontSize="9" Wrap="false">{}</Label></Border>)",
				escape_xml("\xE2\x87\x84 " + r.host));
		const std::string xml = std::format(
			R"(<Button Style="Flat" Tooltip="click: open the session · double-click / F2: rename · right click: more"><HBox Spacing="6" Slot.Padding="2,2">
				<Label Name="session.dot" Class="{}" FontSize="12" Slot.VAlign="Center">{}</Label>
				<VBox Slot.Fill="1" Spacing="0"><HBox Spacing="4"><Label Name="session.title" FontSize="12" Slot.Fill="1">{}</Label>{}</HBox><Label Class="dim" FontSize="10">{}</Label></VBox>
			</HBox></Button>)",
			dot_class, "\xE2\x97\x8F", escape_xml(title), badge, escape_xml(state));
		const Rid row = Rwidget_create_from_xml(xml.c_str(), xml.size());
		if (row == R_INVALID_ID) continue;
		Rwidget_add_child(sessions_list_, row);
		if (r.busy && r.activity != "needs you") busy_dots_.push_back(find_widget(row, "session.dot"));
		session_bindings_.push_back({ this, i, r.key });
		Rbutton_set_clicked_callback(row, &Explorer::on_session_clicked, &session_bindings_.back());
		Rwidget_set_event_callback(row, &Explorer::on_session_event, &session_bindings_.back());
		session_rows_[r.key] = row;
	}
	// the dot of a session at work pulses (a timer only while one works: no frame when idle)
	if (busy_dots_.empty()) {
		pulse_.cancel();
	} else if (!pulse_.active()) {
		pulse_.start(0.6, true, [this] {
			pulse_on_ = !pulse_on_;
			for (const Rid dot : busy_dots_) {
				if (dot == R_INVALID_ID || !Rwidget_is_valid(dot)) continue;
				set_class(dot, "t-emerald", !pulse_on_);
				set_class(dot, "dim", pulse_on_);
			}
		});
	}
}

void Explorer::on_place_clicked(Rid, void* user_data) {
	auto* b = static_cast<RowBinding*>(user_data);
	Explorer* self = b->self;
	const size_t index = b->index;
	// the rows are rebuilt by the selection: next frame
	post_ui([self, index] {
		if (index == kAllPlaces) {
			self->app_.sessions().select_all_places();
			self->place_scope({});
			return;
		}
		const auto& list = self->app_.sessions().working_projects();
		if (index >= list.size()) return;
		const Sessions::WorkingProject p = list[index];
		self->app_.sessions().select_place(p); // the tree, GIT CHANGES / AI CHANGES grouped on it
		self->place_scope(p.root);
	});
}

// the scope is "only <a place of the session>" (what a click in SESSION PLACES sets)
bool Explorer::place_only_scope(const scope::SearchScope& current) const {
	const Workspace& ws = app_.workspace();
	for (const auto& p : app_.sessions().working_projects()) {
		if (p.root.empty()) continue;
		const std::string key = scope::normalize(files::generic(ws.relative(p.root)));
		if (key.empty() || key.front() == '/') continue;
		scope::SearchScope only;
		only.only({ key });
		if (only == current) return true;
	}
	return false;
}

// a place clicked: "Search Only Here" on its folder (a folder of the workspace: the search scope
// holds index paths) and the folder shown in the tree; empty: the scope it replaced comes back
void Explorer::place_scope(const fs::path& root) {
	Workspace& ws = app_.workspace();
	if (!ws.has_folder()) return;
	if (root.empty()) {
		if (scope_before_place_) {
			ws.set_search_scope(std::move(*scope_before_place_));
			scope_before_place_.reset();
			return;
		}
		// (after a restart the scope a place set is kept, what it replaced is not): a scope that is
		// exactly "only this place" goes back to everything
		if (place_only_scope(ws.search_scope())) ws.set_search_scope({});
		return;
	}
	const std::string key = scope::normalize(files::generic(ws.relative(root)));
	// outside the workspace's folders (an absolute path) or the whole workspace: the tree's place
	// scope alone (select_place) says where; the search scope is for its folders
	if (key.empty() || key.front() == '/' || key.starts_with("..") || (key.size() > 1 && key[1] == ':')) return;
	// what it replaces, unless a place's own "only" (left from a click before a restart)
	if (!scope_before_place_) scope_before_place_ = place_only_scope(ws.search_scope()) ? scope::SearchScope() : ws.search_scope();
	scope::SearchScope next = *scope_before_place_;
	next.only({ key });
	ws.set_search_scope(std::move(next));
	reveal(key);
	app_.status("Searching only {} \xE2\x80\x94 \"all\" in SESSION PLACES searches everything again.", key);
}

int Explorer::on_place_event(Rid, const REvent* event, void* user_data) {
	if (event->type != R_EVENT_MOUSE_DOWN || event->button != R_MOUSE_RIGHT) return R_FALSE;
	auto* b = static_cast<RowBinding*>(user_data);
	b->self->open_place_menu(b->index, event->x, event->y);
	return R_TRUE;
}

int Explorer::on_session_event(Rid, const REvent* event, void* user_data) {
	auto* b = static_cast<RowBinding*>(user_data);
	Explorer* self = b->self;
	const std::string key = b->key;
	// the row as it is when the field opens (a click may have rebuilt the list)
	auto label = [self, key] {
		const auto it = self->session_rows_.find(key);
		return it == self->session_rows_.end() || !Rwidget_is_valid(it->second) ? R_INVALID_ID : find_widget(it->second, "session.title");
	};
	if ((event->type == R_EVENT_MOUSE_DOWN && event->button == R_MOUSE_LEFT && event->clicks == 2) ||
		(event->type == R_EVENT_KEY_DOWN && event->key == R_KEY_F2 && event->modifiers == 0)) {
		self->app_.sessions().rename_inline(key, label);
		return R_TRUE;
	}
	if (event->type == R_EVENT_MOUSE_DOWN && event->button == R_MOUSE_RIGHT) {
		self->app_.sessions().session_menu(key, event->x, event->y, [self, key, label] { self->app_.sessions().rename_inline(key, label); });
		return R_TRUE;
	}
	return R_FALSE;
}

void Explorer::on_session_clicked(Rid, void* user_data) {
	auto* b = static_cast<RowBinding*>(user_data);
	Explorer* self = b->self;
	const std::string key = b->key;
	post_ui([self, key] { self->app_.sessions().open_session(key); });
}

void Explorer::reveal(std::string_view relative_path) {
	if (!filter_text_.empty() || !panel_shown(sidebar::kFiles)) return;
	const std::string path(relative_path);
	std::vector<std::string> chain;
	size_t start = 0;
	for (size_t slash; (slash = path.find('/', start)) != std::string::npos; start = slash + 1) chain.push_back(path.substr(0, slash));
	chain.push_back(path);
	files_->reveal(chain);
}

void Explorer::mark_active() {
	if (!files_ || !panel_shown(sidebar::kFiles)) return;
	std::vector<std::string> chain;
	if (Document* doc = app_.docs().current(); doc && !doc->untitled()) {
		const std::string path = app_.workspace().relative(doc->path());
		if (!path.empty() && !path.starts_with("..") && !fs::path(path).is_absolute()) {
			size_t start = 0;
			for (size_t slash; (slash = path.find('/', start)) != std::string::npos; start = slash + 1) chain.push_back(path.substr(0, slash));
			chain.push_back(path);
		}
	}
	files_->set_active(std::move(chain));
}

void Explorer::set_git_statuses(std::unordered_map<std::string, char> statuses) {
	profile::Scope time("explorer.badges");
	git_ = std::move(statuses);
	git_dirs_.clear();
	for (const auto& [path, badge] : git_) {
		for (size_t slash = path.find('/'); slash != std::string::npos; slash = path.find('/', slash + 1)) git_dirs_.insert(path.substr(0, slash));
	}
	if (panel_shown(sidebar::kFiles)) files_->refresh_badges();
	set_text(branch_label_, app_.git().branch());
}

void Explorer::on_filter_changed(Rid, const char* text, void* user_data) {
	auto* self = static_cast<Explorer*>(user_data);
	self->filter_text_ = text ? text : "";
	// a pause in typing rebuilds the tree once
	self->filter_timer_.start(0.12, false, [self] {
		self->files_source_->index();
		self->files_->rebuild();
	});
}

// ---------------------------------------------------------------------------
//  File operations (FILE EXPLORER)
// ---------------------------------------------------------------------------

const TreeRow* Explorer::selected() const { return files_->selected(); }

std::string Explorer::target_folder() const {
	const TreeRow* row = files_->selected();
	if (!row) return "";
	return row->is_dir ? row->key : parent_of(row->key);
}

void Explorer::new_entry(bool folder) {
	Workspace& ws = app_.workspace();
	if (!ws.has_folder()) return;
	const std::string where = target_folder();
	const auto name = prompt_text(app_.window(), folder ? "New folder" : "New file",
		where.empty() ? "In the workspace root" : "In " + where, "");
	if (!name || name->empty()) return;
	const std::string relative = where.empty() ? *name : where + "/" + *name;
	const fs::path path = ws.absolute(relative);
	if (ws.remote()) {
		remote_new_entry(path, relative, folder);
		return;
	}
	std::error_code error;
	if (fs::exists(path, error)) {
		app_.status("{} already exists.", relative);
		return;
	}
	if (folder) fs::create_directories(path, error);
	else {
		fs::create_directories(path.parent_path(), error);
		files::write(path, "");
	}
	ws.reindex();
	if (!folder) app_.docs().open(path);
}

// a new file / folder on the remote: checked, made by its server, then the file opens
void Explorer::remote_new_entry(const fs::path& path, const std::string& relative, bool folder) {
	const remote::Located at = remote::host_for(path);
	if (!at.host) return app_.status("Cannot create {}: not connected", relative);
	auto host = at.host;
	std::weak_ptr<bool> alive = alive_;
	host->stat(at.path, [this, host, at, path, relative, folder, alive](remote::Result<remote::FileStat> st) {
		if (st.ok() && st.value.exists) {
			post_ui([this, relative, alive] {
				if (!alive.expired()) app_.status("{} already exists.", relative);
			});
			return;
		}
		auto done = [this, path, relative, folder, alive](remote::Result<bool> r) {
			post_ui([this, path, relative, folder, alive, r] {
				if (alive.expired()) return;
				if (!r.ok()) return app_.status("Cannot create {}: {}", relative, r.error->message);
				app_.workspace().reindex();
				if (!folder) app_.docs().open(path);
			});
		};
		if (folder) {
			host->mkdir(at.path, true, done);
			return;
		}
		const std::string parent = remote::parent_posix(at.path);
		host->mkdir(parent, true, [host, at, done](remote::Result<bool>) {
			host->write(at.path, std::string(), std::nullopt, [done](remote::Result<remote::FileStat> w) {
				done(w.ok() ? remote::Result<bool>{ true, std::nullopt } : remote::Result<bool>::failure(*w.error));
			});
		});
	});
}

// a root of a multi-folder workspace (renaming or deleting it would touch the project itself)
bool Explorer::is_root(const TreeRow& row) const {
	return app_.workspace().roots().multi() && row.key.find('/') == std::string::npos;
}

void Explorer::rename_selected() {
	const TreeRow* selected_row = files_->selected();
	if (!selected_row) {
		return;
	}
	const TreeRow row = *selected_row;
	if (is_root(row)) {
		app_.status("{} is a folder of the workspace: \"Remove Folder from Workspace\" takes it out.", row.key);
		return;
	}
	const auto name = prompt_text(app_.window(), "Rename", row.key, leaf_of(row.key));
	if (!name || name->empty() || *name == leaf_of(row.key)) return;
	const std::string parent = parent_of(row.key);
	const fs::path from = app_.workspace().absolute(row.key);
	const fs::path to = app_.workspace().absolute(parent.empty() ? *name : parent + "/" + *name);
	if (app_.workspace().remote()) {
		// on the remote: its server moves it (no language server runs there yet to update references)
		const remote::Located a = remote::host_for(from), b = remote::host_for(to);
		if (!a.host) return app_.status("Cannot rename: not connected");
		a.host->rename(a.path, b.path, false, [this, from, to, alive = std::weak_ptr<bool>(alive_)](remote::Result<bool> r) {
			post_ui([this, from, to, alive, r] {
				if (alive.expired()) return;
				if (!r.ok()) return app_.status("Cannot rename: {}", r.error->message);
				app_.docs().path_renamed(from, &to);
				app_.workspace().reindex();
				app_.status("Renamed to {}", files::generic(to.filename()));
			});
		});
		return;
	}
	std::error_code exists_error;
	if (fs::exists(to, exists_error)) {
		app_.status("Cannot rename: {} already exists", files::generic(to));
		return;
	}
	const std::string old_stem = from.stem().string();
	// the language servers update the references first (imports, `mod` lines), then the file moves
	app_.lsp().will_rename(from, to, [this, from, to, old_stem](bool handled) {
		std::error_code error;
		fs::rename(from, to, error);
		if (error) {
			app_.status("Cannot rename: {}", error.message());
			return;
		}
		app_.docs().path_renamed(from, &to);
		app_.lsp().did_rename(from, to);
		app_.workspace().reindex();
		app_.git().refresh();
		if (handled) {
			app_.status("Renamed to {}; references updated by the language server", files::generic(to.filename()));
			return;
		}
		// no server for it: show where the old name is used, to update by hand
		app_.global_search().search_for(old_stem, true);
		app_.status("Renamed to {}; no language server updated references: search results for \"{}\"", files::generic(to.filename()), old_stem);
	});
}

void Explorer::delete_selected() {
	const TreeRow* selected_row = files_->selected();
	if (!selected_row) {
		return;
	}
	const TreeRow row = *selected_row;
	if (is_root(row)) {
		app_.status("{} is a folder of the workspace: \"Remove Folder from Workspace\" takes it out.", row.key);
		return;
	}
	if (!confirm(app_.window(), "Delete", "Delete " + row.key + (row.is_dir ? " and everything in it?" : "?"))) return;
	const fs::path path = app_.workspace().absolute(row.key);
	if (app_.workspace().remote()) {
		const remote::Located at = remote::host_for(path);
		if (!at.host) return app_.status("Cannot delete: not connected");
		at.host->remove(at.path, true, [this, path, alive = std::weak_ptr<bool>(alive_)](remote::Result<bool> r) {
			post_ui([this, path, alive, r] {
				if (alive.expired()) return;
				if (!r.ok()) return app_.status("Cannot delete: {}", r.error->message);
				app_.docs().path_renamed(path, nullptr);
				app_.workspace().reindex();
			});
		});
		return;
	}
	std::error_code error;
	fs::remove_all(path, error);
	if (error) {
		app_.status("Cannot delete: {}", error.message());
		return;
	}
	app_.docs().path_renamed(path, nullptr);
	app_.workspace().reindex();
}

void Explorer::open_context_menu(float x, float y) {
	if (menu_ == R_INVALID_ID) {
		menu_ = Rwidget_create(R_WIDGET_MENU);
		auto add = [this](const char* text, const char* action) { Rwidget_set_action(Rmenu_add_item(menu_, text), action); };
		add("New File...", "explorer.new_file");
		add("New Folder...", "explorer.new_folder");
		Rmenu_add_separator(menu_);
		add("Rename...", "explorer.rename");
		add("Delete", "explorer.delete");
		Rmenu_add_separator(menu_);
		add("Copy Path", "explorer.copy_path");
		add("Copy Relative Path", "explorer.copy_relative");
		add("Search in Folder", "explorer.search_here");
		Rmenu_add_separator(menu_);
		// the search scope: the selected folders (several with Mod+click / Shift+click)
		add("Include in Search", "explorer.scope.include");
		add("Exclude from Search", "explorer.scope.exclude");
		add("Only These (Exclude Everything Else)", "explorer.scope.only");
		add("Search Only Here", "explorer.scope.search_only_here");
		add("Include All", "explorer.scope.include_all");
		Rmenu_add_separator(menu_);
		add("Add Folder to Workspace...", "workspace.add_folder");
		add("Remove Folder from Workspace...", "workspace.remove_folder");
		Rmenu_add_separator(menu_);
		add("Send to AI Session", "explorer.send_to_claude");
		add("New AI Session Here", "explorer.claude_here");
	}
	Rmenu_open(menu_, app_.window(), x, y);
}

void Explorer::open_place_menu(size_t index, float x, float y) {
	const auto& projects = app_.sessions().working_projects();
	if (index >= projects.size()) return;
	const Sessions::WorkingProject& p = projects[index];
	if (ai_menu_ != R_INVALID_ID) Rwidget_destroy(ai_menu_);
	ai_menu_ = Rwidget_create(R_WIDGET_MENU);
	auto add = [this](const char* text, const char* action) {
		const Rid item = Rmenu_add_item(ai_menu_, text);
		Rwidget_set_action(item, action);
		return item;
	};
	ai_target_ = static_cast<int>(index);
	if (!p.root.empty()) {
		add("Open in Terminal", "explorer.ai_terminal");
		add("Reveal", "explorer.ai_reveal");
		add("Diff All", "explorer.ai_diff");
		add("Keep in Workspace", "explorer.ai_keep");
		add("Forget Place (remove from the workspace)", "explorer.ai_forget");
		if (p.worktree) add("Remove Worktree...", "explorer.ai_remove_worktree");
	} else {
		add("Reveal", "explorer.ai_reveal");
	}
	Rmenu_add_separator(ai_menu_);
	const Rid search = add("Include in Search", "explorer.ai_search");
	Rmenu_item_set_checkable(search, R_TRUE);
	Rmenu_item_set_checked(search, app_.workspace().searched(Workspace::Scope::Claude));
	Rmenu_open(ai_menu_, app_.window(), x, y);
}

} // namespace ed
