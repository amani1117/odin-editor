#include "workspace/workspaces_panel.hpp"

#include "app/editor_app.hpp"
#include "app/session.hpp"
#include "core/files.hpp"
#include "core/log.hpp"
#include "core/ui_kit.hpp"
#include "editor/document_manager.hpp"
#include "remote/host.hpp"
#include "remote/remote_ui.hpp"
#include "remote/target.hpp"
#include "session/inline_rename.hpp"
#include "session/session_model.hpp"
#include "session/session_workspace.hpp"
#include "session/sessions.hpp"
#include "workspace/explorer.hpp"
#include "workspace/sidebar_layout.hpp"
#include "workspace/workspace.hpp"
#include "workspace/workspace_roots.hpp"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <format>

#ifdef _WIN32
#include <windows.h>
#else
#include <cerrno>
#include <csignal>
#include <unistd.h>
#endif

namespace ed {

namespace {

int64_t now_ms() {
	return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
}

fs::path list_file() { return files::config_dir() / "workspaces.json"; }
fs::path lock_file() { return files::config_dir() / "workspaces.lock"; }

long long this_pid() {
#ifdef _WIN32
	return static_cast<long long>(GetCurrentProcessId());
#else
	return static_cast<long long>(::getpid());
#endif
}

bool pid_alive(long long pid) {
	if (pid <= 0) return false;
#ifdef _WIN32
	HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, static_cast<DWORD>(pid));
	if (!h) return GetLastError() == ERROR_ACCESS_DENIED;
	DWORD code = 0;
	const bool running = GetExitCodeProcess(h, &code) && code == STILL_ACTIVE;
	CloseHandle(h);
	return running;
#else
	return ::kill(static_cast<pid_t>(pid), 0) == 0 || errno == EPERM;
#endif
}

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

// a folder as the workspace's roots have it (a local one canonical: /tmp is /private/tmp on macOS)
std::string root_form(const fs::path& folder) {
	if (remote::is_remote_path(folder)) return wslist::normal(remote::canonical(files::generic(folder)));
	std::error_code error;
	const fs::path c = fs::weakly_canonical(folder, error);
	return wslist::normal(files::generic(error ? folder : c));
}

std::vector<std::string> generic_roots(const WorkspaceRoots& roots) {
	std::vector<std::string> out;
	for (const WorkspaceRoot& r : roots.list()) out.push_back(wslist::normal(files::generic(r.path)));
	return out;
}

} // namespace

WorkspacesPanel::WorkspacesPanel(EditorApp& app) : Module(app) {}
WorkspacesPanel::~WorkspacesPanel() = default;

void WorkspacesPanel::init() {
	load();

	auto& c = app_.commands();
	c.add("explorer.section.workspaces", "Explorer: Toggle Workspaces Section", "", [this] {
		app_.explorer().set_section_collapsed(sidebar::kWorkspaces, !app_.explorer().section_collapsed(sidebar::kWorkspaces));
	});
	c.add("workspace.rename", "Workspace: Rename\xE2\x80\xA6", "", [this] {
		const wslist::Entry* a = list_.active_entry();
		if (!a) return app_.status("No workspace yet: New Workspace\xE2\x80\xA6 makes one.");
		const std::string id = a->id;
		if (const auto text = prompt_text(app_.window(), "Rename Workspace", "The workspace's name (empty: Workspace N)", a->name)) rename(id, *text);
	});
	c.add("workspace.close", "Workspace: Close Workspace (its AI sessions stop)", "", [this] {
		if (!list_.active.empty()) close(list_.active);
	});
	auto step = [this](int delta) {
		if (list_.items.size() < 2) return;
		const int at = std::max(0, list_.index_of(list_.active));
		const int n = static_cast<int>(list_.items.size());
		activate(list_.items[static_cast<size_t>(((at + delta) % n + n) % n)].id);
	};
	c.add("workspace.next", "Workspace: Next Workspace", "", [step] { step(1); });
	c.add("workspace.previous", "Workspace: Previous Workspace", "", [step] { step(-1); });

	const std::string content_xml = R"(<ScrollBox><VBox Name="workspaces.list" Spacing="1" Slot.Padding="4,0,4,4"/></ScrollBox>)";
	const Rid content = Rwidget_create_from_xml(content_xml.c_str(), content_xml.size());
	const std::string plus_xml =
		R"(<Button Style="Flat" OnClicked="workspace.new" Tooltip="New workspace: its folder and a first AI session, in this window">+</Button>)";
	const Rid plus = Rwidget_create_from_xml(plus_xml.c_str(), plus_xml.size());
	if (content != R_INVALID_ID) {
		list_box_ = Rwidget_find(content, "workspaces.list");
		app_.explorer().add_section(sidebar::kWorkspaces, "WORKSPACES", content, "explorer.section.workspaces", plus);
	}

	app_.workspace().on_changed([this](bool switched) { workspace_changed(switched); });
	app_.sessions().on_activity([this] {
		activity_timer_.start(0.25, false, [this] { update_activity(); });
	});
	started_ = true;
	refresh_repos();
	rebuild_rows();
}

