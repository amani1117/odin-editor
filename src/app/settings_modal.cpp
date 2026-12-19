#include "app/settings_modal.hpp"
#include "engine/engines_window.hpp"
#include "engine/engine.hpp"
#include "engine/engine_setup.hpp"
#include "engine/engine_switcher.hpp"
#include "engine/engine_detect.hpp"
#include "engine/engine_picker.hpp"
#include "ci/ci_center.hpp"

#include "app/editor_app.hpp"
#include "app/shortcuts_page.hpp"
#include "app/sidebar_page.hpp"
#include "account/account.hpp"
#include "hub/hub.hpp"
#include "session/sessions.hpp"
#include "core/crash.hpp"
#include "core/crash_upload.hpp"
#include "core/files.hpp"
#include "core/privacy.hpp"
#include "core/scrub.hpp"
#include "core/modal_panel.hpp"
#include "core/power.hpp"
#include "core/raven.hpp"
#include "core/toml_edit.hpp"
#include "editor/document_manager.hpp"
#include "editor/keymap.hpp"
#include "panels/claude_integration.hpp"
#include "remote/remote_ui.hpp"
#include "remote/target.hpp"
#include "workspace/workspace.hpp"

#include <algorithm>
#include <deque>
#include <chrono>
#include <cmath>
#include <format>

namespace ed {

namespace {

// the code shown under the theme list: names of every kind, so the colors can be compared
constexpr const char* kPreview = R"(// a preview of the theme
import { useState } from "react";

const MAX_ITEMS = 42;

export function Counter({ title, onSave }: Props) {
	const [count, setCount] = useState(0);
	const label = title.toUpperCase();
	return <Button onClick={() => onSave(count + 1)}>{label}: {count}</Button>;
}
)";

// "node C:/x/a.js --flag" or one argument per line -> argv (quotes group words)
std::vector<std::string> split_words(std::string_view text) {
	std::vector<std::string> out;
	std::string word;
	bool quoted = false, has = false;
	for (char c : text) {
		if (c == '"') {
			quoted = !quoted;
			has = true;
			continue;
		}
		if (!quoted && (c == ' ' || c == '\t' || c == '\n' || c == '\r')) {
			if (has) out.push_back(word);
			word.clear();
			has = false;
			continue;
		}
		word += c;
		has = true;
	}
	if (has) out.push_back(word);
	return out;
}

std::string join_words(const std::vector<std::string>& words) {
	std::string out;
	for (const std::string& w : words) {
		if (!out.empty()) out += ' ';
		out += w.find(' ') != std::string::npos ? "\"" + w + "\"" : w;
	}
	return out;
}

const char* kSections[] = { "Editor", "Appearance", "Keymap", "Keyboard Shortcuts", "Files & search", "Review / git", "AI", "Sessions", "Panels", "Sidebar", "Remote", "Privacy", "Account" };

} // namespace

SettingsModal::SettingsModal(EditorApp& app, Rid overlay) : app_(app) {
	modal_ = std::make_unique<ModalPanel>(overlay, files::generic(app_.ui_dir()), "Settings", "settings", "settings.content");
	modal_->on_close = [this] {
		restore_theme();
		if (shortcuts_) shortcuts_->stop();
	};
}

SettingsModal::~SettingsModal() { *alive_ = false; }

Rid SettingsModal::find(const char* name) const { return root_ == R_INVALID_ID ? R_INVALID_ID : Rwidget_find(root_, name); }

bool SettingsModal::build() {
	if (root_ != R_INVALID_ID) return true;
	const std::string path = files::generic(app_.ui_dir() / "panels" / "settings.xml");
	root_ = Rwidget_create_from_xml_file(path.c_str());
	if (root_ == R_INVALID_ID) return false;
	Rwidget_add_child(modal_->content(), root_);
	Rslot_set_fill(root_, 1.0f);
	sections_ = find("set.sections");
	pages_ = find("set.pages");
	themes_ = find("set.themes");
	panels_ = find("set.panels");
	for (const char* s : kSections) Rlist_view_add_item(sections_, s);
	Rlist_view_set_selection_changed_callback(sections_, &SettingsModal::on_section, this);
	Rlist_view_set_selection_changed_callback(themes_, &SettingsModal::on_theme, this);
	Rlist_view_set_selection_changed_callback(panels_, &SettingsModal::on_panel, this);

	bind_button("set.tab2", kTab2);
	bind_button("set.tab4", kTab4);
	bind_button("set.tab8", kTab8);
	bind_spin("set.tab", kTab, 1, 16, 1, 0);
	bind_combo("set.indent", kIndent, { "Spaces", "Tabs" });
	bind_check("set.numbers", kNumbers);
	bind_check("set.wrap", kWrap);
	bind_check("set.format", kFormat);
	bind_check("set.trim", kTrim);
	bind_check("set.newline", kNewline);
	bind_button("set.theme.apply", kThemeApply);
	bind_button("set.theme.cancel", kThemeCancel);
	bind_button("set.font.browse", kFontBrowse);
	bind_button("set.font.default", kFontDefault);
	Rtext_input_set_committed_callback(find("set.font"), &SettingsModal::on_font_committed, this);
	bind_check("set.ligatures", kLigatures);
	bind_spin("set.size", kSize, 8, 32, 1, 0);
	bind_spin("set.scale", kScale, 0.75, 2.0, 0.05, 2);
	bind_spin("set.contrast", kContrast, 0.0, 2.0, 0.25, 2);
	bind_combo("set.keymap", kKeymap, { "Default", "Vim", "Emacs" });
	bind_spin("set.maxfile", kMaxFile, 64, 1024 * 1024, 1024, 0);
	bind_spin("set.maxindex", kMaxIndex, 1000, 5000000, 10000, 0);
	bind_button("set.bases.save", kBasesSave);
	bind_check("set.claude.explorer", kClaudeExplorer);
	bind_check("set.claude.panel", kClaudePanel);
	bind_check("set.claude.awake", kKeepAwake);
	bind_spin("set.claude.stall", kStallMinutes, 0, 120, 1, 0);
	bind_check("set.claude.resume", kAutoResume);
	Rtext_input_set_committed_callback(find("set.claude.resumemsg"), &SettingsModal::on_resume_committed, this);
	bind_check("set.ai.bypass", kAiBypass);
	bind_check("set.ai.scope", kAiScope);
	bind_button("set.ai.refresh", kAiRefresh);
	bind_button("set.ai.setup", kAiSetup);
	bind_button("set.ai.save", kAiSave);
	{
		const Rid def = find("set.ai.default"), edit = find("set.ai.edit");
		bindings_.push_back({ this, kAiDefault });
		if (def != R_INVALID_ID) Rcombo_box_set_changed_callback(def, &SettingsModal::on_combo, &bindings_.back());
		bindings_.push_back({ this, kAiEdit });
		if (edit != R_INVALID_ID) Rcombo_box_set_changed_callback(edit, &SettingsModal::on_combo, &bindings_.back());
	}
	bind_button("set.panel.add", kPanelAdd);
	bind_button("set.panel.remove", kPanelRemove);
	bind_button("set.rules.remove", kRuleRemove);
	rules_ = find("set.rules");
	app_.sessions().approvals().on_changed = [this, alive = std::weak_ptr<bool>(alive_)] {
		if (const auto a = alive.lock(); a && *a) fill_rules();
	};
	bind_button("set.panel.save", kPanelSave);
	bind_text("set.remote.ssh", kRemoteSsh);
	bind_text("set.remote.args", kRemoteArgs);
	bind_text("set.remote.dir", kRemoteDir);
	bind_spin("set.remote.keep", kRemoteKeep, 0, 24 * 60, 5, 0);
	bind_check("set.remote.forward", kRemoteForward);
	bind_check("set.remote.master", kRemoteMaster);
	bind_check("set.remote.cli", kRemoteCli);
	bind_button("set.remote.forget", kRemoteForget);
	bind_button("set.remote.clear", kRemoteClear);
	bind_button("set.open.file", kOpenFile);
	bind_check("set.privacy.send", kPrivacySend);
	bind_button("set.privacy.folder", kPrivacyFolder);
	bind_button("set.privacy.last", kPrivacyLast);
	bind_button("set.privacy.report", kPrivacyReport);
	bind_button("set.acct.google", kAcctGoogle);
	bind_button("set.acct.github", kAcctGithub);
	bind_button("set.acct.signin", kAcctSignIn);
	bind_button("set.acct.create", kAcctCreate);
	bind_button("set.acct.link", kAcctLink);
	bind_button("set.acct.paste.go", kAcctPasteGo);
	bind_button("set.acct.cancel", kAcctCancel);
	bind_button("set.acct.signout", kAcctSignOut);
	bind_button("set.acct.refresh", kAcctRefresh);
	bind_button("set.acct.team", kAcctTeam);
	bind_button("set.acct.devices.refresh", kAcctDevicesRefresh);
	bind_text("set.acct.device.name", kAcctDeviceName);
	if (const Rid pw = find("set.acct.password"); pw != R_INVALID_ID) Rtext_input_set_password(pw, R_TRUE);
	app_.account().on_changed([this, alive = std::weak_ptr<bool>(alive_)] {
		if (const auto a = alive.lock(); a && *a) fill_account();
	});

	// the theme preview: a read-only editor with the code font and its colors
	preview_ = Rtext_editor_create(kPreview);
	Rtext_editor_set_read_only(preview_, R_TRUE);
	Rtext_editor_set_language(preview_, "TypeScript");
	Rtext_editor_set_completion(preview_, R_FALSE);
	if (const Rid holder = find("set.preview"); holder != R_INVALID_ID) {
		Rwidget_add_child(holder, preview_);
		Rslot_set_fill(preview_, 1.0f);
	}
	// the review bases: one per line
	bases_ = Rtext_editor_create(nullptr);
	Rtext_editor_set_line_numbers(bases_, R_FALSE);
	Rtext_editor_set_completion(bases_, R_FALSE);
	if (const Rid holder = find("set.bases"); holder != R_INVALID_ID) {
		Rwidget_add_child(holder, bases_);
		Rslot_set_fill(bases_, 1.0f);
	}
	shortcuts_ = std::make_unique<ShortcutsPage>(app_, root_);
	shortcuts_->on_close_request = [this] { modal_->close(); };
	sidebar_ = std::make_unique<SidebarPage>(app_, root_);
	Rlist_view_set_selected(sections_, 0);
	return true;
}

