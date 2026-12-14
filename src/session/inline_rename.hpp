// A name edited where it is shown (macOS: Finder, Xcode's navigator): a text field takes the
// place of a widget (a list's row, a header's title), its text selected. Enter keeps it, Esc
// cancels, a click elsewhere (the field loses the keyboard) keeps it too. One at a time: lists
// that rebuild their rows wait while one is open (active()).
#pragma once

#include "core/raven.hpp"

#include <Raven.h>

#include <functional>
#include <optional>
#include <string>

namespace ed::session {

class InlineRename {
public:
	// the text kept (nullopt: cancelled); called on the next frame, the field gone
	using Done = std::function<void(std::optional<std::string> text)>;

	static InlineRename& shared();

	// a field in place of `widget` (in its parent, at its place), `text` in it, selected; false
	// when the widget is in no parent
	bool begin(Rid widget, const std::string& text, Done done, float font_size = 12.0f);
	bool active() const { return field_ != R_INVALID_ID; }
	// the widget renamed in place of (R_INVALID_ID: none)
	Rid target() const { return hidden_; }
	void cancel() { finish(false); }

private:
	void finish(bool keep);
	static int on_event(Rid widget, const REvent* event, void* user_data);
	static void on_committed(Rid input, const char* text, void* user_data);

	Rid field_ = R_INVALID_ID, input_ = R_INVALID_ID, hidden_ = R_INVALID_ID;
	Done done_;
	std::string initial_;
	double started_ = 0.0; // when it began (seconds): the keyboard taken back right after (a tab coming forward) is not a click elsewhere
};

} // namespace ed::session
