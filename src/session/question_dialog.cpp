#include "session/question_dialog.hpp"

#include "app/editor_app.hpp"

#include <cstdint>
#include <format>

namespace ed::session {

namespace {

QuestionDialog* g_open = nullptr; // the dialog on screen (one at a time: it is window modal)

std::string escape_xml(std::string_view text) {
	std::string out;
	out.reserve(text.size());
	for (char c : text) {
		switch (c) {
		case '&': out += "&amp;"; break;
		case '<': out += "&lt;"; break;
		case '>': out += "&gt;"; break;
		case '"': out += "&quot;"; break;
		default: out += c;
		}
	}
	return out;
}

constexpr uintptr_t kSend = 1;
constexpr uintptr_t kSkip = 2;

} // namespace

QuestionDialog::QuestionDialog(EditorApp& app) : app_(app) {}

QuestionDialog::~QuestionDialog() { cancel(); }

bool QuestionDialog::open(std::vector<AskQuestion> questions, const std::string& who, Done done) {
	if (is_open() || g_open != nullptr || questions.empty()) return false;
	if (questions.size() > 4) questions.resize(4);
	std::string body;
	for (size_t qi = 0; qi < questions.size(); ++qi) {
		const AskQuestion& q = questions[qi];
		std::string options;
		for (size_t oi = 0; oi < q.options.size(); ++oi) {
			const AskOption& o = q.options[oi];
			std::string extra;
			if (o.recommended) extra += R"(<Border Class="chip-cyan" Padding="6,1" Slot.VAlign="Center"><Label Class="t-cyan" FontSize="10">recommended</Label></Border>)";
			options += std::format(R"(<VBox Spacing="1">
				<HBox Spacing="8"><Checkbox Name="ask.q{}.o{}">{}.  {}</Checkbox>{}</HBox>)",
				qi, oi, oi + 1, escape_xml(o.label), extra);
			if (!o.description.empty()) options += std::format(R"(<Label Class="dim" Wrap="true" Slot.Padding="28,0,0,0">{}</Label>)", escape_xml(o.description));
			if (!o.preview.empty()) {
				options += std::format(R"(<Border Class="plate" Padding="8" Slot.Padding="28,2,0,0"><Label Name="ask.q{}.p{}" Wrap="false">{}</Label></Border>)",
					qi, oi, escape_xml(o.preview));
			}
			options += "</VBox>";
		}
		const std::string header = q.header.empty() ? std::string()
			: std::format(R"(<Border Class="chip-violet" Padding="6,1" Slot.VAlign="Top"><Label Class="t-violet" FontSize="10">{}</Label></Border>)", escape_xml(q.header));
		body += std::format(R"(<VBox Spacing="6">
				<HBox Spacing="8">{}<Label Wrap="true" TextSize="15" Slot.Fill="1">{}</Label></HBox>
				<Label Class="dim" FontSize="11">{}</Label>
				<VBox Spacing="4">{}</VBox>
				<TextInput Name="ask.q{}.other" Placeholder="Other: type your own answer"/>
			</VBox>)",
			header, escape_xml(q.question), q.multi ? "Pick any that apply" : "Pick one", options, qi);
	}
	const std::string xml = std::format(
		R"(<Border Class="overlay" Padding="16" MinWidth="520" MaxWidth="760">
			<VBox Spacing="12">
				<HBox Spacing="8">
					<Label Class="section">&#x2726;  CLAUDE ASKS</Label>
					<Label Class="muted" Slot.Fill="1">{}</Label>
				</HBox>
				<ScrollBox MaxHeight="560"><VBox Spacing="16" Slot.Padding="0,0,8,0">{}</VBox></ScrollBox>
				<HBox Spacing="8">
					<Label Class="dim" Slot.VAlign="Center" Slot.Fill="1">1–9 pick · Enter answers · Esc skips</Label>
					<Button Name="ask.skip" Style="Flat">Skip</Button>
					<Button Name="ask.send" Style="Primary">Answer</Button>
				</HBox>
			</VBox>
		</Border>)",
		escape_xml(who), body);
	dialog_ = Rwidget_create_from_xml(xml.c_str(), xml.size());
	if (dialog_ == R_INVALID_ID) return false;
	questions_ = std::move(questions);
	done_ = std::move(done);
	rows_.assign(questions_.size(), Row{});
	const Rid code_font = app_.code_font();
	for (size_t qi = 0; qi < questions_.size(); ++qi) {
		Row& row = rows_[qi];
		row.other = Rwidget_find(dialog_, std::format("ask.q{}.other", qi).c_str());
		for (size_t oi = 0; oi < questions_[qi].options.size(); ++oi) {
			const Rid box = Rwidget_find(dialog_, std::format("ask.q{}.o{}", qi, oi).c_str());
			if (!questions_[qi].multi) Rcheckbox_set_style(box, R_CHECKBOX_RADIO);
			Rwidget_set_user_handle(box, reinterpret_cast<void*>(static_cast<uintptr_t>((qi << 8) | oi)));
			Rcheckbox_set_changed_callback(box, &QuestionDialog::on_checked, this);
			row.options.push_back(box);
			if (!questions_[qi].options[oi].preview.empty() && code_font != R_INVALID_ID) {
				const Rid preview = Rwidget_find(dialog_, std::format("ask.q{}.p{}", qi, oi).c_str());
				if (preview != R_INVALID_ID) Rlabel_set_font(preview, code_font);
			}
		}
		// Enter in an "Other" field answers
		Rtext_input_set_committed_callback(row.other, [](Rid input, const char*, void*) { Rdialog_close(input, static_cast<int>(kSend)); }, nullptr);
	}
	const Rid send = Rwidget_find(dialog_, "ask.send");
	const Rid skip = Rwidget_find(dialog_, "ask.skip");
	Rwidget_set_user_handle(send, reinterpret_cast<void*>(kSend));
	Rwidget_set_user_handle(skip, reinterpret_cast<void*>(kSkip));
	Rbutton_set_clicked_callback(send, &QuestionDialog::on_button, nullptr);
	Rbutton_set_clicked_callback(skip, &QuestionDialog::on_button, nullptr);
	Rwidget_set_event_callback(dialog_, &QuestionDialog::on_event, this);
	g_open = this;
	Rwindow_focus(app_.window());
	Rdialog_open(app_.window(), dialog_, &QuestionDialog::on_closed, this);
	if (!rows_[0].options.empty()) Rwidget_focus(rows_[0].options[0]);
	else Rwidget_focus(rows_[0].other);
	return true;
}

