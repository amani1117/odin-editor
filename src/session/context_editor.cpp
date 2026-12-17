#include "session/context_editor.hpp"

#include "app/editor_app.hpp"
#include "core/config.hpp"
#include "core/files.hpp"
#include "core/modal_panel.hpp"
#include "core/raven.hpp"
#include "engine/engine.hpp"
#include "session/agent_view.hpp"
#include "session/handoff.hpp"

#include <cstdio>
#include <cstdlib>
#include <format>

namespace ed::session {

namespace {

std::string esc(std::string_view text) {
	std::string out;
	out.reserve(text.size());
	for (char ch : text) {
		switch (ch) {
		case '<': out += "&lt;"; break;
		case '>': out += "&gt;"; break;
		case '&': out += "&amp;"; break;
		case '"': out += "&quot;"; break;
		default: out += ch;
		}
	}
	return out;
}

std::string chip(const char* tone, const std::string& text, const std::string& tip) {
	return std::format("<Border Class=\"chip {}\" Padding=\"6,0\" Slot.VAlign=\"Center\" Tooltip=\"{}\"><Label FontSize=\"10\">{}</Label></Border>", tone,
		esc(tip), esc(text));
}

const char* kind_label(CtxItem::Kind kind) {
	switch (kind) {
	case CtxItem::Kind::User: return "You";
	case CtxItem::Kind::Answer: return "Answer";
	case CtxItem::Kind::Tool: return "Tool";
	case CtxItem::Kind::Marker: return "";
	}
	return "";
}

std::string editor_text(Rid editor) {
	if (editor == R_INVALID_ID) return {};
	const char* t = Rtext_editor_get_text(editor);
	return t ? std::string(t) : std::string();
}

} // namespace

ContextEditor::ContextEditor(EditorApp& app, AgentView& view) : app_(app), view_(view) {}

ContextEditor::~ContextEditor() { *alive_ = false; }

bool ContextEditor::build() {
	if (root_ != R_INVALID_ID) return true;
	const Rid find = app_.widget("findwidget");
	const Rid overlay = find != R_INVALID_ID ? Rwidget_get_parent(find) : R_INVALID_ID;
	if (overlay == R_INVALID_ID) return false;
	modal_ = std::make_unique<ModalPanel>(overlay, files::generic(app_.ui_dir()), "Edit Context", "sparkle", "context_edit.content");
	modal_->set_size_policy("context_edit", 0.74f, 0.82f);
	root_ = Rwidget_create_from_xml_file(files::generic(app_.ui_dir() / "panels" / "context_edit.xml").c_str());
	if (root_ == R_INVALID_ID) return false;
	Rwidget_add_child(modal_->content(), root_);
	Rslot_set_fill(root_, 1.0f);
	list_ = find_widget(root_, "ctxe.list");
	head_ = find_widget(root_, "ctxe.head");
	footer_ = find_widget(root_, "ctxe.footer");
	why_ = find_widget(root_, "ctxe.why");
	apply_ = find_widget(root_, "ctxe.apply");
	composer_note_ = find_widget(root_, "ctxe.composer");
	auto editor = [this](const char* box_name, const char* placeholder) {
		const Rid box = find_widget(root_, box_name);
		const Rid ed = Rtext_editor_create(nullptr);
		Rtext_editor_set_line_numbers(ed, R_FALSE);
		Rtext_editor_set_completion(ed, R_FALSE);
		Rtext_editor_set_word_wrap(ed, R_TRUE);
		Rtext_editor_set_placeholder(ed, placeholder);
		if (app_.code_font() != R_INVALID_ID) Rtext_editor_set_font(ed, app_.code_font(), std::max(10.0f, app_.config().font_size - 1.0f));
		if (box != R_INVALID_ID) {
			Rwidget_add_child(box, ed);
			Rslot_set_fill(ed, 1.0f);
		}
		return ed;
	};
	notes_ = editor("ctxe.notes.box", "One fact per line: the right file is src/x.go; don't touch the generated code\xE2\x80\xA6");
	summary_ = editor("ctxe.summary.box", "No summary: only the kept conversation goes");
	auto button = [this](const char* name, std::function<void()> fn) {
		if (const Rid b = find_widget(root_, name); b != R_INVALID_ID) on_click(b, std::move(fn), true);
	};
	button("ctxe.large", [this] {
		const size_t n = model_.drop_large();
		refresh();
		app_.status(n ? std::format("Dropped {} large tool result{}.", n, n == 1 ? "" : "s") : std::string("No tool result over 5k tokens is kept."));
	});
	button("ctxe.failed", [this] {
		const size_t n = model_.drop_failed();
		refresh();
		app_.status(n ? std::format("Dropped {} failed attempt{}.", n, n == 1 ? "" : "s") : std::string("No failed tool call is kept."));
	});
	button("ctxe.all", [this] {
		model_.keep_all();
		refresh();
	});
	button("ctxe.summary.refill", [this] {
		summary_auto_ = generated_summary();
		Rtext_editor_set_text(summary_, summary_auto_.c_str());
	});
	button("ctxe.cancel", [this] { close(); });
	button("ctxe.apply", [this] { apply(); });
	return true;
}

void ContextEditor::open() {
	if (!build()) return;
	rebuild_model(false);
	Rtext_editor_set_text(notes_, read_pinned_notes(files::config_dir(), view_.key()).c_str());
	summary_auto_ = generated_summary();
	Rtext_editor_set_text(summary_, summary_auto_.c_str());
	modal_->set_subtitle(engine::Registry::get().engine(view_.session().engine_id()).name());
	modal_->open();
	render();
}

bool ContextEditor::is_open() const { return modal_ && modal_->visible(); }

void ContextEditor::close() {
	if (modal_) modal_->close();
}

void ContextEditor::rebuild_model(bool carry) {
	const Conversation& conv = view_.session().conversation();
	ContextEdit next = ContextEdit::from_blocks(conv.blocks(), files::generic(view_.session().cwd()));
	if (carry) next.carry_from(model_);
	model_ = std::move(next);
}

void ContextEditor::sync() {
	if (!is_open()) return;
	const AgentSession::State st = view_.session().state();
	const bool busy = st == AgentSession::State::Working || st == AgentSession::State::Waiting || st == AgentSession::State::Starting;
	// the conversation grew while it was open (a turn ended): read again, the choices kept
	if (!busy && view_.session().conversation().size() != model_.block_count()) {
		rebuild_model(true);
		render();
		return;
	}
	sync_busy();
}

void ContextEditor::sync_busy() {
	const AgentSession::State st = view_.session().state();
	const bool busy = st == AgentSession::State::Working || st == AgentSession::State::Waiting || st == AgentSession::State::Starting;
	std::string why;
	if (busy) why = "A turn is running: Apply once it is over (or stop it).";
	else if (model_.total_count() == 0) why = "Nothing to edit yet: the conversation is empty.";
	set_visible(why_, !why.empty());
	set_text(why_, why);
	Rwidget_set_enabled(apply_, why.empty() ? R_TRUE : R_FALSE);
}

void ContextEditor::render() {
	if (list_ == R_INVALID_ID) return;
	row_hits_.clear();
	item_checks_.assign(model_.items().size(), R_INVALID_ID);
	item_titles_.assign(model_.items().size(), R_INVALID_ID);
	turn_checks_.assign(model_.turns().size(), R_INVALID_ID);
	turn_counts_.assign(model_.turns().size(), R_INVALID_ID);
	Rwidget_clear_children(list_);
	const auto& items = model_.items();
	const auto& turns = model_.turns();
	if (turns.empty()) {
		const std::string xml = "<Label Class=\"dim\" FontSize=\"12\" Wrap=\"true\">Nothing in this conversation yet: send a message first.</Label>";
		Rwidget_add_child(list_, Rwidget_create_from_xml(xml.c_str(), xml.size()));
	}
	for (size_t t = 0; t < turns.size(); ++t) {
		const CtxTurn& turn = turns[t];
		std::string xml = "<Border Class=\"card\" Padding=\"10,6,10,8\"><VBox Spacing=\"3\"><HBox Spacing=\"8\">";
		xml += "<Checkbox Name=\"turn\" Slot.VAlign=\"Center\" Tooltip=\"Keep or drop the whole turn\"/>";
		xml += std::format("<Label Class=\"caption\" Slot.VAlign=\"Center\">{}</Label>",
			turn.user == ContextEdit::npos ? std::string("BEFORE YOUR FIRST MESSAGE") : std::format("TURN {}", t + (turns.front().user == ContextEdit::npos ? 0 : 1)));
		xml += "<Label Name=\"count\" Class=\"dim\" FontSize=\"11\" Slot.VAlign=\"Center\"> </Label>";
		xml += "<Spacer Slot.Fill=\"1\"/>";
		std::string tokens = "~" + short_tokens(turn.estimate);
		std::string tip = "An estimate: characters / 4";
		if (turn.measured >= 0) {
			tokens = "~" + short_tokens(std::max(turn.measured, turn.estimate)) + " measured";
			tip = std::format("The engine measured the context window grow by {} tokens over this turn (the items' own estimate: {})", short_tokens(turn.measured),
				short_tokens(turn.estimate));
		}
		xml += std::format("<Label Class=\"dim\" FontSize=\"11\" Slot.VAlign=\"Center\" Tooltip=\"{}\">{}</Label>", esc(tip), esc(tokens));
		xml += "</HBox>";
		for (size_t i = turn.first; i < turn.end; ++i) {
			const CtxItem& it = items[i];
			if (it.kind == CtxItem::Kind::Marker) {
				xml += "<HBox Spacing=\"8\" Slot.Padding=\"26,2,0,2\">";
				xml += chip(it.compaction ? "chip-violet" : "chip-cyan", it.compaction ? "COMPACTION" : "HANDOFF",
					it.compaction ? "The engine summarized the context here: what came before reached the model as its summary"
								  : "The context was reset here (an engine switch, a fresh restart, an edit): what came before reached the model as a handoff");
				xml += std::format("<Label Class=\"dim\" FontSize=\"11\" Slot.VAlign=\"Center\" Slot.Fill=\"1\">{}</Label></HBox>", esc(it.title));
				continue;
			}
			xml += "<HBox Spacing=\"8\" Slot.Padding=\"22,0,0,0\">";
			xml += std::format("<Checkbox Name=\"k{}\" Slot.VAlign=\"Center\"/>", i);
			xml += std::format("<Label Class=\"dim\" FontSize=\"11\" Width=\"46\" Slot.VAlign=\"Center\">{}</Label>", kind_label(it.kind));
			xml += "<VBox Spacing=\"0\" Slot.Fill=\"1\" Slot.VAlign=\"Center\">";
			xml += std::format("<Label Name=\"t{}\" FontSize=\"12.5\">{}</Label>", i, esc(it.title));
			if (!it.detail.empty()) xml += std::format("<Label Class=\"dim\" FontSize=\"11\">{}</Label>", esc(it.detail));
			xml += "</VBox>";
			if (it.failed) xml += chip("chip-red", "FAILED", "This call failed: a dead end the model may keep tripping over");
			if (it.retry) xml += chip("chip-amber", "RETRY", "The same call again right after it failed");
			if (it.reread) xml += chip("chip-violet", "RE-READ", "A file read again with nothing written to it since: the same content twice in the context");
			if (it.large) xml += chip("chip-amber", "LARGE", std::format("A tool result of ~{} tokens (over 5k)", short_tokens(it.result_tokens)));
			xml += std::format("<Label Class=\"dim\" FontSize=\"11\" Slot.VAlign=\"Center\" Tooltip=\"Estimate: characters / 4\">~{}</Label>", short_tokens(it.tokens));
			if (it.kind == CtxItem::Kind::User) {
				xml += "<Button Name=\"rw\" Style=\"Flat\" Slot.VAlign=\"Center\" Tooltip=\"Keep this message, drop everything after it\">Rewind to here</Button>";
				xml += "<Button Name=\"rwe\" Style=\"Flat\" Slot.VAlign=\"Center\" Tooltip=\"Drop this message and everything after it; after Apply the message is back in the composer to edit and send again\">Rewind &amp; edit</Button>";
			}
			xml += "</HBox>";
		}
		xml += "</VBox></Border>";
		const Rid card = Rwidget_create_from_xml(xml.c_str(), xml.size());
		if (card == R_INVALID_ID) continue;
		Rwidget_add_child(list_, card);
		turn_checks_[t] = find_widget(card, "turn");
		turn_counts_[t] = find_widget(card, "count");
		on_check(turn_checks_[t], [this, t] {
			model_.set_turn_keep(t, !model_.turn_all_kept(t));
			refresh();
		});
		for (size_t i = turn.first; i < turn.end; ++i) {
			if (items[i].kind == CtxItem::Kind::Marker) continue;
			item_checks_[i] = find_widget(card, std::format("k{}", i).c_str());
			item_titles_[i] = find_widget(card, std::format("t{}", i).c_str());
			on_check(item_checks_[i], [this, i] {
				model_.set_keep(i, !model_.items()[i].keep);
				refresh();
			});
		}
		if (turn.user != ContextEdit::npos) {
			const size_t u = turn.user;
			if (const Rid b = find_widget(card, "rw"); b != R_INVALID_ID)
				on_click(b, [this, u] {
					model_.rewind(u, false);
					refresh();
				});
			if (const Rid b = find_widget(card, "rwe"); b != R_INVALID_ID)
				on_click(b, [this, u] {
					model_.rewind(u, true);
					refresh();
				});
		}
	}
	refresh();
}

void ContextEditor::refresh() {
	if (root_ == R_INVALID_ID) return;
	syncing_ = true;
	const auto& items = model_.items();
	for (size_t i = 0; i < items.size() && i < item_checks_.size(); ++i) {
		if (item_checks_[i] != R_INVALID_ID) Rcheckbox_set_checked(item_checks_[i], items[i].keep ? R_TRUE : R_FALSE);
		if (item_titles_[i] != R_INVALID_ID) set_class(item_titles_[i], "muted", !items[i].keep);
	}
	for (size_t t = 0; t < model_.turns().size() && t < turn_checks_.size(); ++t) {
		const CtxTurn& turn = model_.turns()[t];
		size_t n = 0, kept = 0;
		for (size_t i = turn.first; i < turn.end; ++i) {
			if (!items[i].toggles()) continue;
			++n;
			kept += items[i].keep ? 1 : 0;
		}
		if (turn_checks_[t] != R_INVALID_ID) Rcheckbox_set_checked(turn_checks_[t], kept == n && n > 0 ? R_TRUE : R_FALSE);
		if (turn_counts_[t] != R_INVALID_ID)
			set_text(turn_counts_[t], kept == n ? std::format("{} item{}", n, n == 1 ? "" : "s") : std::format("{} of {} kept", kept, n));
	}
	syncing_ = false;
	// the counts at the top: what the session holds now, as the engine says it
	const AgentSession::ContextView c = view_.session().context();
	std::string head = std::format("{} items in {} turn{}", model_.total_count(), model_.turns().size(), model_.turns().size() == 1 ? "" : "s");
	size_t large = 0, failed = 0, reread = 0;
	for (const CtxItem& it : items) {
		large += it.large ? 1 : 0;
		failed += it.failed ? 1 : 0;
		reread += it.reread ? 1 : 0;
	}
	if (large) head += std::format(" \xC2\xB7 {} large result{}", large, large == 1 ? "" : "s");
	if (failed) head += std::format(" \xC2\xB7 {} failed", failed);
	if (reread) head += std::format(" \xC2\xB7 {} re-read{}", reread, reread == 1 ? "" : "s");
	if (c.used > 0) head += std::format(" \xC2\xB7 the window holds {}{}", short_tokens(c.used), c.size > 0 ? " of " + short_tokens(c.size) : std::string());
	set_text(head_, head);
	std::string footer = model_.footer();
	if (c.size > 0) footer += std::format(" \xC2\xB7 window {}", short_tokens(c.size));
	set_text(footer_, footer);
	const std::string& back = model_.composer_text();
	set_visible(composer_note_, !back.empty());
	if (!back.empty()) {
		std::string shown = back.substr(0, 60);
		for (char& ch : shown)
			if (ch == '\n') ch = ' ';
		set_text(composer_note_, std::format("\xC2\xB7 \"{}{}\" goes back to the composer", shown, back.size() > 60 ? "\xE2\x80\xA6" : ""));
	}
	// the summary follows the choices until the user writes in it
	if (summary_ != R_INVALID_ID && summary_text() == summary_auto_) {
		summary_auto_ = generated_summary();
		Rtext_editor_set_text(summary_, summary_auto_.c_str());
	}
	sync_busy();
}

std::string ContextEditor::notes_text() const { return editor_text(notes_); }
std::string ContextEditor::summary_text() const { return editor_text(summary_); }

std::string ContextEditor::generated_summary() const {
	const std::vector<Block>& blocks = view_.session().conversation().blocks();
	const std::vector<bool> mask = model_.keep_mask();
	std::vector<Block> kept;
	for (size_t i = 0; i < blocks.size() && i < mask.size(); ++i)
		if (mask[i]) kept.push_back(blocks[i]);
	if (kept.empty()) return {};
	HandoffInfo info;
	info.from_engine = info.to_engine = engine::Registry::get().engine(view_.session().engine_id()).name();
	info.cwd = files::generic(view_.session().cwd());
	return handoff_summary(kept, info, 2500);
}

void ContextEditor::apply() {
	sync_busy();
	if (!Rwidget_is_enabled(apply_)) {
		app_.status("{}", Rlabel_get_text(why_));
		return;
	}
	// the conversation the choices were made on (a turn may have ended since)
	if (view_.session().conversation().size() != model_.block_count()) rebuild_model(true);
	if (!view_.apply_context_edit(model_, notes_text(), summary_text())) return;
	close();
}

void ContextEditor::on_click(Rid button, std::function<void()> fn, bool fixed) {
	auto& hits = fixed ? hits_ : row_hits_; // a row's go with the rows (render)
	hits.push_back(std::make_unique<Hit>(Hit{ this, std::move(fn), false }));
	Rbutton_set_clicked_callback(button, &ContextEditor::on_hit, hits.back().get());
}

void ContextEditor::on_check(Rid checkbox, std::function<void()> fn) {
	if (checkbox == R_INVALID_ID) return;
	row_hits_.push_back(std::make_unique<Hit>(Hit{ this, std::move(fn), true }));
	Rcheckbox_set_changed_callback(checkbox, &ContextEditor::on_checked, row_hits_.back().get());
}

void ContextEditor::on_hit(Rid, void* user_data) {
	// after the click: the handler may rebuild the rows (and this button)
	auto* hit = static_cast<Hit*>(user_data);
	auto fn = hit->fn;
	post_ui([fn, alive = std::weak_ptr<bool>(hit->self->alive_)] {
		if (const auto a = alive.lock(); a && *a) fn();
	});
}

void ContextEditor::on_checked(Rid, int, void* user_data) {
	auto* hit = static_cast<Hit*>(user_data);
	if (hit->self->syncing_) return;
	hit->fn();
}

void ContextEditor::test(const std::string& what) {
	auto number = [&](size_t prefix) -> size_t {
		const long n = std::strtol(what.c_str() + prefix, nullptr, 10);
		return n > 0 ? static_cast<size_t>(n - 1) : ContextEdit::npos;
	};
	if (!is_open()) open();
	if (what.starts_with("drop:")) model_.set_keep(number(5), false);
	else if (what.starts_with("keep:")) model_.set_keep(number(5), true);
	else if (what.starts_with("drop-turn:")) model_.set_turn_keep(number(10), false);
	else if (what.starts_with("rewind:")) model_.rewind(number(7), false);
	else if (what.starts_with("rewind-edit:")) model_.rewind(number(12), true);
	else if (what == "drop-large") model_.drop_large();
	else if (what == "drop-failed") model_.drop_failed();
	else if (what == "keep-all") model_.keep_all();
	else if (what.starts_with("note:")) {
		std::string notes = notes_text();
		if (!notes.empty() && !notes.ends_with('\n')) notes += '\n';
		notes += what.substr(5);
		Rtext_editor_set_text(notes_, notes.c_str());
	}
	else if (what.starts_with("summary:")) Rtext_editor_set_text(summary_, what.substr(8).c_str());
	else if (what == "apply") {
		apply();
		return;
	}
	else if (what == "cancel") {
		close();
		return;
	}
	else if (what == "dump") {
		std::string out = "[ctx-edit] " + model_.footer() + "\n";
		for (size_t i = 0; i < model_.items().size(); ++i) {
			const CtxItem& it = model_.items()[i];
			out += std::format("  {:>3} {} turn{} {} ~{}{}{}{}{} {}\n", i + 1, it.toggles() ? (it.keep ? "[x]" : "[ ]") : " - ", it.turn + 1, kind_label(it.kind),
				short_tokens(it.tokens), it.large ? " LARGE" : "", it.failed ? " FAILED" : "", it.reread ? " REREAD" : "",
				it.compaction ? " COMPACTION" : it.handoff ? " HANDOFF" : "", it.title.substr(0, 80));
		}
		std::fprintf(stderr, "%s", out.c_str());
		return;
	}
	refresh();
}

} // namespace ed::session
