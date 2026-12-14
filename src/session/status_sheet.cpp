#include "session/status_sheet.hpp"

#include "app/editor_app.hpp"
#include "session/agent_protocol.hpp"
#include "session/chat_view.hpp"
#include "core/files.hpp"
#include "core/modal_panel.hpp"
#include "core/raven.hpp"
#include "editor/document_manager.hpp"

#include <algorithm>

namespace ed::session {

StatusSheet::StatusSheet(EditorApp& app) : app_(app) {}

StatusSheet::~StatusSheet() = default;

bool StatusSheet::is_open() const { return modal_ && modal_->visible(); }

void StatusSheet::close() {
	if (modal_) modal_->close();
}

bool StatusSheet::build() {
	if (modal_) return true;
	const Rid find = app_.widget("findwidget");
	const Rid overlay = find != R_INVALID_ID ? Rwidget_get_parent(find) : R_INVALID_ID;
	if (overlay == R_INVALID_ID) return false;
	modal_ = std::make_unique<ModalPanel>(overlay, files::generic(app_.ui_dir()), "Session status", "sparkle", "status.content");
	modal_->set_size_policy("status", 0.56f, 0.72f);
	conv_ = std::make_unique<Conversation>();
	view_ = std::make_unique<ChatView>(Rfont_get_default(), app_.code_font(), app_.config().font_size);
	view_->set_conversation(conv_.get());
	view_->fold_steps = false;
	view_->document = true;
	view_->on_open_location = [this](const fs::path& path, int line, int column, int, bool) {
		app_.docs().open_at(path, { std::max(0, line - 1), std::max(0, column - 1) });
		modal_->close();
	};
	Rwidget_add_child(modal_->content(), view_->widget());
	Rslot_set_fill(view_->widget(), 1.0f);
	return true;
}

void StatusSheet::show(const std::string& title, const std::string& markdown) {
	if (!build()) return;
	markdown_ = markdown;
	modal_->set_title(title);
	conv_->clear();
	Json content = Json::array();
	content.push(Json::object({ { "type", "text" }, { "text", markdown } }));
	conv_->apply(Json::object({ { "type", "assistant" },
		{ "message", Json::object({ { "id", "status" }, { "role", "assistant" }, { "content", std::move(content) } }) } }));
	conv_->settle();
	for (size_t i = 0; i < conv_->size(); ++i) conv_->block(i).revision = ++revision_;
	view_->refresh();
	if (!modal_->visible()) {
		view_->scroll_to_top();
		modal_->open();
	}
}

} // namespace ed::session
