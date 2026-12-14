#include "session/slash_picker.hpp"

#include "core/raven.hpp"
#include "engine/slash_commands.hpp"

#include <algorithm>

namespace ed {

SlashPicker::SlashPicker(Rid composer, Rid box, Rid list) : composer_(composer), box_(box), list_(list) {
	if (list_ != R_INVALID_ID) Rlist_view_set_activated_callback(list_, &SlashPicker::on_activated, this);
	set_visible(box_, false);
}

// "/que|" on the first line, nothing but the command's name between the '/' and the caret
bool SlashPicker::query_at_caret(std::string& query, int& to) const {
	int line = 0, column = 0;
	Rtext_editor_get_cursor(composer_, &line, &column);
	if (line != 0) return false;
	const char* text = Rtext_editor_get_line(composer_, 0);
	if (!text || text[0] != '/') return false;
	const std::string_view l(text);
	column = std::clamp(column, 0, static_cast<int>(l.size()));
	if (column < 1) return false;
	for (int i = 1; i < column; ++i) {
		const char c = l[static_cast<size_t>(i)];
		if (c == ' ' || c == '\t' || c == '/') return false;
	}
	query = std::string(l.substr(1, static_cast<size_t>(column - 1)));
	to = column;
	return true;
}

void SlashPicker::update() {
	std::string query;
	int to = 0;
	if (list_ == R_INVALID_ID || !commands || !query_at_caret(query, to)) {
		hide();
		return;
	}
	const bool opening = !visible_;
	if (opening && on_open) on_open();
	to_ = to;
	const std::vector<engine::Command>& all = commands();
	const auto hits = engine::slash::filter(all, query);
	shown_.clear();
	rows_.clear();
	for (const engine::Command* c : hits) {
		shown_.push_back(*c);
		rows_.push_back(engine::slash::row_text(*c));
	}
	if (shown_.empty()) {
		hide();
		return;
	}
	Rlist_view_clear_items(list_);
	for (const std::string& r : rows_) Rlist_view_add_item(list_, r.c_str());
	Rlist_view_set_selected(list_, 0);
	Rlist_view_scroll_to_item(list_, 0);
	set_visible(box_, true);
	visible_ = true;
}

void SlashPicker::hide() {
	if (!visible_) return;
	visible_ = false;
	set_visible(box_, false);
}

bool SlashPicker::handle_key(const REvent& event) {
	if (!visible_ || event.type != R_EVENT_KEY_DOWN) return false;
	const int count = static_cast<int>(shown_.size());
	const int selected = std::max(0, Rlist_view_get_selected(list_));
	auto move = [&](int to) {
		to = std::clamp(to, 0, count - 1);
		Rlist_view_set_selected(list_, to);
		Rlist_view_scroll_to_item(list_, to);
		return true;
	};
	switch (event.key) {
	case R_KEY_UP: return move(selected - 1);
	case R_KEY_DOWN: return move(selected + 1);
	case R_KEY_PAGE_UP: return move(selected - 8);
	case R_KEY_PAGE_DOWN: return move(selected + 8);
	case R_KEY_ENTER:
	case R_KEY_KP_ENTER: accept(selected, true); return true;
	case R_KEY_TAB: accept(selected, false); return true;
	case R_KEY_ESCAPE: hide(); return true;
	default: return false;
	}
}

void SlashPicker::accept(int index, bool run) {
	if (index < 0 || index >= static_cast<int>(shown_.size())) return;
	const engine::Command c = shown_[static_cast<size_t>(index)];
	hide();
	// "/mc" -> "/mcp " (the rest of the line stays: arguments typed before)
	Rtext_editor_select(composer_, 0, 0, 0, to_);
	Rtext_editor_insert_text(composer_, ("/" + c.name + " ").c_str());
	Rwidget_focus(composer_);
	if (run && c.args_hint.empty() && on_run) on_run();
}

void SlashPicker::on_activated(Rid, int index, void* user_data) { static_cast<SlashPicker*>(user_data)->accept(index, false); }

std::string SlashPicker::test_dump() const {
	std::string out = visible_ ? "slash: open\n" : "slash: closed\n";
	for (const std::string& r : rows_) out += "  " + r + "\n";
	return out;
}

} // namespace ed