void WorkspacesPanel::shutdown() {
	*alive_ = false;
	save_timer_.cancel();
	activity_timer_.cancel();
	if (started_) {
		capture();
		save();
		if (owner_) {
			std::string text;
			if (files::read(lock_file(), text) && std::atoll(text.c_str()) == this_pid()) {
				std::error_code error;
				fs::remove(lock_file(), error);
			}
		}
	}
	started_ = false;
}

// ---- the list, kept ----

void WorkspacesPanel::load() {
	// one window keeps the list: the first one; another running at the same time has its own
	std::string text;
	const long long holder = files::read(lock_file(), text) ? std::atoll(text.c_str()) : 0;
	owner_ = holder == 0 || holder == this_pid() || !pid_alive(holder);
	if (!owner_) {
		log::info(std::format("workspaces: the list is kept by window {}; this one has its own", holder));
		return;
	}
	std::error_code error;
	fs::create_directories(files::config_dir(), error);
	files::write(lock_file(), std::to_string(this_pid()) + "\n");
	if (files::read(list_file(), text)) {
		if (auto read = wslist::parse(text)) list_ = std::move(*read);
		else log::warn("workspaces: workspaces.json unreadable, starting a new list");
	}
}

void WorkspacesPanel::save() const {
	if (!owner_) return;
	files::write(list_file(), wslist::to_json(list_).dump() + "\n");
}

void WorkspacesPanel::save_soon() {
	if (started_) save_timer_.start(0.5, false, [this] {
		capture();
		save();
	});
}

void WorkspacesPanel::capture() {
	wslist::Entry* a = list_.active_entry();
	if (!a || !applied_) return;
	std::string front;
	a->sessions = app_.sessions().shown_sessions(front);
	a->front = front;
}

void WorkspacesPanel::refresh_repos() {
	repos_.clear();
	for (const wslist::Entry& e : list_.items) {
		std::vector<std::string>& out = repos_[e.id];
		for (const std::string& r : e.roots) {
			if (files::is_remote(fs::path(r))) continue;
			const fs::path repo = session::find_repo_root(fs::path(r));
			if (!repo.empty()) out.push_back(wslist::normal(files::generic(repo)));
		}
	}
}

std::string WorkspacesPanel::name() const {
	const wslist::Entry* a = list_.active_entry();
	return a ? a->name : std::string();
}

bool WorkspacesPanel::custom_name() const {
	const wslist::Entry* a = list_.active_entry();
	return a && a->custom;
}

// ---- which workspace ----

std::string WorkspacesPanel::workspace_of(const session::SessionRecord& r, bool* by_active) const {
	const wslist::Assignment a = wslist::assign(list_, r.workspace, r.cwd.empty() ? r.repo : r.cwd, r.repo,
		[this](const wslist::Entry& e) {
			const auto it = repos_.find(e.id);
			return it == repos_.end() ? std::vector<std::string>() : it->second;
		});
	if (by_active) *by_active = a.why == wslist::Why::Active;
	return a.id;
}