void SettingsModal::bind_button(const char* name, Field field) {
	const Rid b = find(name);
	if (b == R_INVALID_ID) return;
	bindings_.push_back({ this, field });
	Rbutton_set_clicked_callback(b, &SettingsModal::on_button, &bindings_.back());
}

void SettingsModal::bind_text(const char* name, Field field) {
	const Rid t = find(name);
	if (t == R_INVALID_ID) return;
	bindings_.push_back({ this, field });
	Rtext_input_set_committed_callback(t, &SettingsModal::on_text_committed, &bindings_.back());
}

void SettingsModal::on_text_committed(Rid, const char* raw, void* user_data) {
	auto* b = static_cast<Binding*>(user_data);
	SettingsModal* self = b->self;
	if (self->filling_) return;
	std::string value = raw ? raw : "";
	while (!value.empty() && (value.back() == ' ' || value.back() == '\n')) value.pop_back();
	while (!value.empty() && value.front() == ' ') value.erase(0, 1);
	if (b->field == kAcctDeviceName) {
		self->app_.account().set_device_name(value);
		self->app_.status("Account: this computer is now called \"{}\"", self->app_.account().device_name());
		return;
	}
	Config& c = self->app_.config();
	switch (b->field) {
	case kRemoteSsh:
		c.remote_ssh = value;
		self->write("remote", "ssh", toml_edit::quote(value));
		break;
	case kRemoteArgs:
		c.remote_ssh_args = split_words(value);
		self->write("remote", "ssh_args", toml_edit::string_array(c.remote_ssh_args));
		break;
	case kRemoteDir:
		c.remote_server_dir = value;
		self->write("remote", "server_dir", toml_edit::quote(value));
		break;
	default: return;
	}
	self->app_.status("Remote: saved (the next connection uses it)");
}

void SettingsModal::fill_remote_hosts() {
	const Rid list = find("set.remote.hosts");
	if (list == R_INVALID_ID) return;
	remote::RecentHosts recents;
	recents.load(files::config_dir() / "remote-hosts.json");
	Rlist_view_clear_items(list);
	remote_hosts_.clear();
	for (const remote::RecentHost& h : recents.list()) {
		const auto t = remote::Target::parse(h.target);
		if (!t) continue;
		remote_hosts_.push_back(h.target);
		const std::string row = t->label() + (h.folders.empty() ? std::string() : "   ·   " + h.folders.front());
		Rlist_view_add_item(list, row.c_str());
	}
	set_text(find("set.remote.count"), std::format("{} recent host{}", remote_hosts_.size(), remote_hosts_.size() == 1 ? "" : "s"));
}

void SettingsModal::bind_check(const char* name, Field field) {
	const Rid c = find(name);
	if (c == R_INVALID_ID) return;
	bindings_.push_back({ this, field });
	Rcheckbox_set_changed_callback(c, &SettingsModal::on_check, &bindings_.back());
}

void SettingsModal::bind_spin(const char* name, Field field, double min, double max, double step, int decimals) {
	const Rid s = find(name);
	if (s == R_INVALID_ID) return;
	Rspin_box_set_range(s, min, max);
	Rspin_box_set_step(s, step);
	Rspin_box_set_decimals(s, decimals);
	bindings_.push_back({ this, field });
	Rspin_box_set_changed_callback(s, &SettingsModal::on_spin, &bindings_.back());
}

void SettingsModal::bind_combo(const char* name, Field field, std::initializer_list<const char*> items) {
	const Rid c = find(name);
	if (c == R_INVALID_ID) return;
	for (const char* item : items) Rcombo_box_add_item(c, item);
	bindings_.push_back({ this, field });
	Rcombo_box_set_changed_callback(c, &SettingsModal::on_combo, &bindings_.back());
}

void SettingsModal::open(int section) {
	if (!build()) return;
	theme_before_ = app_.config().theme;
	fill();
	if (sidebar_) sidebar_->fill();
	if (section >= 0 && section < static_cast<int>(std::size(kSections))) {
		Rlist_view_set_selected(sections_, section);
		Rswitcher_set_index(pages_, section);
	}
	modal_->open();
	if (section == kShortcutsSection && shortcuts_) shortcuts_->focus_search();
}

