#include "features/find_widget.hpp"
#include "session/chat_view.hpp"

#include "app/editor_app.hpp"
#include "editor/document_manager.hpp"
#include "features/outline.hpp"
#include "git/line_pane.hpp"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <initializer_list>
#include <format>
#include <functional>

namespace ed {

namespace {

// calls fn(line_index, line) for every line of a text
template <class Fn>
void for_each_line(std::string_view text, Fn&& fn) {
	size_t start = 0;
	int index = 0;
	for (;;) {
		const size_t end = text.find('\n', start);
		std::string_view line = text.substr(start, end == std::string_view::npos ? std::string_view::npos : end - start);
		if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
		if (!fn(index++, line)) return;
		if (end == std::string_view::npos) return;
		start = end + 1;
	}
}

} // namespace

// ---------------------------------------------------------------------------
//  FindWidget
// ---------------------------------------------------------------------------

// ---------------------------------------------------------------------------
//  Targets: the current document, or a diff / merge pane
// ---------------------------------------------------------------------------

class FindWidget::DocTarget final : public FindTarget {
public:
	Document* doc = nullptr;
	Rid find_id() const override { return doc->editor(); }
	uint64_t find_version() const override {
		const std::string_view text = doc->text();
		return std::hash<std::string_view>{}(text) ^ (static_cast<uint64_t>(text.size()) << 1);
	}
	int find_line_count() const override { return doc->line_count(); }
	std::string_view find_line(int index) const override { return doc->line(index); }
	bool find_selection(TextRange& range) const override { return doc->selection(range); }
	TextPos find_cursor() const override { return doc->cursor(); }
	std::string find_selected_text() const override { return doc->selected_text(); }
	void find_select(TextPos from, TextPos to) override {
		doc->select(from, to);
		doc->scroll_to_line(from.line);
	}
	void set_find_highlights(const std::vector<FindMatch>& all) override {
		// only the lines on screen are painted; the list itself is cheap (3 ints per match)
		std::vector<int> ranges;
		ranges.reserve(all.size() * 3);
		for (const FindMatch& m : all) {
			ranges.push_back(m.line);
			ranges.push_back(m.column);
			ranges.push_back(m.column + m.length);
		}
		// amber, like the design's search results; the current match is the selection on top
		Rtext_editor_set_highlights(doc->editor(), ranges.empty() ? nullptr : ranges.data(), static_cast<int>(all.size()), 0.98f, 0.75f, 0.14f, 0.28f);
	}
	void find_focus() override { doc->focus(); }
	bool find_read_only() const override { return false; }
};

FindWidget::FindWidget(EditorApp& app) : Module(app), doc_target_(std::make_unique<DocTarget>()) {}
FindWidget::~FindWidget() = default;

FindTarget* FindWidget::target() {
	// a diff / merge pane with the keyboard
	if (LinePane* pane = LinePane::focused()) return pane;
	// a Claude conversation with the keyboard (a session tab, the agent viewer)
	if (session::ChatView* chat = session::ChatView::focused()) return chat;
	// else what the active tab shows: a document, or a view holding panes
	DocumentManager& docs = app_.docs();
	const Pane& pane = docs.pane(docs.active_pane());
	const int active = Rtab_view_get_active(pane.tabs);
	const Rid content = active >= 0 ? Rtab_view_get_tab(pane.tabs, active) : R_INVALID_ID;
	if (Document* doc = docs.find_editor(content)) {
		doc_target_->doc = doc;
		return doc_target_.get();
	}
	if (content != R_INVALID_ID) {
		// a session tab (its message box has the keyboard): its conversation
		if (session::ChatView* chat = session::ChatView::inside(content)) return chat;
		// the pane searched last, when it is in that tab; else its first one
		if (highlighted_ && highlighted_ != doc_target_.get() && !session::ChatView::alive(highlighted_) && LinePane::alive(static_cast<LinePane*>(highlighted_)) &&
			static_cast<LinePane*>(highlighted_)->inside(content))
			return highlighted_;
		if (LinePane* inside = LinePane::first_inside(content)) return inside;
	}
	if (Document* doc = docs.current()) {
		doc_target_->doc = doc;
		return doc_target_.get();
	}
	return nullptr;
}

const std::vector<FindWidget::Match>& FindWidget::matches(FindTarget& target) {
	const uint64_t version = target.find_version();
	if (cached_editor_ == target.find_id() && cached_version_ == version) return matches_;
	matches_.clear();
	cached_editor_ = target.find_id();
	cached_version_ = version;
	if (!matcher_.valid()) return matches_;
	std::vector<Matcher::Hit> hits;
	const int lines = target.find_line_count();
	for (int index = 0; index < lines && matches_.size() < 200000; ++index) { // a cap for pathological queries
		matcher_.find(target.find_line(index), hits);
		for (const auto& h : hits) matches_.push_back({ index, h.column, h.length });
	}
	return matches_;
}

void FindWidget::update_count(FindTarget* target, int index) {
	if (matcher_.bad_regex()) {
		set_text(count_, "bad regex");
		return;
	}
	if (!target || query_.empty()) {
		set_text(count_, "");
		refresh_highlights();
		return;
	}
	const size_t total = matches(*target).size();
	refresh_highlights();
	if (total == 0) set_text(count_, "No results");
	else if (index < 0) set_text(count_, std::format("{} found", total));
	else set_text(count_, std::format("{} of {}", index + 1, total));
}

void FindWidget::select_match(FindTarget& target, const Match& m) { target.find_select({ m.line, m.column }, { m.line, m.column + m.length }); }

// the index of the match exactly under the selection, -1 if none
int FindWidget::match_at_selection(FindTarget& target) {
	TextRange range;
	if (!target.find_selection(range)) return -1;
	const auto& all = matches(target);
	for (size_t i = 0; i < all.size(); ++i) {
		const Match& m = all[i];
		if (m.line == range.from.line && m.column == range.from.column && range.to.line == m.line && range.to.column == m.column + m.length) {
			return static_cast<int>(i);
		}
	}
	return -1;
}

void FindWidget::step(int direction) {
	FindTarget* t = target();
	if (!t) return;
	if (!visible_ && query_.empty()) {
		show(false);
		return;
	}
	const auto& all = matches(*t);
	if (all.empty()) {
		update_count(t, -1);
		return;
	}
	TextRange range;
	if (!t->find_selection(range)) range.from = range.to = t->find_cursor();
	int index = -1;
	if (direction > 0) {
		// first match starting at or after the end of the selection
		const auto it = std::lower_bound(all.begin(), all.end(), range.to, [](const Match& m, const TextPos& p) {
			return TextPos{ m.line, m.column } < p;
		});
		index = it == all.end() ? 0 : static_cast<int>(it - all.begin());
	} else {
		// last match starting before the selection
		const auto it = std::lower_bound(all.begin(), all.end(), range.from, [](const Match& m, const TextPos& p) {
			return TextPos{ m.line, m.column } < p;
		});
		index = it == all.begin() ? static_cast<int>(all.size()) - 1 : static_cast<int>(it - all.begin()) - 1;
	}
	select_match(*t, all[static_cast<size_t>(index)]);
	update_count(t, index);
}

void FindWidget::on_query_changed() {
	const char* text = Rtext_input_get_text(text_);
	query_ = text ? text : "";
	matcher_ = Matcher(query_, options_);
	invalidate();
	FindTarget* t = target();
	if (!t || !matcher_.valid()) {
		update_count(t, -1);
		return;
	}
	// incremental: the first match from where the search started
	const auto& all = matches(*t);
	if (all.empty()) {
		update_count(t, -1);
		return;
	}
	const auto it = std::lower_bound(all.begin(), all.end(), origin_, [](const Match& m, const TextPos& p) {
		return TextPos{ m.line, m.column } < p;
	});
	const int index = it == all.end() ? 0 : static_cast<int>(it - all.begin());
	select_match(*t, all[static_cast<size_t>(index)]);
	update_count(t, index);
}

void FindWidget::replace_one() {
	FindTarget* t = target();
	Document* doc = t == doc_target_.get() ? doc_target_->doc : nullptr;
	if (!doc || !matcher_.valid()) return; // diffs are read-only
	const int index = match_at_selection(*t);
	if (index < 0) {
		step(+1);
		return;
	}
	const char* with = Rtext_input_get_text(replace_);
	const std::string selected = doc->selected_text();
	doc->insert(matcher_.replacement(selected, with ? with : ""));
	invalidate();
	step(+1);
}

void FindWidget::replace_all() {
	FindTarget* t = target();
	Document* doc = t == doc_target_.get() ? doc_target_->doc : nullptr;
	if (!doc || !matcher_.valid()) return; // diffs are read-only
	const char* with = Rtext_input_get_text(replace_);
	int count = 0;
	const std::string result = matcher_.replace_all(doc->text(), with ? with : "", count);
	if (count == 0) {
		update_count(t, -1);
		return;
	}
	const TextPos cursor = doc->cursor();
	// one edit: one undo step, one changed callback
	Rtext_editor_select_all(doc->editor());
	doc->insert(result);
	doc->set_cursor({ std::min(cursor.line, doc->line_count() - 1), cursor.column });
	invalidate();
	update_count(t, -1);
	app_.status("Replaced {} occurrence{}.", count, count == 1 ? "" : "s");
}

void FindWidget::toggle(bool SearchOptions::*flag, const char*) {
	options_.*flag = !(options_.*flag);
	refresh_buttons();
	on_query_changed();
}

void FindWidget::refresh_buttons() {
	set_class(app_.widget("find.case"), "active", options_.match_case);
	set_class(app_.widget("find.word"), "active", options_.whole_word);
	set_class(app_.widget("find.regex"), "active", options_.regex);
}

void FindWidget::show(bool replace) {
	FindTarget* t = target();
	goto_visible_ = false;
	set_visible(goto_box_, false);
	visible_ = true;
	set_visible(box_, true);
	drag_find_->restore();
	// a diff or a merge side is read-only: no replace there
	const bool can_replace = replace && t && !t->find_read_only();
	set_visible(replace_row_, can_replace);
	if (t) {
		TextRange range;
		const bool has_selection = t->find_selection(range);
		origin_ = has_selection ? range.from : t->find_cursor();
		// a selection on one line becomes the query
		if (has_selection && range.from.line == range.to.line) {
			const std::string selected = t->find_selected_text();
			if (!selected.empty() && selected.size() < 200) {
				Rtext_input_set_text(text_, selected.c_str());
				query_ = selected;
			}
		}
	}
	matcher_ = Matcher(query_, options_);
	invalidate();
	update_count(t, t ? match_at_selection(*t) : -1);
	Rwidget_focus(can_replace && !query_.empty() ? replace_ : text_);
	Rtext_input_select_all(text_);
}

void FindWidget::refresh_highlights() {
	FindTarget* t = visible_ && !query_.empty() && matcher_.valid() ? target() : nullptr;
	// the one that showed matches before, when it is another (and still there)
	if (highlighted_ && (highlighted_ != t || (t && highlighted_id_ != t->find_id()))) {
		const bool alive = highlighted_ == doc_target_.get() ? (doc_target_->doc && Rwidget_is_valid(highlighted_id_) && app_.docs().find_editor(highlighted_id_))
			: session::ChatView::alive(highlighted_)            ? true
															 : LinePane::alive(static_cast<LinePane*>(highlighted_));
		if (alive) {
			if (highlighted_ == doc_target_.get()) Rtext_editor_set_highlights(highlighted_id_, nullptr, 0, 0, 0, 0, 0);
			else highlighted_->set_find_highlights({});
		}
	}
	highlighted_ = t;
	highlighted_id_ = t ? t->find_id() : R_INVALID_ID;
	if (!t) return;
	t->set_find_highlights(matches(*t));
}

void FindWidget::hide() {
	FindTarget* t = target();
	visible_ = goto_visible_ = false;
	refresh_highlights();
	typing_timer_.cancel();
	set_visible(box_, false);
	set_visible(goto_box_, false);
	if (t) t->find_focus();
}

void FindWidget::show_goto_line() {
	set_visible(box_, false);
	visible_ = false;
	goto_visible_ = true;
	set_visible(goto_box_, true);
	drag_goto_->restore();
	if (Document* doc = app_.docs().current()) {
		const std::string hint = std::format("1 - {}", doc->line_count());
		Rtext_input_set_placeholder(goto_line_, hint.c_str());
	}
	Rtext_input_set_text(goto_line_, "");
	Rwidget_focus(goto_line_);
}

void FindWidget::goto_line(int line, int column) {
	Document* doc = app_.docs().current();
	if (!doc) return;
	line = std::clamp(line, 0, std::max(0, doc->line_count() - 1));
	column = std::clamp(column, 0, static_cast<int>(doc->line(line).size()));
	app_.outline().jump_push();
	doc->set_cursor({ line, column });
	doc->scroll_to_line(line);
	doc->focus();
}

void FindWidget::go() {
	const char* text = Rtext_input_get_text(goto_line_);
	const std::string_view s = text ? text : "";
	int line = 0, column = 1;
	const auto colon = s.find(':');
	const auto line_part = s.substr(0, colon);
	if (std::from_chars(line_part.data(), line_part.data() + line_part.size(), line).ec != std::errc() || line < 1) {
		app_.status("Not a line number: {}", s);
		return;
	}
	if (colon != std::string_view::npos) {
		const auto col_part = s.substr(colon + 1);
		std::from_chars(col_part.data(), col_part.data() + col_part.size(), column);
	}
	hide();
	goto_line(line - 1, std::max(0, column - 1));
}

void FindWidget::on_text_changed(Rid, const char*, void* user_data) {
	auto* self = static_cast<FindWidget*>(user_data);
	// one search once typing pauses, not one per key
	self->typing_timer_.start(0.12, false, [self] { self->on_query_changed(); });
}

int FindWidget::on_input_event(Rid input, const REvent* event, void* user_data) {
	auto* self = static_cast<FindWidget*>(user_data);
	if (event->type != R_EVENT_KEY_DOWN) return R_FALSE;
	if (event->key == R_KEY_ESCAPE) {
		self->hide();
		return R_TRUE;
	}
	if (input == self->text_ && event->key == R_KEY_ENTER && (event->modifiers & R_MOD_SHIFT)) {
		self->step(-1);
		return R_TRUE;
	}
	// Tab moves between the find and replace fields (Odin find bar)
	if (event->key == R_KEY_TAB && Rwidget_get_visibility(self->replace_row_) == R_VISIBLE) {
		Rwidget_focus(input == self->text_ ? self->replace_ : self->text_);
		return R_TRUE;
	}
	if (input == self->replace_ && event->key == R_KEY_ENTER && (event->modifiers & (R_MOD_CTRL | R_MOD_SUPER))) {
		self->replace_all();
		return R_TRUE;
	}
	return R_FALSE;
}

void FindWidget::init() {
	box_ = app_.widget("findwidget");
	text_ = app_.widget("find.text");
	replace_ = app_.widget("find.replace");
	replace_row_ = app_.widget("find.replace.row");
	count_ = app_.widget("find.count");
	goto_box_ = app_.widget("gotowidget");
	goto_line_ = app_.widget("goto.line");
	// the slots of workspace.xml, for a double click that puts them back
	drag_find_ = std::make_unique<Draggable>(Draggable::Kind::Overlay, box_, std::initializer_list<Rid>{ box_ },
		Draggable::Home{ R_HALIGN_RIGHT, R_VALIGN_TOP, 0.0f, 44.0f, 24.0f, 0.0f });
	drag_goto_ = std::make_unique<Draggable>(Draggable::Kind::Overlay, goto_box_, std::initializer_list<Rid>{ goto_box_ },
		Draggable::Home{ R_HALIGN_CENTER, R_VALIGN_TOP, 0.0f, 44.0f, 0.0f, 0.0f });
	Rtext_input_set_changed_callback(text_, &FindWidget::on_text_changed, this);
	for (Rid input : { text_, replace_, goto_line_ }) Rwidget_set_event_callback(input, &FindWidget::on_input_event, this);

	auto& c = app_.commands();
	c.add("find.show", "Find", "Mod+F", [this] { show(false); });
	c.add("find.show_replace", "Replace", "Mod+H", [this] { show(true); });
	c.add("find.next", "Find Next", "F3", [this] { step(+1); });
	c.add("find.prev", "Find Previous", "Shift+F3", [this] { step(-1); });
	c.add("find.replace", "Replace Next Match", "", [this] { replace_one(); });
	c.add("find.replace_all", "Replace All in File", "", [this] { replace_all(); });
	c.add("find.toggle_case", "Find: Toggle Match Case", "", [this] { toggle(&SearchOptions::match_case, "find.case"); });
	c.add("find.toggle_word", "Find: Toggle Whole Word", "", [this] { toggle(&SearchOptions::whole_word, "find.word"); });
	c.add("find.toggle_regex", "Find: Toggle Regex", "", [this] { toggle(&SearchOptions::regex, "find.regex"); });
	c.add("find.hide", "Close Find", "", [this] { hide(); });
	c.add("goto.show", "Go to Line...", "Mod+G", [this] { show_goto_line(); });
	c.add("goto.go", "Go to Line (commit)", "", [this] { go(); });
	refresh_buttons();
}

} // namespace ed