std::string WorkspacesPanel::workspace_for_folder(const fs::path& folder, bool create) {
	const std::string where = root_form(folder);
	const std::string repo = files::is_remote(folder) ? std::string() : wslist::normal(files::generic(session::find_repo_root(folder)));
	const std::string owner = wslist::owner_of(list_, where, repo, [this](const wslist::Entry& e) {
		const auto it = repos_.find(e.id);
		return it == repos_.end() ? std::vector<std::string>() : it->second;
	});
	if (!owner.empty()) return owner;
	if (wslist::Entry* a = list_.active_entry(); a && a->roots.empty()) {
		a->roots = { where };
		refresh_repos();
		return a->id;
	}
	if (!create && !list_.active.empty()) return list_.active;
	const std::string id = wslist::add(list_, { where }, now_ms());
	if (list_.active.empty()) list_.active = id;
	refresh_repos();
	save_soon();
	rebuild_rows();
	return id;
}

// ---- switching ----

bool WorkspacesPanel::route_open(const WorkspaceRoots& roots, const fs::path& file) {
	if (!started_) return false;
	const std::vector<std::string> wanted = generic_roots(roots);
	const std::string ws_file = file.empty() || session::is_session_workspace(file) ? std::string() : files::generic(file);
	std::string id = wslist::with_roots(list_, wanted);
	bool made = false;
	if (id.empty()) {
		if (wslist::Entry* a = list_.active_entry(); a && a->roots.empty()) {
			// a workspace without a folder yet (a new window's): it takes them
			a->roots = wanted;
			a->file = ws_file;
			id = a->id;
		} else {
			id = wslist::add(list_, wanted, now_ms());
			made = true;
			list_.find(id)->file = ws_file;
			// a .ced-workspace file's own name comes with it
			if (!ws_file.empty()) {
				if (const auto wf = WorkspaceFile::load(file); wf && !wf->name.empty()) wslist::rename(list_, id, wf->name);
			}
			log::info(std::format("workspaces: {} for {}", list_.find(id)->name, wanted.front()));
		}
		refresh_repos();
	} else if (id == list_.active && applied_ && wslist::same_roots(generic_roots(app_.workspace().roots()), wanted)) {
		return true; // already shown
	}
	// the switch cancelled: the workspace made for it goes
	if (!activate(id) && made) wslist::remove(list_, id);
	rebuild_rows();
	return true;
}

bool WorkspacesPanel::activate(const std::string& id) {
	if (!started_) return false;
	const wslist::Entry* target = list_.find(id);
	if (!target) return false;
	if (applied_ && id == list_.active && wslist::same_roots(generic_roots(app_.workspace().roots()), target->roots)) {
		rebuild_rows();
		return true;
	}
	// the workspace left: its session tabs as they are
	capture();
	const std::string previous = list_.active;
	const bool was_applied = applied_;
	list_.active = id;
	std::vector<fs::path> folders;
	for (const std::string& r : target->roots) folders.emplace_back(r);
	const fs::path file = target->file.empty() ? fs::path() : fs::path(target->file);
	log::info(std::format("workspaces: switch to {} ({})", target->name, wslist::folders_line(*target)));
	// a remote folder not connected yet: connected, then opened (it comes back here through route_open)
	if (!folders.empty() && remote::is_remote_path(folders.front())) {
		const auto at = remote::split_path(folders.front());
		const auto host = at ? remote::host_by_key(at->target.key()) : nullptr;
		if (at && (!host || !host->connected())) {
			app_.remote().open_folder(folders.front());
			rebuild_rows();
			return true;
		}
	}
	if (!app_.workspace().switch_to(folders, file, id, !was_applied)) {
		list_.active = previous;
		app_.status("Stayed in {}: the switch was cancelled.", name());
		rebuild_rows();
		return false;
	}
	applied_ = true;
	// its folders as the window has them now (canonical; a folder gone left out)
	if (wslist::Entry* e = list_.find(id); e && app_.workspace().has_folder()) e->roots = generic_roots(app_.workspace().roots());
	refresh_repos();
	// its AI session tabs (the running ones shown again, the others reopened from their transcripts),
	// and what was in front
	wslist::Entry* e = list_.find(id);
	if (e) {
		const Document* doc = app_.docs().current();
		const fs::path doc_path = doc && !doc->untitled() ? doc->path() : fs::path();
		app_.sessions().show_sessions(e->sessions, e->front);
		if (e->front.empty() && !doc_path.empty()) app_.docs().open(doc_path);
	}
	save_soon();
	update_activity();
	rebuild_rows();
	app_.refresh_chrome();
	app_.status("Workspace: {}", name());
	return true;
}

