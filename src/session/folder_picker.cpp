#include "session/folder_picker.hpp"

#include "app/clone_sheet.hpp"
#include "app/editor_app.hpp"
#include "session/session_model.hpp"
#include "core/files.hpp"
#include "core/process.hpp"
#include "core/modal_panel.hpp"
#include "core/raven.hpp"
#include "engine/engine.hpp"
#include "engine/engine_detect.hpp"
#include "features/palette.hpp"
#include "workspace/workspace.hpp"

#include <algorithm>

namespace ed::session {

namespace {

// "~/dev/git-crab" for paths under the home folder
std::string shown_path(const fs::path& path) {
	const std::string p = files::generic(path), home = files::generic(files::home());
	if (!home.empty() && p.size() > home.size() && p.compare(0, home.size(), home) == 0 && p[home.size()] == '/') return "~" + p.substr(home.size());
	return p;
}

} // namespace

// ---------------------------------------------------------------------------
//  FolderList
// ---------------------------------------------------------------------------

void FolderList::set(const std::vector<fs::path>& candidates) {
	// duplicates out first (cheap), then a look at the disk for the first ones only: a long history
	// lists hundreds of folders, and each look is a system call on the UI thread
	constexpr size_t kMax = 40;
	candidates_.clear();
	std::vector<std::string> seen;
	for (const fs::path& c : candidates) {
		if (candidates_.size() >= kMax) break;
		if (c.empty()) continue;
		try {
			const std::string g = files::generic(c);
			if (std::any_of(seen.begin(), seen.end(), [&](const std::string& d) { return same_folder(d, g); })) continue;
			seen.push_back(g);
			// a remote folder (ssh://, wsl://) is not on this disk: kept as it is (its session runs there).
			// A network share (\\server\share) is kept unchecked too: a share that is down blocks
			// the look for many seconds (Windows: the window would stop answering)
			const bool unc = g.size() > 2 && g[0] == '/' && g[1] == '/';
			std::error_code error;
			if (!is_remote_cwd(c) && !unc && !fs::is_directory(c, error)) continue;
			candidates_.push_back(c);
		} catch (...) {
			// a path the platform cannot convert: left out
		}
	}
}

void FolderList::fill(Rid list, const std::string& query) {
	struct Hit {
		size_t index;
		int score;
	};
	std::vector<Hit> hits;
	for (size_t i = 0; i < candidates_.size(); ++i) {
		if (query.empty()) {
			hits.push_back({ i, 0 });
			continue;
		}
		const int name = Palette::fuzzy_score(query, files::generic(candidates_[i].filename()));
		const int path = Palette::fuzzy_score(query, files::generic(candidates_[i]));
		const int score = std::max(name >= 0 ? name + 40 : -1, path);
		if (score >= 0) hits.push_back({ i, score });
	}
	if (!query.empty()) std::stable_sort(hits.begin(), hits.end(), [](const Hit& a, const Hit& b) { return a.score > b.score; });
	shown_.clear();
	texts_.clear();
	for (const Hit& h : hits) {
		const fs::path& p = candidates_[h.index];
		texts_.push_back(files::generic(p.filename()) + "   \xC2\xB7   " + shown_path(p.parent_path()));
		shown_.push_back(h.index);
	}
	if (list == R_INVALID_ID) return;
	Rlist_view_set_virtual_items(list, static_cast<int>(texts_.size()), &FolderList::on_item_text, this);
	if (!texts_.empty()) {
		Rlist_view_set_selected(list, 0);
		Rlist_view_scroll_to_item(list, 0);
	}
}

const fs::path* FolderList::selected(Rid list) const {
	const int index = list == R_INVALID_ID ? -1 : Rlist_view_get_selected(list);
	if (index < 0 || index >= static_cast<int>(shown_.size())) return nullptr;
	return &candidates_[shown_[static_cast<size_t>(index)]];
}

std::string FolderList::describe(Rid list) const {
	if (const fs::path* p = selected(list)) return shown_path(*p);
	return candidates_.empty() ? "No recent folder: Browse\xE2\x80\xA6 picks one." : "No folder matches.";
}

const char* FolderList::on_item_text(Rid, int index, void* user_data) {
	auto* self = static_cast<FolderList*>(user_data);
	return index >= 0 && index < static_cast<int>(self->texts_.size()) ? self->texts_[static_cast<size_t>(index)].c_str() : "";
}

EngineLine default_engine_line() {
	// a new session always runs on the default engine ([ai] engine): no choice, only what the
	// engine abstraction says of it (installed, version, a login it needs)
	engine::Registry& registry = engine::Registry::get();
	const engine::EnginePicker picker =
		engine::EnginePicker::make(registry.profiles(), engine::Detector::get().all(), registry.default_id(), registry.default_id());
	EngineLine line;
	line.id = picker.selected_id();
	line.name = registry.engine(line.id.empty() ? registry.default_id() : line.id).name();
	const engine::PickerItem* item = picker.current();
	if (!item) {
		line.text = line.name;
		return line;
	}
	line.name = item->name;
	line.text = item->name + "  \xC2\xB7  " + item->status;
	if (!item->hint.empty()) line.text += std::string(item->missing ? "  \xC2\xB7  install: " : "  \xC2\xB7  log in: ") + item->hint;
	line.warn = !item->hint.empty();
	return line;
}

// ---------------------------------------------------------------------------
//  FolderPicker ("AI: New Session...")
// ---------------------------------------------------------------------------

FolderPicker::FolderPicker(EditorApp& app) : app_(app) {}

FolderPicker::~FolderPicker() { *alive_ = false; }

bool FolderPicker::build() {
	if (panel_) return true;
	const Rid find = app_.widget("findwidget");
	const Rid overlay = find != R_INVALID_ID ? Rwidget_get_parent(find) : R_INVALID_ID;
	if (overlay == R_INVALID_ID) return false;
	panel_ = std::make_unique<ModalPanel>(overlay, files::generic(app_.ui_dir()), "New AI Session", "sparkle", "claude.folder");
	const std::string xml = files::generic(app_.ui_dir() / "panels" / "claude_folder.xml");
	const Rid page = Rwidget_create_from_xml_file(xml.c_str());
	if (page == R_INVALID_ID) return false;
	Rwidget_add_child(panel_->content(), page);
	Rslot_set_fill(page, 1.0f);
	filter_ = find_widget(page, "folder.filter");
	list_ = find_widget(page, "folder.list");
	path_ = find_widget(page, "folder.path");
	browse_ = find_widget(page, "folder.browse");
	engine_status_ = find_widget(page, "folder.engine.status");
	if (const Rid settings = find_widget(page, "folder.engine.settings"); settings != R_INVALID_ID) {
		Rbutton_set_clicked_callback(settings, [](Rid, void* user_data) {
			auto* self = static_cast<FolderPicker*>(user_data);
			self->panel_->close();
			post_ui([self] { self->app_.commands().run("settings.ai"); });
		}, this);
	}
	Rwidget_set_event_callback(filter_, &FolderPicker::on_filter_event, this);
	Rtext_input_set_changed_callback(filter_, &FolderPicker::on_filter_changed, this);
	Rlist_view_set_activated_callback(list_, &FolderPicker::on_activated, this);
	Rlist_view_set_selection_changed_callback(list_, &FolderPicker::on_selection, this);
	if (browse_ != R_INVALID_ID) Rbutton_set_clicked_callback(browse_, &FolderPicker::on_browse, this);
	if (const Rid clone = find_widget(page, "folder.clone"); clone != R_INVALID_ID) Rbutton_set_clicked_callback(clone, &FolderPicker::on_clone, this);
	panel_->on_open = [this] {
		Rwidget_focus(filter_);
		Rtext_input_select_all(filter_);
	};
	return true;
}

void FolderPicker::open(std::vector<fs::path> candidates, std::function<void(fs::path, std::string)> chosen) {
	if (!build()) {
		app_.status("AI: cannot show the folder picker.");
		return;
	}
	folders_.set(candidates);
	chosen_ = std::move(chosen);
	Rtext_input_set_text(filter_, "");
	panel_->open();
	fill();
	show_engine();
	// what is installed: looked up once in the background, the line says it when it is known
	engine::Detector::get().ensure(engine::Registry::get().profiles(), [this, alive = std::weak_ptr<bool>(alive_)] {
		if (const auto a = alive.lock(); a && *a) show_engine();
	});
}

void FolderPicker::show_engine() {
	engine_ = default_engine_line();
	set_text(engine_status_, engine_.text.empty() ? std::string(" ") : engine_.text);
	set_class(engine_status_, "t-amber", engine_.warn);
}

void FolderPicker::fill() {
	const char* raw = Rtext_input_get_text(filter_);
	folders_.fill(list_, raw ? raw : "");
	show_selected();
}

void FolderPicker::show_selected() { set_text(path_, folders_.describe(list_)); }

void FolderPicker::move(int delta) {
	const int count = static_cast<int>(folders_.shown());
	if (count == 0) return;
	const int index = std::clamp(Rlist_view_get_selected(list_) + delta, 0, count - 1);
	Rlist_view_set_selected(list_, index);
	Rlist_view_scroll_to_item(list_, index);
	show_selected();
}

void FolderPicker::choose(const fs::path& folder) {
	panel_->close();
	auto chosen = chosen_;
	const std::string engine = engine_.id;
	if (chosen) post_ui([chosen, folder, engine] { chosen(folder, engine); });
}

void FolderPicker::accept() {
	if (const fs::path* folder = folders_.selected(list_)) choose(*folder);
}

int FolderPicker::on_filter_event(Rid, const REvent* event, void* user_data) {
	auto* self = static_cast<FolderPicker*>(user_data);
	if (event->type != R_EVENT_KEY_DOWN) return R_FALSE;
	switch (event->key) {
	case R_KEY_UP: self->move(-1); return R_TRUE;
	case R_KEY_DOWN: self->move(+1); return R_TRUE;
	case R_KEY_PAGE_UP: self->move(-10); return R_TRUE;
	case R_KEY_PAGE_DOWN: self->move(+10); return R_TRUE;
	case R_KEY_ENTER:
	case R_KEY_KP_ENTER: self->accept(); return R_TRUE;
	case R_KEY_ESCAPE: self->panel_->close(); return R_TRUE;
	default: return R_FALSE;
	}
}

void FolderPicker::on_filter_changed(Rid, const char*, void* user_data) { static_cast<FolderPicker*>(user_data)->fill(); }

void FolderPicker::on_activated(Rid, int, void* user_data) { static_cast<FolderPicker*>(user_data)->accept(); }

void FolderPicker::on_selection(Rid, int, void* user_data) { static_cast<FolderPicker*>(user_data)->show_selected(); }

void FolderPicker::on_browse(Rid, void* user_data) {
	auto* self = static_cast<FolderPicker*>(user_data);
	self->panel_->close();
	auto chosen = self->chosen_;
	const std::string engine = self->engine_.id;
	self->app_.workspace().ask_path(Workspace::Ask::Folder, "Start the session in", [chosen, engine](fs::path folder) {
		if (chosen && !folder.empty()) chosen(folder, engine);
	});
}

void FolderPicker::on_clone(Rid, void* user_data) {
	auto* self = static_cast<FolderPicker*>(user_data);
	self->panel_->close();
	auto chosen = self->chosen_;
	const std::string engine = self->engine_.id;
	CloneSheet::Request request;
	request.title = "Clone, then Start a Session";
	request.engine = engine;
	request.on_cloned = [chosen, engine](const fs::path& folder) {
		if (chosen && !folder.empty()) chosen(folder, engine);
	};
	EditorApp& app = self->app_;
	post_ui([&app, request] { app.clone_sheet().open(request); });
}

} // namespace ed::session
