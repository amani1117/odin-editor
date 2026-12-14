#include "session/skill_sheet.hpp"

#include "app/editor_app.hpp"
#include "session/chat_view.hpp"
#include "core/files.hpp"
#include "core/modal_panel.hpp"
#include "core/raven.hpp"
#include "core/rich_list.hpp"
#include "editor/document_manager.hpp"
#include "hub/hub.hpp"

#include <format>

namespace ed::session {

namespace {

enum Do : int { kOpen = 1, kHub, kCopy, kPath };

// "a, b and c"
std::string listed(const std::vector<std::string>& items, size_t max = 12) {
	std::string out;
	for (size_t i = 0; i < items.size() && i < max; ++i) out += (i == 0 ? "" : ", ") + items[i];
	if (items.size() > max) out += std::format(" and {} more", items.size() - max);
	return out;
}

} // namespace

SkillSheet::SkillSheet(EditorApp& app) : app_(app) {}

SkillSheet::~SkillSheet() = default;

bool SkillSheet::is_open() const { return modal_ && modal_->visible(); }

bool SkillSheet::build() {
	if (root_ != R_INVALID_ID) return true;
	const Rid find = app_.widget("findwidget");
	const Rid overlay = find != R_INVALID_ID ? Rwidget_get_parent(find) : R_INVALID_ID;
	if (overlay == R_INVALID_ID) return false;
	modal_ = std::make_unique<ModalPanel>(overlay, files::generic(app_.ui_dir()), "Skill", "puzzle", "skill.content");
	modal_->set_size_policy("skill", 0.66f, 0.78f);
	root_ = Rwidget_create_from_xml_file(files::generic(app_.ui_dir() / "panels" / "skill.xml").c_str());
	if (root_ == R_INVALID_ID) return false;
	Rwidget_add_child(modal_->content(), root_);
	Rslot_set_fill(root_, 1.0f);
	name_ = find_widget(root_, "skill.name");
	scope_ = find_widget(root_, "skill.scope");
	scope_box_ = find_widget(root_, "skill.scope.box");
	state_ = find_widget(root_, "skill.state");
	state_box_ = find_widget(root_, "skill.state.box");
	desc_ = find_widget(root_, "skill.desc");
	path_ = find_widget(root_, "skill.path");
	meta_ = find_widget(root_, "skill.meta");
	tools_ = find_widget(root_, "skill.tools");
	tools_caption_ = find_widget(root_, "skill.tools.caption");
	files_caption_ = find_widget(root_, "skill.files.caption");
	note_ = find_widget(root_, "skill.note");
	open_ = find_widget(root_, "skill.open");
	hub_ = find_widget(root_, "skill.hub");
	copy_ = find_widget(root_, "skill.copy");
	for (const auto& [b, what] : { std::pair{ open_, kOpen }, std::pair{ hub_, kHub }, std::pair{ copy_, kCopy }, std::pair{ path_, kPath } }) {
		if (b == R_INVALID_ID) continue;
		Rwidget_set_user_handle(b, reinterpret_cast<void*>(static_cast<intptr_t>(what)));
		Rbutton_set_clicked_callback(b, &SkillSheet::on_button, this);
	}
	// the SKILL.md: the chat's Markdown, as a document
	doc_conv_ = std::make_unique<Conversation>();
	doc_view_ = std::make_unique<ChatView>(Rfont_get_default(), app_.code_font(), app_.config().font_size);
	doc_view_->set_conversation(doc_conv_.get());
	doc_view_->fold_steps = false;
	doc_view_->document = true;
	doc_view_->on_open_location = [this](const fs::path& path, int line, int column, int, bool) {
		app_.docs().open_at(path, { std::max(0, line - 1), std::max(0, column - 1) });
		modal_->close();
	};
	if (const Rid box = find_widget(root_, "skill.doc"); box != R_INVALID_ID) {
		Rwidget_add_child(box, doc_view_->widget());
		Rslot_set_fill(doc_view_->widget(), 1.0f);
	}
	// the files beside it: a click opens one
	files_ = std::make_unique<RichList>();
	files_->set_empty_text("No other file.");
	if (const Rid box = find_widget(root_, "skill.files"); box != R_INVALID_ID) {
		Rwidget_add_child(box, files_->widget());
		Rslot_set_fill(files_->widget(), 1.0f);
	}
	auto open_file = [this](int index) {
		if (index < 0 || static_cast<size_t>(index) >= shown_.files.size() || !shown_.local) return;
		app_.docs().open(shown_.dir / shown_.files[static_cast<size_t>(index)]);
		modal_->close();
	};
	files_->on_click = open_file;
	files_->on_activate = open_file;
	return true;
}

void SkillSheet::open(SkillDetails d) {
	if (!build()) return;
	shown_ = std::move(d);
	const SkillDetails& s = shown_;
	modal_->set_title("Skill");
	set_text(name_, (s.slash ? "/" : "") + s.name);
	const std::string scope = s.scope.label();
	set_text(scope_, scope.empty() ? std::string("unknown source") : scope);
	// its state: loaded (green), loading (amber), failed (red)
	const bool failed = s.state == "failed", loading = s.state == "loading";
	set_class(state_box_, "chip-emerald", !failed && !loading);
	set_class(state_box_, "chip-amber", loading);
	set_class(state_box_, "chip-red", failed);
	set_class(state_, "t-emerald", !failed && !loading);
	set_class(state_, "t-amber", loading);
	set_class(state_, "t-red", failed);
	set_text(state_, failed ? "\xE2\x9C\x95 failed" : loading ? "\xE2\x97\x8F loading\xE2\x80\xA6" : "\xE2\x9C\x93 loaded");
	std::string desc = s.description;
	if (failed && !s.error.empty()) desc = s.error + (desc.empty() ? "" : "\n" + desc);
	if (desc.empty()) desc = s.local ? "No description in its frontmatter." : "No description: the skill is not on this machine.";
	set_text(desc_, desc);
	// its folder: the SKILL.md opens in a tab (a folder elsewhere: shown, not opened)
	const std::string where = s.local ? files::generic(s.skill_md) : s.dir.empty() ? std::string("(not said)") : files::generic(s.dir) + "  (not on this machine)";
	set_text(path_, where);
	Rwidget_set_enabled(path_, s.local ? R_TRUE : R_FALSE);
	// who used it, with what
	std::vector<std::string> meta;
	if (!s.agent.empty()) meta.push_back("Used by " + s.agent + (s.agent_task.empty() ? std::string() : " \xC2\xB7 " + s.agent_task));
	else if (s.slash) meta.push_back("Typed by you (/" + s.name + ")");
	if (!s.args.empty()) meta.push_back("Arguments: " + s.args);
	std::string meta_text;
	for (const std::string& m : meta) meta_text += (meta_text.empty() ? "" : "\n") + m;
	set_text(meta_, meta_text);
	set_visible(meta_, !meta_text.empty());
	// allowed tools
	set_visible(tools_caption_, !s.allowed_tools.empty());
	set_visible(tools_, !s.allowed_tools.empty());
	set_text(tools_, listed(s.allowed_tools, 40));
	// the files
	std::vector<RichList::Row> rows;
	for (const std::string& f : s.files) {
		RichList::Row r;
		r.key = f;
		RichList::Seg icon;
		icon.text = f.ends_with(".md") ? "\xF0\x9F\x93\x84" : (f.ends_with(".sh") || f.ends_with(".py") || f.ends_with(".js")) ? "\xE2\x9A\x99" : "\xC2\xB7";
		icon.tone = RichList::Tone::Dim;
		icon.width = 20.0f;
		r.line1.push_back(icon);
		RichList::Seg name;
		name.text = f;
		name.fill = true;
		r.line1.push_back(name);
		rows.push_back(std::move(r));
	}
	files_->set_empty_text(s.local ? "No other file." : "The folder is not on this machine.");
	files_->set_rows(std::move(rows));
	set_text(files_caption_, s.files.empty() ? std::string("FILES") : std::format("FILES \xC2\xB7 {}", s.files.size()));
	// the SKILL.md
	std::string md = s.markdown;
	if (md.empty()) md = "*The stream did not carry the skill's text.*";
	doc_conv_->clear();
	Json content = Json::array();
	content.push(Json::object({ { "type", "text" }, { "text", md } }));
	doc_conv_->apply(Json::object({ { "type", "assistant" },
		{ "message", Json::object({ { "id", "skill" }, { "role", "assistant" }, { "content", std::move(content) } }) } }));
	doc_conv_->settle();
	for (size_t i = 0; i < doc_conv_->size(); ++i) doc_conv_->block(i).revision = ++revision_;
	if (s.local) doc_view_->set_link_roots({ s.dir });
	doc_view_->refresh();
	doc_view_->scroll_to_top();
	set_text(note_, s.from_stream ? "The text the engine gave the session (the file is not here)." : s.local ? "The SKILL.md as it is now." : "");
	Rwidget_set_enabled(open_, s.local ? R_TRUE : R_FALSE);
	modal_->open();
}

void SkillSheet::on_button(Rid button, void* user_data) {
	auto* self = static_cast<SkillSheet*>(user_data);
	const int what = static_cast<int>(reinterpret_cast<intptr_t>(Rwidget_get_user_handle(button)));
	post_ui([self, what] { self->act(what); });
}

void SkillSheet::act(int what) {
	const SkillDetails& s = shown_;
	switch (what) {
	case kOpen:
	case kPath:
		if (!s.local) return;
		app_.docs().open(s.skill_md);
		modal_->close();
		break;
	case kHub:
		modal_->close();
		if (!app_.hub().open_skill(s.name, s.local ? s.dir : fs::path())) app_.status("{} is not among your skills here: the Skills browser is filtered by its name.", s.name);
		break;
	case kCopy:
		Rclipboard_set_text(s.name.c_str());
		app_.status("Skill name copied: {}", s.name);
		break;
	default: break;
	}
}

std::string SkillSheet::test_dump() const {
	const SkillDetails& s = shown_;
	return std::format("skill {} · {} · {} · local={} · files={} · tools={} · text={}B\n", s.name, s.scope.label(), s.state, s.local ? 1 : 0,
		s.files.size(), s.allowed_tools.size(), s.markdown.size());
}

} // namespace ed::session
