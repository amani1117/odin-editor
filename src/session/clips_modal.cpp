#include "session/clips_modal.hpp"

#include "app/editor_app.hpp"
#include "core/files.hpp"
#include "core/modal_panel.hpp"
#include "core/raven.hpp"
#include "core/toast.hpp"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <ctime>
#include <format>

namespace ed::session {

namespace {

enum Do : int { kCopy, kInsert, kJump, kEdit, kDelete, kCopyAll, kAdd, kSave, kCancel };

std::string lower(std::string s) {
	std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
	return s;
}

// "13:02" today, "24 Nov 13:02" before
std::string when(int64_t seconds) {
	if (seconds <= 0) return {};
	const std::time_t t = static_cast<std::time_t>(seconds), now = std::time(nullptr);
	std::tm at{}, today{};
#ifdef _WIN32
	localtime_s(&at, &t);
	localtime_s(&today, &now);
#else
	localtime_r(&t, &at);
	localtime_r(&now, &today);
#endif
	char buffer[32];
	const bool same_day = at.tm_year == today.tm_year && at.tm_yday == today.tm_yday;
	std::strftime(buffer, sizeof(buffer), same_day ? "%H:%M" : "%d %b %H:%M", &at);
	return buffer;
}

// one line for the list: the title cut, then who said it and when
std::string row_text(const Clip& c) {
	std::string title = c.title();
	if (title.size() > 90) {
		size_t cut = 88;
		while (cut > 0 && (static_cast<unsigned char>(title[cut]) & 0xC0) == 0x80) --cut;
		title = title.substr(0, cut) + "\xE2\x80\xA6";
	}
	size_t lines = static_cast<size_t>(std::count(c.text.begin(), c.text.end(), '\n')) + 1;
	if (!c.text.empty() && c.text.back() == '\n') --lines;
	std::string meta;
	if (!c.source.empty()) meta = (c.emoji.empty() ? "" : c.emoji + " ") + c.source;
	if (const std::string w = when(c.created); !w.empty()) meta += (meta.empty() ? "" : " \xC2\xB7 ") + w;
	if (lines > 1) meta += std::format(" \xC2\xB7 {} lines", lines);
	return title + "      " + meta;
}

} // namespace

ClipsModal::ClipsModal(EditorApp& app, Host host) : app_(app), host_(std::move(host)) {}

ClipsModal::~ClipsModal() = default;

bool ClipsModal::build() {
	if (root_ != R_INVALID_ID) return true;
	const Rid find = app_.widget("findwidget");
	const Rid overlay = find != R_INVALID_ID ? Rwidget_get_parent(find) : R_INVALID_ID;
	if (overlay == R_INVALID_ID) return false;
	modal_ = std::make_unique<ModalPanel>(overlay, files::generic(app_.ui_dir()), "Session Clips", "pin", "clips.content");
	modal_->set_drawer(true); // the clips beside the conversation
	modal_->set_size_policy("drawer.clips", 0.38f, 1.0f);
	const std::string path = files::generic(app_.ui_dir() / "panels" / "clips.xml");
	root_ = Rwidget_create_from_xml_file(path.c_str());
	if (root_ == R_INVALID_ID) return false;
	Rwidget_add_child(modal_->content(), root_);
	Rslot_set_fill(root_, 1.0f);
	filter_ = Rwidget_find(root_, "clips.filter");
	list_ = Rwidget_find(root_, "clips.list");
	preview_ = Rwidget_find(root_, "clips.preview");
	count_ = Rwidget_find(root_, "clips.count");
	empty_ = Rwidget_find(root_, "clips.empty");
	edit_box_ = Rwidget_find(root_, "clips.edit");
	edit_label_ = Rwidget_find(root_, "clips.edit.label");
	// the clip's text: a plain text editor, the code font
	edit_text_ = Rtext_editor_create(nullptr);
	Rtext_editor_set_line_numbers(edit_text_, R_FALSE);
	Rtext_editor_set_word_wrap(edit_text_, R_TRUE);
	Rtext_editor_set_completion(edit_text_, R_FALSE);
	Rtext_editor_set_auto_pairs(edit_text_, R_FALSE);
	if (app_.code_font() != R_INVALID_ID) Rtext_editor_set_font(edit_text_, app_.code_font(), app_.config().font_size);
	if (const Rid holder = Rwidget_find(root_, "clips.edit.text"); holder != R_INVALID_ID) {
		Rwidget_add_child(holder, edit_text_);
		Rslot_set_fill(edit_text_, 1.0f);
	}
	if (preview_ != R_INVALID_ID && app_.code_font() != R_INVALID_ID) {
		Rlabel_set_font(preview_, app_.code_font());
		Rlabel_set_text_size(preview_, app_.config().font_size - 1.0f);
	}
	Rtext_input_set_changed_callback(filter_, &ClipsModal::on_filter, this);
	Rwidget_set_event_callback(filter_, &ClipsModal::on_key, this);
	Rwidget_set_event_callback(list_, &ClipsModal::on_key, this);
	Rlist_view_set_selection_changed_callback(list_, &ClipsModal::on_selected, this);
	Rlist_view_set_activated_callback(list_, &ClipsModal::on_activated, this);
	buttons_.reserve(9);
	const std::pair<const char*, int> names[] = { { "clips.copy", kCopy }, { "clips.insert", kInsert }, { "clips.jump", kJump },
		{ "clips.edit.open", kEdit }, { "clips.delete", kDelete }, { "clips.copy_all", kCopyAll }, { "clips.add", kAdd },
		{ "clips.edit.save", kSave }, { "clips.edit.cancel", kCancel } };
	for (const auto& [name, action] : names) {
		const Rid b = Rwidget_find(root_, name);
		if (b == R_INVALID_ID) continue;
		buttons_.emplace_back(b, action);
		Rbutton_set_clicked_callback(b, &ClipsModal::on_button, this);
	}
	modal_->on_open = [this] {
		Rwidget_focus(filter_);
		Rtext_input_select_all(filter_);
	};
	return true;
}

bool ClipsModal::is_open() const { return modal_ && modal_->visible(); }

void ClipsModal::open(const std::string& key) {
	if (key.empty()) {
		app_.status("Session clips: open an AI session first.");
		return;
	}
	if (!build()) return;
	key_ = key;
	if (host_.title) modal_->set_title("Session Clips \xC2\xB7 " + host_.title(key));
	Rtext_input_set_text(filter_, "");
	finish_edit(false);
	fill();
	modal_->open();
}

void ClipsModal::refresh(const std::string& key) {
	if (is_open() && key == key_ && !edit_open_) fill();
}

void ClipsModal::fill() {
	ClipList* list = host_.clips ? host_.clips(key_) : nullptr;
	const std::string selected_id = selected() ? selected()->id : std::string();
	const char* raw = Rtext_input_get_text(filter_);
	const std::string query = lower(raw ? raw : "");
	shown_.clear();
	Rlist_view_clear_items(list_);
	const size_t total = list ? list->items().size() : 0;
	if (list) {
		for (const Clip& c : list->items()) {
			if (!query.empty() && lower(c.text + " " + c.label + " " + c.source).find(query) == std::string::npos) continue;
			shown_.push_back(c.id);
			Rlist_view_add_item(list_, row_text(c).c_str());
		}
	}
	set_visible(empty_, total == 0);
	set_text(count_, total == 0 ? std::string()
		: query.empty()          ? std::format("{} clip{}", total, total == 1 ? "" : "s")
								 : std::format("{} of {} clips", shown_.size(), total));
	int index = 0;
	for (size_t i = 0; i < shown_.size(); ++i) {
		if (shown_[i] == selected_id) index = static_cast<int>(i);
	}
	if (!shown_.empty()) Rlist_view_set_selected(list_, index);
	show_preview();
}

const Clip* ClipsModal::selected() const {
	if (list_ == R_INVALID_ID || !host_.clips) return nullptr;
	const int index = Rlist_view_get_selected(list_);
	if (index < 0 || index >= static_cast<int>(shown_.size())) return nullptr;
	const ClipList* list = host_.clips(key_);
	return list ? list->find(shown_[static_cast<size_t>(index)]) : nullptr;
}

void ClipsModal::show_preview() {
	const Clip* c = selected();
	set_text(preview_, c ? c->text : std::string());
	for (const auto& [b, action] : buttons_) {
		if (action == kCopy || action == kInsert || action == kEdit || action == kDelete) Rwidget_set_enabled(b, c ? R_TRUE : R_FALSE);
		if (action == kJump) Rwidget_set_enabled(b, c && c->block >= 0 ? R_TRUE : R_FALSE);
		if (action == kCopyAll) Rwidget_set_enabled(b, shown_.empty() ? R_FALSE : R_TRUE);
	}
}

void ClipsModal::copy_selected() {
	const Clip* c = selected();
	if (!c) return;
	Rclipboard_set_text(c->text.c_str());
	app_.toast().show(Toast::Kind::Info, "\xF0\x9F\x93\x8C Copied: " + c->title(), {}, {}, 2.0);
}

void ClipsModal::remove_selected() {
	const Clip* c = selected();
	ClipList* list = host_.clips ? host_.clips(key_) : nullptr;
	if (!c || !list) return;
	const int index = Rlist_view_get_selected(list_);
	list->remove(c->id);
	list->save();
	fill();
	if (!shown_.empty()) {
		Rlist_view_set_selected(list_, std::min(index, static_cast<int>(shown_.size()) - 1));
		show_preview();
	}
	after_change();
}

void ClipsModal::after_change() {
	if (host_.changed) host_.changed(key_);
}

void ClipsModal::start_edit(bool fresh) {
	const Clip* c = fresh ? nullptr : selected();
	if (!fresh && !c) return;
	editing_ = c ? c->id : std::string();
	Rtext_input_set_text(edit_label_, c ? c->label.c_str() : "");
	std::string text = c ? c->text : std::string();
	// a new clip starts from what is copied, when it is text
	if (fresh) {
		if (const char* clip = Rclipboard_get_text(); clip && *clip) text = clip;
	}
	Rtext_editor_set_text(edit_text_, text.c_str());
	set_visible(edit_box_, true);
	edit_open_ = true;
	Rwidget_focus(edit_text_);
}

void ClipsModal::finish_edit(bool save) {
	if (save && edit_open_) {
		ClipList* list = host_.clips ? host_.clips(key_) : nullptr;
		const char* text = Rtext_editor_get_text(edit_text_);
		const char* label = Rtext_input_get_text(edit_label_);
		if (list && text) {
			if (editing_.empty()) {
				Clip c;
				c.text = text;
				c.label = label ? label : "";
				c.source = "You";
				list->add(std::move(c));
			} else {
				list->edit(editing_, text, label ? label : "");
			}
			list->save();
			after_change();
		}
	}
	edit_open_ = false;
	editing_.clear();
	set_visible(edit_box_, false);
	if (save) fill();
	if (filter_ != R_INVALID_ID && is_open()) Rwidget_focus(filter_);
}

int ClipsModal::on_key(Rid, const REvent* event, void* user_data) {
	auto* self = static_cast<ClipsModal*>(user_data);
	if (event->type != R_EVENT_KEY_DOWN || self->edit_open_) return R_FALSE;
	auto move = [self](int delta) {
		if (self->shown_.empty()) return;
		const int index = std::clamp(Rlist_view_get_selected(self->list_) + delta, 0, static_cast<int>(self->shown_.size()) - 1);
		Rlist_view_set_selected(self->list_, index);
		Rlist_view_scroll_to_item(self->list_, index);
		self->show_preview();
	};
	switch (event->key) {
	case R_KEY_UP: move(-1); return R_TRUE;
	case R_KEY_DOWN: move(+1); return R_TRUE;
	case R_KEY_PAGE_UP: move(-10); return R_TRUE;
	case R_KEY_PAGE_DOWN: move(+10); return R_TRUE;
	case R_KEY_ENTER:
	case R_KEY_KP_ENTER: self->copy_selected(); return R_TRUE;
	case R_KEY_ESCAPE: self->modal_->close(); return R_TRUE;
	case R_KEY_DELETE: self->remove_selected(); return R_TRUE;
	default: return R_FALSE;
	}
}

void ClipsModal::on_filter(Rid, const char*, void* user_data) { static_cast<ClipsModal*>(user_data)->fill(); }

void ClipsModal::on_selected(Rid, int, void* user_data) { static_cast<ClipsModal*>(user_data)->show_preview(); }

void ClipsModal::on_activated(Rid, int, void* user_data) { static_cast<ClipsModal*>(user_data)->copy_selected(); }

void ClipsModal::on_button(Rid button, void* user_data) {
	auto* self = static_cast<ClipsModal*>(user_data);
	int action = -1;
	for (const auto& [b, a] : self->buttons_) {
		if (b == button) action = a;
	}
	post_ui([self, action] {
		switch (action) {
		case kCopy: self->copy_selected(); break;
		case kInsert:
			if (const Clip* c = self->selected(); c && self->host_.insert) {
				const std::string text = c->text, key = self->key_;
				self->modal_->close();
				self->host_.insert(key, text);
			}
			break;
		case kJump:
			if (const Clip* c = self->selected(); c && self->host_.jump) {
				const std::string key = self->key_, start = c->block_start;
				const int block = c->block;
				if (self->host_.jump(key, block, start)) self->modal_->close();
				else self->app_.status("That message is no longer in the conversation.");
			}
			break;
		case kEdit: self->start_edit(false); break;
		case kAdd: self->start_edit(true); break;
		case kDelete: self->remove_selected(); break;
		case kSave: self->finish_edit(true); break;
		case kCancel: self->finish_edit(false); break;
		case kCopyAll: {
			const ClipList* list = self->host_.clips ? self->host_.clips(self->key_) : nullptr;
			if (!list) break;
			std::string all;
			for (const std::string& id : self->shown_) {
				if (const Clip* c = list->find(id)) all += (all.empty() ? "" : "\n\n") + c->text;
			}
			Rclipboard_set_text(all.c_str());
			self->app_.toast().show(Toast::Kind::Info, std::format("\xF0\x9F\x93\x8C Copied {} clip{}", self->shown_.size(), self->shown_.size() == 1 ? "" : "s"),
				{}, {}, 2.0);
			break;
		}
		default: break;
		}
	});
}

} // namespace ed::session