void SettingsModal::fill() {
	const Config& c = app_.config();
	filling_ = true;
	Rspin_box_set_value(find("set.tab"), c.tab_size);
	Rcombo_box_set_selected(find("set.indent"), c.use_spaces ? 0 : 1);
	Rcheckbox_set_checked(find("set.numbers"), c.line_numbers);
	Rcheckbox_set_checked(find("set.wrap"), c.word_wrap);
	Rcheckbox_set_checked(find("set.format"), c.format_on_save);
	Rcheckbox_set_checked(find("set.trim"), c.trim_trailing_whitespace);
	Rcheckbox_set_checked(find("set.newline"), c.insert_final_newline);
	Rtext_input_set_text(find("set.font"), c.font_path.c_str());
	Rspin_box_set_value(find("set.size"), c.font_size);
	Rcheckbox_set_checked(find("set.ligatures"), c.ligatures);
	Rspin_box_set_value(find("set.scale"), c.ui_scale);
	Rspin_box_set_value(find("set.contrast"), c.text_contrast);
	Rcombo_box_set_selected(find("set.keymap"), static_cast<int>(c.keymap));
	Rspin_box_set_value(find("set.maxfile"), c.max_file_size_kb);
	Rspin_box_set_value(find("set.maxindex"), c.max_index_entries);
	std::string bases;
	for (const std::string& b : c.review_base_branches) bases += b + "\n";
	Rtext_editor_set_text(bases_, bases.c_str());
	Rcheckbox_set_checked(find("set.claude.explorer"), c.claude_show_in_explorer);
	Rcheckbox_set_checked(find("set.claude.panel"), c.claude_integration_panel);
	Rcheckbox_set_checked(find("set.claude.awake"), c.ai_keep_awake);
	Rspin_box_set_value(find("set.claude.stall"), c.ai_stall_minutes);
	Rcheckbox_set_checked(find("set.claude.resume"), c.ai_auto_resume);
	Rtext_input_set_text(find("set.claude.resumemsg"), c.ai_resume_message.c_str());
	Rcheckbox_set_checked(find("set.ai.bypass"), c.ai_bypass_permissions);
	Rcheckbox_set_checked(find("set.ai.scope"), c.ai_enforce_scope);
	fill_ai();
	// what is installed, looked at again each time Settings opens (in the background)
	engine::Detector::get().refresh(engine::Registry::get().profiles(), [this, alive = std::weak_ptr<bool>(alive_)] {
		if (const auto a = alive.lock(); a && *a && !filling_) fill_ai();
	});
	Rtext_input_set_text(find("set.remote.ssh"), c.remote_ssh.c_str());
	Rtext_input_set_text(find("set.remote.args"), join_words(c.remote_ssh_args).c_str());
	Rtext_input_set_text(find("set.remote.dir"), c.remote_server_dir.c_str());
	Rspin_box_set_value(find("set.remote.keep"), c.remote_keep_terminals);
	Rcheckbox_set_checked(find("set.remote.forward"), c.remote_auto_forward);
	Rcheckbox_set_checked(find("set.remote.master"), c.remote_control_master);
	Rcheckbox_set_checked(find("set.remote.cli"), c.remote_devcontainer_cli);
	fill_remote_hosts();
	fill_privacy();
	fill_account();
	// the themes: every named one (Obsidian Glass and Raven's looks)
	Rlist_view_clear_items(themes_);
	theme_names_.clear();
	int selected = -1;
	// "System": the light or the dark theme as macOS / Windows asks (the default)
	if (c.theme == "System" || c.theme.empty()) selected = 0;
	theme_names_.emplace_back("System");
	Rlist_view_add_item(themes_, "System (light / dark like the computer)");
	for (int i = 0; i < Rtheme_get_count(); ++i) {
		const char* name = Rtheme_get_name_at(i);
		if (!name || !*name) continue;
		if (c.theme == name) selected = static_cast<int>(theme_names_.size());
		theme_names_.emplace_back(name);
		Rlist_view_add_item(themes_, name);
	}
	if (selected >= 0) Rlist_view_set_selected(themes_, selected);
	if (preview_ != R_INVALID_ID && app_.code_font() != R_INVALID_ID) Rtext_editor_set_font(preview_, app_.code_font(), c.font_size);
	fill_panels();
	fill_rules();
	fill_muted();
	refresh_integration();
	if (shortcuts_) shortcuts_->fill();
	set_text(find("set.file"), "Saved to " + files::generic(Config::user_file()));
	// what the workspace's own editor.toml sets wins over the user file
	std::string overridden;
	const fs::path workspace_file = app_.workspace().folder().empty() ? fs::path() : app_.workspace().folder() / "editor.toml";
	if (std::string text; !workspace_file.empty() && files::read(workspace_file, text)) {
		for (const std::string& key : toml_edit::keys(text)) overridden += (overridden.empty() ? "" : ", ") + key;
	}
	set_visible(find("set.override"), !overridden.empty());
	if (!overridden.empty()) set_text(find("set.override"), "This workspace's editor.toml sets " + overridden + ": it wins over the values here.");
	filling_ = false;
}

void SettingsModal::fill_muted() {
	const Rid box = find("set.muted");
	if (box == R_INVALID_ID) return;
	Rwidget_clear_children(box);
	muted_rows_.clear();
	const auto& muted = app_.ci().muted_repos();
	if (muted.empty()) {
		static const char kNone[] = R"(<Label Class="dim" FontSize="12">None muted.</Label>)";
		if (const Rid l = Rwidget_create_from_xml(kNone, sizeof(kNone) - 1); l != R_INVALID_ID) Rwidget_add_child(box, l);
		return;
	}
	for (const std::string& dir : muted) {
		const std::string name = fs::path(dir).filename().string();
		std::string esc;
		for (char ch : dir) esc += ch == '<' ? std::string("&lt;") : ch == '&' ? std::string("&amp;") : std::string(1, ch);
		std::string ename;
		for (char ch : name) ename += ch == '<' ? std::string("&lt;") : ch == '&' ? std::string("&amp;") : std::string(1, ch);
		const std::string xml = "<Border Class=\"card\" Padding=\"10,4,6,4\"><HBox Spacing=\"8\"><Label Class=\"name\" Slot.VAlign=\"Center\">" + ename +
			"</Label><Label Class=\"dim\" Slot.VAlign=\"Center\" Slot.Fill=\"1\" Wrap=\"false\">" + esc +
			"</Label><Button Name=\"unmute\" Class=\"pill\">Unmute</Button></HBox></Border>";
		const Rid row = Rwidget_create_from_xml(xml.c_str(), xml.size());
		if (row == R_INVALID_ID) continue;
		Rwidget_add_child(box, row);
		muted_rows_.push_back(std::make_unique<MutedRow>(MutedRow{ this, dir }));
		Rbutton_set_clicked_callback(find_widget(row, "unmute"), [](Rid, void* u) {
			auto* r = static_cast<MutedRow*>(u);
			SettingsModal* self = r->self;
			const std::string dir = r->dir;
			post_ui([self, dir] {
				self->app_.ci().set_muted(dir, false);
				self->app_.status("Unmuted {}", dir);
				self->fill_muted();
			});
		}, muted_rows_.back().get());
	}
}

void SettingsModal::fill_rules() {
	if (rules_ == R_INVALID_ID) return;
	Rlist_view_clear_items(rules_);
	rule_ids_.clear();
	for (const session::ApprovalRule& r : app_.sessions().approvals().rules()) {
		std::string line = std::format("{}  {}", r.decision == session::ApprovalRule::Decision::Deny ? "\xE2\x9C\x95 deny " : "\xE2\x9C\x93 allow", r.text());
		if (!r.project.empty()) line += "  \xC2\xB7 in " + fs::path(r.project).filename().string();
		else line += "  \xC2\xB7 every project";
		if (!r.teammate.empty()) line += "  \xC2\xB7 only " + r.teammate;
		Rlist_view_add_item(rules_, line.c_str());
		rule_ids_.push_back(r.id);
	}
	set_text(find("set.rules.count"), rule_ids_.empty() ? std::string("No rule yet.") : std::format("{} rule{}", rule_ids_.size(), rule_ids_.size() == 1 ? "" : "s"));
}

void SettingsModal::fill_panels() {
	Rlist_view_clear_items(panels_);
	for (const PanelConfig& p : app_.config().panels) Rlist_view_add_item(panels_, (p.title.empty() ? p.id : p.title).c_str());
	show_panel(app_.config().panels.empty() ? -1 : std::clamp(panel_index_, 0, static_cast<int>(app_.config().panels.size()) - 1));
}

void SettingsModal::show_panel(int index) {
	panel_index_ = index;
	const auto& panels = app_.config().panels;
	const PanelConfig empty{};
	const PanelConfig& p = index >= 0 && index < static_cast<int>(panels.size()) ? panels[static_cast<size_t>(index)] : empty;
	Rtext_input_set_text(find("set.panel.id"), p.id.c_str());
	Rtext_input_set_text(find("set.panel.title"), p.title.c_str());
	Rtext_input_set_text(find("set.panel.source"), p.source.c_str());
	Rtext_input_set_text(find("set.panel.action"), join_words(p.action).c_str());
	Rtext_input_set_text(find("set.panel.shortcut"), p.shortcut.c_str());
	if (index >= 0) Rlist_view_set_selected(panels_, index);
}

namespace {
// the Engines… buttons of the engine integrations' lines: which engine each opens
struct EngineButton {
	EditorApp* app = nullptr;
	std::string engine;
};
std::deque<EngineButton> g_engine_buttons;
void on_engine_button(Rid, void* user_data) {
	const auto* b = static_cast<const EngineButton*>(user_data);
	const std::string id = b->engine;
	EditorApp* app = b->app;
	post_ui([app, id] { app->engines().open(id); });
}
std::string xml_text(std::string_view text) {
	std::string out;
	for (char c : text) {
		if (c == '&') out += "&amp;";
		else if (c == '<') out += "&lt;";
		else if (c == '>') out += "&gt;";
		else if (c == '"') out += "&quot;";
		else out += c;
	}
	return out;
}
} // namespace