bool WorkspacesPanel::restore() {
	if (!started_) return false;
	const wslist::Entry* a = list_.active_entry();
	if (!a || a->roots.empty()) return false;
	return activate(a->id);
}

void WorkspacesPanel::new_workspace(const fs::path& folder, const std::string& engine, bool with_session) {
	if (folder.empty()) return;
	const std::string where = root_form(folder);
	std::string id;
	bool made = false;
	if (wslist::Entry* a = list_.active_entry(); a && a->roots.empty()) {
		a->roots = { where };
		id = a->id;
	} else {
		id = wslist::add(list_, { where }, now_ms());
		made = true;
	}
	refresh_repos();
	if (!activate(id)) {
		if (made) wslist::remove(list_, id);
		rebuild_rows();
		return;
	}
	if (with_session) app_.sessions().new_session(folder, "maestro", engine);
	save_soon();
}

void WorkspacesPanel::workspace_changed(bool) {
	if (!started_) return;
	// a folder added or removed (or the folders a switch opened): the active workspace's own
	wslist::Entry* a = list_.active_entry();
	const Workspace& ws = app_.workspace();
	if (!a && ws.has_folder()) {
		// none yet (the list was empty): this one is the first
		list_.active = wslist::add(list_, generic_roots(ws.roots()), now_ms());
		a = list_.active_entry();
		applied_ = true;
	}
	if (a && applied_ && ws.has_folder()) {
		a->roots = generic_roots(ws.roots());
		a->file = ws.file().empty() || session::is_session_workspace(ws.file()) ? std::string() : files::generic(ws.file());
	}
	refresh_repos();
	save_soon();
	rebuild_rows();
	app_.refresh_chrome();
}

void WorkspacesPanel::sessions_changed() {
	save_soon();
	update_activity();
}

void WorkspacesPanel::update_activity() {
	if (!started_) return;
	std::map<std::string, wslist::Activity> now;
	for (const wslist::Entry& e : list_.items) now[e.id] = app_.sessions().activity_of(e.id);
	if (now == activity_) return;
	activity_ = std::move(now);
	rebuild_rows();
}

// ---- the rows ----

