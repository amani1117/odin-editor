#pragma once
// Claude's AskUserQuestion, answered in the editor: a dialog in front of the session with each
// question, its options (one or several picked), an "Other…" field, Answer / Skip.
// Keys: 1–9 pick an option of the question being answered, Enter answers, Esc skips.

#include "session/agent_protocol.hpp"

#include "core/raven.hpp"

#include <functional>
#include <string>
#include <utility>
#include <vector>

namespace ed {
class EditorApp;
}

namespace ed::session {

class QuestionDialog {
public:
	// answered: false when skipped (Esc, Skip, the session went away)
	using Done = std::function<void(bool answered, std::vector<std::pair<std::string, std::string>> answers)>;

	explicit QuestionDialog(EditorApp& app);
	~QuestionDialog();
	QuestionDialog(const QuestionDialog&) = delete;
	QuestionDialog& operator=(const QuestionDialog&) = delete;

	// false when it could not be shown (one is open already: that one is answered first)
	bool open(std::vector<AskQuestion> questions, const std::string& who, Done done);
	bool is_open() const { return dialog_ != R_INVALID_ID; }
	// closes it as skipped, without calling back (the session that asked is gone)
	void cancel();

	// tests (EDITOR_RUN ask:...): "0|1+2=more text" picks per question ('|' between questions,
	// option indexes joined by '+' (EDITOR_RUN splits on commas), '=' then the Other text); "skip" skips
	static void answer_open(const std::string& spec);

private:
	struct Row {
		Rid other = R_INVALID_ID;
		std::vector<Rid> options;
	};
	static void on_closed(Rid dialog, int result, void* user_data);
	static void on_button(Rid button, void* user_data);
	static void on_checked(Rid checkbox, int checked, void* user_data);
	static int on_event(Rid widget, const REvent* event, void* user_data);
	void pick(size_t question, size_t option);
	std::vector<std::pair<std::string, std::string>> collect() const;
	size_t current_question() const;

	EditorApp& app_;
	Rid dialog_ = R_INVALID_ID;
	std::vector<AskQuestion> questions_;
	std::vector<Row> rows_;
	Done done_;
	bool updating_ = false; // a radio group being set: its change callbacks are ours
};

} // namespace ed::session