// ENGINE INTEGRATIONS: one line per installed engine, its integration as engine::Setup reads it (a worker)
void SettingsModal::refresh_integration() {
	const Rid box = find("set.integrations");
	if (box == R_INVALID_ID) return;
	Rwidget_clear_children(box);
	g_engine_buttons.clear();
	std::vector<std::pair<std::string, std::shared_ptr<const engine::Setup>>> engines;
	for (const auto& e : engine::Registry::get().all()) {
		if (!e->available()) continue;
		const std::string id = e->id();
		const std::string xml = std::format(R"(<HBox Spacing="8">
				<Label Width="150" Slot.VAlign="Center">{}</Label>
				<Label Name="int.{}" Class="dim" Slot.VAlign="Center" Slot.Fill="1" Wrap="false">Checking…</Label>
				<Button Name="b" Style="Flat" Tooltip="This engine's page in Engines: its integration, MCP servers, skills">Engines…</Button>
			</HBox>)", xml_text(e->name()), xml_text(id));
		const Rid row = Rwidget_create_from_xml(xml.c_str(), xml.size());
		if (row == R_INVALID_ID) continue;
		Rwidget_add_child(box, row);
		g_engine_buttons.push_back({ &app_, id });
		Rbutton_set_clicked_callback(Rwidget_find(row, "b"), &on_engine_button, &g_engine_buttons.back());
		std::shared_ptr<const engine::Setup> setup = engine::setup_of(id);
		if (setup->caps().integration) engines.emplace_back(id, setup);
		else set_text(Rwidget_find(row, ("int." + id).c_str()), "Not available (nothing Odin installs into it)");
	}
	if (engines.empty()) {
		if (Rwidget_get_child_count(box) == 0) {
			const std::string xml = R"(<Label Class="dim" Wrap="true">No AI engine is installed. AI: Engines… says how to install one.</Label>)";
			if (const Rid l = Rwidget_create_from_xml(xml.c_str(), xml.size()); l != R_INVALID_ID) Rwidget_add_child(box, l);
		}
		return;
	}
	const engine::SetupContext ctx = app_.engines().context();
	run_async_slow([this, alive = std::weak_ptr<bool>(alive_), engines, ctx] {
		std::vector<std::pair<std::string, std::string>> lines;
		for (const auto& [id, setup] : engines) {
			std::string error;
			const engine::SetupIntegration in = setup->integration(ctx, setup->mcp_servers(ctx, error));
			std::string line = !in.supported ? std::string("Not available")
							   : in.installed ? (in.outdated ? "Installed, out of date" : std::string("Installed"))
											  : std::string("Not installed");
			if (in.supported && !in.what.empty()) line += " Â· " + in.what;
			lines.emplace_back(id, line);
		}
		post_ui([this, alive, lines] {
			const auto a = alive.lock();
			if (!a || !*a) return;
			const Rid box = find("set.integrations");
			for (const auto& [id, line] : lines)
				if (const Rid l = Rwidget_find(box, ("int." + id).c_str()); l != R_INVALID_ID) set_text(l, line);
		});
	});
}

void SettingsModal::write(std::string_view section, std::string_view key, const std::string& literal) {
	const fs::path path = Config::user_file();
	Config::write_default(app_.config()); // the file exists from here on (never overwritten)
	std::string text;
	files::read(path, text);
	files::write(path, toml_edit::set(std::move(text), section, key, literal));
}

void SettingsModal::write_panels() {
	std::vector<std::string> blocks;
	for (const PanelConfig& p : app_.config().panels) {
		if (p.id.empty()) continue;
		std::string b = "id = " + toml_edit::quote(p.id) + "\n";
		if (!p.title.empty()) b += "title = " + toml_edit::quote(p.title) + "\n";
		if (!p.source.empty()) b += "source = " + toml_edit::quote(p.source) + "\n";
		if (!p.action.empty()) b += "action = " + toml_edit::string_array(p.action) + "\n";
		if (!p.shortcut.empty()) b += "shortcut = " + toml_edit::quote(p.shortcut) + "\n";
		blocks.push_back(std::move(b));
	}
	const fs::path path = Config::user_file();
	Config::write_default(app_.config());
	std::string text;
	files::read(path, text);
	files::write(path, toml_edit::set_table_array(std::move(text), "panels", blocks));
	app_.commands().run("panels.refresh");
}

void SettingsModal::apply_editor_options() {
	app_.docs().apply_options();
	app_.refresh_chrome();
}

void SettingsModal::preview_theme(int index) {
	if (index < 0 || index >= static_cast<int>(theme_names_.size())) return;
	app_.use_theme(theme_names_[static_cast<size_t>(index)]);
}

void SettingsModal::restore_theme() {
	// a theme browsed but not applied goes back to the one in use
	if (!theme_before_.empty() && app_.config().theme == theme_before_) app_.use_theme(theme_before_);
}

void SettingsModal::set_font(const std::string& path) {
	Config& c = app_.config();
	Rid font = R_INVALID_ID;
	if (path.empty()) {
		font = Rfont_create_from_file(files::generic(app_.ui_dir() / "fonts" / "FiraCode-Regular.ttf").c_str());
	} else {
		std::error_code error;
		if (!fs::exists(path, error)) {
			app_.status("No font file at {}", path);
			return;
		}
		font = Rfont_create_from_file(path.c_str());
	}
	if (font == R_INVALID_ID) {
		app_.status("Cannot read the font {}", path);
		return;
	}
	c.font_path = path;
	EditorApp::apply_ligatures(font, c.ligatures);
	app_.docs().set_code_font(font);
	Rtext_editor_set_font(preview_, font, c.font_size);
	write("font", "path", toml_edit::quote(path));
	apply_editor_options();
}