void WorkspacesPanel::rebuild_rows() {
	if (!started_) return;
	app_.explorer().set_section_count(sidebar::kWorkspaces, std::to_string(list_.items.size()));
	if (list_box_ == R_INVALID_ID || !app_.explorer().panel_shown(sidebar::kWorkspaces)) return;
	if (session::InlineRename::shared().active()) return; // a name being edited in a row: after it
	Rwidget_clear_children(list_box_);
	bindings_.clear();
	rows_.clear();
	if (list_.items.empty()) {
		const std::string xml = R"(<Label Class="dim" FontSize="11" Wrap="true" Slot.Padding="6,4">No workspace yet: + starts one (its folder, a first AI session).</Label>)";
		if (const Rid hint = Rwidget_create_from_xml(xml.c_str(), xml.size()); hint != R_INVALID_ID) Rwidget_add_child(list_box_, hint);
		return;
	}
	for (size_t i = 0; i < list_.items.size(); ++i) {
		const wslist::Entry& w = list_.items[i];
		const bool current = w.id == list_.active;
		const auto it = activity_.find(w.id);
		const wslist::Activity act = it == activity_.end() ? wslist::Activity{} : it->second;
		const char* dot_class = act.waiting > 0 ? "t-amber" : act.working > 0 ? "t-emerald" : current ? "t-cyan" : "dim";
		std::string line = wslist::folders_line(w);
		if (const std::string s = wslist::sessions_line(act); !s.empty()) line += " \xC2\xB7 " + s;
		std::string tip;
		for (const std::string& r : w.roots) tip += r + "\n";
		if (w.roots.empty()) tip += "No folder yet\n";
		tip += current ? "Shown now \xC2\xB7 double-click: rename \xC2\xB7 right click: more"
					   : "click: switch to it \xC2\xB7 double-click: rename \xC2\xB7 right click: more";
		const std::string xml = std::format(
			R"(<Button Style="Flat" Class="{}" Tooltip="{}"><HBox Spacing="6" Slot.Padding="2,2">
				<Label Class="{}" FontSize="12" Slot.VAlign="Center">{}</Label>
				<VBox Slot.Fill="1" Spacing="0">
					<Label Name="workspace.title" FontSize="12" Wrap="false">{}</Label>
					<Label Class="dim" FontSize="10" Wrap="false">{}</Label>
				</VBox>
			</HBox></Button>)",
			current ? "active" : "", escape_xml(tip), dot_class, "\xE2\x97\x8F", escape_xml(w.name), escape_xml(line));
		const Rid row = Rwidget_create_from_xml(xml.c_str(), xml.size());
		if (row == R_INVALID_ID) continue;
		Rwidget_add_child(list_box_, row);
		bindings_.push_back({ this, i });
		Rbutton_set_clicked_callback(row, &WorkspacesPanel::on_row_clicked, &bindings_.back());
		Rwidget_set_event_callback(row, &WorkspacesPanel::on_row_event, &bindings_.back());
		rows_.push_back(row);
	}
}

void WorkspacesPanel::on_row_clicked(Rid, void* user_data) {
	const auto* b = static_cast<const RowBinding*>(user_data);
	WorkspacesPanel* self = b->self;
	const size_t index = b->index;
	post_ui([self, index] {
		if (index < self->list_.items.size()) self->activate(self->list_.items[index].id);
	});
}

int WorkspacesPanel::on_row_event(Rid, const REvent* event, void* user_data) {
	const auto* b = static_cast<const RowBinding*>(user_data);
	WorkspacesPanel* self = b->self;
	const size_t index = b->index;
	if ((event->type == R_EVENT_MOUSE_DOWN && event->button == R_MOUSE_LEFT && event->clicks == 2) ||
		(event->type == R_EVENT_KEY_DOWN && event->key == R_KEY_F2 && event->modifiers == 0)) {
		post_ui([self, index] { self->rename_row(index, true); });
		return R_TRUE;
	}
	if (event->type == R_EVENT_MOUSE_DOWN && event->button == R_MOUSE_RIGHT) {
		const float x = event->x, y = event->y;
		post_ui([self, index, x, y] { self->open_menu(index, x, y); });
		return R_TRUE;
	}
	return R_FALSE;
}

void WorkspacesPanel::open_menu(size_t index, float x, float y) {
	if (index >= list_.items.size()) return;
	menu_index_ = index;
	const wslist::Entry& w = list_.items[index];
	if (menu_ != R_INVALID_ID) Rwidget_destroy(menu_);
	menu_ = Rwidget_create(R_WIDGET_MENU);
	auto add = [this, x, y](const char* text, uintptr_t id) {
		const Rid item = Rmenu_add_item(menu_, text);
		Rwidget_set_user_handle(item, reinterpret_cast<void*>(id));
		struct Where {
			WorkspacesPanel* self;
			float x, y;
		};
		static Where where;
		where = { this, x, y };
		Rmenu_item_set_clicked_callback(item, [](Rid item, void* user_data) {
			const Where at = *static_cast<Where*>(user_data);
			WorkspacesPanel* self = at.self;
			const auto id = reinterpret_cast<uintptr_t>(Rwidget_get_user_handle(item));
			const size_t index = self->menu_index_;
			// after the menu closed (a field or a dialog takes the keyboard)
			post_ui([self, id, index, at] {
				if (index >= self->list_.items.size()) return;
				const std::string ws = self->list_.items[index].id;
				switch (id) {
				case 1: self->activate(ws); break;
				case 2: self->rename_row(index, false); break;
				case 3: self->add_folder(ws); break;
				case 4: self->remove_folder(ws, at.x, at.y); break;
				case 5: self->close(ws); break;
				default: break;
				}
			});
		}, &where);
		return item;
	};
	if (w.id != list_.active) add("Switch to Workspace", 1);
	add("Rename\xE2\x80\xA6", 2);
	add("Add Folder\xE2\x80\xA6", 3);
	if (w.roots.size() > 1) add("Remove Folder\xE2\x80\xA6", 4);
	Rmenu_add_separator(menu_);
	add("Close Workspace", 5);
	Rmenu_open(menu_, app_.window(), x, y);
}

