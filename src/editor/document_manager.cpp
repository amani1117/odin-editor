#include "editor/document_manager.hpp"
#include "workspace/file_kind_ui.hpp"
#include "core/modal_panel.hpp"
#include "core/crash.hpp"
#include "core/signals.hpp"
#include "session/image_preview.hpp"

#include "app/editor_app.hpp"
#include "session/sessions.hpp"
#include "browser/browser.hpp"
#include "core/files.hpp"
#include "core/raven.hpp"
#include "core/profile.hpp"
#include "editor/keymap.hpp"
#include "features/find_widget.hpp"
#include "features/outline.hpp"
#include "git/change_gutter.hpp"
#include "git/git.hpp"
#include "hub/hub.hpp"
#include "lsp/lsp_manager.hpp"
#include "core/toast.hpp"
#include "remote/host.hpp"
#include "remote/target.hpp"
#include "workspace/explorer.hpp"
#include "workspace/workspace.hpp"

#include <algorithm>
#include <cctype>

namespace ed {

namespace {

const RFileFilter kFilters[] = {
	{ "Text and code", "*.txt;*.md;*.c;*.h;*.cpp;*.hpp;*.cc;*.odin;*.zig;*.rs;*.go;*.py;*.js;*.ts;*.java;*.cs;*.json;*.toml;*.xml;*.html;*.css;*.glsl;*.frag;*.vert" },
	{ "All files", "*" },
};

} // namespace

// ---------------------------------------------------------------------------
//  Lookup
// ---------------------------------------------------------------------------

Document* DocumentManager::find_editor(Rid editor) const {
	for (const auto& doc : docs_) {
		if (doc->editor() == editor) return doc.get();
	}
	return nullptr;
}

Document* DocumentManager::find_path(const fs::path& path) const {
	for (const auto& doc : docs_) {
		if (!doc->untitled() && files::same_path(doc->path(), path)) return doc.get();
	}
	return nullptr;
}

Document* DocumentManager::current() const {
	const Pane& pane = panes_[static_cast<size_t>(active_pane_)];
	const int index = Rtab_view_get_active(pane.tabs);
	if (index < 0) return nullptr;
	return find_editor(Rtab_view_get_tab(pane.tabs, index));
}

bool DocumentManager::any_modified() const {
	return std::any_of(docs_.begin(), docs_.end(), [](const auto& doc) { return doc->modified(); });
}

void DocumentManager::update_title(Document& doc) {
	const std::string title = doc.title();
	const Rid tabs = panes_[static_cast<size_t>(doc.pane())].tabs;
	Rtab_view_set_tab_title(tabs, doc.editor(), title.c_str());
	// the file's kind before its name ("go", "xml", "h"), in the light or dark shade of the theme
	const FileKind k = doc.path().empty() ? FileKind{} : file_kind(doc.path().filename().string());
	const uint32_t c = k.word ? file_kind_rgb(k) : 0;
	Rtab_view_set_tab_icon_text(tabs, doc.editor(), k.word, static_cast<float>((c >> 16) & 0xFF) / 255.0f, static_cast<float>((c >> 8) & 0xFF) / 255.0f,
		static_cast<float>(c & 0xFF) / 255.0f, 1.0f);
}

void DocumentManager::restyle_tabs() {
	for (const auto& doc : docs_) update_title(*doc);
}

// ---------------------------------------------------------------------------
//  Editor callbacks
// ---------------------------------------------------------------------------

void DocumentManager::after_typing() {
	profile::Scope total("typing pause (UI): outline + find + lsp + gutter");
	{
		profile::Scope t("typing pause: outline.refresh");
		app_.outline().refresh();
	}
	{
		profile::Scope t("typing pause: find.refresh_highlights");
		app_.find().refresh_highlights(); // search results follow the edit
	}
	if (Document* doc = current()) {
		{
			profile::Scope t("typing pause: lsp.did_change");
			app_.lsp().did_change(*doc);
		}
		profile::Scope t("typing pause: gutter.document_changed");
		app_.git().gutter().document_changed(*doc); // changed-line marks
	}
}

void DocumentManager::on_changed(Rid editor, void* user_data) {
	auto* self = static_cast<DocumentManager*>(user_data);
	Document* doc = self->find_editor(editor);
	if (!doc || self->loading_) return;
	if (!doc->modified()) {
		doc->set_modified(true);
		self->update_title(*doc);
		self->app_.refresh_chrome();
	}
	// once typing pauses, not once per key
	self->typing_timer_.start(0.35, false, [self] { self->after_typing(); });
}

int DocumentManager::on_editor_event(Rid editor, const REvent* event, void* user_data) {
	auto* self = static_cast<DocumentManager*>(user_data);
	Document* doc = self->find_editor(editor);
	if (doc && event->type == R_EVENT_MOUSE_DOWN && doc->pane() != self->active_pane_) self->focus_pane(doc->pane());
	// Mod+click (Cmd on macOS, Ctrl elsewhere): go to definition; Mod+Alt+click: implementation.
	// The press moved the caret to the word; the release jumps (after Raven is done with it).
#ifdef __APPLE__
	constexpr Ruint kJumpMod = R_MOD_SUPER;
#else
	constexpr Ruint kJumpMod = R_MOD_CTRL;
#endif
	if (doc && event->type == R_EVENT_MOUSE_DOWN && event->button == R_MOUSE_RIGHT) {
		self->open_context_menu(*doc, *event);
		return R_TRUE;
	}
	if (doc && event->type == R_EVENT_MOUSE_DOWN && event->button == R_MOUSE_LEFT) {
		self->jump_click_ = (event->modifiers & kJumpMod) && !(event->modifiers & R_MOD_SHIFT) ? editor : R_INVALID_ID;
	}
	// once per click: the release can reach the editor more than once (bubbling)
	if (doc && event->type == R_EVENT_MOUSE_UP && event->button == R_MOUSE_LEFT && self->jump_click_ == editor) {
		self->jump_click_ = R_INVALID_ID;
		const bool implementation = (event->modifiers & R_MOD_ALT) != 0;
		EditorApp* app = &self->app_;
		post_ui([app, implementation] { app->commands().run(implementation ? "lsp.implementation" : "outline.goto_definition"); });
		return R_FALSE;
	}
	if (event->type != R_EVENT_KEY_DOWN && event->type != R_EVENT_TEXT) return R_FALSE;
	return doc && self->app_.keymap().editor_event(*doc, *event) ? R_TRUE : R_FALSE;
}

void DocumentManager::on_zoom(Rid, float zoom, void* user_data) {
	auto* self = static_cast<DocumentManager*>(user_data);
	self->app_.config().zoom = zoom;
	self->apply_options();
}

void DocumentManager::apply_options(Document& doc) {
	const Config& c = app_.config();
	const Rid e = doc.editor();
	Rtext_editor_set_line_numbers(e, c.line_numbers);
	Rtext_editor_set_word_wrap(e, c.word_wrap);
	Rtext_editor_set_tab_size(e, c.tab_size);
	Rtext_editor_set_tab_inserts_spaces(e, c.use_spaces);
	Rtext_editor_set_zoomable(e, R_TRUE);
	if (Rid font = code_font_ != R_INVALID_ID ? code_font_ : app_.code_font(); font != R_INVALID_ID) Rtext_editor_set_font(e, font, c.font_size);
	if (c.zoom > 0.0f && Rtext_editor_get_zoom(e) != c.zoom) Rtext_editor_set_zoom(e, c.zoom);
}

void DocumentManager::apply_options() {
	for (auto& doc : docs_) apply_options(*doc);
}

// ---------------------------------------------------------------------------
//  Creating and opening
// ---------------------------------------------------------------------------

Document* DocumentManager::create(int pane, std::string_view text, int untitled_number) {
	auto doc = std::make_unique<Document>(pane, untitled_number);
	++loading_;
	if (!text.empty()) doc->set_text(text);
	--loading_;
	apply_options(*doc);
	Rtext_editor_set_changed_callback(doc->editor(), &DocumentManager::on_changed, this);
	Rtext_editor_set_zoom_callback(doc->editor(), &DocumentManager::on_zoom, this);
	Rwidget_set_event_callback(doc->editor(), &DocumentManager::on_editor_event, this);
	const std::string title = doc->title();
	Rtab_view_add_tab(panes_[static_cast<size_t>(pane)].tabs, title.c_str(), doc->editor());
	docs_.push_back(std::move(doc));
	return docs_.back().get();
}

void DocumentManager::show(Document& doc) {
	if (doc.pane() != active_pane_) focus_pane(doc.pane());
	Rtab_view_show_tab(panes_[static_cast<size_t>(doc.pane())].tabs, doc.editor());
	doc.focus();
	app_.refresh_chrome();
	app_.outline().refresh();
	app_.explorer().mark_active();
}

Document* DocumentManager::create_untitled() {
	Document* doc = create(active_pane_, {}, ++untitled_counter_);
	show(*doc);
	return doc;
}

Document* DocumentManager::open(const fs::path& requested) {
	if (remote::is_remote_path(requested)) {
		const fs::path path(remote::canonical(files::generic(requested)));
		if (Document* doc = find_path(path)) {
			show(*doc);
			return doc;
		}
		open_remote(path);
		return nullptr;
	}
	std::error_code error;
	fs::path path = fs::weakly_canonical(requested, error);
	if (error) path = requested;
	if (Document* doc = find_path(path)) {
		show(*doc);
		return doc;
	}
	if (fs::is_directory(path, error)) {
		app_.workspace().open_folder(path);
		return nullptr;
	}
	// a picture: shown in a modal, not opened as text
	if (open_image(path)) return nullptr;
	// a PDF / an Office document: not text, the system's program shows it
	if (app_.hub().open_binary_deliverable(path)) return nullptr;
	// a file with merge conflicts: the resolver (ours | result | theirs), not raw markers
	if (app_.git().open_if_conflicted(path)) return nullptr;
	const auto size = fs::file_size(path, error);
	const int limit = app_.config().max_file_size_kb;
	if (!error && limit > 0 && size > static_cast<std::uintmax_t>(limit) * 1024u) {
		app_.status("{} is larger than max_file_size_kb ({} KB).", path.filename().string(), limit);
		return nullptr;
	}
	profile::Scope open_time("docs.open (total)");
	std::string text;
	if (!files::read(path, text)) {
		app_.status("Cannot read {}", files::generic(path));
		return nullptr;
	}
	Document* doc = nullptr;
	{
		profile::Scope t("docs.open: create");
		doc = create(active_pane_, text);
	}
	doc->set_path(path);
	{
		profile::Scope t("docs.open: remember_disk_state");
		doc->remember_disk_state();
	}
	update_title(*doc);
	{
		profile::Scope t("docs.open: show");
		show(*doc);
	}
	app_.workspace().touch_recent(path);
	{
		profile::Scope t("docs.open: notify_opened");
		notify_opened(*doc);
	}
	app_.status("Opened {}", app_.workspace().relative(path));
	return doc;
}

Document* DocumentManager::open_at(const fs::path& path, TextPos pos, int length) {
	app_.outline().jump_push();
	if (remote::is_remote_path(path) && !find_path(fs::path(remote::canonical(files::generic(path))))) {
		open_remote(path, pos, length); // the cursor goes there when the text arrives
		return nullptr;
	}
	Document* doc = open(path);
	if (!doc) return nullptr;
	if (length > 0) doc->select(pos, { pos.line, pos.column + length });
	else doc->set_cursor(pos);
	doc->scroll_to_line(pos.line);
	doc->focus();
	return doc;
}

void DocumentManager::reload_from_disk(Document& doc) {
	if (doc.remote()) {
		reload_remote(doc);
		return;
	}
	std::string text;
	if (doc.untitled() || !files::read(doc.path(), text)) return;
	const TextPos pos = doc.cursor();
	++loading_;
	doc.set_text(text);
	--loading_;
	doc.set_cursor(pos);
	doc.remember_disk_state();
	doc.set_modified(false);
	update_title(doc);
	app_.outline().refresh();
	app_.lsp().did_change(doc);
	app_.git().gutter().document_changed(doc);
}

void DocumentManager::reload_changed() {
	int reloaded = 0;
	std::string conflict;
	for (const auto& doc : docs_) {
		if (doc->untitled() || !doc->changed_on_disk()) continue;
		if (doc->modified()) {
			conflict = doc->name();
			doc->remember_disk_state(); // warn once per change
			continue;
		}
		reload_from_disk(*doc);
		++reloaded;
	}
	if (!conflict.empty()) app_.status("{} changed on disk and has unsaved edits (File: Reload to take the disk version)", conflict);
	else if (reloaded == 1) app_.status("Reloaded a file changed on disk");
	else if (reloaded > 1) app_.status("Reloaded {} files changed on disk", reloaded);
}

// ---------------------------------------------------------------------------
//  Saving and closing
// ---------------------------------------------------------------------------

bool DocumentManager::save(Document* doc, bool ask) {
	if (!doc) return false;
	fs::path target = doc->path();
	if (!ask && doc->remote()) return save_remote(doc, target);
	if (ask || target.empty()) {
		RFileDialogDesc desc{};
		const std::string name = doc->untitled() ? doc->name() + ".txt" : doc->name();
		const std::string folder = files::generic(app_.workspace().current_root());
		desc.parent = app_.window();
		desc.title = "Save as";
		desc.file_name = name.c_str();
		desc.directory = folder.empty() ? nullptr : folder.c_str();
		desc.filters = kFilters;
		desc.filter_count = 2;
		const crash::UiWait ui_wait; // a native modal: no hang report while it is open
		const char* chosen = Rfile_dialog_save(&desc);
		if (!chosen) return false;
		target = chosen;
	}
	// format on save: the language server first, then the save (once, without asking again)
	const Config& c = app_.config();
	// (only the Save command formats: closing and Save All write at once)
	if (c.format_on_save && format_requested_ && !formatting_before_save_ && !doc->untitled() && target == doc->path()) {
		Rid editor = doc->editor();
		formatting_before_save_ = true;
		const bool asked = app_.lsp().format_document(*doc, [this, editor] {
			if (Document* d = find_editor(editor)) save(d, false);
			formatting_before_save_ = false;
		});
		if (asked) return true;
		formatting_before_save_ = false;
	}
	clean_before_save(*doc);
	if (!files::write(target, doc->text())) {
		app_.status("Cannot write {}", files::generic(target));
		return false;
	}
	if (target != doc->path()) {
		doc->set_path(target);
		app_.workspace().touch_recent(target);
		notify_opened(*doc);
	}
	doc->remember_disk_state();
	doc->set_modified(false);
	update_title(*doc);
	app_.lsp().did_save(*doc);
	app_.git().file_changed(target);
	app_.git().refresh();
	app_.refresh_chrome();
	app_.status("Saved {}", app_.workspace().relative(target));
	app_.browser().file_saved(); // "Reload on Save"
	if (signals::wanted()) {
		signals::Signal sig;
		sig.kind = "file_saved";
		sig.dir = files::generic(app_.workspace().current_root());
		sig.vars = { { "file.path", files::generic(target) }, { "file.name", target.filename().string() },
			{ "file.rel", app_.workspace().relative(target) } };
		signals::emit(sig);
	}
	return true;
}

// trailing whitespace and the final newline ([editor] settings), as one undo step
void DocumentManager::clean_before_save(Document& doc) {
	const Config& c = app_.config();
	if (!c.trim_trailing_whitespace && !c.insert_final_newline) return;
	const std::string before(doc.text());
	std::string after;
	after.reserve(before.size() + 1);
	size_t start = 0;
	while (start <= before.size()) {
		size_t end = before.find('\n', start);
		const bool last = end == std::string::npos;
		if (last) end = before.size();
		std::string_view line = std::string_view(before).substr(start, end - start);
		const bool cr = !line.empty() && line.back() == '\r';
		if (cr) line.remove_suffix(1);
		if (c.trim_trailing_whitespace) {
			while (!line.empty() && (line.back() == ' ' || line.back() == '\t')) line.remove_suffix(1);
		}
		after.append(line);
		if (cr) after += '\r';
		if (last) break;
		after += '\n';
		start = end + 1;
	}
	if (c.insert_final_newline && !after.empty() && after.back() != '\n') after += before.find("\r\n") != std::string::npos ? "\r\n" : "\n";
	if (after == before) return;
	const TextPos cursor = doc.cursor();
	Rtext_editor_select_all(doc.editor());
	doc.insert(after);
	doc.set_cursor(cursor);
}

bool DocumentManager::save_all() {
	bool ok = true;
	for (auto& doc : docs_) {
		if (doc->modified() && !doc->untitled()) ok &= save(doc.get(), false);
	}
	return ok;
}

bool DocumentManager::confirm_close(Document& doc) {
	if (!doc.modified()) return true;
	const std::string text = "Save the changes to " + doc.name() + "?";
	const crash::UiWait ui_wait; // a native modal: no hang report while it is open
	const RMessageResult result = Rmessage_box(app_.window(), "Unsaved changes", text.c_str(), R_MESSAGE_YES_NO_CANCEL);
	if (result == R_MESSAGE_RESULT_YES) return save(&doc, false);
	return result == R_MESSAGE_RESULT_NO;
}

void DocumentManager::forget(Document& doc) {
	app_.lsp().did_close(doc);
	std::erase_if(docs_, [&](const auto& d) { return d.get() == &doc; });
}

bool DocumentManager::close(Document* doc) {
	if (!doc || !confirm_close(*doc)) return false;
	Rwidget_destroy(doc->editor());
	forget(*doc);
	app_.refresh_chrome();
	app_.outline().refresh();
	return true;
}

bool DocumentManager::close_all() {
	while (!docs_.empty()) {
		if (!close(docs_.back().get())) return false;
	}
	return true;
}

int DocumentManager::on_tab_close(Rid, int, Rid content, void* user_data) {
	auto* self = static_cast<DocumentManager*>(user_data);
	Document* doc = self->find_editor(content);
	if (!doc) return R_TRUE;
	if (!self->confirm_close(*doc)) return R_FALSE;
	self->forget(*doc);
	// the tab view deletes the page after this returns
	post_ui([self] {
		self->app_.refresh_chrome();
		self->app_.outline().refresh();
	});
	return R_TRUE;
}

int DocumentManager::on_tabs_event(Rid tabs, const REvent* event, void* user_data) {
	if (event->type != R_EVENT_MOUSE_DOWN || event->button != R_MOUSE_RIGHT) return R_FALSE;
	const int index = Rtab_view_tab_at(tabs, event->local_x, event->local_y);
	if (index < 0) return R_FALSE; // the page's own right click
	auto* self = static_cast<DocumentManager*>(user_data);
	return self->app_.sessions().tab_menu(Rtab_view_get_tab(tabs, index), event->x, event->y) ? R_TRUE : R_FALSE;
}

void DocumentManager::on_tab_changed(Rid tab_view, int, void* user_data) {
	auto* self = static_cast<DocumentManager*>(user_data);
	if (self->loading_) return;
	for (int i = 0; i < kPanes; ++i) {
		if (self->panes_[static_cast<size_t>(i)].tabs == tab_view) self->active_pane_ = i;
	}
	// most recently used tabs first (Ctrl+Tab); not while Ctrl+Tab itself walks the list
	const int active = Rtab_view_get_active(tab_view);
	const Rid content = active >= 0 ? Rtab_view_get_tab(tab_view, active) : R_INVALID_ID;
	if (content != R_INVALID_ID && !self->mru_walking_) self->touch_mru(content);
	self->app_.refresh_chrome();
	self->app_.outline().refresh();
	self->app_.explorer().mark_active();
}

void DocumentManager::touch_mru(Rid content) {
	std::erase(mru_, content);
	mru_.insert(mru_.begin(), content);
	if (mru_.size() > 64) mru_.resize(64);
}

// Ctrl+Tab: the previous tab; pressed again within a moment, one further back
// (Ctrl+Shift+Tab the other way). The order settles when the walk ends.
const std::vector<Rid>& DocumentManager::tabs_by_recency() {
	// tabs that are gone leave the list
	std::erase_if(mru_, [this](Rid content) {
		for (const Pane& pane : panes_) {
			if (Rtab_view_find_tab(pane.tabs, content) >= 0) return false;
		}
		return true;
	});
	// tabs never activated yet (opened in the background) go at the end
	for (const Pane& pane : panes_) {
		for (int i = 0; i < Rtab_view_get_tab_count(pane.tabs); ++i) {
			const Rid content = Rtab_view_get_tab(pane.tabs, i);
			if (std::find(mru_.begin(), mru_.end(), content) == mru_.end()) mru_.push_back(content);
		}
	}
	return mru_;
}

int DocumentManager::pane_of_tab(Rid content) const {
	for (int i = 0; i < kPanes; ++i) {
		if (Rtab_view_find_tab(panes_[static_cast<size_t>(i)].tabs, content) >= 0) return i;
	}
	return -1;
}

void DocumentManager::show_tab(Rid content) {
	const int pane = pane_of_tab(content);
	if (pane < 0) return;
	active_pane_ = pane;
	Rtab_view_set_active(panes_[static_cast<size_t>(pane)].tabs, Rtab_view_find_tab(panes_[static_cast<size_t>(pane)].tabs, content));
	if (Document* doc = find_editor(content)) doc->focus();
	else Rwidget_focus(content);
	touch_mru(content);
}

bool DocumentManager::close_tab(Rid content) {
	if (Document* doc = find_editor(content)) return close(doc); // asks about unsaved edits
	if (pane_of_tab(content) < 0) return false;
	Rwidget_destroy(content); // an agent / diff tab: its owner sees its widget go
	return true;
}

void DocumentManager::switch_recent_tab(int direction) {
	tabs_by_recency();
	if (mru_.size() < 2) return;
	if (!mru_walking_) mru_index_ = 0;
	const int count = static_cast<int>(mru_.size());
	mru_index_ = ((mru_index_ + direction) % count + count) % count;
	if (mru_index_ == 0) mru_index_ = direction > 0 ? 1 : count - 1;
	const Rid target = mru_[static_cast<size_t>(mru_index_)];
	mru_walking_ = true;
	for (int i = 0; i < kPanes; ++i) {
		const int index = Rtab_view_find_tab(panes_[static_cast<size_t>(i)].tabs, target);
		if (index < 0) continue;
		active_pane_ = i;
		Rtab_view_set_active(panes_[static_cast<size_t>(i)].tabs, index);
		if (Document* doc = find_editor(target)) doc->focus();
		else Rwidget_focus(target);
		break;
	}
	// the walk ends after a pause: the tab reached becomes the most recent
	mru_timer_.start(0.9, false, [this, target] {
		mru_walking_ = false;
		touch_mru(target);
	});
}

// ---------------------------------------------------------------------------
//  Panes and tabs
// ---------------------------------------------------------------------------

void DocumentManager::focus_pane(int pane) {
	if (pane < 0 || pane >= kPanes || (pane == 1 && !split_visible_)) return;
	active_pane_ = pane;
	if (Document* doc = current()) doc->focus();
	app_.refresh_chrome();
	app_.outline().refresh();
}

void DocumentManager::toggle_split() {
	if (!split_visible_) {
		Document* front = current();
		split_visible_ = true;
		set_visible(panes_[1].box, true);
		active_pane_ = 1;
		// the new pane starts with a second view of the file in front (Odin: Ctrl+W)
		if (front && !front->untitled()) {
			Document* copy = create(1, front->text());
			copy->set_path(front->path());
			copy->set_modified(front->modified());
			copy->remember_disk_state();
			update_title(*copy);
			show(*copy);
		}
		app_.status("Split editor.");
	} else {
		// fold the second pane: its tabs move back to the first
		std::vector<Document*> moving;
		for (auto& doc : docs_) {
			if (doc->pane() == 1) moving.push_back(doc.get());
		}
		for (Document* doc : moving) {
			Document* twin = nullptr;
			for (auto& other : docs_) {
				if (other.get() != doc && other->pane() == 0 && !doc->untitled() && files::same_path(other->path(), doc->path())) twin = other.get();
			}
			if (twin && !doc->modified()) {
				Rwidget_destroy(doc->editor());
				forget(*doc);
				continue;
			}
			Rwidget_remove_child(panes_[1].tabs, doc->editor());
			doc->set_pane(0);
			const std::string title = doc->title();
			Rtab_view_add_tab(panes_[0].tabs, title.c_str(), doc->editor());
			update_title(*doc);
		}
		split_visible_ = false;
		set_visible(panes_[1].box, false);
		active_pane_ = 0;
		app_.status("Closed the split.");
	}
	app_.refresh_chrome();
}

void DocumentManager::cycle_tabs(int step) {
	const Pane& pane = panes_[static_cast<size_t>(active_pane_)];
	const int count = Rtab_view_get_tab_count(pane.tabs);
	if (count <= 1) return;
	const int index = ((Rtab_view_get_active(pane.tabs) + step) % count + count) % count;
	Rtab_view_set_active(pane.tabs, index);
	if (Document* doc = current()) doc->focus();
}

void DocumentManager::go_to_tab(int index) {
	const Pane& pane = panes_[static_cast<size_t>(active_pane_)];
	const int count = Rtab_view_get_tab_count(pane.tabs);
	if (count <= 0) return;
	if (index < 0) index = count - 1; // the last one
	if (index >= count) return;
	Rtab_view_set_active(pane.tabs, index);
	if (Document* doc = current()) doc->focus();
}

void DocumentManager::path_renamed(const fs::path& from, const fs::path* to) {
	const std::string prefix = files::generic(from);
	for (auto& doc : docs_) {
		if (doc->untitled()) continue;
		const std::string path = files::generic(doc->path());
		if (path.compare(0, prefix.size(), prefix) != 0 || (path.size() > prefix.size() && path[prefix.size()] != '/')) continue;
		if (to) {
			// the server knew it by its old URI
			app_.lsp().did_close(*doc);
			doc->set_path(fs::path(files::generic(*to) + path.substr(prefix.size())));
			notify_opened(*doc);
		} else {
			doc->set_modified(true); // deleted: the text stays, unsaved
		}
		update_title(*doc);
	}
	app_.refresh_chrome();
}

// ---------------------------------------------------------------------------
//  Editing commands (Odin keys: Ctrl+D delete line, Shift+Alt+Up/Down move)
// ---------------------------------------------------------------------------

void DocumentManager::delete_line() {
	Document* doc = current();
	if (!doc) return;
	TextRange range;
	if (!doc->selection(range)) range.from = range.to = doc->cursor();
	const int first = range.from.line, last = range.to.line, count = doc->line_count();
	if (last + 1 < count) doc->replace({ { first, 0 }, { last + 1, 0 } }, "");
	else if (first > 0) doc->replace({ { first - 1, static_cast<int>(doc->line(first - 1).size()) }, { last, static_cast<int>(doc->line(last).size()) } }, "");
	else doc->replace({ { 0, 0 }, { last, static_cast<int>(doc->line(last).size()) } }, "");
	doc->set_cursor({ std::min(first, doc->line_count() - 1), 0 });
}

void DocumentManager::move_lines(int direction) {
	Document* doc = current();
	if (!doc) return;
	const TextPos caret = doc->cursor();
	TextRange range;
	const bool has_selection = doc->selection(range);
	if (!has_selection) range.from = range.to = caret;
	else if (range.to.column == 0 && range.to.line > range.from.line) range.to.line--;
	const int first = range.from.line, last = range.to.line, count = doc->line_count();
	if ((direction < 0 && first == 0) || (direction > 0 && last + 1 >= count)) return;
	const int a = direction < 0 ? first - 1 : first;
	const int b = direction < 0 ? last : last + 1;
	std::string block;
	auto append = [&](int line, bool newline) {
		block += doc->line(line);
		if (newline) block += '\n';
	};
	if (direction < 0) {
		for (int i = first; i <= last; ++i) append(i, true);
		append(a, false);
	} else {
		append(b, true);
		for (int i = first; i <= last; ++i) append(i, i < last);
	}
	doc->replace({ { a, 0 }, { b, static_cast<int>(doc->line(b).size()) } }, block);
	if (has_selection) doc->select({ first + direction, 0 }, { last + direction + 1, 0 });
	else doc->set_cursor({ caret.line + direction, caret.column });
}

void DocumentManager::zoom(float factor) {
	float& z = app_.config().zoom;
	z = factor == 0.0f ? 1.0f : std::clamp((z > 0.0f ? z : 1.0f) * factor, 0.5f, 3.0f);
	apply_options();
}

void DocumentManager::open_dialog() {
	RFileDialogDesc desc{};
	const std::string folder = files::generic(app_.workspace().current_root());
	desc.parent = app_.window();
	desc.title = "Open files";
	desc.directory = folder.empty() ? nullptr : folder.c_str();
	desc.filters = kFilters;
	desc.filter_count = 2;
	desc.flags = R_FILE_DIALOG_MULTIPLE;
	const crash::UiWait ui_wait; // a native modal: no hang report while it is open
	if (!Rfile_dialog_open(&desc)) return;
	std::vector<std::string> chosen;
	for (int i = 0; i < Rfile_dialog_get_result_count(); ++i) chosen.emplace_back(Rfile_dialog_get_result(i));
	for (const auto& path : chosen) open(path);
}

void DocumentManager::init() {
	static const char* const names[kPanes][6] = {
		{ "pane0", "pane0.tabs", "pane0.state", "pane0.info", "pane0.cursors", "pane0.mode" },
		{ "pane1", "pane1.tabs", "pane1.state", "pane1.info", "pane1.cursors", "pane1.mode" },
	};
	for (int i = 0; i < kPanes; ++i) {
		Pane& pane = panes_[static_cast<size_t>(i)];
		pane.box = app_.widget(names[i][0]);
		pane.tabs = app_.widget(names[i][1]);
		pane.state = app_.widget(names[i][2]);
		pane.info = app_.widget(names[i][3]);
		pane.cursors = app_.widget(names[i][4]);
		pane.mode = app_.widget(names[i][5]);
		Rtab_view_set_close_callback(pane.tabs, &DocumentManager::on_tab_close, this);
		Rtab_view_set_changed_callback(pane.tabs, &DocumentManager::on_tab_changed, this);
		Rwidget_set_event_callback(pane.tabs, &DocumentManager::on_tabs_event, this);
	}

	auto& c = app_.commands();
	auto with_doc = [this](void (*fn)(Document&)) {
		return [this, fn] {
			if (Document* doc = current()) fn(*doc);
		};
	};
	c.add("file.new", "New File", "Mod+N", [this] { create_untitled(); });
	c.add("file.open", "Open File...", "Mod+Alt+P", [this] { open_dialog(); });
	c.add("file.save", "Save", "Mod+S", [this] {
		format_requested_ = true;
		save(current(), false);
		format_requested_ = false;
	});
	c.add("file.save_as", "Save As...", "Mod+Shift+S", [this] { save(current(), true); });
	c.add("file.save_all", "Save All", "Mod+Alt+S", [this] { save_all(); });
	// Mod+W closes what is in front: a sheet / drawer / modal first, the tab when none is open
	c.add("file.close", "Close Tab (or the sheet in front)", "Mod+W", [this] {
		if (ModalPanel::close_front(app_.window())) return;
		close(current());
	});
	c.add("file.reload", "Reload File From Disk", "", [this] {
		Document* doc = current();
		if (!doc || doc->untitled()) return;
		const crash::UiWait ui_wait; // a native modal: no hang report while it is open
		if (doc->modified() && Rmessage_box(app_.window(), "Reload", "Discard the changes and read the file again?", R_MESSAGE_OK_CANCEL) != R_MESSAGE_RESULT_OK) return;
		reload_from_disk(*doc);
	});
	c.add("tab.recent", "Switch to Previous Tab", "Ctrl+Tab", [this] { switch_recent_tab(+1); });
	c.add("tab.recent_back", "Switch to Next Recent Tab", "Ctrl+Shift+Tab", [this] { switch_recent_tab(-1); });
	c.add("edit.copy", "Copy", "", [this] {
		if (Document* doc = current(); doc && !doc->selected_text().empty()) Rclipboard_set_text(doc->selected_text().c_str());
	});
	c.add("edit.cut", "Cut", "", [this] {
		Document* doc = current();
		if (!doc) return;
		const std::string text = doc->selected_text();
		if (text.empty()) return;
		Rclipboard_set_text(text.c_str());
		doc->insert("");
	});
	c.add("edit.paste", "Paste", "", [this] {
		Document* doc = current();
		const char* text = Rclipboard_get_text();
		if (doc && text && *text) doc->insert(text);
	});
	c.add("file.copy_path", "Copy Path", "", [this] {
		if (Document* doc = current(); doc && !doc->untitled()) {
			Rclipboard_set_text(files::generic(doc->path()).c_str());
			app_.status("Copied {}", files::generic(doc->path()));
		}
	});
	c.add("tab.next", "Next Tab", "Mod+PgDn", [this] { cycle_tabs(1); });
	c.add("tab.prev", "Previous Tab", "Mod+PgUp", [this] { cycle_tabs(-1); });
	// Mod+1..8: that tab of the pane in front; Mod+9: its last tab (as browsers do)
	for (int n = 1; n <= 9; ++n) {
		c.add(std::format("tab.go{}", n), n == 9 ? std::string("Go to Last Tab") : std::format("Go to Tab {}", n), std::format("Mod+{}", n),
			[this, n] { go_to_tab(n == 9 ? -1 : n - 1); });
	}
	c.add("pane.split", "Split Vertical", "Mod+\\", [this] { toggle_split(); });
	c.add("pane.close", "Close Split", "Mod+Shift+W", [this] { if (split_visible_) toggle_split(); });
	c.add("pane.next", "Next Pane", "Mod+O", [this] { if (split_visible_) focus_pane(1 - active_pane_); });
	c.add("view.numbers", "Toggle Line Numbers", "Mod+Shift+L", [this] {
		app_.config().line_numbers = !app_.config().line_numbers;
		apply_options();
	});
	c.add("view.wrap", "Toggle Word Wrap", "Alt+Z", [this] {
		app_.config().word_wrap = !app_.config().word_wrap;
		apply_options();
	});
	c.add("view.zoom_in", "Zoom In", "Mod+=", [this] { zoom(1.1f); });
	c.add("view.zoom_out", "Zoom Out", "Mod+-", [this] { zoom(1.0f / 1.1f); });
	c.add("view.zoom_reset", "Reset Zoom", "Mod+0", [this] { zoom(0.0f); });
	c.add("view.markdown", "Toggle Markdown Preview", "Mod+Shift+V", with_doc([](Document& d) {
		Rtext_editor_set_markdown(d.editor(), !Rtext_editor_get_markdown(d.editor()));
	}));
	c.add("edit.delete_line", "Delete Line", "Mod+D", [this] { delete_line(); });
	c.add("edit.move_up", "Move Line Up", "Shift+Alt+Up", [this] { move_lines(-1); });
	c.add("edit.move_down", "Move Line Down", "Shift+Alt+Down", [this] { move_lines(1); });
	c.add("edit.undo", "Undo", "", with_doc([](Document& d) { Rtext_editor_undo(d.editor()); }));
	c.add("edit.redo", "Redo", "", with_doc([](Document& d) { Rtext_editor_redo(d.editor()); }));
	c.add("edit.select_all", "Select All", "", with_doc([](Document& d) { Rtext_editor_select_all(d.editor()); }));
	c.add("edit.complete", "Trigger Completion", "Ctrl+Space", with_doc([](Document& d) { Rtext_editor_show_completions(d.editor()); }));
}

// ---------------------------------------------------------------------------
//  Remote files (docs/remote.md): through the Host of their target, never on the UI thread
// ---------------------------------------------------------------------------

void DocumentManager::open_remote(const fs::path& requested, std::optional<TextPos> pos, int length) {
	const fs::path path(remote::canonical(files::generic(requested)));
	const std::string key = files::generic(path);
	if (Document* doc = find_path(path)) {
		show(*doc);
		if (pos) {
			if (length > 0) doc->select(*pos, { pos->line, pos->column + length });
			else doc->set_cursor(*pos);
			doc->scroll_to_line(pos->line);
		}
		return;
	}
	const remote::Located located = remote::host_for(path);
	if (!located.host || !located.host->connected()) {
		app_.status("{}: not connected to {} (connect from the target selector in the header)", path.filename().string(), remote::key_of(key));
		return;
	}
	if (std::find(remote_opening_.begin(), remote_opening_.end(), key) != remote_opening_.end()) return;
	remote_opening_.push_back(key);
	app_.status("Opening {}…", app_.workspace().relative(path));
	std::weak_ptr<bool> alive = alive_;
	located.host->read(located.path, [this, alive, path, key, pos, length](remote::Result<remote::FileData> result) {
		auto shared = std::make_shared<remote::Result<remote::FileData>>(std::move(result));
		post_ui([this, alive, path, key, pos, length, shared] {
			if (alive.expired()) return;
			std::erase(remote_opening_, key);
			if (!shared->ok()) {
				if (shared->error->code == "EISDIR") app_.workspace().open_folder(path);
				else app_.status("Cannot open {}: {}", app_.workspace().relative(path), shared->error->message);
				return;
			}
			const int limit = app_.config().max_file_size_kb;
			if (limit > 0 && shared->value.data.size() > static_cast<size_t>(limit) * 1024u) {
				app_.status("{} is larger than max_file_size_kb ({} KB).", path.filename().string(), limit);
				return;
			}
			if (Document* open = find_path(path)) { // opened meanwhile
				show(*open);
				return;
			}
			Document* doc = create(active_pane_, shared->value.data);
			doc->set_path(path);
			doc->set_remote_stamp(shared->value.stat.size, shared->value.stat.mtime_ns);
			update_title(*doc);
			show(*doc);
			app_.workspace().touch_recent(path);
			notify_opened(*doc);
			if (pos) {
				if (length > 0) doc->select(*pos, { pos->line, pos->column + length });
				else doc->set_cursor(*pos);
				doc->scroll_to_line(pos->line);
				doc->focus();
			}
			app_.status("Opened {}", app_.workspace().relative(path));
		});
	});
}

void DocumentManager::reload_remote(Document& doc) {
	const remote::Located located = remote::host_for(doc.path());
	if (!located.host || !located.host->connected()) {
		app_.status("Cannot reload {}: not connected", doc.name());
		return;
	}
	const Rid editor = doc.editor();
	std::weak_ptr<bool> alive = alive_;
	located.host->read(located.path, [this, alive, editor](remote::Result<remote::FileData> result) {
		auto shared = std::make_shared<remote::Result<remote::FileData>>(std::move(result));
		post_ui([this, alive, editor, shared] {
			if (alive.expired()) return;
			Document* doc = find_editor(editor);
			if (!doc) return;
			if (!shared->ok()) {
				app_.status("Cannot reload {}: {}", doc->name(), shared->error->message);
				return;
			}
			const TextPos pos = doc->cursor();
			++loading_;
			doc->set_text(shared->value.data);
			--loading_;
			doc->set_cursor(pos);
			doc->set_remote_stamp(shared->value.stat.size, shared->value.stat.mtime_ns);
			doc->set_modified(false);
			update_title(*doc);
			app_.outline().refresh();
		});
	});
}

void DocumentManager::remote_file_changed(const fs::path& path, bool deleted) {
	Document* doc = find_path(path);
	if (!doc) return;
	if (deleted) {
		doc->clear_remote_stamp();
		app_.status("{} was deleted on the remote{}", doc->name(), doc->modified() ? ": saving writes it again" : "");
		return;
	}
	// our own save comes back as a change too: only a file that is no longer the one we know counts
	const remote::Located located = remote::host_for(path);
	if (!located.host) return;
	const Rid editor = doc->editor();
	std::weak_ptr<bool> alive = alive_;
	located.host->stat(located.path, [this, alive, editor](remote::Result<remote::FileStat> st) {
		if (!st.ok() || !st.value.exists) return;
		post_ui([this, alive, editor, st] {
			if (alive.expired()) return;
			Document* doc = find_editor(editor);
			if (!doc || (doc->has_remote_stamp() && doc->remote_size() == st.value.size && doc->remote_mtime() == st.value.mtime_ns)) return;
			if (doc->modified()) {
				app_.status("{} changed on the remote and has unsaved edits (File: Reload to take the remote version)", doc->name());
				return;
			}
			reload_remote(*doc);
			app_.status("Reloaded {} (changed on the remote)", doc->name());
		});
	});
}

bool DocumentManager::save_remote(Document* doc, const fs::path& target) {
	const remote::Located located = remote::host_for(target);
	if (!located.host || !located.host->connected()) {
		app_.toast().show(Toast::Kind::Error, std::format("Not connected: {} is not saved (your edits stay here)", doc->name()));
		return false;
	}
	clean_before_save(*doc);
	struct Save {
		std::string text, name, path;
		size_t hash = 0;
		Rid editor = R_INVALID_ID;
	};
	auto save = std::make_shared<Save>();
	save->text = std::string(doc->text());
	save->hash = std::hash<std::string_view>{}(save->text);
	save->editor = doc->editor();
	save->name = doc->name();
	save->path = files::generic(target);
	std::optional<remote::FileStat> expect;
	if (doc->has_remote_stamp()) {
		remote::FileStat st;
		st.exists = true;
		st.size = doc->remote_size();
		st.mtime_ns = doc->remote_mtime();
		expect = st;
	}
	std::weak_ptr<bool> alive = alive_;
	auto host = located.host;
	auto finish = std::make_shared<std::function<void(remote::Result<remote::FileStat>)>>();
	*finish = [this, alive, save, host, located, finish](remote::Result<remote::FileStat> result) {
		post_ui([this, alive, save, host, located, finish, result] {
			// the callback refers to itself for the overwrite after a conflict: let go of it at the end
			bool retried = false;
			struct Release {
				std::shared_ptr<std::function<void(remote::Result<remote::FileStat>)>> f;
				bool& retried;
				~Release() {
					if (!retried) *f = nullptr;
				}
			} release{ finish, retried };
			if (alive.expired()) return;
			Document* doc = find_editor(save->editor);
			if (result.ok()) {
				if (doc) {
					doc->set_remote_stamp(result.value.size, result.value.mtime_ns);
					// edits made while it was being written keep the tab modified
					if (std::hash<std::string_view>{}(doc->text()) == save->hash) doc->set_modified(false);
					update_title(*doc);
					app_.refresh_chrome();
				}
				app_.status("Saved {}", app_.workspace().relative(fs::path(save->path)));
				return;
			}
			if (result.error->code == "CONFLICT" && doc) {
				const crash::UiWait ui_wait; // a native modal: no hang report while it is open
				const RMessageResult choice = Rmessage_box(app_.window(), "File changed on the remote",
					(save->name + " changed on the remote since it was opened here.\n\nYes: overwrite it with your version\nNo: reload the remote version (your edits are dropped)\nCancel: keep editing").c_str(),
					R_MESSAGE_YES_NO_CANCEL);
				if (choice == R_MESSAGE_RESULT_YES) {
					retried = true;
					host->write(located.path, save->text, std::nullopt, *finish);
				}
				else if (choice == R_MESSAGE_RESULT_NO) reload_remote(*doc);
				return;
			}
			if (!doc) {
				// the tab was closed while it was being saved: the text is kept on this computer
				const fs::path backup = files::config_dir() / "remote-unsaved" / save->name;
				std::error_code error;
				fs::create_directories(backup.parent_path(), error);
				files::write(backup, save->text);
				app_.toast().show(Toast::Kind::Error, std::format("{} could not be saved ({}); a copy is in {}", save->name, result.error->message, files::generic(backup)));
				return;
			}
			app_.toast().show(Toast::Kind::Error, std::format("Cannot save {}: {}", save->name, result.error->message));
		});
	};
	app_.status("Saving {}…", doc->name());
	host->write(located.path, save->text, expect, *finish);
	return true;
}

void DocumentManager::notify_opened(Document& doc) {
	app_.lsp().did_open(doc);
	app_.git().gutter().document_changed(doc);
	for (const auto& listener : opened_listeners_) listener(doc);
}

// ---------------------------------------------------------------------------
//  Mod + hover: the word under the pointer as a link
// ---------------------------------------------------------------------------

namespace {
#ifdef __APPLE__
constexpr Ruint kLinkMod = R_MOD_SUPER;
#else
constexpr Ruint kLinkMod = R_MOD_CTRL;
#endif

bool is_ident(char c) { return std::isalnum(static_cast<unsigned char>(c)) || c == '_' || static_cast<unsigned char>(c) >= 0x80; }
} // namespace

void DocumentManager::link_hover(const REvent& event) {
	switch (event.type) {
	case R_EVENT_MOUSE_MOVE: {
		// which editor is under the pointer (the target is the deepest widget there)
		hover_editor_ = find_editor(event.target) ? event.target : R_INVALID_ID;
		hover_x_ = event.x;
		hover_y_ = event.y;
		show_link((event.modifiers & kLinkMod) && !(event.modifiers & R_MOD_SHIFT));
		break;
	}
	case R_EVENT_KEY_DOWN:
	case R_EVENT_KEY_UP:
		show_link((event.modifiers & kLinkMod) && !(event.modifiers & R_MOD_SHIFT) && event.type == R_EVENT_KEY_DOWN &&
			(event.key == R_KEY_LEFT_SUPER || event.key == R_KEY_RIGHT_SUPER || event.key == R_KEY_LEFT_CTRL || event.key == R_KEY_RIGHT_CTRL));
		break;
	case R_EVENT_MOUSE_LEAVE:
		if (event.target == hover_editor_) hover_editor_ = R_INVALID_ID;
		show_link(false);
		break;
	default: break;
	}
}

void DocumentManager::show_link(bool mod_down) {
	auto clear = [this] {
		if (link_editor_ != R_INVALID_ID && Rwidget_is_valid(link_editor_)) {
			Rtext_editor_set_link(link_editor_, -1, 0, 0);
			Rwidget_set_cursor(link_editor_, R_CURSOR_IBEAM);
		}
		link_editor_ = R_INVALID_ID;
	};
	if (!mod_down || hover_editor_ == R_INVALID_ID || !Rwidget_is_valid(hover_editor_)) {
		clear();
		return;
	}
	float x = 0, y = 0, w = 0, h = 0;
	Rwidget_get_rect(hover_editor_, &x, &y, &w, &h);
	int line = 0, column = 0;
	if (!Rtext_editor_get_position_at(hover_editor_, hover_x_ - x, hover_y_ - y, &line, &column)) {
		clear();
		return;
	}
	const char* text = Rtext_editor_get_line(hover_editor_, line);
	const std::string_view l = text ? text : "";
	int from = std::min(column, static_cast<int>(l.size())), to = from;
	while (from > 0 && is_ident(l[static_cast<size_t>(from - 1)])) --from;
	while (to < static_cast<int>(l.size()) && is_ident(l[static_cast<size_t>(to)])) ++to;
	if (to <= from || std::isdigit(static_cast<unsigned char>(l[static_cast<size_t>(from)]))) {
		clear();
		return;
	}
	if (link_editor_ != hover_editor_) clear();
	link_editor_ = hover_editor_;
	Rtext_editor_set_link(hover_editor_, line, from, to);
	Rwidget_set_cursor(hover_editor_, R_CURSOR_HAND);
}

// ---------------------------------------------------------------------------
//  Right click in an editor: navigation, refactoring, git, clipboard
// ---------------------------------------------------------------------------

void DocumentManager::open_context_menu(Document& doc, const REvent& event) {
	// the caret goes where the click was, unless it was inside the selection
	int line = 0, column = 0;
	if (Rtext_editor_get_position_at(doc.editor(), event.local_x, event.local_y, &line, &column)) {
		TextRange range;
		const TextPos at{ line, column };
		if (!doc.selection(range) || at < range.from || range.to < at) doc.set_cursor(at);
	}
	doc.focus();
	if (context_menu_ != R_INVALID_ID) Rwidget_destroy(context_menu_);
	context_menu_ = Rwidget_create(R_WIDGET_MENU);
	auto add = [this](Rid menu, const char* text, const char* action) {
		const Rid item = Rmenu_add_item(menu, text);
		Rwidget_set_action(item, action);
		// the shortcut beside it, from the command registry
		if (const Command* c = app_.commands().find(action); c && !c->keys.empty()) {
			RKey key;
			Ruint mods;
			if (CommandRegistry::parse(c->keys, key, mods)) Rmenu_item_set_shortcut(item, key, mods);
		}
	};
	const Rid m = context_menu_;
	add(m, "Go to Definition", "outline.goto_definition");
	add(m, "Go to Implementation", "lsp.implementation");
	add(m, "Go to Type Definition", "lsp.type_definition");
	add(m, "Find References", "outline.references");
	add(m, "Go to Symbol in File...", "outline.focus");
	Rmenu_add_separator(m);
	const Rid refactor = Rmenu_add_menu(m, "Refactor");
	add(refactor, "Rename Symbol...", "lsp.rename");
	add(refactor, "Code Actions...", "lsp.code_actions");
	add(refactor, "Format Document", "lsp.format");
	add(refactor, "Show Hover", "lsp.hover");
	const Rid git = Rmenu_add_menu(m, "Git");
	add(git, "Toggle Blame", "git.blame_toggle");
	add(git, "Blame This Line", "git.blame_line");
	add(git, "Show Commit of This Line", "git.blame_commit");
	add(git, "Diff of This File", "git.diff_file");
	add(git, "History", "git.history");
	add(m, "Split Right", "pane.split");
	Rmenu_add_separator(m);
	add(m, "Cut", "edit.cut");
	add(m, "Copy", "edit.copy");
	add(m, "Paste", "edit.paste");
	Rmenu_add_separator(m);
	add(m, "Send to AI Session", "claude.send_file");
	add(m, "Copy Path", "file.copy_path");
	Rmenu_open(m, app_.window(), event.x, event.y);
}

} // namespace ed