void SettingsModal::changed(Field field, double number, int checked, int index) {
	if (filling_) return;
	Config& c = app_.config();
	auto set_tab = [&](int size) {
		c.tab_size = std::clamp(size, 1, 16);
		filling_ = true;
		Rspin_box_set_value(find("set.tab"), c.tab_size);
		filling_ = false;
		write("editor", "tab_size", std::to_string(c.tab_size));
		apply_editor_options();
	};
	switch (field) {
	case kTab2: set_tab(2); break;
	case kTab4: set_tab(4); break;
	case kTab8: set_tab(8); break;
	case kTab: set_tab(static_cast<int>(std::lround(number))); break;
	case kIndent:
		c.use_spaces = index == 0;
		write("editor", "use_spaces", toml_edit::boolean(c.use_spaces));
		apply_editor_options();
		break;
	case kNumbers:
		c.line_numbers = checked != 0;
		write("editor", "line_numbers", toml_edit::boolean(c.line_numbers));
		apply_editor_options();
		break;
	case kLigatures: {
		c.ligatures = checked != 0;
		write("font", "ligatures", toml_edit::boolean(c.ligatures));
		const Rid font = app_.docs().code_font() != R_INVALID_ID ? app_.docs().code_font() : app_.code_font();
		EditorApp::apply_ligatures(font, c.ligatures);
		if (font != app_.code_font()) EditorApp::apply_ligatures(app_.code_font(), c.ligatures);
		break;
	}
	case kWrap:
		c.word_wrap = checked != 0;
		write("editor", "word_wrap", toml_edit::boolean(c.word_wrap));
		apply_editor_options();
		break;
	case kFormat:
		c.format_on_save = checked != 0;
		write("editor", "format_on_save", toml_edit::boolean(c.format_on_save));
		break;
	case kTrim:
		c.trim_trailing_whitespace = checked != 0;
		write("editor", "trim_trailing_whitespace", toml_edit::boolean(c.trim_trailing_whitespace));
		break;
	case kNewline:
		c.insert_final_newline = checked != 0;
		write("editor", "insert_final_newline", toml_edit::boolean(c.insert_final_newline));
		break;
	case kThemeApply: {
		const int selected = Rlist_view_get_selected(themes_);
		if (selected < 0 || selected >= static_cast<int>(theme_names_.size())) break;
		c.theme = theme_names_[static_cast<size_t>(selected)];
		theme_before_ = c.theme;
		app_.use_theme(c.theme);
		write("", "theme", toml_edit::quote(c.theme));
		write("", "appearance", "2");
		app_.status("Theme: {}", c.theme);
		break;
	}
	case kThemeCancel:
		app_.use_theme(theme_before_);
		for (size_t i = 0; i < theme_names_.size(); ++i) {
			if (theme_names_[i] == theme_before_) Rlist_view_set_selected(themes_, static_cast<int>(i));
		}
		break;
	case kFontBrowse: {
		static const RFileFilter filter{ "Fonts", "*.ttf;*.otf" };
		RFileDialogDesc desc{};
		desc.parent = app_.window();
		desc.title = "Code font";
		desc.filters = &filter;
		desc.filter_count = 1;
		const crash::UiWait ui_wait; // a native modal: no hang report while it is open
		if (const char* chosen = Rfile_dialog_open(&desc)) {
			Rtext_input_set_text(find("set.font"), chosen);
			set_font(chosen);
		}
		break;
	}
	case kFontDefault:
		Rtext_input_set_text(find("set.font"), "");
		set_font("");
		break;
	case kSize:
		c.font_size = static_cast<float>(number);
		write("font", "size", toml_edit::number(number));
		if (app_.code_font() != R_INVALID_ID) Rtext_editor_set_font(preview_, app_.code_font(), c.font_size);
		apply_editor_options();
		break;
	case kScale:
		c.ui_scale = static_cast<float>(number);
		Rset_ui_scale(c.ui_scale);
		write("ui", "scale", toml_edit::number(std::round(number * 100.0) / 100.0));
		break;
	case kContrast:
		// (glyphs already drawn keep their look: it takes effect at the next start)
		c.text_contrast = static_cast<float>(number);
		write("font", "contrast", toml_edit::number(std::round(number * 100.0) / 100.0));
		app_.status("Text contrast: applies the next time the editor starts.");
		break;
	case kKeymap:
		c.keymap = static_cast<KeymapMode>(std::clamp(index, 0, 2));
		app_.keymap().set_mode(c.keymap);
		write("editor", "keymap_mode", toml_edit::quote(index == 1 ? "vim" : index == 2 ? "emacs" : "default"));
		break;
	case kMaxFile:
		c.max_file_size_kb = static_cast<int>(std::lround(number));
		write("performance", "max_file_size_kb", std::to_string(c.max_file_size_kb));
		break;
	case kMaxIndex:
		c.max_index_entries = static_cast<int>(std::lround(number));
		write("performance", "max_index_entries", std::to_string(c.max_index_entries));
		break;
	case kBasesSave: {
		const char* text = Rtext_editor_get_text(bases_);
		std::vector<std::string> list = split_words(text ? text : "");
		if (list.empty()) break;
		c.review_base_branches = list;
		write("review", "base_branches", toml_edit::string_array(list));
		app_.status("Review bases saved ({}).", list.size());
		break;
	}
	case kClaudeExplorer:
		c.claude_show_in_explorer = checked != 0;
		write("sessions", "show_in_explorer", toml_edit::boolean(c.claude_show_in_explorer));
		app_.refresh_chrome();
		break;
	case kClaudePanel:
		c.claude_integration_panel = checked != 0;
		write("sessions", "integration_panel", toml_edit::boolean(c.claude_integration_panel));
		break;
	case kKeepAwake:
		c.ai_keep_awake = checked != 0;
		write("ai", "keep_awake", toml_edit::boolean(c.ai_keep_awake));
		power::set_enabled(c.ai_keep_awake);
		break;
	case kStallMinutes:
		c.ai_stall_minutes = static_cast<int>(std::lround(number));
		write("ai", "stall_minutes", std::to_string(c.ai_stall_minutes));
		break;
	case kAutoResume:
		c.ai_auto_resume = checked != 0;
		write("ai", "auto_resume", toml_edit::boolean(c.ai_auto_resume));
		break;
	case kRemoteSsh:
	case kRemoteArgs:
	case kRemoteDir: break; // text fields: on_text_committed
	case kRemoteKeep:
		c.remote_keep_terminals = static_cast<int>(number);
		write("remote", "keep_terminals_minutes", toml_edit::number(c.remote_keep_terminals));
		break;
	case kRemoteForward:
		c.remote_auto_forward = checked != 0;
		write("remote", "auto_forward", toml_edit::boolean(c.remote_auto_forward));
		break;
	case kRemoteMaster:
		c.remote_control_master = checked != 0;
		write("remote", "control_master", toml_edit::boolean(c.remote_control_master));
		break;
	case kRemoteCli:
		c.remote_devcontainer_cli = checked != 0;
		write("remote", "devcontainer_cli", toml_edit::boolean(c.remote_devcontainer_cli));
		break;
	case kRemoteForget:
	case kRemoteClear: {
		remote::RecentHosts recents;
		const std::filesystem::path file = files::config_dir() / "remote-hosts.json";
		recents.load(file);
		const int index = Rlist_view_get_selected(find("set.remote.hosts"));
		if (field == kRemoteClear) {
			for (const std::string& key : remote_hosts_) recents.forget(key);
		} else if (index >= 0 && index < static_cast<int>(remote_hosts_.size())) {
			recents.forget(remote_hosts_[static_cast<size_t>(index)]);
		} else {
			return;
		}
		recents.save(file);
		app_.remote().reload_recents();
		fill_remote_hosts();
		break;
	}
	case kAiDefault: {
		if (filling_ || index < 0 || index >= static_cast<int>(ai_ids_.size())) break;
		engine_switch::set_default(app_, ai_ids_[static_cast<size_t>(index)]);
		fill_ai();
		break;
	}
	case kAiBypass:
		c.ai_bypass_permissions = checked != 0;
		write("ai", "bypass_permissions", toml_edit::boolean(c.ai_bypass_permissions));
		app_.sessions().apply_bypass();
		app_.status(c.ai_bypass_permissions ? "Bypass permissions enabled for all engines." : "Bypass permissions turned off.");
		break;
	case kAiScope:
		c.ai_enforce_scope = checked != 0;
		write("ai", "enforce_scope", toml_edit::boolean(c.ai_enforce_scope));
		app_.status(c.ai_enforce_scope ? "Agents are kept inside the search scope (their file tools outside it are denied)."
									   : "Agents may read and search outside the search scope.");
		break;
	case kAiEdit:
		if (!filling_ && index >= 0) show_ai_engine(index);
		break;
	case kAiRefresh:
		engine::Detector::get().refresh(engine::Registry::get().profiles(), [this, alive = std::weak_ptr<bool>(alive_)] {
			if (const auto a = alive.lock(); a && *a) fill_ai();
		});
		fill_ai();
		break;
	case kAiSave: save_ai_engine(); break;
	case kAiSetup:
		modal_->close();
		app_.engines().open();
		break;
	case kClaudeInstall: // no button any more (ENGINE INTEGRATIONS: each engine's own in Engines)
		app_.commands().run("ai.integration.install");
		refresh_integration();
		break;
	case kClaudeUninstall:
		app_.commands().run("ai.integration.uninstall");
		refresh_integration();
		break;
	case kPanelAdd:
		c.panels.push_back(PanelConfig{ "panel" + std::to_string(c.panels.size() + 1), "New panel", "", "", {} });
		panel_index_ = static_cast<int>(c.panels.size()) - 1;
		fill_panels();
		break;
	case kRuleRemove: {
		const int at = rules_ != R_INVALID_ID ? Rlist_view_get_selected(rules_) : -1;
		if (at >= 0 && static_cast<size_t>(at) < rule_ids_.size()) app_.sessions().approvals().remove(rule_ids_[static_cast<size_t>(at)]);
		else app_.status("Select a rule first.");
		break;
	}
	case kPanelRemove:
		if (panel_index_ >= 0 && panel_index_ < static_cast<int>(c.panels.size())) {
			c.panels.erase(c.panels.begin() + panel_index_);
			panel_index_ = std::min(panel_index_, static_cast<int>(c.panels.size()) - 1);
			write_panels();
			fill_panels();
		}
		break;
	case kPanelSave: {
		if (panel_index_ < 0 || panel_index_ >= static_cast<int>(c.panels.size())) break;
		auto text_of = [this](const char* name) {
			const char* t = Rtext_input_get_text(find(name));
			return std::string(t ? t : "");
		};
		PanelConfig& p = c.panels[static_cast<size_t>(panel_index_)];
		p.id = text_of("set.panel.id");
		p.title = text_of("set.panel.title");
		p.source = text_of("set.panel.source");
		p.action = split_words(text_of("set.panel.action"));
		p.shortcut = text_of("set.panel.shortcut");
		if (p.id.empty()) {
			app_.status("A panel needs an id.");
			break;
		}
		write_panels();
		fill_panels();
		app_.status("Panel {} saved.", p.id);
		break;
	}
	case kOpenFile:
		modal_->close();
		app_.commands().run("settings.file");
		break;
	case kPrivacySend: {
		privacy::Settings p = privacy::load();
		p.send_crash_reports = checked != 0 && crash_upload::available();
		p.chosen = true; // the user's own choice from now on (the default is on)
		p.asked = true;
		if (p.send_crash_reports && p.install_id.empty()) p.install_id = privacy::new_uuid();
		privacy::save(p);
		crash_upload::consent_changed(p.send_crash_reports);
		app_.status(p.send_crash_reports ? "Privacy: crash reports are sent automatically" : "Privacy: crash reports stay on this computer");
		break;
	}
	case kPrivacyFolder: app_.commands().run("help.crash_reports"); break;
	case kPrivacyLast:
		modal_->close();
		app_.commands().run("help.last_crash");
		break;
	case kPrivacyReport:
		modal_->close();
		app_.commands().run("help.report_problem");
		break;
	case kAcctGoogle: app_.account().sign_in_google(); break;
	case kAcctGithub: app_.account().sign_in_github(); break;
	case kAcctSignIn:
	case kAcctCreate: {
		const std::string password = input_text("set.acct.password");
		if (password.empty() && field == kAcctSignIn) app_.account().send_email_link(input_text("set.acct.email"));
		else app_.account().sign_in_password(input_text("set.acct.email"), password, field == kAcctCreate);
		Rtext_input_set_text(find("set.acct.password"), "");
		break;
	}
	case kAcctLink: app_.account().send_email_link(input_text("set.acct.email")); break;
	case kAcctPasteGo: app_.account().complete_email_link(input_text("set.acct.paste")); break;
	case kAcctCancel: app_.account().cancel(); break;
	case kAcctSignOut: app_.account().sign_out(); break;
	case kAcctRefresh: app_.account().refresh_license(); break;
	case kAcctDevicesRefresh: app_.account().load_devices(); break;
	case kAcctTeam:
		modal_->close();
		app_.hub().open(Hub::Tab::Team);
		break;
	}
}