void WorkspacesPanel::rename_row(size_t index, bool inline_field) {
	if (index >= list_.items.size()) return;
	const wslist::Entry w = list_.items[index];
	const Rid label = index < rows_.size() && Rwidget_is_valid(rows_[index]) ? Rwidget_find(rows_[index], "workspace.title") : R_INVALID_ID;
	if (inline_field && label != R_INVALID_ID) {
		session::InlineRename::shared().begin(label, w.name, [this, id = w.id, shown = w.name](std::optional<std::string> text) {
			if (text && wslist::clean_name(*text) != shown) rename(id, *text);
			else rebuild_rows(); // the list waited while the field was open
		});
		return;
	}
	if (const auto text = prompt_text(app_.window(), "Rename Workspace", "The workspace's name (empty: Workspace N)", w.name)) rename(w.id, *text);
}

// ---- what the menu does ----

void WorkspacesPanel::rename(const std::string& id, const std::string& text) {
	if (!wslist::rename(list_, id, text)) return;
	const wslist::Entry* e = list_.find(id);
	// a saved workspace keeps its name in its .ced-workspace file too
	if (e && !e->file.empty() && !session::is_session_workspace(e->file)) {
		if (auto wf = WorkspaceFile::load(e->file)) {
			wf->name = e->custom ? e->name : std::string();
			wf->save(e->file);
		}
	}
	save_soon();
	rebuild_rows();
	app_.refresh_chrome();
	if (e) app_.status("Workspace: {}", e->name);
}

void WorkspacesPanel::close(const std::string& id) {
	const wslist::Entry* e = list_.find(id);
	if (!e) return;
	const std::string shown = e->name;
	const wslist::Activity act = app_.sessions().activity_of(id);
	if (act.sessions > 0 && !confirm(app_.window(), "Close Workspace",
			std::format("Close {}? Its {} AI session{} stop{} (they stay in the history, to resume later).", shown, act.sessions,
				act.sessions == 1 ? "" : "s", act.sessions == 1 ? "s" : "")))
		return;
	if (id == list_.active) {
		// the window shows another one first (none: no folder)
		const int at = list_.index_of(id);
		std::string next;
		if (list_.items.size() > 1) next = list_.items[static_cast<size_t>(at + 1 < static_cast<int>(list_.items.size()) ? at + 1 : at - 1)].id;
		if (!next.empty()) {
			if (!activate(next)) return;
		} else if (app_.workspace().has_folder()) {
			app_.session().save_tabs(app_.workspace().tabs_key());
			app_.workspace().close_folder();
			if (app_.workspace().has_folder()) return; // unsaved work kept
		}
	}
	app_.sessions().close_sessions_of(id);
	wslist::remove(list_, id);
	if (list_.active.empty()) applied_ = false;
	refresh_repos();
	save_soon();
	update_activity();
	rebuild_rows();
	app_.refresh_chrome();
	app_.status("Closed {}", shown);
}

void WorkspacesPanel::add_folder(const std::string& id) {
	app_.workspace().ask_path(Workspace::Ask::Folder, "Add a folder to the workspace", [this, id](fs::path folder) {
		if (folder.empty()) return;
		if (id == list_.active && applied_) {
			app_.workspace().add_folder(folder); // the explorer follows; the entry with it
			return;
		}
		if (wslist::add_root(list_, id, files::generic(folder))) {
			refresh_repos();
			save_soon();
			rebuild_rows();
		}
	});
}

