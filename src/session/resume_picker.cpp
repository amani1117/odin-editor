#include "session/resume_picker.hpp"
#include "session/session_index.hpp"
#include "engine/engine.hpp"
#include "engine/engine_detect.hpp"

#include "app/clone_sheet.hpp"
#include "app/editor_app.hpp"
#include "core/files.hpp"
#include "workspace/workspace.hpp"
#include "core/modal_panel.hpp"
#include "core/raven.hpp"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <format>
#include <set>

namespace ed::session {

namespace {

int64_t now_seconds() {
	return std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count();
}

// a query that is a piece of the id (case and dashes ignored, 4 characters at least)
bool id_matches(const std::string& query, const std::string& id) {
	auto compact = [](const std::string& text) {
		std::string out;
		for (char c : text) {
			if (c == '-' || c == ' ') continue;
			out += static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
		}
		return out;
	};
	const std::string q = compact(query), i = compact(id);
	return q.size() >= 4 && !i.empty() && i.find(q) != std::string::npos;
}

// the last part of a folder ("git-crab"), from the string itself: no fs::path, so no conversion
// that can throw (Windows: a name that is not valid in the code page)
std::string folder_name(const std::string& cwd) {
	std::string p = cwd;
	while (p.size() > 1 && (p.back() == '/' || p.back() == '\\')) p.pop_back();
	const size_t slash = p.find_last_of("/\\");
	std::string name = slash == std::string::npos ? p : p.substr(slash + 1);
	return name.empty() ? cwd : name;
}

// the home folder as "~" in what is shown
std::string pretty_path(const std::string& path) {
	const std::string home = files::generic(files::home());
	if (!home.empty() && path.size() >= home.size() && path.compare(0, home.size(), home) == 0) return "~" + path.substr(home.size());
	return path;
}

// a folder on this disk (false for a remote one, or anything that cannot be asked)
bool local_folder(const std::string& path) {
	try {
		const fs::path p(path);
		if (files::is_remote(p)) return false;
		std::error_code error;
		return fs::is_directory(p, error);
	} catch (...) {
		return false;
	}
}

// one engine's history root: every project folder in it, each transcript from the sidecar index
// or read at its head and tail. Errors skip what they touch (a folder, a transcript), never more.
void scan_root(const HistoryRoot& root, std::vector<PastSession>& found) {
	if (root.root.empty()) return;
	// the engine's own history (Codex's rollouts): read only, through the index too
	if (!root.native.empty()) {
		for (const TranscriptMeta& m : TranscriptIndex::shared().scan_native(root.root, root.native)) {
			try {
				PastSession s;
				s.id = m.id;
				s.engine = root.engine;
				s.transcript = m.path;
				s.native_format = root.native;
				s.size = m.size;
				s.updated = m.mtime;
				s.prompt = m.title;
				s.title = derive_title(m.title);
				s.cwd = m.cwd.empty() ? std::string() : files::generic(fs::path(m.cwd));
				if (s.prompt.empty()) continue; // nothing was said in it
				found.push_back(std::move(s));
			} catch (...) {
			}
		}
		return;
	}
	std::map<std::string, std::string> decoded; // project folder name -> its path, once per folder
	auto is_dir = [](const std::string& p) {
		try {
			std::error_code error;
			return fs::is_directory(fs::path(p), error);
		} catch (...) {
			return false;
		}
	};
	std::error_code error;
	// increment(error), never ++: a range-for over a directory_iterator throws when the listing fails half way
	for (fs::directory_iterator it(root.root, error), end; !error && it != end; it.increment(error)) {
		try {
			std::error_code e;
			if (!it->is_directory(e)) continue;
			const fs::path project = it->path();
			const std::string folder = files::generic(project.filename());
			for (const TranscriptMeta& m : TranscriptIndex::shared().scan(project)) {
				try {
					PastSession s;
					s.id = m.id;
					s.engine = root.engine;
					s.transcript = m.path;
					s.size = m.size;
					s.updated = m.mtime;
					s.prompt = m.title;
					s.title = !m.custom_title.empty() ? clean_title(m.custom_title) : !m.ai_title.empty() ? clean_title(m.ai_title) : derive_title(m.title);
					s.cwd = m.cwd;
					if (s.cwd.empty()) {
						auto d = decoded.find(folder);
						if (d == decoded.end()) d = decoded.emplace(folder, decode_project_folder(folder, is_dir)).first;
						s.cwd = d->second;
					}
					s.cwd = files::generic(fs::path(s.cwd));
					if (s.prompt.empty() && s.title.empty() && s.size < 512) continue; // an empty transcript (a session that never started)
					found.push_back(std::move(s));
				} catch (...) {
					// one transcript the platform cannot name: the others are listed
				}
			}
		} catch (...) {
			// one project folder that cannot be listed or named: the next one
		}
	}
}

} // namespace

std::vector<HistoryRoot> history_roots() {
	std::vector<HistoryRoot> out;
	engine::Registry& registry = engine::Registry::get();
	for (const auto& e : registry.all()) {
		if (!e) continue;
		HistoryRoot r;
		r.engine = engine::stored_engine(e->id());
		r.name = registry.short_name(e->id());
		r.root = e->history().root();
		// the engine's own history too, when the editor can read it (Codex's ~/.codex/sessions)
		HistoryRoot native = r;
		const engine::NativeHistory own = e->history().native();
		native.root = own.root;
		native.native = own.format;
		for (HistoryRoot* each : { &r, &native }) {
			if (each->root.empty()) continue;
			// two engines on one folder (a profile pointing at another's): read once
			if (std::any_of(out.begin(), out.end(), [&](const HistoryRoot& o) { return files::same_path(o.root, each->root); })) continue;
			out.push_back(std::move(*each));
		}
	}
	return out;
}

std::vector<PastSession> scan_histories(const std::vector<HistoryRoot>& roots) {
	std::vector<PastSession> found;
	for (const HistoryRoot& root : roots) {
		try {
			scan_root(root, found);
		} catch (...) {
		}
	}
	// a native session the editor ran itself (or opened before) has its transcript: listed once, as that
	std::set<std::pair<std::string, std::string>> editor_has;
	for (const PastSession& s : found) {
		if (s.native_format.empty()) editor_has.emplace(s.engine, s.id);
	}
	std::erase_if(found, [&](const PastSession& s) { return !s.native_format.empty() && editor_has.contains({ s.engine, s.id }); });
	std::stable_sort(found.begin(), found.end(), [](const PastSession& a, const PastSession& b) { return a.updated > b.updated; });
	return found;
}

bool adopt_native(PastSession& session, const fs::path& editor_transcript) {
	if (session.native_format.empty()) return true;
	std::error_code error;
	if (!fs::exists(editor_transcript, error)) {
		std::string text;
		if (!files::read(fs::path(session.transcript), text)) return false;
		std::vector<std::string> lines;
		if (session.native_format == "codex-rollout") lines = codex_rollout_transcript(text, session.id, session.cwd);
		if (lines.empty()) return false;
		std::string out;
		for (const std::string& l : lines) out += l + "\n";
		fs::create_directories(editor_transcript.parent_path(), error);
		if (!files::write(editor_transcript, out)) return false;
	}
	session.transcript = files::generic(editor_transcript);
	session.native_format.clear();
	return true;
}

ResumePicker::ResumePicker(EditorApp& app, Host host) : app_(app), host_(std::move(host)) {}

ResumePicker::~ResumePicker() { *alive_ = false; }

bool ResumePicker::build() {
	if (panel_) return true;
	const Rid find = app_.widget("findwidget");
	const Rid overlay = find != R_INVALID_ID ? Rwidget_get_parent(find) : R_INVALID_ID;
	if (overlay == R_INVALID_ID) return false;
	panel_ = std::make_unique<ModalPanel>(overlay, files::generic(app_.ui_dir()), "New Workspace", "sparkle", "claude.resume");
	const std::string xml = files::generic(app_.ui_dir() / "panels" / "claude_resume.xml");
	const Rid page = Rwidget_create_from_xml_file(xml.c_str());
	if (page == R_INVALID_ID) return false;
	Rwidget_add_child(panel_->content(), page);
	Rslot_set_fill(page, 1.0f);
	filter_ = find_widget(page, "resume.filter");
	list_ = find_widget(page, "resume.list");
	path_ = find_widget(page, "resume.path");
	count_ = find_widget(page, "resume.count");
	new_box_ = find_widget(page, "resume.newbox");
	folder_list_ = find_widget(page, "resume.folders");
	engine_title_ = find_widget(page, "resume.engine.title");
	engine_status_ = find_widget(page, "resume.engine.status");
	resume_title_ = find_widget(page, "resume.title");
	hint_ = find_widget(page, "resume.hint");
	Rwidget_set_event_callback(filter_, &ResumePicker::on_filter_event, this);
	Rtext_input_set_changed_callback(filter_, &ResumePicker::on_filter_changed, this);
	for (Rid list : { list_, folder_list_ }) {
		if (list == R_INVALID_ID) continue;
		Rlist_view_set_activated_callback(list, &ResumePicker::on_activated, this);
		Rlist_view_set_selection_changed_callback(list, &ResumePicker::on_selection, this);
	}
	browse_ = find_widget(page, "resume.browse");
	clone_ = find_widget(page, "resume.clone");
	settings_ = find_widget(page, "resume.engine.settings");
	open_folder_ = find_widget(page, "resume.folder");
	project_ = find_widget(page, "resume.project");
	for (Rid b : { browse_, clone_, settings_, open_folder_, project_ }) {
		if (b != R_INVALID_ID) Rbutton_set_clicked_callback(b, &ResumePicker::on_button, this);
	}
	panel_->on_open = [this] {
		Rwidget_focus(filter_);
		Rtext_input_select_all(filter_);
	};
	return true;
}

void ResumePicker::on_button(Rid button, void* user_data) {
	auto* self = static_cast<ResumePicker*>(user_data);
	EditorApp& app = self->app_;
	const std::string engine = self->engine_.id;
	auto start = self->host_.start_new;
	std::function<void()> action;
	if (button == self->browse_) {
		action = [&app, start, engine] {
			app.workspace().ask_path(Workspace::Ask::Folder, "Start the session in", [start, engine](fs::path folder) {
				if (start && !folder.empty()) start(folder, engine);
			});
		};
	} else if (button == self->clone_) {
		action = [&app, start, engine] {
			CloneSheet::Request request;
			request.title = "Clone, then Start a Session";
			request.engine = engine;
			request.on_cloned = [start, engine](const fs::path& folder) {
				if (start && !folder.empty()) start(folder, engine);
			};
			app.clone_sheet().open(request);
		};
	} else if (button == self->settings_) {
		action = self->host_.engine_settings;
	} else if (button == self->open_folder_) {
		action = self->host_.open_folder;
	} else if (button == self->project_) {
		action = self->host_.back_to_project;
	}
	self->panel_->close();
	// after the modal is gone (the next one may open in its place)
	if (action) post_ui([action] { action(); });
}

std::vector<fs::path> ResumePicker::recent_folders() const {
	std::vector<fs::path> out;
	for (const PastSession& s : sessions_) {
		if (s.cwd.empty()) continue;
		if (std::none_of(out.begin(), out.end(), [&](const fs::path& p) { return same_folder(files::generic(p), s.cwd); })) {
			try {
				out.emplace_back(s.cwd);
			} catch (...) {
			}
		}
	}
	return out;
}

void ResumePicker::open(Mode mode) {
	if (!build()) {
		app_.status("AI: cannot show the session picker.");
		return;
	}
	mode_ = mode;
	const bool workspace = mode == Mode::Workspace;
	panel_->set_title(workspace ? "New Workspace" : "Switch Session");
	set_visible(new_box_, workspace);
	set_text(resume_title_, workspace ? "Resume a session" : "Sessions of every project");
	set_text(hint_, workspace ? "\xE2\x86\x91\xE2\x86\x93 move \xC2\xB7 Tab next list \xC2\xB7 Enter open \xC2\xB7 Mod+Enter in terminal \xC2\xB7 Esc close"
							  : "\xE2\x86\x91\xE2\x86\x93 move \xC2\xB7 Enter open (its own context) \xC2\xB7 Mod+Enter in terminal \xC2\xB7 Esc close");
	// "Back to Project" only when there is one
	{
		const Workspace& ws = app_.workspace();
		set_visible(project_, workspace && !ws.last_project().empty() && !files::same_path(ws.last_project(), ws.key()));
		set_visible(open_folder_, workspace); // a workspace without a session: the New Workspace sheet's way out
	}
	Rtext_input_set_text(filter_, "");
	folders_touched_ = false;
	if (workspace) {
		folders_.set(host_.folders ? host_.folders() : std::vector<fs::path>{});
		show_engine();
		// what is installed: looked up once in the background, the engine line says it when known
		engine::Detector::get().ensure(engine::Registry::get().profiles(), [this, alive = std::weak_ptr<bool>(alive_)] {
			if (const auto a = alive.lock(); a && *a && panel_ && panel_->visible() && mode_ == Mode::Workspace) show_engine();
		});
	}
	focus_ = workspace ? Focus::Folders : Focus::Sessions;
	panel_->open();
	fill();  // what the last scan found, at once
	scan();  // then what changed since
}

void ResumePicker::show_engine() {
	engine_ = default_engine_line();
	set_text(engine_title_, std::format("New session on {} in\xE2\x80\xA6", engine_.name.empty() ? std::string("the default engine") : engine_.name));
	// the title names the engine: the status line says only what is found of it
	std::string status = engine_.text;
	if (!engine_.name.empty() && status.starts_with(engine_.name)) {
		status = status.substr(engine_.name.size());
		while (!status.empty() && (status.front() == ' ' || status.starts_with("\xC2\xB7"))) status = status.substr(status.front() == ' ' ? 1 : 2);
	}
	set_text(engine_status_, status.empty() ? std::string(" ") : status);
	set_class(engine_status_, "t-amber", engine_.warn);
}

// every engine's history, read on a worker (session/session_index: unchanged transcripts are not read)
void ResumePicker::scan() {
	if (scanning_) return;
	scanning_ = true;
	if (sessions_.empty()) set_text(count_, "Reading sessions\xE2\x80\xA6");
	std::vector<HistoryRoot> roots = history_roots();
	for (const HistoryRoot& r : roots) engine_names_[r.engine] = r.name;
	run_async([this, alive = alive_, roots = std::move(roots)] {
		auto found = std::make_shared<std::vector<PastSession>>(scan_histories(roots));
		post_ui([this, alive, found] {
			if (!*alive) return;
			scanning_ = false;
			sessions_ = std::move(*found);
			// the editor's sessions on remote hosts (their history is on those hosts): listed with
			// their host, resumed by connecting there (docs/remote.md)
			for (const SessionRecord& r : host_.records()) {
				const std::string where = r.cwd.empty() ? r.repo : r.cwd;
				if (r.claude_id.empty() || !files::is_remote(fs::path(where))) continue;
				PastSession s;
				s.id = r.claude_id;
				s.engine = r.engine;
				s.title = r.title;
				s.cwd = files::generic(fs::path(where));
				s.transcript = r.transcript;
				s.updated = r.updated;
				sessions_.push_back(std::move(s));
			}
			std::stable_sort(sessions_.begin(), sessions_.end(), [](const PastSession& a, const PastSession& b) { return a.updated > b.updated; });
			if (!panel_ || !panel_->visible()) return; // a prefetch: the lists fill when the sheet opens
			// the folders of the sessions just read join the new-session list (unless the user is in it)
			if (mode_ == Mode::Workspace && !folders_touched_ && host_.folders) folders_.set(host_.folders());
			fill();
		});
	});
}

void ResumePicker::fill() {
	if (list_ == R_INVALID_ID) return;
	const char* raw = Rtext_input_get_text(filter_);
	const std::string query = raw ? raw : "";
	syncing_ = true;
	if (mode_ == Mode::Workspace) fill_folders(query);
	fill_sessions(query);
	// one list has the selection: the folders' (a new session) unless nothing is there to start in
	if (mode_ == Mode::Workspace && focus_ == Focus::Folders && folders_.shown() == 0 && !shown_.empty()) focus_ = Focus::Sessions;
	if (mode_ == Mode::Workspace && focus_ == Focus::Sessions && shown_.empty() && folders_.shown() > 0) focus_ = Focus::Folders;
	if (mode_ == Mode::Workspace) {
		if (focus_ == Focus::Folders) Rlist_view_set_selected(list_, -1);
		else Rlist_view_set_selected(folder_list_, -1);
	}
	syncing_ = false;
	show_selected_path();
}

void ResumePicker::fill_folders(const std::string& query) {
	if (folder_list_ == R_INVALID_ID) return;
	folders_.fill(folder_list_, query);
}

void ResumePicker::fill_sessions(const std::string& query) {
	// the editor's own titles: a name the user gave wins over the engine's; the others fill gaps
	std::map<std::string, std::pair<std::string, bool>> titles; // session id -> title, named by the user
	for (const SessionRecord& r : host_.records()) {
		if (!r.claude_id.empty() && !r.title.empty()) titles[r.claude_id] = { r.title, !r.custom_title.empty() };
	}
	for (PastSession& s : sessions_) {
		if (const auto it = titles.find(s.id); it != titles.end() && (s.title.empty() || it->second.second)) s.title = it->second.first;
	}
	auto engine_name = [this](const std::string& id) {
		if (const auto it = engine_names_.find(id); it != engine_names_.end()) return it->second;
		return engine::Registry::get().short_name(engine::record_engine(id));
	};
	struct Hit {
		size_t index;
		int score;
	};
	std::vector<Hit> hits;
	hits.reserve(sessions_.size());
	for (size_t i = 0; i < sessions_.size(); ++i) {
		const PastSession& s = sessions_[i];
		if (query.empty()) {
			hits.push_back({ i, 0 });
			continue;
		}
		// the session id (from the hooks, the terminal, `claude --resume <id>`): a piece of it is enough
		if (id_matches(query, s.id)) {
			hits.push_back({ i, 1000000 });
			continue;
		}
		const int title = std::max(fuzzy_rank(query, s.title), fuzzy_rank(query, s.prompt));
		const int path = fuzzy_rank(query, s.cwd);
		const int engine = fuzzy_rank(query, engine_name(s.engine));
		const int score = std::max({ title >= 0 ? title + 20 : -1, path, engine >= 0 ? engine + 10 : -1 });
		if (score >= 0) hits.push_back({ i, score });
	}
	// newest first; with a query, the best matches first and then the newest
	if (!query.empty()) {
		std::stable_sort(hits.begin(), hits.end(), [](const Hit& a, const Hit& b) { return a.score > b.score; });
	}
	shown_.clear();
	texts_.clear();
	const int64_t now = now_seconds();
	for (const Hit& h : hits) {
		const PastSession& s = sessions_[h.index];
		// its name; its engine and where it ran are the next columns
		std::string title = s.title.empty() ? std::string("(no prompt)") : s.title;
		if (title.size() > 90) {
			size_t cut = 88;
			while (cut > 0 && (static_cast<unsigned char>(title[cut]) & 0xC0) == 0x80) --cut;
			title = title.substr(0, cut) + "\xE2\x80\xA6";
		}
		std::string status;
		switch (host_.live_status(s.id)) {
		case Status::Working: status = "  \xE2\x97\x8F working"; break;
		case Status::Waiting: status = "  \xE2\x97\x86 waiting"; break;
		default: break;
		}
		// a session on a remote: its host ("⇄ SSH: acme-dev")
		std::string host;
		if (const std::string base = files::remote_base(s.cwd); !base.empty()) {
			const size_t scheme = base.find("://");
			host = "   \xE2\x87\x84 " + (scheme == std::string::npos ? base : base.substr(scheme + 3));
		}
		texts_.push_back(std::format("{}   \xC2\xB7   [{}]   \xC2\xB7   {}{}   \xC2\xB7   {}   \xC2\xB7   {}{}", title, engine_name(s.engine), folder_name(s.cwd), host,
			relative_time(now, s.updated), s.id.substr(0, 8), status));
		shown_.push_back(h.index);
	}
	Rlist_view_set_virtual_items(list_, static_cast<int>(texts_.size()), &ResumePicker::on_item_text, this);
	if (!texts_.empty()) {
		Rlist_view_set_selected(list_, 0);
		Rlist_view_scroll_to_item(list_, 0);
	}
	set_text(count_, scanning_ && sessions_.empty() ? std::string("Reading sessions\xE2\x80\xA6")
		: query.empty() ? std::format("{} sessions \xC2\xB7 every engine", sessions_.size())
		: std::format("{} of {} sessions", shown_.size(), sessions_.size()));
}

void ResumePicker::show_selected_path() {
	if (mode_ == Mode::Workspace && focus_ == Focus::Folders) {
		set_text(path_, folders_.describe(folder_list_));
		return;
	}
	const int index = Rlist_view_get_selected(list_);
	if (index < 0 || index >= static_cast<int>(shown_.size())) {
		set_text(path_, shown_.empty() && !sessions_.empty() ? "No session matches." : "");
		return;
	}
	const PastSession& s = sessions_[shown_[static_cast<size_t>(index)]];
	const bool exists = files::is_remote(fs::path(s.cwd)) || local_folder(s.cwd);
	set_text(path_, pretty_path(s.cwd) + "   \xC2\xB7   " + s.id + (exists ? "" : "   (folder not found)"));
}

void ResumePicker::focus(Focus which) {
	if (mode_ != Mode::Workspace) which = Focus::Sessions;
	focus_ = which;
	syncing_ = true;
	const Rid on = which == Focus::Folders ? folder_list_ : list_;
	const Rid off = which == Focus::Folders ? list_ : folder_list_;
	if (off != R_INVALID_ID) Rlist_view_set_selected(off, -1);
	const int count = which == Focus::Folders ? static_cast<int>(folders_.shown()) : static_cast<int>(shown_.size());
	if (on != R_INVALID_ID && count > 0 && Rlist_view_get_selected(on) < 0) {
		Rlist_view_set_selected(on, 0);
		Rlist_view_scroll_to_item(on, 0);
	}
	syncing_ = false;
	show_selected_path();
}

void ResumePicker::move(int delta) {
	const bool folders = mode_ == Mode::Workspace && focus_ == Focus::Folders;
	const Rid list = folders ? folder_list_ : list_;
	const int count = folders ? static_cast<int>(folders_.shown()) : static_cast<int>(shown_.size());
	const int current = Rlist_view_get_selected(list);
	// the two lists are one column: past the last folder is the first session, and back
	if (mode_ == Mode::Workspace) {
		if (folders && current + delta >= count && delta > 0 && !shown_.empty()) {
			syncing_ = true;
			Rlist_view_set_selected(list_, 0);
			Rlist_view_scroll_to_item(list_, 0);
			syncing_ = false;
			return focus(Focus::Sessions);
		}
		if (!folders && current + delta < 0 && delta < 0 && folders_.shown() > 0) {
			syncing_ = true;
			const int last = static_cast<int>(folders_.shown()) - 1;
			Rlist_view_set_selected(folder_list_, last);
			Rlist_view_scroll_to_item(folder_list_, last);
			syncing_ = false;
			return focus(Focus::Folders);
		}
	}
	if (count == 0) return;
	if (folders) folders_touched_ = true;
	const int index = std::clamp(std::max(0, current) + delta, 0, count - 1);
	Rlist_view_set_selected(list, index);
	Rlist_view_scroll_to_item(list, index);
	show_selected_path();
}

void ResumePicker::start_in(const fs::path& folder) {
	const std::string engine = engine_.id;
	auto start = host_.start_new;
	panel_->close();
	if (start) post_ui([start, folder, engine] { start(folder, engine); });
}

void ResumePicker::accept(bool terminal) {
	if (mode_ == Mode::Workspace && focus_ == Focus::Folders) {
		if (const fs::path* folder = folders_.selected(folder_list_)) start_in(*folder);
		return;
	}
	const int index = Rlist_view_get_selected(list_);
	if (index < 0 || index >= static_cast<int>(shown_.size())) return;
	PastSession session = sessions_[shown_[static_cast<size_t>(index)]];
	engine::Engine& eng = engine::Registry::get().engine(engine::record_engine(session.engine));
	// a terminal runs the engine's own CLI (`claude --resume`, `codex resume`): an engine without one
	// opens the session as a tab
	if (terminal && eng.resume_command(fs::path(session.cwd), session.id).empty()) {
		app_.status("{} cannot resume a session in a terminal: it opens as a tab.", engine::Registry::get().short_name(engine::record_engine(session.engine)));
		terminal = false;
	}
	// one of the engine's own sessions (Codex's ~/.codex/sessions): a copy in the editor's transcript
	// shape, so the chat shows it and the next message resumes it (its file there is never written)
	if (!session.native_format.empty()) {
		try {
			if (!adopt_native(session, eng.history().transcript(fs::path(session.cwd), session.id))) {
				app_.status("AI: cannot read that session ({}).", session.transcript);
				return;
			}
		} catch (...) {
			return;
		}
	}
	panel_->close();
	host_.resume(session, terminal);
}

const char* ResumePicker::on_item_text(Rid, int index, void* user_data) {
	auto* self = static_cast<ResumePicker*>(user_data);
	return index >= 0 && index < static_cast<int>(self->texts_.size()) ? self->texts_[static_cast<size_t>(index)].c_str() : "";
}

int ResumePicker::on_filter_event(Rid, const REvent* event, void* user_data) {
	auto* self = static_cast<ResumePicker*>(user_data);
	if (event->type != R_EVENT_KEY_DOWN) return R_FALSE;
#ifdef __APPLE__
	const bool mod = (event->modifiers & R_MOD_SUPER) != 0;
#else
	const bool mod = (event->modifiers & R_MOD_CTRL) != 0;
#endif
	switch (event->key) {
	case R_KEY_UP: self->move(-1); return R_TRUE;
	case R_KEY_DOWN: self->move(+1); return R_TRUE;
	case R_KEY_PAGE_UP: self->move(-10); return R_TRUE;
	case R_KEY_PAGE_DOWN: self->move(+10); return R_TRUE;
	case R_KEY_TAB:
		if (self->mode_ != Mode::Workspace) return R_FALSE;
		self->focus(self->focus_ == Focus::Folders ? Focus::Sessions : Focus::Folders);
		return R_TRUE;
	case R_KEY_ENTER:
	case R_KEY_KP_ENTER: self->accept(mod); return R_TRUE;
	case R_KEY_ESCAPE: self->panel_->close(); return R_TRUE;
	default: return R_FALSE;
	}
}

void ResumePicker::on_filter_changed(Rid, const char*, void* user_data) { static_cast<ResumePicker*>(user_data)->fill(); }

void ResumePicker::on_activated(Rid list, int, void* user_data) {
	auto* self = static_cast<ResumePicker*>(user_data);
	self->focus_ = list == self->folder_list_ ? Focus::Folders : Focus::Sessions;
	self->accept(false);
}

void ResumePicker::on_selection(Rid list, int index, void* user_data) {
	auto* self = static_cast<ResumePicker*>(user_data);
	if (self->syncing_) return;
	// a click in one list: it has the selection now (the other one's goes)
	const Focus which = list == self->folder_list_ ? Focus::Folders : Focus::Sessions;
	if (which == Focus::Folders) self->folders_touched_ = true;
	if (index >= 0 && which != self->focus_) self->focus(which);
	else self->show_selected_path();
}

} // namespace ed::session