std::string SettingsModal::input_text(const char* name) const {
	const Rid input = find(name);
	const char* raw = input != R_INVALID_ID ? Rtext_input_get_text(input) : nullptr;
	std::string value = raw ? raw : "";
	while (!value.empty() && (value.back() == ' ' || value.back() == '\n' || value.back() == '\r')) value.pop_back();
	while (!value.empty() && value.front() == ' ') value.erase(0, 1);
	return value;
}

void SettingsModal::fill_account() {
	if (root_ == R_INVALID_ID) return;
	const Account& a = app_.account();
	const Account::Phase phase = a.phase();
	const account::CloudConfig& cloud = a.cloud();
	const bool out = phase == Account::Phase::SignedOut || (phase == Account::Phase::Working && !a.signed_in() && a.device_code().empty());
	set_visible(find("set.acct.out"), out);
	set_visible(find("set.acct.wait"), phase == Account::Phase::Waiting || phase == Account::Phase::Working);
	set_visible(find("set.acct.in"), phase == Account::Phase::SignedIn);
	set_visible(find("set.acct.code.box"), !a.device_code().empty());
	set_text(find("set.acct.code"), a.device_code());
	set_visible(find("set.acct.paste.row"), a.awaiting_email_link());
	for (const char* b : { "set.acct.google", "set.acct.github", "set.acct.signin", "set.acct.create", "set.acct.link" })
		Rwidget_set_enabled(find(b), phase == Account::Phase::SignedOut);
	if (phase == Account::Phase::SignedOut) {
		Rwidget_set_enabled(find("set.acct.google"), cloud.google());
		Rwidget_set_enabled(find("set.acct.github"), cloud.github());
		for (const char* b : { "set.acct.signin", "set.acct.create", "set.acct.link" }) Rwidget_set_enabled(find(b), cloud.configured());
	}
	// signed in: who, the plan, the license
	const account::Session s = a.session();
	const account::LicenseState& l = a.license();
	const account::License& lic = l.verified.license;
	std::string provider = s.provider == "google.com" ? "Google" : s.provider == "github.com" ? "GitHub" : s.provider == "emailLink" ? "e-mail link" : "e-mail and password";
	set_text(find("set.acct.who"), s.email.empty() ? std::string("Signed in") : s.email + "   \xC2\xB7   " + provider);
	const bool licensed = l.entitlement == account::Entitlement::Active || l.entitlement == account::Entitlement::Grace;
	const std::string plan = !licensed ? std::string("Free") : lic.plan == "team" ? "Team" : lic.plan == "pro" ? "Pro" : "Free";
	set_text(find("set.acct.plan"), plan);
	std::string info;
	if (licensed && lic.plan == "team")
		info = std::string("Team Workspace is on") + (lic.role == "admin" ? " \xC2\xB7 you are an admin of your team" : " \xC2\xB7 you are a member of your team");
	else if (l.entitlement == account::Entitlement::None && phase == Account::Phase::SignedIn)
		info = "Getting your license…";
	else
		info = "The editor is all yours. Team Workspace comes with a Team plan for companies.";
	set_text(find("set.acct.planinfo"), info);
	if (l.verified.license.expires_at > 0) {
		auto date = [](int64_t t) {
			const std::time_t tt = static_cast<std::time_t>(t);
			std::tm tm{};
#ifdef _WIN32
			localtime_s(&tm, &tt);
#else
			localtime_r(&tt, &tm);
#endif
			char buf[32];
			std::strftime(buf, sizeof buf, "%Y-%m-%d %H:%M", &tm);
			return std::string(buf);
		};
		set_text(find("set.acct.licinfo"), std::format("License {} \xC2\xB7 issued {} \xC2\xB7 valid until {} (renewed every few days while signed in; works offline until then)",
											   account::entitlement_name(l.entitlement), date(lic.issued_at), date(lic.expires_at)));
	} else set_text(find("set.acct.licinfo"), "");
	// the banner: premium features off (expired, blocked) or on borrowed time (grace)
	const bool banner = phase == Account::Phase::SignedIn && !l.message.empty();
	set_visible(find("set.acct.banner"), banner);
	set_text(find("set.acct.banner.text"), l.message);
	// the message of the last action
	Rid msg = find("set.acct.message");
	std::string message = a.message();
	if (message.empty() && !cloud.configured()) message = "Odin Cloud is not set up in this build (cloud/odin-cloud.json has no API key / public key): signing in is off. The editor is not affected.";
	if (message.empty() && cloud.emulator) message = "Odin Cloud: the local emulators (ODIN_CLOUD=emulator).";
	set_text(msg, message);
	set_class(msg, "t-red", a.message_is_error());
	set_text(find("set.acct.store"), "Sign-in token kept in: " + a.store_name() + "   \xC2\xB7   install id: " + a.install_id().substr(0, 8) + "\xE2\x80\xA6");
	// the banner's color: amber while the features are on, red when they are off
	const bool off = l.entitlement == account::Entitlement::Blocked || l.entitlement == account::Entitlement::Expired ||
		l.notice == account::Notice::VersionUnsupported || l.notice == account::Notice::DeviceLimit;
	set_class(find("set.acct.banner.text"), "t-red", off);
	set_class(find("set.acct.banner.text"), "t-amber", !off);
	fill_devices();
}