void WorkspacesPanel::remove_folder(const std::string& id, float x, float y) {
	const wslist::Entry* e = list_.find(id);
	if (!e || e->roots.size() < 2) return;
	if (menu_ != R_INVALID_ID) Rwidget_destroy(menu_);
	menu_ = Rwidget_create(R_WIDGET_MENU);
	struct Pick {
		WorkspacesPanel* self;
		std::string id;
	};
	static Pick pick;
	pick = { this, id };
	for (size_t i = 0; i < e->roots.size(); ++i) {
		const Rid item = Rmenu_add_item(menu_, ("Remove " + e->roots[i]).c_str());
		Rwidget_set_user_handle(item, reinterpret_cast<void*>(static_cast<uintptr_t>(i)));
		Rmenu_item_set_clicked_callback(item, [](Rid item, void* user_data) {
			const Pick p = *static_cast<Pick*>(user_data);
			const auto index = reinterpret_cast<uintptr_t>(Rwidget_get_user_handle(item));
			post_ui([p, index] {
				WorkspacesPanel* self = p.self;
				if (p.id == self->list_.active && self->applied_) {
					self->app_.workspace().remove_folder(static_cast<size_t>(index));
					return;
				}
				if (wslist::remove_root(self->list_, p.id, static_cast<size_t>(index))) {
					self->refresh_repos();
					self->save_soon();
					self->rebuild_rows();
				}
			});
		}, &pick);
	}
	Rmenu_open(menu_, app_.window(), x, y);
}

// ---- tests ----

void WorkspacesPanel::test(const std::string& what) {
	auto nth = [this](const std::string& n) -> std::string {
		const size_t i = static_cast<size_t>(std::atoi(n.c_str()));
		return i < list_.items.size() ? list_.items[i].id : std::string();
	};
	if (what == "dump") {
		std::fprintf(stderr, "workspaces: active=%s name=\"%s\" owner=%d applied=%d\n", list_.active.c_str(), name().c_str(), owner_ ? 1 : 0, applied_ ? 1 : 0);
		for (const wslist::Entry& w : list_.items) {
			const auto it = activity_.find(w.id);
			const wslist::Activity act = it == activity_.end() ? wslist::Activity{} : it->second;
			std::string keys;
			for (const std::string& k : w.sessions) keys += (keys.empty() ? "" : ",") + k;
			std::fprintf(stderr, "workspaces: row \"%s\" %s | %s | tabs=[%s] front=%s%s\n", w.name.c_str(), wslist::folders_line(w).c_str(),
				wslist::sessions_line(act).c_str(), keys.c_str(), w.front.c_str(), w.id == list_.active ? " (active)" : "");
		}
		for (const Sessions::SessionRow& r : app_.sessions().explorer_sessions(50))
			std::fprintf(stderr, "workspaces: ai-sessions row \"%s\" %s%s\n", r.title.c_str(), r.folder.c_str(), r.open ? " (open)" : "");
	} else if (what.starts_with("rename:")) {
		if (!list_.active.empty()) rename(list_.active, what.substr(7));
	} else if (what.starts_with("click:")) {
		if (const std::string id = nth(what.substr(6)); !id.empty()) activate(id);
	} else if (what.starts_with("menu:")) {
		int width = 0, height = 0;
		Rwindow_get_size(app_.window(), &width, &height);
		open_menu(static_cast<size_t>(std::atoi(what.substr(5).c_str())), 120.0f, static_cast<float>(height) * 0.45f);
	} else if (what.starts_with("new:")) {
		new_workspace(fs::path(what.substr(4)), {}, true);
	} else if (what.starts_with("open:")) {
		new_workspace(fs::path(what.substr(5)), {}, false);
	} else if (what.starts_with("add:")) {
		if (applied_) app_.workspace().add_folder(fs::path(what.substr(4)));
	} else if (what.starts_with("close:")) {
		if (const std::string id = nth(what.substr(6)); !id.empty()) close(id);
	}
}

} // namespace ed