void QuestionDialog::cancel() {
	if (!is_open()) return;
	done_ = nullptr; // no answer goes anywhere
	Rdialog_close(dialog_, 0);
}

void QuestionDialog::on_button(Rid button, void*) {
	Rdialog_close(button, static_cast<int>(reinterpret_cast<uintptr_t>(Rwidget_get_user_handle(button))));
}

void QuestionDialog::on_checked(Rid checkbox, int checked, void* user_data) {
	auto* self = static_cast<QuestionDialog*>(user_data);
	if (self->updating_ || !checked) return;
	const auto handle = reinterpret_cast<uintptr_t>(Rwidget_get_user_handle(checkbox));
	const size_t qi = handle >> 8, oi = handle & 0xFF;
	if (qi < self->questions_.size() && !self->questions_[qi].multi) self->pick(qi, oi);
}

// one picked in a single-choice question: the others off
void QuestionDialog::pick(size_t question, size_t option) {
	if (question >= rows_.size() || option >= rows_[question].options.size()) return;
	updating_ = true;
	if (questions_[question].multi) {
		const Rid box = rows_[question].options[option];
		Rcheckbox_set_checked(box, !Rcheckbox_is_checked(box));
	} else {
		for (size_t i = 0; i < rows_[question].options.size(); ++i) Rcheckbox_set_checked(rows_[question].options[i], i == option);
	}
	updating_ = false;
}

