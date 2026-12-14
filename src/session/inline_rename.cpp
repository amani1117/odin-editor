#include "session/inline_rename.hpp"

#include "core/modal_panel.hpp"

#include <chrono>
#include <format>

namespace ed::session {

namespace {
double now() { return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count(); }

std::string xml_attr(std::string_view text) {
	std::string out;
	for (char c : text) {
		switch (c) {
		case '&': out += "&amp;"; break;
		case '<': out += "&lt;"; break;
		case '>': out += "&gt;"; break;
		case '"': out += "&quot;"; break;
		case '\n':
		case '\r':
		case '\t': out += ' '; break;
		default: out += c;
		}
	}
	return out;
}
} // namespace

InlineRename& InlineRename::shared() {
	static InlineRename rename;
	return rename;
}

bool InlineRename::begin(Rid widget, const std::string& text, Done done, float font_size) {
	if (active()) finish(true); // one at a time: the one open keeps what it holds
	if (widget == R_INVALID_ID || !Rwidget_is_valid(widget)) return false;
	const Rid parent = Rwidget_get_parent(widget);
	if (parent == R_INVALID_ID) return false;
	int index = -1;
	for (int i = 0, n = Rwidget_get_child_count(parent); i < n; ++i) {
		if (Rwidget_get_child(parent, i) == widget) index = i;
	}
	if (index < 0) return false;
	// the field where the name was: the theme's text field (a focus ring in the accent, as on macOS)
	const std::string xml = std::format(
		R"X(<HBox Slot.Padding="2,1" Slot.Fill="1"><TextInput Name="rename.input" Slot.Fill="1" Text="{}" Placeholder="Automatic title (empty: back to it)" Metric.FontSize="{:.0f}"
			Tooltip="Enter: rename · Esc: cancel · empty: the automatic title"/></HBox>)X",
		xml_attr(text), font_size);
	const Rid field = Rwidget_create_from_xml(xml.c_str(), xml.size());
	if (field == R_INVALID_ID) return false;
	field_ = field;
	input_ = find_widget(field, "rename.input");
	hidden_ = widget;
	done_ = std::move(done);
	Rwidget_insert_child(parent, field, index + 1);
	set_visible(widget, false);
	Rtext_input_set_committed_callback(input_, &InlineRename::on_committed, this);
	Rwidget_set_event_callback(input_, &InlineRename::on_event, this);
	// Esc is the field's before any panel's (a drawer, a modal)
	ModalPanel::add_escape_hook(this, [this] {
		if (!active()) return false;
		finish(false);
		return true;
	});
	started_ = now();
	initial_ = text;
	Rwidget_focus(input_);
	Rtext_input_select_all(input_);
	return true;
}

void InlineRename::finish(bool keep) {
	if (!active()) return;
	std::optional<std::string> text;
	if (keep && input_ != R_INVALID_ID && Rwidget_is_valid(input_)) {
		const char* raw = Rtext_input_get_text(input_);
		text = raw ? raw : "";
	}
	const Rid field = field_, hidden = hidden_;
	Done done = std::move(done_);
	field_ = input_ = hidden_ = R_INVALID_ID;
	done_ = nullptr;
	ModalPanel::remove_escape_hook(this);
	// not inside the field's own callbacks: gone on the next frame, the name shown again
	post_ui([field, hidden, done = std::move(done), text = std::move(text)] {
		if (field != R_INVALID_ID && Rwidget_is_valid(field)) Rwidget_destroy(field);
		if (hidden != R_INVALID_ID && Rwidget_is_valid(hidden)) set_visible(hidden, true);
		if (done) done(text);
	});
}

int InlineRename::on_event(Rid, const REvent* event, void* user_data) {
	auto* self = static_cast<InlineRename*>(user_data);
	if (event->type == R_EVENT_KEY_DOWN && event->key == R_KEY_ESCAPE) {
		self->finish(false);
		return R_TRUE;
	}
	if (event->type == R_EVENT_FOCUS_LOST) {
		// the double-click that began it also opened the session: its tab took the keyboard
		if (now() - self->started_ < 0.8) {
			const Rid input = self->input_;
			post_ui([self, input] {
				if (self->input_ != input || !Rwidget_is_valid(input)) return;
				Rwidget_focus(input);
				const char* now_text = Rtext_input_get_text(input);
				if (now_text && self->initial_ == now_text) Rtext_input_select_all(input); // still all to replace
			});
			return R_FALSE;
		}
		self->finish(true); // a click elsewhere keeps it (Finder)
	}
	return R_FALSE;
}

void InlineRename::on_committed(Rid, const char*, void* user_data) { static_cast<InlineRename*>(user_data)->finish(true); }

} // namespace ed::session