void SettingsModal::fill_devices() {
	Account& a = app_.account();
	if (a.phase() != Account::Phase::SignedIn) {
		devices_shown_.clear();
		return;
	}
	a.ensure_devices();
	// the name field (not while it is being typed in)
	const Rid name = find("set.acct.device.name");
	if (name != R_INVALID_ID && Rwindow_get_focused_widget(app_.window()) != name) {
		const char* raw = Rtext_input_get_text(name);
		if (!raw || a.device_name() != raw) {
			const bool was = filling_;
			filling_ = true;
			Rtext_input_set_text(name, a.device_name().c_str());
			filling_ = was;
		}
	}
	const account::DeviceList& list = a.devices();
	const int64_t now = std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count();
	std::string count = list.known ? account::device_count_text(list) : std::string();
	if (a.devices_loading()) count += count.empty() ? "Loading\xE2\x80\xA6" : "  \xC2\xB7  refreshing\xE2\x80\xA6";
	else if (!a.devices_error().empty()) count = a.devices_error();
	set_text(find("set.acct.devices.count"), count);

	const Rid box = find("set.acct.devices");
	if (box == R_INVALID_ID) return;
	// one row per device: the name, "This computer", the OS · version · last seen, Sign Out
	std::string key;
	for (const account::DeviceEntry& d : list.devices)
		key += std::format("{}|{}|{}|{}|{}|{}|{}\n", d.hash, d.name, d.revoked, d.blocked, d.current, d.last_seen / 60, d.version);
	if (key == devices_shown_ && Rwidget_get_child_count(box) > 0) return;
	devices_shown_ = key;
	Rwidget_clear_children(box);
	device_rows_.clear();
	auto esc = [](std::string_view text) {
		std::string out;
		for (char ch : text) out += ch == '<' ? std::string("&lt;") : ch == '>' ? std::string("&gt;") : ch == '&' ? std::string("&amp;") : ch == '"' ? std::string("&quot;") : std::string(1, ch);
		return out;
	};
	if (list.devices.empty()) {
		const std::string none = list.known ? R"(<Label Class="dim" FontSize="12">No devices yet: this computer is added with its next license.</Label>)" : R"(<Label Class="dim" FontSize="12">—</Label>)";
		if (const Rid l = Rwidget_create_from_xml(none.c_str(), none.size()); l != R_INVALID_ID) Rwidget_add_child(box, l);
		return;
	}
	for (const account::DeviceEntry& d : list.devices) {
		std::string chip;
		if (d.current) chip = R"(<Border Class="chip-cyan" Padding="6,0" Slot.VAlign="Center"><Label Class="t-cyan" FontSize="10">This computer</Label></Border>)";
		else if (d.blocked) chip = R"(<Border Class="chip-red" Padding="6,0" Slot.VAlign="Center"><Label Class="t-red" FontSize="10">Blocked</Label></Border>)";
		else if (d.revoked) chip = R"(<Border Class="chip" Padding="6,0" Slot.VAlign="Center"><Label Class="dim" FontSize="10">Signed out</Label></Border>)";
		else if (!d.active) chip = R"(<Border Class="chip" Padding="6,0" Slot.VAlign="Center"><Label Class="dim" FontSize="10">Inactive</Label></Border>)";
		const bool can_revoke = !d.current && !d.revoked && !d.blocked;
		const std::string xml = std::format(
			R"xml(<Border Class="card" Padding="10,6,6,6"><HBox Spacing="10">
				<Image Name="os" Width="16" Height="16" Slot.VAlign="Center"/>
				<VBox Spacing="1" Slot.Fill="1">
					<HBox Spacing="6"><Label Class="name" Slot.VAlign="Center">{}</Label>{}</HBox>
					<Label Class="dim" FontSize="11">{}</Label>
				</VBox>{}
			</HBox></Border>)xml",
			esc(d.name), chip, esc(account::device_detail(d, now)), can_revoke ? R"(<Button Name="revoke" Class="pill" Slot.VAlign="Center">Sign Out</Button>)" : "");
		const Rid row = Rwidget_create_from_xml(xml.c_str(), xml.size());
		if (row == R_INVALID_ID) continue;
		Rwidget_add_child(box, row);
		if (const Rid icon = find_widget(row, "os"); icon != R_INVALID_ID) {
			Rimage_set_texture(icon, app_.icons().get(d.os == "windows" || d.os == "linux" ? "monitor" : "laptop"));
			Rimage_set_tint_text(icon, R_TRUE);
		}
		if (!can_revoke) continue;
		device_rows_.push_back(std::make_unique<DeviceRow>(DeviceRow{ this, d.hash, d.name }));
		Rbutton_set_clicked_callback(find_widget(row, "revoke"), [](Rid, void* u) {
			auto* r = static_cast<DeviceRow*>(u);
			SettingsModal* self = r->self;
			const std::string hash = r->hash;
			post_ui([self, hash] { self->app_.account().revoke_device(hash); });
		}, device_rows_.back().get());
	}
}

void SettingsModal::fill_privacy() {
	const bool available = crash_upload::available();
	const privacy::Settings p = privacy::load();
	const Rid send = find("set.privacy.send");
	Rcheckbox_set_checked(send, available && p.send_crash_reports);
	Rwidget_set_enabled(send, available);
	set_text(find("set.privacy.server"),
		available ? std::format("This build can send crash reports to the Odin developers' Sentry ({} handler). On by default (scrubbed) so crashes get fixed; turn it off here.", crash_upload::backend())
				  : std::string("This build has no crash-report server: nothing can be sent. Reports stay on this computer; Report a Problem makes a zip to send by hand."));
	set_text(find("set.privacy.where"), std::format("Local reports: {}   ·   Log: {}", scrub::paths(crash::crashes_dir().string()),
		scrub::paths((files::config_dir() / "logs" / "odin.log").string())));
	set_text(find("set.privacy.id"), available && !p.install_id.empty() ? "Anonymous install id: " + p.install_id : std::string());
}

void SettingsModal::fill_ai() {
	const Rid box = find("set.ai.engines");
	if (box == R_INVALID_ID) return;
	const bool was_filling = filling_;
	filling_ = true;
	const engine::Registry& registry = engine::Registry::get();
	const std::vector<engine::EngineProfile> profiles = registry.profiles();
	const engine::EnginePicker picker = engine::EnginePicker::make(profiles, engine::Detector::get().all(), registry.default_id());
	ai_ids_.clear();
	const Rid def = find("set.ai.default"), edit = find("set.ai.edit");
	Rcombo_box_clear_items(def);
	Rcombo_box_clear_items(edit);
	for (size_t i = 0; i < picker.items().size(); ++i) {
		const engine::PickerItem& item = picker.items()[i];
		ai_ids_.push_back(item.id);
		const std::string mark = item.missing ? "  \xE2\x80\x94 not installed" : !item.hint.empty() ? "  \xE2\x80\x94 needs login" : item.ready ? "  \xE2\x9C\x93" : "";
		Rcombo_box_add_item(def, (item.name + mark).c_str());
		Rcombo_box_add_item(edit, item.name.c_str());
	}
	Rcombo_box_set_selected(def, picker.selected());
	ai_edit_ = std::clamp(ai_edit_, 0, std::max(0, static_cast<int>(ai_ids_.size()) - 1));
	Rcombo_box_set_selected(edit, ai_edit_);
	// a card per engine: its name, what was found, what to do (install / log in) with a Copy button
	auto esc = [](std::string_view text) {
		std::string out;
		for (char ch : text) out += ch == '<' ? std::string("&lt;") : ch == '&' ? std::string("&amp;") : ch == '"' ? std::string("&quot;") : std::string(1, ch);
		return out;
	};
	Rwidget_clear_children(box);
	engine_rows_.clear();
	for (size_t i = 0; i < picker.items().size(); ++i) {
		const engine::PickerItem& item = picker.items()[i];
		const engine::EngineProfile& p = profiles[i];
		const char* tone = item.missing ? "muted" : !item.hint.empty() ? "t-amber" : item.ready ? "t-emerald" : "dim";
		std::string kind = p.kind == engine::EngineKind::Claude ? "stream-json" : p.builtin ? "ACP" : "ACP \xC2\xB7 yours";
		if (!p.legacy.empty()) kind += " \xC2\xB7 " + p.legacy;
		std::string xml = "<Border Class=\"card\" Padding=\"10,6,8,6\"><VBox Spacing=\"3\"><HBox Spacing=\"8\"><Label Class=\"name\" Slot.VAlign=\"Center\">" +
			esc(item.name) + "</Label><Label Class=\"dim\" FontSize=\"11\" Slot.VAlign=\"Center\">" + esc(kind) + "</Label>";
		if (item.is_default) xml += "<Border Class=\"chip\" Padding=\"6,0\" Slot.VAlign=\"Center\"><Label FontSize=\"10\" Class=\"t-violet\">DEFAULT</Label></Border>";
		xml += "<Spacer Slot.Fill=\"1\"/>";
		if (!item.is_default) xml += "<Button Name=\"use\" Class=\"pill\" Tooltip=\"New sessions start on it\">Make Default</Button>";
		xml += "<Button Name=\"setup\" Class=\"pill\" Tooltip=\"Its MCP servers, agents, skills, integration and permission mode (the Engines window)\">Setup\xE2\x80\xA6</Button>";
		xml += "<Button Name=\"configure\" Class=\"pill\" Tooltip=\"Its command, arguments, environment and model, below\">Configure</Button></HBox>";
		xml += std::string("<Label Class=\"") + tone + "\" FontSize=\"12\" Wrap=\"true\">" + esc(item.status) + "</Label>";
		if (!item.hint.empty())
			xml += "<HBox Spacing=\"6\"><Label Class=\"dim\" FontSize=\"11\" Slot.VAlign=\"Center\">" + std::string(item.missing ? "Install:" : "Log in:") +
				"</Label><Border Class=\"chip\" Padding=\"6,1\" Slot.VAlign=\"Center\"><Label FontSize=\"11\">" + esc(item.hint) +
				"</Label></Border><Button Name=\"copy\" Style=\"Flat\" Tooltip=\"Copy the command (run it in a terminal)\">Copy</Button><Spacer Slot.Fill=\"1\"/></HBox>";
		xml += "</VBox></Border>";
		const Rid row = Rwidget_create_from_xml(xml.c_str(), xml.size());
		if (row == R_INVALID_ID) continue;
		Rwidget_add_child(box, row);
		engine_rows_.push_back(std::make_unique<EngineRow>(EngineRow{ this, item.id, item.hint }));
		EngineRow* r = engine_rows_.back().get();
		if (const Rid b = item.is_default ? R_INVALID_ID : find_widget(row, "use"); b != R_INVALID_ID) {
			Rbutton_set_clicked_callback(b, [](Rid, void* u) {
				auto* r = static_cast<EngineRow*>(u);
				SettingsModal* self = r->self;
				const auto it = std::find(self->ai_ids_.begin(), self->ai_ids_.end(), r->id);
				const int index = static_cast<int>(it - self->ai_ids_.begin());
				post_ui([self, index] { self->changed(kAiDefault, 0, 0, index); });
			}, r);
		}
		if (const Rid b = find_widget(row, "setup"); b != R_INVALID_ID) {
			Rbutton_set_clicked_callback(b, [](Rid, void* u) {
				auto* r = static_cast<EngineRow*>(u);
				SettingsModal* self = r->self;
				const std::string id = r->id;
				post_ui([self, id] {
					self->modal_->close();
					self->app_.engines().open(id);
				});
			}, r);
		}
		if (const Rid b = find_widget(row, "configure"); b != R_INVALID_ID) {
			Rbutton_set_clicked_callback(b, [](Rid, void* u) {
				auto* r = static_cast<EngineRow*>(u);
				SettingsModal* self = r->self;
				const auto it = std::find(self->ai_ids_.begin(), self->ai_ids_.end(), r->id);
				const int index = static_cast<int>(it - self->ai_ids_.begin());
				post_ui([self, index] {
					self->filling_ = true;
					Rcombo_box_set_selected(self->find("set.ai.edit"), index);
					self->filling_ = false;
					self->show_ai_engine(index);
					Rwidget_focus(self->find("set.ai.command"));
				});
			}, r);
		}
		if (const Rid b = item.hint.empty() ? R_INVALID_ID : find_widget(row, "copy"); b != R_INVALID_ID) {
			Rbutton_set_clicked_callback(b, [](Rid, void* u) {
				auto* r = static_cast<EngineRow*>(u);
				Rclipboard_set_text(r->text.c_str());
				r->self->app_.status("Copied: {}", r->text);
			}, r);
		}
	}
	filling_ = was_filling;
	show_ai_engine(ai_edit_);
}