namespace ed {

bool DocumentManager::open_image(const fs::path& path) {
	std::string ext = path.extension().string();
	std::transform(ext.begin(), ext.end(), ext.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
	const char* media = ext == ".png" ? "image/png" : ext == ".jpg" || ext == ".jpeg" ? "image/jpeg" : ext == ".gif" ? "image/gif"
		: ext == ".bmp" ? "image/bmp" : ext == ".webp" ? "image/webp" : nullptr;
	if (!media) return false;
	std::weak_ptr<bool> alive = alive_;
	const std::string type = media;
	run_async([this, alive, path, type] {
		auto image = std::make_shared<session::BlockImage>();
		image->name = path.filename().string();
		image->media_type = type;
		if (!files::read(path, image->data)) return;
		post_ui([this, alive, image] {
			const auto a = alive.lock();
			if (!a || !*a) return;
			if (!image_preview_) {
				const Rid find = app_.widget("findwidget");
				const Rid overlay = find != R_INVALID_ID ? Rwidget_get_parent(find) : R_INVALID_ID;
				if (overlay == R_INVALID_ID) return;
				image_preview_ = std::make_unique<session::ImagePreview>(overlay, files::generic(app_.ui_dir()));
			}
			image_preview_->open(image);
		});
	});
	return true;
}

} // namespace ed