// the first question with nothing picked nor typed (the last one when all are)
size_t QuestionDialog::current_question() const {
	for (size_t qi = 0; qi < rows_.size(); ++qi) {
		bool any = false;
		for (Rid box : rows_[qi].options) any = any || Rcheckbox_is_checked(box);
		const char* typed = Rtext_input_get_text(rows_[qi].other);
		if (!any && !(typed && *typed)) return qi;
	}
	return rows_.empty() ? 0 : rows_.size() - 1;
}

int QuestionDialog::on_event(Rid, const REvent* event, void* user_data) {
	auto* self = static_cast<QuestionDialog*>(user_data);
	if (event->type != R_EVENT_KEY_DOWN) return R_FALSE;
	// typing in an "Other" field: its keys
	const Rid focused = Rwindow_get_focused_widget(self->app_.window());
	for (const Row& row : self->rows_) {
		if (focused == row.other) return R_FALSE;
	}
	if (event->key >= R_KEY_1 && event->key <= R_KEY_9) {
		self->pick(self->current_question(), static_cast<size_t>(event->key - R_KEY_1));
		return R_TRUE;
	}
	if (event->key == R_KEY_ENTER || event->key == R_KEY_KP_ENTER) {
		Rdialog_close(self->dialog_, static_cast<int>(kSend));
		return R_TRUE;
	}
	return R_FALSE;
}

std::vector<std::pair<std::string, std::string>> QuestionDialog::collect() const {
	std::vector<std::pair<std::string, std::string>> answers;
	for (size_t qi = 0; qi < questions_.size(); ++qi) {
		std::vector<size_t> picked;
		for (size_t oi = 0; oi < rows_[qi].options.size(); ++oi) {
			if (Rcheckbox_is_checked(rows_[qi].options[oi])) picked.push_back(oi);
		}
		const char* typed = Rtext_input_get_text(rows_[qi].other);
		answers.emplace_back(questions_[qi].question, ask_answer(questions_[qi], picked, typed ? typed : ""));
	}
	return answers;
}

void QuestionDialog::on_closed(Rid, int result, void* user_data) {
	auto* self = static_cast<QuestionDialog*>(user_data);
	std::vector<std::pair<std::string, std::string>> answers;
	bool answered = false;
	if (result == static_cast<int>(kSend)) {
		answers = self->collect();
		for (const auto& a : answers) answered = answered || !a.second.empty();
	}
	Done done = std::move(self->done_);
	self->done_ = nullptr;
	self->dialog_ = R_INVALID_ID;
	self->rows_.clear();
	if (g_open == self) g_open = nullptr;
	// nothing picked: the same as skipping (Claude would read "did not answer")
	if (done) done(answered, std::move(answers));
}

void QuestionDialog::answer_open(const std::string& spec) {
	QuestionDialog* self = g_open;
	if (!self || !self->is_open()) return;
	if (spec == "skip") {
		Rdialog_close(self->dialog_, static_cast<int>(kSkip));
		return;
	}
	size_t qi = 0, start = 0;
	while (start <= spec.size() && qi < self->rows_.size()) {
		size_t end = spec.find('|', start);
		if (end == std::string::npos) end = spec.size();
		std::string part = spec.substr(start, end - start);
		const size_t eq = part.find('=');
		if (eq != std::string::npos) {
			Rtext_input_set_text(self->rows_[qi].other, part.substr(eq + 1).c_str());
			part.resize(eq);
		}
		size_t p = 0;
		while (p < part.size()) {
			size_t comma = part.find_first_of(",+", p);
			if (comma == std::string::npos) comma = part.size();
			const std::string n = part.substr(p, comma - p);
			if (!n.empty() && n.find_first_not_of("0123456789") == std::string::npos) self->pick(qi, static_cast<size_t>(std::stoul(n)));
			p = comma + 1;
		}
		++qi;
		start = end + 1;
	}
	Rdialog_close(self->dialog_, static_cast<int>(kSend));
}

} // namespace ed::session