void SettingsModal::show_ai_engine(int index) {
	if (index < 0 || index >= static_cast<int>(ai_ids_.size())) return;
	ai_edit_ = index;
	const engine::Engine& e = engine::Registry::get().engine(ai_ids_[static_cast<size_t>(index)]);
	const engine::EngineProfile* p = e.profile_of();
	if (!p) return;
	const bool claude = p->kind == engine::EngineKind::Claude;
	Rtext_input_set_text(find("set.ai.command"), p->command.c_str());
	Rtext_input_set_text(find("set.ai.args"), join_words(p->args).c_str());
	Rtext_input_set_text(find("set.ai.env"), join_words(p->env).c_str());
	Rtext_input_set_text(find("set.ai.model"), p->model.c_str());
	for (const char* name : { "set.ai.command", "set.ai.args", "set.ai.env" }) Rwidget_set_enabled(find(name), R_TRUE);
	std::string note;
	if (claude) note = "Claude Code runs this command (`claude` from the PATH by default; ODIN_CLAUDE_CMD overrides it), its arguments added to every session. ";
	else if (!p->fallback.empty()) note = std::format("Not on the PATH: `{}` runs instead. ", join_words(p->fallback));
	if (!claude && !p->modes.empty()) note += "Permission modes map onto its own. ";
	if (!p->docs.empty()) note += p->docs;
	set_text(find("set.ai.note"), note);
}

void SettingsModal::save_ai_engine() {
	if (ai_edit_ < 0 || ai_edit_ >= static_cast<int>(ai_ids_.size())) return;
	const std::string id = ai_ids_[static_cast<size_t>(ai_edit_)];
	auto text_of = [this](const char* name) {
		const char* t = Rtext_input_get_text(find(name));
		std::string v = t ? t : "";
		while (!v.empty() && (v.back() == ' ' || v.back() == '\n')) v.pop_back();
		while (!v.empty() && v.front() == ' ') v.erase(0, 1);
		return v;
	};
	Config& c = app_.config();
	auto it = std::find_if(c.ai_engines.begin(), c.ai_engines.end(), [&](const Config::AiEngine& e) { return e.id == id; });
	if (it == c.ai_engines.end()) {
		c.ai_engines.push_back(Config::AiEngine{});
		c.ai_engines.back().id = id;
		it = c.ai_engines.end() - 1;
	}
	const std::string section = "ai.engines." + id;
	it->model = text_of("set.ai.model");
	write(section, "model", toml_edit::quote(it->model));
	{
		const std::string command = text_of("set.ai.command");
		const std::vector<std::string> args = split_words(text_of("set.ai.args")), env = split_words(text_of("set.ai.env"));
		// only what differs from the built-in profile is written (the editor's defaults may change)
		const std::vector<engine::EngineProfile> defaults = engine::builtin_profiles();
		const engine::EngineProfile* def = engine::find_profile(defaults, id);
		if (!def || command != def->command) {
			it->command = command;
			write(section, "command", toml_edit::quote(command));
		}
		if (!def || args != def->args) {
			it->args = args;
			it->has_args = true;
			write(section, "args", toml_edit::string_array(args));
		}
		if (!def || env != def->env || it->has_env) {
			it->env = env;
			it->has_env = true;
			write(section, "env", toml_edit::string_array(env));
		}
	}
	// sessions started from now on use it
	for (const engine::EngineProfile& p : engine::resolve_profiles(c.engine_overrides())) {
		if (p.id == id) engine::Registry::get().engine(id).set_profile(p);
	}
	engine::Detector::get().refresh(engine::Registry::get().profiles(), [this, alive = std::weak_ptr<bool>(alive_)] {
		if (const auto a = alive.lock(); a && *a) fill_ai();
	});
	app_.status("{}: saved (new sessions use it).", engine::Registry::get().engine(id).name());
}

void SettingsModal::on_button(Rid, void* user_data) {
	auto* b = static_cast<Binding*>(user_data);
	b->self->changed(b->field, 0, 0, -1);
}

void SettingsModal::on_check(Rid, int checked, void* user_data) {
	auto* b = static_cast<Binding*>(user_data);
	b->self->changed(b->field, 0, checked, -1);
}

void SettingsModal::on_spin(Rid, double value, void* user_data) {
	auto* b = static_cast<Binding*>(user_data);
	b->self->changed(b->field, value, 0, -1);
}

void SettingsModal::on_combo(Rid, int index, void* user_data) {
	auto* b = static_cast<Binding*>(user_data);
	b->self->changed(b->field, 0, 0, index);
}

void SettingsModal::on_section(Rid, int index, void* user_data) {
	auto* self = static_cast<SettingsModal*>(user_data);
	if (index >= 0) Rswitcher_set_index(self->pages_, index);
	if (index != kShortcutsSection && self->shortcuts_) self->shortcuts_->stop(); // keys go back to the window
}

void SettingsModal::on_theme(Rid, int index, void* user_data) {
	auto* self = static_cast<SettingsModal*>(user_data);
	if (!self->filling_) self->preview_theme(index);
}

void SettingsModal::on_panel(Rid, int index, void* user_data) {
	auto* self = static_cast<SettingsModal*>(user_data);
	if (!self->filling_ && index >= 0) self->show_panel(index);
}

void SettingsModal::on_resume_committed(Rid, const char* text, void* user_data) {
	auto* self = static_cast<SettingsModal*>(user_data);
	if (self->filling_) return;
	std::string value = text ? text : "";
	while (!value.empty() && (value.back() == ' ' || value.back() == '\n')) value.pop_back();
	self->app_.config().ai_resume_message = value;
	self->write("ai", "resume_message", toml_edit::quote(value));
	self->app_.status(value.empty() ? "Resume message: the default one." : "Resume message saved.");
}

void SettingsModal::on_font_committed(Rid, const char* text, void* user_data) {
	auto* self = static_cast<SettingsModal*>(user_data);
	if (!self->filling_) self->set_font(text ? text : "");
}

} // namespace ed
