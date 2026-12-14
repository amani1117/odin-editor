#include "hub/hub.hpp"
#include "account/account.hpp"
#include "app/layout.hpp"
#include "app/settings_modal.hpp"
#include "core/crash.hpp"
#include "core/brand.hpp"
#include "session/skill_use.hpp"

#include "app/editor_app.hpp"
#include "session/agent_protocol.hpp"
#include "session/agent_session.hpp"
#include "session/agent_view.hpp"
#include "session/chat_view.hpp"
#include "session/sessions.hpp"
#include "core/files.hpp"
#include "core/modal_panel.hpp"
#include "core/process.hpp"
#include "core/raven.hpp"
#include "core/rich_list.hpp"
#include "core/toast.hpp"
#include "routines/routine_center.hpp"
#include "session/approvals.hpp"
#include "core/ui_kit.hpp"
#include "editor/document_manager.hpp"
#include "session/approval_rules.hpp"
#include "engine/engine.hpp"
#include "engine/engine_quick.hpp"
#include "engine/engine_setup.hpp"
#include "engine/mcp_all.hpp"
#include "engine/slash_commands.hpp"
#include "hub/preview.hpp"
#include "engine/engines_window.hpp"
#include "panels/claude_integration.hpp"
#include "team/claude_config.hpp"
#include "team/team.hpp"
#include "terminal/terminal_panel.hpp"
#include "workspace/workspace.hpp"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <format>
#include <set>

namespace ed {

namespace {

constexpr size_t kHeader = static_cast<size_t>(-1);

std::string lower(std::string s) {
	std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
	return s;
}

bool matches(const std::string& query, std::initializer_list<std::string_view> fields) {
	if (query.empty()) return true;
	for (std::string_view f : fields)
		if (lower(std::string(f)).find(query) != std::string::npos) return true;
	return false;
}

std::string md_escape(std::string_view s) {
	std::string out;
	for (char c : s) {
		if (c == '|' || c == '*' || c == '_' || c == '`') out += '\\';
		out += c;
	}
	return out;
}

std::string ago(int64_t when) {
	const int64_t now = std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count();
	const int64_t d = now - when;
	if (d < 60) return "just now";
	if (d < 3600) return std::format("{} min ago", d / 60);
	if (d < 86400) return std::format("{} h ago", d / 3600);
	return std::format("{} d ago", d / 86400);
}

RichList::Seg seg(std::string text, RichList::Tone tone = RichList::Tone::Text) {
	RichList::Seg s;
	s.text = std::move(text);
	s.tone = tone;
	return s;
}

RichList::Seg chip(std::string text, RichList::Tone tone) {
	RichList::Seg s = seg(std::move(text), tone);
	s.chip = true;
	s.right = true;
	return s;
}

RichList::Row header_row(const std::string& key, const std::string& text) {
	RichList::Row r;
	r.key = key;
	r.header = true;
	RichList::Seg s = seg(text, RichList::Tone::Dim);
	s.bold = true;
	r.line1.push_back(std::move(s));
	return r;
}

fs::path personal_agents_dir() { return files::config_dir() / "teammates"; }

// a session view's engine (its record: "" is Claude Code's, from before engines)
std::string view_engine(session::AgentView& v) { return engine::record_engine(v.session().engine_id()); }

// the editor's skills reach Claude Code with its plugin: "Publish" is offered only when that plugin is in
// use (Claude Code the default engine, installed, the integration installed). No PATH lookup: the
// registry's answer is cached
bool claude_plugin_in_use() {
	engine::Registry& reg = engine::Registry::get();
	if (reg.default_id() != "claude") return false;
	engine::Engine& claude = reg.engine("claude");
	return claude.id() == "claude" && claude.available() && claude.integration().installed();
}

// a session of `engine` the editor has open: the one in front when it is that engine's, else the first
// open one (nullptr none): that engine's MCP actions go through it
session::AgentView* view_of_engine(session::AgentView* focus, const std::vector<session::AgentView*>& open, const std::string& engine) {
	if (focus && view_engine(*focus) == engine) return focus;
	for (session::AgentView* v : open)
		if (v && view_engine(*v) == engine) return v;
	return nullptr;
}

// a command line as typed in a terminal (quoted where it has spaces)
std::string typed_command(const std::vector<std::string>& argv) {
	std::string out;
	for (const std::string& a : argv) {
		out += out.empty() ? "" : " ";
		out += a.find_first_of(" \t'\"") == std::string::npos ? a : "'" + a + "'";
	}
	return out;
}

Rid g_window = R_INVALID_ID;

// a confirmation (OK / Cancel); automated runs (EDITOR_FRAMES: tests, screenshots) answer OK
bool ask(std::string_view title, std::string_view text) {
	if (std::getenv("EDITOR_FRAMES")) return true;
	return confirm(g_window, title, text);
}

// the editor's own skills as plugin files: skills/<name>/<file>
std::vector<std::pair<std::string, std::string>> plugin_skill_files() {
	std::vector<std::pair<std::string, std::string>> out;
	std::error_code error;
	const fs::path dir = Hub::editor_skills_dir();
	if (!fs::is_directory(dir, error)) return out;
	std::vector<fs::path> dirs;
	for (fs::directory_iterator it(dir, error), end; !error && it != end; it.increment(error)) {
		std::error_code ec;
		if (it->is_directory(ec)) dirs.push_back(it->path());
	}
	std::sort(dirs.begin(), dirs.end());
	for (const fs::path& d : dirs) {
		const hub::PackSkill s = hub::read_skill_folder(d, d.filename().string());
		if (s.files.empty() || s.files.front().first != "SKILL.md") continue;
		for (const auto& [path, text] : s.files) out.emplace_back(s.name + "/" + path, text);
	}
	return out;
}

} // namespace

Hub::Hub(EditorApp& app) : Module(app) {}

Hub::~Hub() { *alive_ = false; }

fs::path Hub::editor_skills_dir() { return files::config_dir() / "skills"; }

void Hub::init() {
	g_window = app_.window();
	CommandRegistry& c = app_.commands();
	// every engine's MCP servers and skills in one view each (the Engines window keeps the per-engine
	// one); the old ids stay as untitled actions (keybindings.json, buttons)
	c.add("ai.mcp_servers", "AI: MCP Servers (Connectors)...", "", [this] { open(Tab::Connectors); });
	c.add("ai.skills", "AI: Skills...", "", [this] { open(Tab::Skills); });
	c.add("claude.connectors", "", "", [this] { open(Tab::Connectors); });
	c.add("claude.skills", "", "", [this] { open(Tab::Skills); });
	c.add("claude.save_skill", "AI: Save Last Turn as Skill...", "", [this] { save_turn_as_skill(); });
	c.add("team.memory", "Team: Bots' Memory (notes)...", "", [this] { open(Tab::Memory); });
	c.add("team.packs", "Team: Packs & Templates (export, import, templates)...", "", [this] { open(Tab::Packs); });
	c.add("team.workspace", "Team: Team Workspace (shared bots, skills, rules, routines)...", "", [this] { open(Tab::Team); });
	c.add("team.pull", "Team: Pull Team Assets", "", [this] { pull_team(); });
	c.add("kiro.specs", "Kiro: Specs, Steering & Agents...", "", [this] { open(Tab::Kiro); });
	c.add("kiro.publish", "Kiro: Publish the Team as Kiro Agents", "", [this] { publish_kiro_team(true); });
	c.add("kiro.unpublish", "Kiro: Remove the Team's Kiro Agents", "", [this] { publish_kiro_team(false); });
	c.add("file.preview", "File: Preview (HTML report, CSV table, PDF)", "", [this] {
		Document* doc = app_.docs().current();
		if (!doc || doc->path().empty() || (!preview(doc->path()) && !open_binary_deliverable(doc->path())))
			app_.status("Preview: open an .html, .csv / .tsv or .pdf file first.");
	});
	// signed in / out, a new license: the Team tab follows
	app_.account().on_changed([this, alive = std::weak_ptr<bool>(alive_)] {
		const auto a = alive.lock();
		if (!a || !*a) return;
		team_loaded_ = false;
		if (modal_ && modal_->visible() && tab_ == Tab::Team) fill();
	});
	// the editor's own skills go to Claude Code with its plugin
	panels::set_plugin_skills([] { return plugin_skill_files(); });
	// a session's MCP report noted without its engine: the engine in use
	hub::set_mcp_default_engine([] { return engine::Registry::get().default_id(); });
}

bool Hub::build() {
	if (root_ != R_INVALID_ID) return true;
	const Rid find = app_.widget("findwidget");
	const Rid overlay = find != R_INVALID_ID ? Rwidget_get_parent(find) : R_INVALID_ID;
	if (overlay == R_INVALID_ID) return false;
	modal_ = std::make_unique<ModalPanel>(overlay, files::generic(app_.ui_dir()), "AI", "sparkle", "hub.content");
	modal_->set_size_policy("hub", 0.82f, 0.82f);
	root_ = Rwidget_create_from_xml_file(files::generic(app_.ui_dir() / "panels" / "hub.xml").c_str());
	if (root_ == R_INVALID_ID) return false;
	Rwidget_add_child(modal_->content(), root_);
	Rslot_set_fill(root_, 1.0f);
	filter_ = Rwidget_find(root_, "hub.filter");
	title_ = Rwidget_find(root_, "hub.title");
	status_ = Rwidget_find(root_, "hub.status");
	detail_box_ = Rwidget_find(root_, "hub.detail.box");
	editor_box_ = Rwidget_find(root_, "hub.editor.box");
	form_box_ = Rwidget_find(root_, "hub.form.box");
	const std::pair<const char*, Tab> tabs[] = { { "hub.tab.connectors", Tab::Connectors }, { "hub.tab.skills", Tab::Skills },
		{ "hub.tab.memory", Tab::Memory }, { "hub.tab.packs", Tab::Packs }, { "hub.tab.kiro", Tab::Kiro }, { "hub.tab.team", Tab::Team } };
	for (const auto& [name, tab] : tabs) {
		const Rid b = Rwidget_find(root_, name);
		tabs_.emplace_back(b, tab);
		Rbutton_set_clicked_callback(b, &Hub::on_button, this);
	}
	for (int i = 1; i <= 5; ++i) {
		item_buttons_.push_back(Rwidget_find(root_, std::format("hub.a{}", i).c_str()));
		global_buttons_.push_back(Rwidget_find(root_, std::format("hub.g{}", i).c_str()));
	}
	for (Rid b : item_buttons_) Rbutton_set_clicked_callback(b, &Hub::on_button, this);
	for (Rid b : global_buttons_) Rbutton_set_clicked_callback(b, &Hub::on_button, this);
	Rbutton_set_clicked_callback(Rwidget_find(root_, "hub.refresh"), &Hub::on_button, this);
	Rtext_input_set_changed_callback(filter_, &Hub::on_filter, this);

	list_ = std::make_unique<RichList>();
	Rwidget_add_child(Rwidget_find(root_, "hub.list.box"), list_->widget());
	Rslot_set_fill(list_->widget(), 1.0f);
	list_->on_select = [this](int) { select_changed(); };
	list_->on_action = [this](int index, const std::string& action) {
		if (index < 0 || static_cast<size_t>(index) >= shown_.size()) return;
		const size_t at = shown_[static_cast<size_t>(index)];
		if (action == "include" && importing_ && at < include_.size()) {
			include_[at] = !include_[at];
			fill();
		} else if (action == "tick" && tab_ == Tab::Team) {
			if (at >= 5000000 && at - 5000000 < team_ticks_.size()) team_ticks_[at - 5000000] = !team_ticks_[at - 5000000];
			fill();
		} else if (action == "tick" && exporting_) {
			if (at < export_agents_.size()) export_agents_[at].second = !export_agents_[at].second;
			else if (at - export_agents_.size() < export_skills_.size()) export_skills_[at - export_agents_.size()].second = !export_skills_[at - export_agents_.size()].second;
			else if (const size_t k = at - export_agents_.size() - export_skills_.size(); k < export_targets_.size()) export_targets_[k].second = !export_targets_[k].second;
			fill();
		}
	};

	doc_conv_ = std::make_unique<session::Conversation>();
	doc_view_ = std::make_unique<session::ChatView>(Rfont_get_default(), app_.code_font(), app_.config().font_size);
	doc_view_->set_conversation(doc_conv_.get());
	doc_view_->fold_steps = false;
	doc_view_->document = true;
	doc_view_->on_open_location = [this](const fs::path& path, int line, int column, int, bool) {
		app_.docs().open_at(path, { std::max(0, line - 1), std::max(0, column - 1) });
	};
	Rwidget_add_child(detail_box_, doc_view_->widget());
	Rslot_set_fill(doc_view_->widget(), 1.0f);

	editor_ = Rtext_editor_create(nullptr);
	Rtext_editor_set_line_numbers(editor_, R_FALSE);
	Rtext_editor_set_word_wrap(editor_, R_TRUE);
	Rtext_editor_set_completion(editor_, R_FALSE);
	Rtext_editor_set_auto_pairs(editor_, R_FALSE);
	if (app_.code_font() != R_INVALID_ID) Rtext_editor_set_font(editor_, app_.code_font(), app_.config().font_size);
	Rwidget_add_child(editor_box_, editor_);
	Rslot_set_fill(editor_, 1.0f);
	modal_->on_open = [this] { list_->focus(); };
	return true;
}

void Hub::open(Tab tab) {
	if (!build()) return;
	drafting_ = importing_ = exporting_ = false;
	mcp_tools_of_.clear();
	mcp_form_pending_ = false;
	mcp_loaded_ = engine_skills_loaded_ = false; // read again each time it opens
	show_tab(tab);
	modal_->open();
	// the servers' status now, from the session in front when it runs (a sign-in done in a
	// terminal meanwhile shows at once)
	if (tab == Tab::Connectors) {
		if (session::AgentView* v = app_.sessions().focus_view(); v && v->session().running() && v->session().capabilities().mcp_status)
			v->session().mcp_refresh();
	}
}

bool Hub::open_skill(const std::string& name, const fs::path& dir) {
	open(Tab::Skills);
	if (!list_) return false;
	// the skills are read on a worker: selected once they are
	if (!engine_skills_loaded_) {
		pending_skill_ = { name, dir };
		return true;
	}
	return select_skill(name, dir);
}

bool Hub::select_skill(const std::string& name, const fs::path& dir) {
	const hub::SkillFile* s = session::find_skill(skills_, name, dir.empty() ? std::string() : files::generic(dir));
	if (!s) {
		// not listed (a remote session's, a built-in one): the filter says which
		Rtext_input_set_text(filter_, name.substr(name.find(':') == std::string::npos ? 0 : name.find(':') + 1).c_str());
		fill();
		return false;
	}
	const size_t at = static_cast<size_t>(s - skills_.data());
	for (size_t r = 0; r < shown_.size(); ++r) {
		if (shown_[r] != at) continue;
		list_->select(static_cast<int>(r), true);
		list_->scroll_to(static_cast<int>(r));
		return true;
	}
	return false;
}

void Hub::show_tab(Tab tab) {
	tab_ = tab;
	for (const auto& [b, t] : tabs_) set_class(b, "active", t == tab);
	static const char* titles[] = { "MCP Servers", "Skills", "Team \xC2\xB7 Memory", "Team \xC2\xB7 Packs & templates",
		"Kiro \xC2\xB7 Specs, steering & agents", "Team \xC2\xB7 Team Workspace" };
	modal_->set_title(titles[static_cast<int>(tab)]);
	Rtext_input_set_text(filter_, "");
	fill();
}

std::string Hub::filter() const {
	const char* raw = filter_ != R_INVALID_ID ? Rtext_input_get_text(filter_) : nullptr;
	return lower(raw ? raw : "");
}

std::vector<fs::path> Hub::project_roots() const {
	std::vector<fs::path> roots;
	for (const WorkspaceRoot& r : app_.workspace().roots().list()) roots.push_back(r.path);
	if (session::AgentView* v = app_.sessions().focus_view()) {
		const fs::path& cwd = v->session().cwd();
		if (!cwd.empty() && std::find(roots.begin(), roots.end(), cwd) == roots.end()) roots.push_back(cwd);
	}
	return roots;
}

fs::path Hub::project_root() const {
	if (session::AgentView* v = app_.sessions().focus_view(); v && !v->session().cwd().empty()) return v->session().cwd();
	return app_.workspace().current_root();
}

void Hub::set_status(const std::string& text) { set_text(status_, text); }

void Hub::fill() {
	if (!list_) return;
	set_visible(editor_box_, false);
	set_visible(form_box_, false);
	set_visible(detail_box_, true);
	// a skill draft takes the whole width; the list is back otherwise
	set_visible(Rwidget_find(root_, "hub.list.box"), !(tab_ == Tab::Skills && drafting_));
	switch (tab_) {
	case Tab::Connectors: fill_connectors(); break;
	case Tab::Skills: fill_skills(); break;
	case Tab::Memory: fill_memory(); break;
	case Tab::Packs: importing_ ? fill_import() : fill_packs(); break;
	case Tab::Kiro: fill_kiro(); break;
	case Tab::Team: fill_team(); break;
	}
}

void Hub::select_changed() {
	const int index = list_ ? list_->selected() : -1;
	if (index < 0 || static_cast<size_t>(index) >= shown_.size() || shown_[static_cast<size_t>(index)] == kHeader) {
		if (!drafting_) set_actions({}, global_actions_);
		return;
	}
	const size_t at = shown_[static_cast<size_t>(index)];
	switch (tab_) {
	case Tab::Connectors: mcp_detail(at); break;
	case Tab::Skills:
		if (!drafting_) skill_detail(at);
		break;
	case Tab::Memory: memory_detail(at); break;
	case Tab::Kiro: kiro_detail(at); break;
	case Tab::Team: team_detail(at); break;
	case Tab::Packs:
		if (importing_) {
			if (at < plan_.size()) {
				const hub::ImportItem& item = plan_[at];
				std::string md;
				if (item.kind == hub::ImportItem::Kind::Agent) md = "```markdown\n" + pack_.agents[item.index].text + "\n```\n";
				else
					for (const auto& [path, text] : pack_.skills[item.index].files)
						md += "### " + path + "\n\n```" + (path.ends_with(".md") ? "markdown" : "") + "\n" + text + "\n```\n\n";
				show_markdown(item.name + " \xC2\xB7 " + item.note, md);
			}
		} else if (!exporting_) {
			template_detail(at);
		}
		break;
	}
}

void Hub::set_actions(std::vector<Action> item, std::vector<Action> global) {
	item_actions_ = std::move(item);
	global_actions_ = std::move(global);
	auto apply = [](const std::vector<Rid>& buttons, const std::vector<Action>& actions) {
		for (size_t i = 0; i < buttons.size(); ++i) {
			const bool on = i < actions.size();
			set_visible(buttons[i], on);
			if (!on) continue;
			Rbutton_set_text(buttons[i], actions[i].label.c_str());
			Rwidget_set_tooltip(buttons[i], actions[i].tip.c_str());
			set_class(buttons[i], "active", actions[i].primary);
		}
	};
	apply(item_buttons_, item_actions_);
	apply(global_buttons_, global_actions_);
}

void Hub::show_markdown(const std::string& title, const std::string& markdown) {
	set_text(title_, title);
	set_visible(editor_box_, false);
	set_visible(form_box_, false);
	set_visible(detail_box_, true);
	doc_view_->set_link_roots(project_roots());
	doc_conv_->clear();
	Json content = Json::array();
	content.push(Json::object({ { "type", "text" }, { "text", markdown } }));
	doc_conv_->apply(Json::object({ { "type", "assistant" },
		{ "message", Json::object({ { "id", "hub" }, { "role", "assistant" }, { "content", std::move(content) } }) } }));
	doc_conv_->settle();
	for (size_t i = 0; i < doc_conv_->size(); ++i) doc_conv_->block(i).revision = ++revision_;
	doc_view_->refresh();
	doc_view_->scroll_to_top();
}

void Hub::show_editor(const std::string& title, const std::string& text) {
	set_text(title_, title);
	set_visible(detail_box_, false);
	set_visible(form_box_, false);
	set_visible(editor_box_, true);
	if (targets_box_ != R_INVALID_ID) set_visible(targets_box_, drafting_ && tab_ == Tab::Skills);
	Rtext_editor_set_text(editor_, text.c_str());
}

std::string Hub::editor_text() const {
	const char* t = Rtext_editor_get_text(editor_);
	return t ? t : "";
}

// ------------------------------------------------------------------ MCP servers (every engine)

namespace {

std::vector<std::string> words(const std::string& text) {
	std::vector<std::string> out;
	std::string w;
	for (char c : text) {
		if (c == ' ' || c == '\t' || c == '\n') {
			if (!w.empty()) out.push_back(std::move(w));
			w.clear();
		} else w += c;
	}
	if (!w.empty()) out.push_back(std::move(w));
	return out;
}

std::string esc_xml(std::string_view text) {
	std::string out;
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

std::string text_of(Rid input) {
	const char* t = input != R_INVALID_ID ? Rtext_input_get_text(input) : nullptr;
	std::string s = t ? t : "";
	const size_t b = s.find_first_not_of(" \t\n");
	if (b == std::string::npos) return {};
	return s.substr(b, s.find_last_not_of(" \t\n") - b + 1);
}

// the engines whose MCP servers are listed: installed (or configured) ones that have any, the default first
std::vector<std::string> mcp_engine_ids() {
	engine::Registry& reg = engine::Registry::get();
	std::vector<std::string> out;
	auto add = [&](const std::string& id) {
		if (std::find(out.begin(), out.end(), id) != out.end()) return;
		for (const auto& e : reg.all()) {
			if (e->id() != id) continue;
			const engine::EngineProfile* p = e->profile_of();
			if (!e->available() && !(p && p->configured)) return;
			if (engine::setup_of(id)->caps().mcp) out.push_back(id);
		}
	};
	add(reg.default_id());
	for (const auto& e : reg.all()) add(e->id());
	return out;
}

// a Claude Code server as the hub's model has it (the `claude mcp` commands, the bots naming its tools)
hub::McpServer claude_server(const engine::McpEntry& e) {
	hub::McpServer s;
	s.name = e.name;
	s.scope = e.scope;
	s.transport = e.transport;
	s.target = e.target;
	s.source = e.source;
	s.project = e.project;
	s.disabled = !e.enabled;
	s.needs_approval = e.status == "pending approval";
	s.env_keys = e.env_keys;
	if (e.scope == "plugin" && e.name.starts_with("plugin:")) {
		const size_t a = e.name.find(':'), b = e.name.find(':', a + 1);
		if (b != std::string::npos) s.plugin = e.name.substr(a + 1, b - a - 1);
	}
	return s;
}

} // namespace

void Hub::load_mcp() {
	if (mcp_loading_) return;
	mcp_loading_ = true;
	const unsigned generation = ++mcp_generation_;
	std::vector<std::pair<std::shared_ptr<const engine::Setup>, std::string>> setups;
	for (const std::string& id : mcp_engine_ids()) setups.emplace_back(engine::setup_of(id), engine::Registry::get().short_name(id));
	const engine::SetupContext ctx = app_.engines().context();
	run_async_slow([this, alive = std::weak_ptr<bool>(alive_), setups, ctx, generation] {
		std::vector<engine::EngineMcpList> lists;
		for (const auto& [setup, name] : setups) lists.push_back(engine::read_engine_mcp(*setup, name, ctx));
		post_ui([this, alive, lists = std::move(lists), generation]() mutable {
			const auto a = alive.lock();
			if (!a || !*a || generation != mcp_generation_) return;
			mcp_loading_ = false;
			mcp_loaded_ = true;
			mcp_lists_ = std::move(lists);
			// the Add… form open meanwhile stays (its engines are the ones read when it opened)
			const bool form_open = form_box_ != R_INVALID_ID && Rwidget_get_visibility(form_box_) == R_VISIBLE;
			if (modal_ && modal_->visible() && tab_ == Tab::Connectors && !drafting_ && !form_open) {
				fill();
				if (mcp_form_pending_) show_mcp_form();
			}
		});
	});
}

void Hub::fill_connectors() {
	if (!mcp_loaded_) load_mcp();
	// the servers an engine's session reported that no file declares (claude.ai connectors, --mcp-config,
	// a remote's): listed too, under what the session said
	std::vector<engine::EngineMcpList> lists = mcp_lists_;
	std::map<std::string, std::map<std::string, hub::McpLive>> live; // engine -> its sessions' reports
	for (engine::EngineMcpList& l : lists) {
		const auto& of = live[l.engine] = hub::mcp_live(l.engine);
		for (const auto& [name, rep] : of) {
			const bool known = std::any_of(l.servers.begin(), l.servers.end(), [&](const engine::McpEntry& e) { return e.name == name; });
			if (known || name == "odin" || name == "odin-assistant") continue;
			engine::McpEntry e;
			e.name = name;
			e.scope = "session";
			e.transport = rep.transport.empty() ? std::string("?") : rep.transport;
			e.target = rep.scope.empty() ? std::string("reported by a session") : "reported by a session \xC2\xB7 " + rep.scope;
			e.removable = false;
			e.status = rep.status;
			l.servers.push_back(std::move(e));
		}
	}
	mcp_rows_ = engine::merge_mcp(lists);
	const std::string q = filter();
	std::vector<RichList::Row> rows;
	shown_.clear();
	size_t problems = 0;
	for (size_t i = 0; i < mcp_rows_.size(); ++i) {
		const engine::McpRow& row = mcp_rows_[i];
		// what the engines' sessions said of it (the worst of them)
		std::string status;
		for (const engine::McpOn& on : row.on) {
			const auto& of = live[on.engine];
			const auto it = of.find(row.name);
			const std::string& st = it != of.end() ? it->second.status : on.entry.status;
			if (st == "failed" || (st == "needs-auth" && status != "failed") || status.empty()) status = st;
		}
		if (status == "failed" || status == "needs-auth") ++problems;
		if (!engine::mcp_row_matches(row, q)) continue;
		RichList::Row r;
		r.key = "mcp:" + row.name;
		RichList::Seg name = seg(row.name.starts_with("plugin:") ? row.name.substr(row.name.rfind(':') + 1) : row.name);
		name.bold = true;
		name.fill = true;
		r.line1.push_back(name);
		// the engines that have it, as badges (the default engine's in the accent color)
		for (const std::string& e : row.engines()) {
			const auto on = std::find_if(row.on.begin(), row.on.end(), [&](const engine::McpOn& o) { return o.engine == e; });
			r.line1.push_back(chip(on != row.on.end() ? on->name : e, e == engine::Registry::get().default_id() ? RichList::Tone::Accent : RichList::Tone::Dim));
		}
		if (row.odin()) r.line1.push_back(chip("Odin", RichList::Tone::Info));
		if (status == "needs-auth") r.line1.push_back(chip("needs sign-in", RichList::Tone::Warning));
		else if (status == "failed") r.line1.push_back(chip("failed", RichList::Tone::Danger));
		else if (std::all_of(row.on.begin(), row.on.end(), [](const engine::McpOn& o) { return !o.entry.enabled; })) r.line1.push_back(chip("off", RichList::Tone::Dim));
		RichList::Seg target = seg(row.first().transport + " \xC2\xB7 " + row.first().target, RichList::Tone::Dim);
		target.fill = true;
		r.line2.push_back(target);
		rows.push_back(std::move(r));
		shown_.push_back(i);
	}
	list_->set_empty_text(mcp_loading_ && mcp_rows_.empty() ? "Reading every engine's MCP servers\xE2\x80\xA6"
						  : mcp_rows_.empty()			  ? "No MCP server in any engine yet."
														  : "Nothing matches the filter.");
	const int keep = list_->selected();
	list_->set_rows(std::move(rows));
	std::string unread;
	for (const engine::EngineMcpList& l : mcp_lists_)
		if (!l.error.empty()) unread += (unread.empty() ? "" : ", ") + l.name;
	set_status(std::format("{} server{} \xC2\xB7 {} engine{}{}{}", mcp_rows_.size(), mcp_rows_.size() == 1 ? "" : "s", mcp_lists_.size(), mcp_lists_.size() == 1 ? "" : "s",
		problems ? std::format(" \xC2\xB7 {} need{} you", problems, problems == 1 ? "s" : "") : std::string(),
		unread.empty() ? std::string() : " \xC2\xB7 could not read " + unread));
	global_actions_.clear();
	global_actions_.push_back({ "Add\xE2\x80\xA6", "A server in the engines you pick (through each engine's own CLI)", [this] { show_mcp_form(); }, true });
	global_actions_.push_back({ "Engines\xE2\x80\xA6", "Each engine's own setup: its servers, skills, integration", [this] {
		 modal_->close();
		 app_.engines().open();
	 } });
	// the session in front, when its engine reports its servers' status
	if (session::AgentView* v = app_.sessions().focus_view(); v && v->session().capabilities().mcp_status)
		global_actions_.push_back({ "Refresh status", "Ask the " + engine::Registry::get().short_name(view_engine(*v)) + " session in front for every server's status now", [this] {
			if (session::AgentView* f = app_.sessions().focus_view(); f && f->session().capabilities().mcp_status) f->session().mcp_refresh();
		} });
	if (keep >= 0 && static_cast<size_t>(keep) < shown_.size()) list_->select(keep);
	if (list_->selected() < 0 && !shown_.empty()) list_->select(0);
	select_changed();
	if (shown_.empty()) {
		set_actions({}, global_actions_);
		show_markdown("MCP Servers",
			std::string(mcp_rows_.empty() && !mcp_loading_ ? "**No MCP server in any engine yet.** Add\xE2\x80\xA6 puts one in the engines you pick.\n\n" : "") +
			"Every MCP server of every installed engine shows here, once per server, with the engines that have it: Claude Code, Codex, "
			"Antigravity, Kiro, OpenCode, Gemini CLI.\n\n**Add\xE2\x80\xA6** puts a server in the engines you pick and **Remove** takes it out of "
			"one, through each engine's own command line (`claude mcp`, `codex mcp`, `agy mcp`, `kiro-cli mcp`). An engine without one "
			"(OpenCode) is read only. The editor never edits another tool's files.");
	}
}

void Hub::mcp_changed() {
	if (!modal_ || !modal_->visible() || tab_ != Tab::Connectors || drafting_ || (form_box_ != R_INVALID_ID && Rwidget_get_visibility(form_box_) == R_VISIBLE)) return;
	fill();
}

void Hub::mcp_live_extras(const engine::McpOn& on, std::string& md, std::vector<Action>& first, std::vector<Action>& last, size_t index) {
	const hub::McpServer s = claude_server(on.entry);
	const std::string eng = on.engine;
	const bool claude = eng == "claude";
	const std::string who = engine::Registry::get().short_name(eng);
	const auto live = hub::mcp_live(eng);
	const auto it = live.find(s.name);
	const std::string status = it != live.end() ? it->second.status : std::string();
	// a session of this engine the editor has open (the one in front when it is one): its servers' actions go through it
	session::AgentView* view = view_of_engine(app_.sessions().focus_view(), app_.sessions().open_views(), eng);
	// what that session can do (before it runs: what a new one of the engine says)
	engine::Capabilities caps;
	if (view) {
		if (view->session().running()) caps = view->session().capabilities();
		else if (auto probe = engine::Registry::get().engine(eng).new_session()) caps = probe->capabilities();
	}
	const engine::Engine& engine_of = engine::Registry::get().engine(eng);
	const std::vector<std::string> login = engine_of.mcp_login_command(s.name);
	if (it != live.end())
		md += std::format("| Status | **{}** \xC2\xB7 {} tool{} \xC2\xB7 {} |\n", engine::slash::status_label(status), it->second.tools, it->second.tools == 1 ? "" : "s", ago(it->second.when));
	else if (!on.entry.status.empty()) md += "| Status | " + md_escape(on.entry.status) + " |\n";
	else md += "| Status | no " + md_escape(who) + " session the editor ran reported it yet |\n";
	if (it != live.end() && !it->second.error.empty()) md += "| Error | " + md_escape(it->second.error) + " |\n";
	const auto users = hub::teammates_using(s, app_.team().members());
	if (!users.empty()) {
		std::string names;
		for (const auto& n : users) names += (names.empty() ? "" : ", ") + n;
		md += "| Bots naming its tools | " + names + " |\n";
	}
	md += "\n";
	if (claude && s.needs_approval && status.empty()) md += "> Claude Code asks to approve the project's servers the first time it runs there (or `enableAllProjectMcpServers`).\n\n";
	if (status == "needs-auth") {
		if (caps.mcp_auth) md += "> **It needs you to sign in.** *Authenticate* opens its sign-in page in your browser; the session reconnects it once you are done.\n\n";
		else if (!login.empty()) md += "> **It needs you to sign in.** *Sign in in a terminal* runs `" + md_escape(typed_command(login)) + "` there; the open " + md_escape(who) + " session reconnects it once you are done.\n\n";
		else md += "> **It needs you to sign in.** *Sign in in a terminal* opens " + md_escape(who) + " there: sign in to the server from its MCP list (/mcp).\n\n";
	}
	if (status == "failed")
		md += std::string("> **It failed to connect.** ") + (view && caps.mcp_reconnect ? "*Reconnect* tries again" : "Start a new " + md_escape(who) + " session to try again") +
			(claude ? "; *Logs* runs `claude mcp get` in a terminal (its command and the error)" : "") + ".\n\n";
	if (s.scope == "session") md += "A " + md_escape(who) + " session reported it; no file here declares it (a connector of the account, a server given on the command line, a remote's).\n\n";
	auto act = [this, eng, who](std::function<void(session::AgentView&)> fn) {
		return [this, eng, who, fn] {
			if (session::AgentView* v = view_of_engine(app_.sessions().focus_view(), app_.sessions().open_views(), eng)) fn(*v);
			else app_.status("No " + who + " session is open: open one first (these actions go through it).");
		};
	};
	const std::string name = s.name;
	if (view && status == "needs-auth" && caps.mcp_auth)
		first.push_back({ "Authenticate", "Its sign-in page in your browser; the session reconnects it once you are done", act([name](session::AgentView& v) { v.mcp_authenticate(name); }), true });
	else if (view && (status == "needs-auth" || (claude && status.empty() && s.transport != "stdio" && s.transport != "?")))
		first.push_back({ "Sign In\xE2\x80\xA6", (login.empty() ? who : typed_command(login)) + " in a terminal; the open " + who + " session reconnects it after",
			act([name](session::AgentView& v) { v.mcp_login_in_terminal(name); }), status == "needs-auth" });
	else if (!view && status == "needs-auth") {
		const std::vector<std::string> argv = login.empty() ? engine_of.login_command() : login;
		if (!argv.empty())
			first.push_back({ "Log In\xE2\x80\xA6", login.empty() ? who + " in a terminal: sign in to the server from its MCP list (/mcp)" : typed_command(login) + " in a terminal",
				[this, argv, who, generic = login.empty()] { open_terminal(who + (generic ? " /mcp" : " MCP sign-in"), typed_command(argv), generic ? who : std::string()); }, true });
	}
	if (view && caps.mcp_reconnect && status == "failed")
		first.push_back({ "Reconnect", "Connect it again in the open " + who + " session", act([name](session::AgentView& v) { v.mcp_reconnect(name); }), true });
	if (view && caps.mcp_toggle && status == "disabled")
		first.push_back({ "Enable", "Turn it on (" + who + " keeps it for this project)", act([name](session::AgentView& v) { v.mcp_toggle(name, true); }) });
	if (it != live.end() && (it->second.tools > 0 || !it->second.tool_names.empty()))
		last.push_back({ "View Tools", "The tools it gives " + who + "'s sessions", [this, index, name, eng] { mcp_tools_of_ = name; mcp_tools_engine_ = eng; mcp_detail(index); } });
	// `claude mcp get`: Claude Code's only (the other CLIs have no such report)
	if (claude && s.scope != "session")
		last.push_back({ "Logs", "claude mcp get in a terminal: its command, its health, the error", [this, s] { open_terminal("MCP " + s.name, hub::mcp_get_command(s)); } });
}

void Hub::mcp_detail(size_t index) {
	if (index >= mcp_rows_.size()) return;
	const engine::McpRow row = mcp_rows_[index];
	if (!mcp_tools_of_.empty() && mcp_tools_of_ == row.name) {
		const auto live = hub::mcp_live(mcp_tools_engine_);
		const auto it = live.find(row.name);
		std::string md = "| Tool |\n| --- |\n";
		if (it == live.end() || it->second.tool_names.empty())
			md = it != live.end() && it->second.tools > 0 ? std::format("{} tools (their names were not reported).\n", it->second.tools) : "No tools reported.\n";
		else
			for (const std::string& t : it->second.tool_names) md += "| `" + md_escape(t) + "` |\n";
		show_markdown(row.name + " \xC2\xB7 tools", md);
		set_actions({ { "Back", "The server's details", [this, index] { mcp_tools_of_.clear(); mcp_detail(index); } } }, global_actions_);
		return;
	}
	mcp_tools_of_.clear();
	std::string engines;
	for (const std::string& e : row.engines()) {
		const auto on = std::find_if(row.on.begin(), row.on.end(), [&](const engine::McpOn& o) { return o.engine == e; });
		engines += (engines.empty() ? "" : " \xC2\xB7 ") + (on != row.on.end() ? on->name : e);
	}
	std::string md = "| Server | " + md_escape(row.name) + " |\n| --- | --- |\n| Engines | " + engines + " |\n";
	if (row.odin()) md += "| | the editor's own MCP server (each engine's integration installs it) |\n";
	md += "\n";
	std::vector<Action> first, removes, last;
	const engine::McpOn* file_of = nullptr;
	std::set<std::string> live_done; // an engine's live part once (a server in two of its scopes)
	for (const engine::McpOn& on : row.on) {
		const engine::McpEntry& e = on.entry;
		md += "### " + md_escape(on.name) + (e.scope.empty() ? std::string() : " \xC2\xB7 " + md_escape(e.scope)) + "\n\n";
		md += "| Transport | " + md_escape(e.transport) + " |\n| --- | --- |\n";
		if (e.scope != "session") md += "| Runs | `" + md_escape(e.target) + "` |\n";
		md += "| Declared in | " + (e.source.empty() ? std::string("listed by its CLI") : "`" + files::generic(e.source) + "`") + " |\n";
		if (!e.project.empty()) md += "| Project | `" + files::generic(e.project) + "` |\n";
		if (!e.env_keys.empty()) {
			std::string keys;
			for (const auto& k : e.env_keys) keys += (keys.empty() ? "" : ", ") + ("`" + k + "`");
			md += "| Environment | " + keys + " (values not shown) |\n";
		}
		if (!e.enabled) md += "| | turned off |\n";
		if (live_done.insert(on.engine).second) mcp_live_extras(on, md, first, last, index);
		else md += "\n";
		if (!on.can_write) md += "> " + md_escape(on.name) + " is read only here: change it with " + md_escape(on.name) + " itself.\n\n";
		if (on.can_write && e.removable && !e.odin) {
			const engine::McpOn copy = on;
			removes.push_back({ "Remove from " + on.name + (row.on.size() > row.engines().size() ? " (" + e.scope + ")" : std::string()) + "\xE2\x80\xA6",
				"Take it out of " + on.name + " through its own CLI (asks first)", [this, copy] { remove_mcp(copy); } });
		}
		if (!file_of && !e.source.empty()) file_of = &on;
	}
	show_markdown(row.name, md);
	std::vector<Action> item = first;
	item.insert(item.end(), removes.begin(), removes.end());
	if (file_of) {
		const fs::path source = file_of->entry.source;
		item.push_back({ "Open File", "The file it is declared in (" + file_of->name + ")", [this, source] {
			app_.docs().open(source);
			modal_->close();
		} });
	}
	item.insert(item.end(), last.begin(), last.end());
	if (item.size() > item_buttons_.size()) item.resize(item_buttons_.size());
	set_actions(std::move(item), global_actions_);
}

void Hub::show_mcp_form() {
	if (form_box_ == R_INVALID_ID) return;
	if (!mcp_loaded_) { // its engines are the ones read: opened once they are
		mcp_form_pending_ = true;
		set_status("Reading every engine's MCP servers\xE2\x80\xA6");
		return;
	}
	mcp_form_pending_ = false;
	set_text(title_, "Add an MCP server");
	set_visible(detail_box_, false);
	set_visible(editor_box_, false);
	Rwidget_clear_children(form_box_);
	f_engines_.clear();
	const std::string def = engine::Registry::get().default_id();
	std::string boxes, read_only;
	for (const engine::EngineMcpList& l : mcp_lists_) {
		if (!l.can_write) {
			read_only += (read_only.empty() ? "" : ", ") + l.name;
			continue;
		}
		boxes += std::format("<Checkbox Name=\"f.e.{}\">{}</Checkbox>", esc_xml(l.engine), esc_xml(l.name));
	}
	const std::string xml = std::string("<Border Class=\"card\" Padding=\"12,10,12,10\"><VBox Spacing=\"8\">") +
		"<HBox Spacing=\"8\"><Label Width=\"130\" Slot.VAlign=\"Center\">Name</Label><TextInput Name=\"f.name\" Placeholder=\"github\" Slot.Fill=\"1\"/></HBox>"
		"<HBox Spacing=\"8\"><Label Width=\"130\" Slot.VAlign=\"Center\">Command or URL</Label><TextInput Name=\"f.command\" Placeholder=\"npx  \xC2\xB7  https://mcp.example.com/mcp\" Slot.Fill=\"1\"/></HBox>"
		"<HBox Spacing=\"8\"><Label Width=\"130\" Slot.VAlign=\"Center\">Arguments</Label><TextInput Name=\"f.args\" Placeholder=\"-y @modelcontextprotocol/server-github\" Slot.Fill=\"1\"/></HBox>"
		"<HBox Spacing=\"8\"><Label Width=\"130\" Slot.VAlign=\"Center\">Environment</Label><TextInput Name=\"f.env\" Placeholder=\"KEY=value KEY2=value\" Slot.Fill=\"1\"/></HBox>"
		"<HBox Spacing=\"8\"><Label Width=\"130\" Slot.VAlign=\"Center\">Available in</Label><ComboBox Name=\"f.where\" Width=\"240\"/></HBox>"
		"<HBox Spacing=\"8\"><Label Width=\"130\" Slot.VAlign=\"Top\">Engines</Label><VBox Spacing=\"4\" Slot.Fill=\"1\">" +
		(boxes.empty() ? std::string("<Label Class=\"dim\" Wrap=\"true\">No installed engine can add a server through its CLI.</Label>") : boxes) +
		(read_only.empty() ? std::string() : "<Label Class=\"dim\" FontSize=\"11\" Wrap=\"true\">Read only here (no CLI to add one): " + esc_xml(read_only) + "</Label>") +
		"</VBox></HBox>"
		"<Label Name=\"f.error\" Class=\"t-red\" FontSize=\"12\" Wrap=\"true\"/>"
		"<HBox Spacing=\"8\"><Spacer Slot.Fill=\"1\"/><Button Name=\"f.cancel\" Style=\"Flat\">Cancel</Button><Button Name=\"f.add\" Style=\"Primary\">Add Server</Button></HBox>"
		"</VBox></Border>";
	const Rid form = Rwidget_create_from_xml(xml.c_str(), xml.size());
	if (form == R_INVALID_ID) return;
	Rwidget_add_child(form_box_, form);
	f_name_ = Rwidget_find(form, "f.name");
	f_command_ = Rwidget_find(form, "f.command");
	f_args_ = Rwidget_find(form, "f.args");
	f_env_ = Rwidget_find(form, "f.env");
	f_where_ = Rwidget_find(form, "f.where");
	f_error_ = Rwidget_find(form, "f.error");
	f_add_ = Rwidget_find(form, "f.add");
	f_cancel_ = Rwidget_find(form, "f.cancel");
	Rcombo_box_add_item(f_where_, "Every project (yours)");
	Rcombo_box_add_item(f_where_, "This project only");
	Rcombo_box_set_selected(f_where_, 0);
	for (const engine::EngineMcpList& l : mcp_lists_) {
		if (!l.can_write) continue;
		const Rid box = Rwidget_find(form, ("f.e." + l.engine).c_str());
		if (box == R_INVALID_ID) continue;
		Rcheckbox_set_checked(box, l.engine == def ? R_TRUE : R_FALSE);
		f_engines_.emplace_back(l.engine, box);
	}
	Rbutton_set_clicked_callback(f_add_, &Hub::on_button, this);
	Rbutton_set_clicked_callback(f_cancel_, &Hub::on_button, this);
	set_visible(form_box_, true);
	set_actions({}, {});
	Rwidget_focus(f_name_);
}

void Hub::add_mcp() {
	if (mcp_busy_) return;
	engine::McpSpec spec;
	spec.name = text_of(f_name_);
	spec.command = text_of(f_command_);
	spec.args = words(text_of(f_args_));
	spec.env = words(text_of(f_env_));
	spec.transport = spec.command.starts_with("http://") || spec.command.starts_with("https://") ? "http" : "stdio";
	const bool project = f_where_ != R_INVALID_ID && Rcombo_box_get_selected(f_where_) == 1;
	std::string problem;
	if (spec.name.empty()) problem = "Give it a name.";
	else if (spec.command.empty()) problem = "Give its command (npx, uvx, a program) or its URL.";
	std::vector<std::pair<std::shared_ptr<const engine::Setup>, engine::McpSpec>> jobs;
	std::string skipped;
	for (const auto& [id, box] : f_engines_) {
		if (!Rcheckbox_is_checked(box)) continue;
		const auto l = std::find_if(mcp_lists_.begin(), mcp_lists_.end(), [&](const engine::EngineMcpList& x) { return x.engine == id; });
		if (l == mcp_lists_.end()) continue;
		engine::McpSpec one = spec;
		one.scope = engine::mcp_scope_for(l->scopes, project);
		if (one.scope.empty()) {
			skipped += (skipped.empty() ? "" : ", ") + l->name;
			continue;
		}
		jobs.emplace_back(engine::setup_of(id), one);
	}
	if (problem.empty() && jobs.empty())
		problem = skipped.empty() ? "Pick the engines to add it to." : std::format("{} cannot keep a server {}.", skipped, project ? "for one project" : "for every project");
	if (!problem.empty()) {
		set_text(f_error_, problem);
		return;
	}
	mcp_busy_ = true;
	set_text(f_error_, "");
	set_status("Adding " + spec.name + "\xE2\x80\xA6");
	const engine::SetupContext ctx = app_.engines().context();
	run_async_slow([this, alive = std::weak_ptr<bool>(alive_), jobs, ctx, skipped, name = spec.name] {
		std::string done, failed;
		for (const auto& [setup, one] : jobs) {
			const engine::OpResult r = setup->add_mcp(ctx, one);
			const std::string who = engine::short_name(setup->profile());
			if (r.ok) done += (done.empty() ? "" : ", ") + who;
			else failed += (failed.empty() ? "" : "\n") + who + ": " + r.error;
		}
		post_ui([this, alive, done, failed, skipped, name] {
			const auto a = alive.lock();
			if (!a || !*a) return;
			mcp_busy_ = false;
			if (done.empty()) {
				set_status("");
				set_text(f_error_, failed);
				return;
			}
			set_visible(form_box_, false);
			std::string line = std::format("Added {} to {}.", name, done);
			if (!failed.empty()) line += " Failed: " + failed;
			if (!skipped.empty()) line += " Not added to " + skipped + " (no such scope).";
			app_.status(line);
			set_status(line);
			mcp_loaded_ = false;
			fill();
		});
	});
}

void Hub::remove_mcp(const engine::McpOn& on) {
	if (mcp_busy_) return;
	std::string error;
	std::shared_ptr<const engine::Setup> setup = engine::setup_of(on.engine);
	const std::vector<std::string> argv = setup->mcp_remove_argv(on.entry.name, on.entry.scope, error);
	if (argv.empty()) {
		set_status(error.empty() ? "It cannot be removed here." : error);
		return;
	}
	std::string cmd;
	for (const std::string& a : argv) cmd += (cmd.empty() ? "" : " ") + a;
	if (!ask("Remove MCP server", std::format("Remove {} from {} ({})?\n\nOdin runs: {}", on.entry.name, on.name, on.entry.scope, cmd))) return;
	mcp_busy_ = true;
	set_status("Removing " + on.entry.name + " from " + on.name + "\xE2\x80\xA6");
	const engine::SetupContext ctx = app_.engines().context();
	run_async_slow([this, alive = std::weak_ptr<bool>(alive_), setup, ctx, on] {
		const engine::OpResult r = setup->remove_mcp(ctx, on.entry.name, on.entry.scope, on.entry.project);
		post_ui([this, alive, r, on] {
			const auto a = alive.lock();
			if (!a || !*a) return;
			mcp_busy_ = false;
			const std::string line = r.ok ? std::format("Removed {} from {}.", on.entry.name, on.name) : std::format("Could not remove {} from {}: {}", on.entry.name, on.name, r.error);
			set_status(line);
			if (r.ok) app_.status(line);
			mcp_loaded_ = false;
			fill();
		});
	});
}

void Hub::open_terminal(const std::string& title, const std::string& typed, const std::string& mcp_hint) {
	const Rid t = app_.terminal().open(title, {}, project_root());
	if (t == R_INVALID_ID) {
		app_.status("Cannot open a terminal.");
		return;
	}
	modal_->close();
	// typed, not run: Enter is the user's
	app_.terminal().paste(t, typed);
	if (!mcp_hint.empty()) app_.toast().show(Toast::Kind::Info, "In " + mcp_hint + ", open its MCP servers (/mcp) and pick the server to log in.", {}, {}, 8.0);
}

bool Hub::offer_publish(const std::string& line) {
	engine::Registry& reg = engine::Registry::get();
	const std::string id = reg.default_id();
	if (id == "claude") {
		if (!claude_plugin_in_use()) return false;
		app_.toast().show(Toast::Kind::Info, line + " Publish to " + reg.short_name("claude") + " now (Odin's plugin)?", "Publish",
			[this] { app_.commands().run("claude.integration.install"); }, 12.0);
		return true;
	}
	if (!engine::setup_of(id)->caps().skills) return false;
	const std::string who = reg.short_name(id);
	app_.toast().show(Toast::Kind::Info, line + " Publish Odin's skills to " + who + " now (a copy in its skills folder)?", "Publish", [this, id, who] {
		run_async_slow([this, alive = std::weak_ptr<bool>(alive_), id, who] {
			const engine::PublishResult r = engine::publish_odin_skills(id);
			post_ui([this, alive, r, who] {
				const auto a = alive.lock();
				if (!a || !*a) return;
				std::string msg = r.ok ? std::format("{}'s skills in {}: {} written, {} unchanged{}.", brand::kName, who, r.written.size(), r.kept.size(),
											 r.skipped.empty() ? std::string() : std::format(", {} left (yours has that name)", r.skipped.size()))
									   : "Cannot publish to " + who + ": " + r.error;
				app_.status(msg);
				engine_skills_loaded_ = false;
				if (modal_ && modal_->visible() && tab_ == Tab::Skills && !drafting_) fill();
			});
		});
	}, 12.0);
	return true;
}

// ------------------------------------------------------------------ skills

void Hub::fill_skills() {
	if (drafting_) {
		shown_.clear();
		list_->set_rows({});
		return;
	}
	// every engine's skills (Claude Code's too) through its engine::Setup, read on a worker
	if (!engine_skills_loaded_) load_engine_skills();
	skills_.clear();
	skill_engines_.clear();
	// Odin's own (the Claude Code Setup lists them as scope "editor") first, then each engine's group
	for (const engine::EngineSkillList& l : engine_skills_)
		for (const engine::SetupItem& i : l.skills)
			if (i.scope == "editor") {
				skills_.push_back({ i.name, i.description, i.scope, i.file });
				skill_engines_.emplace_back("odin", brand::kName);
			}
	for (const engine::EngineSkillList& l : engine_skills_)
		for (const engine::SetupItem& i : l.skills)
			if (i.scope != "editor") {
				skills_.push_back({ i.name, i.description, i.scope, i.file });
				skill_engines_.emplace_back(l.engine, l.name);
			}
	std::string published; // where Odin's own go: Claude Code with its plugin, the others with their integration
	for (const auto& e : engine::Registry::get().all())
		if (engine::setup_of(e->id())->caps().skills) published += (published.empty() ? "" : ", ") + engine::Registry::get().short_name(e->id());
	const std::string q = filter();
	std::vector<RichList::Row> rows;
	shown_.clear();
	std::string group;
	for (size_t i = 0; i < skills_.size(); ++i) {
		const hub::SkillFile& s = skills_[i];
		const auto& [eng, eng_name] = skill_engines_[i];
		if (!matches(q, { s.name, s.description, s.source, eng, eng_name })) continue;
		if (eng != group) {
			group = eng;
			std::string title = eng == "odin" ? std::string(brand::kName) + "'S OWN (published to " + published + ")" : eng_name;
			std::transform(title.begin(), title.end(), title.begin(), [](unsigned char c) { return static_cast<char>(std::toupper(c)); });
			rows.push_back(header_row("h-e-" + eng, title));
			shown_.push_back(kHeader);
		}
		RichList::Row r;
		r.key = eng + ":" + files::generic(s.dir);
		RichList::Seg name = seg(s.name);
		name.bold = true;
		name.fill = true;
		r.line1.push_back(name);
		if (eng != "odin") r.line1.push_back(chip(eng_name, RichList::Tone::Dim));
		if (!s.source.empty() && s.source != "editor")
			r.line1.push_back(chip(s.source == "odin" ? std::string("from ") + brand::kName : s.source, RichList::Tone::Faint));
		RichList::Seg d = seg(s.description, RichList::Tone::Dim);
		d.fill = true;
		r.line2.push_back(d);
		rows.push_back(std::move(r));
		shown_.push_back(i);
	}
	const size_t total = skills_.size();
	list_->set_empty_text(engine_skills_loading_ && total == 0 ? "Reading every engine's skills\xE2\x80\xA6"
						  : total == 0 ? "No skill yet. Finish a piece of work in a session, then \"Save last turn as skill\"." : "Nothing matches the filter.");
	list_->set_rows(std::move(rows));
	set_status(std::format("{} skill{}{}", total, total == 1 ? "" : "s", engine_skills_loading_ ? " \xC2\xB7 reading the engines\xE2\x80\xA6" : ""));
	global_actions_ = { { "Save last turn as skill\xE2\x80\xA6", "A skill drafted from what the agent just did in the session in front", [this] { save_turn_as_skill(); }, true } };
	if (list_->selected() < 0) {
		for (size_t r = 0; r < shown_.size(); ++r)
			if (shown_[r] != kHeader) {
				list_->select(static_cast<int>(r));
				break;
			}
	}
	select_changed();
	if (shown_.empty()) {
		set_actions({}, global_actions_);
		show_markdown("Skills", "A **skill** is a procedure the agent follows when it applies (a `SKILL.md`: its name, when to use it, the steps).\n\n"
								"When a piece of work went well, **Save last turn as skill** drafts one from what the agent did; you review it and save it "
								"into the skills folders of the engines you pick (a project's, shared through git, or yours).");
	}
}

void Hub::load_engine_skills() {
	if (engine_skills_loading_) return;
	engine_skills_loading_ = true;
	// every engine that keeps skills of its own, installed (or configured); Claude Code's whether it is
	// installed or not (its folders hold the editor's own skills too)
	std::vector<std::pair<std::shared_ptr<const engine::Setup>, std::string>> setups;
	engine::Registry& reg = engine::Registry::get();
	for (const auto& e : reg.all()) {
		const engine::EngineProfile* p = e->profile_of();
		if (e->id() != "claude" && !e->available() && !(p && p->configured)) continue;
		std::shared_ptr<const engine::Setup> setup = engine::setup_of(e->id());
		if (setup->caps().skills) setups.emplace_back(setup, reg.short_name(e->id()));
	}
	const engine::SetupContext ctx = app_.engines().context();
	run_async_slow([this, alive = std::weak_ptr<bool>(alive_), setups, ctx] {
		std::vector<engine::EngineSkillList> lists;
		for (const auto& [setup, name] : setups) {
			engine::EngineSkillList l = engine::read_engine_skills(*setup, name, ctx);
			// a copy of the editor's own (publish_odin_skills) says so
			std::error_code ec;
			for (engine::SetupItem& i : l.skills)
				if (i.scope != "editor" && fs::is_regular_file(i.file / engine::kOdinSkillMark, ec)) i.scope = "odin";
			if (!l.skills.empty()) lists.push_back(std::move(l));
		}
		post_ui([this, alive, lists = std::move(lists)]() mutable {
			const auto a = alive.lock();
			if (!a || !*a) return;
			engine_skills_loading_ = false;
			engine_skills_loaded_ = true;
			engine_skills_ = std::move(lists);
			if (modal_ && modal_->visible() && tab_ == Tab::Skills && !drafting_) {
				fill();
				if (!pending_skill_.first.empty() || !pending_skill_.second.empty()) {
					const auto [name, dir] = pending_skill_;
					pending_skill_ = {};
					select_skill(name, dir);
				}
			}
		});
	});
}

void Hub::skill_detail(size_t index) {
	if (index >= skills_.size()) return;
	const hub::SkillFile s = skills_[index];
	const auto [eng, eng_name] = skill_engines_[index];
	std::error_code ec;
	const fs::path file = fs::is_directory(s.dir, ec) ? s.dir / "SKILL.md" : s.dir;
	std::string text;
	files::read(file, text);
	// the frontmatter's description on top, the body as it is
	std::string body = text;
	if (body.starts_with("---")) {
		const size_t end = body.find("\n---", 3);
		if (end != std::string::npos) body = body.substr(body.find('\n', end + 1) == std::string::npos ? body.size() : body.find('\n', end + 1) + 1);
	}
	const bool own = eng == "odin";
	std::string where = "`" + files::generic(file) + "`";
	if (s.source == "odin") where += " (a copy of " + std::string(brand::kName) + "'s own: it is rewritten when " + brand::kName + "'s changes)";
	show_markdown(s.name + " \xC2\xB7 " + eng_name + (s.source.empty() || own ? std::string() : " \xC2\xB7 " + s.source), "*" + md_escape(s.description) + "*\n\n" + where + "\n\n---\n\n" + body);
	std::vector<Action> item{ { "Open SKILL.md", "Edit it in a tab", [this, file] {
								   app_.docs().open(file);
								   modal_->close();
							   } } };
	// the editor's own and a project's (shared through git) can go from here; an engine's own stay its
	if (own || s.source == "project")
		item.push_back({ "Delete\xE2\x80\xA6", "Remove the skill's folder (asks first)", [this, s] {
							if (!ask("Delete skill", "Delete the skill " + s.name + " (" + files::generic(s.dir) + ")?")) return;
							std::error_code e;
							fs::remove_all(s.dir, e);
							engine_skills_loaded_ = false;
							fill();
						} });
	set_actions(std::move(item), global_actions_);
}

void Hub::save_turn_as_skill() {
	session::AgentView* v = app_.sessions().focus_view();
	if (!v) {
		app_.status("Save as skill: open the AI session whose work you want to keep.");
		return;
	}
	const session::Conversation& conv = v->session().conversation();
	const auto& blocks = conv.blocks();
	const auto turns = session::turns_of(blocks);
	const session::TurnInfo* turn = nullptr;
	for (auto it = turns.rbegin(); it != turns.rend(); ++it)
		if (it->finished() && it->steps > 0) {
			turn = &*it;
			break;
		}
	if (!turn) {
		app_.status("Save as skill: no finished turn with steps in this session yet.");
		return;
	}
	hub::TurnDigest d;
	for (size_t i = turn->first; i-- > 0;) {
		if (blocks[i].kind == session::Block::Kind::User) {
			d.prompt = session::without_image_lines(blocks[i].text);
			break;
		}
	}
	std::set<std::string> files_seen;
	for (size_t i = turn->first; i < turn->end && i < blocks.size(); ++i) {
		const session::Block& b = blocks[i];
		if (b.kind == session::Block::Kind::Tool) {
			if (b.tool_name == "TodoWrite" || b.tool_name == "TaskUpdate" || b.tool_name == "TaskCreate") continue;
			d.steps.emplace_back(b.tool_name, b.tool_arg);
			if (b.tool_name == "Bash" && !b.tool_arg.empty()) d.commands.push_back(b.tool_arg);
			if ((b.tool_name == "Edit" || b.tool_name == "Write" || b.tool_name == "MultiEdit") && files_seen.insert(b.tool_arg).second) d.files.push_back(b.tool_arg);
		}
	}
	if (turn->answer != session::TurnInfo::kNone && turn->answer < blocks.size()) d.answer = blocks[turn->answer].text;
	draft_turn_ = d;
	if (!build()) return;
	importing_ = exporting_ = false;
	tab_ = Tab::Skills;
	for (const auto& [b, t] : tabs_) set_class(b, "active", t == Tab::Skills);
	modal_->set_title("Skills \xC2\xB7 New skill");
	modal_->open();
	start_draft(hub::skill_template(d), "from the last turn of " + v->session().cwd().filename().string());
}

void Hub::start_draft(std::string text, std::string origin) {
	drafting_ = true;
	draft_origin_ = std::move(origin);
	set_visible(Rwidget_find(root_, "hub.list.box"), false);
	shown_.clear();
	list_->set_empty_text("Review the draft on the right: the name, when to use it, the steps. Then save it.");
	list_->set_rows({});
	show_skill_targets();
	show_editor("New skill \xC2\xB7 " + draft_origin_, text);
	set_status("A template from the steps; \"Improve with AI\" asks the default engine's cheapest model to generalize it (a few cents at most).");
	set_actions({ { "Save", "Into the skills folders ticked under the draft", [this] { save_draft(); }, true },
					{ improving_ ? "Improving\xE2\x80\xA6" : "Improve with AI", "Asks the default AI engine (its cheapest model, one quick call) to write it from the turn", [this] { improve_draft(); } },
					{ "Cancel", "Drop the draft", [this] {
						 drafting_ = false;
						 fill();
					 } } },
		{});
}

void Hub::show_skill_targets() {
	if (editor_box_ == R_INVALID_ID) return;
	if (targets_box_ != R_INVALID_ID) {
		Rwidget_destroy(targets_box_);
		targets_box_ = R_INVALID_ID;
	}
	target_boxes_.clear();
	// the engines installed (or configured) whose Setup keeps skills in a folder of its own
	engine::Registry& reg = engine::Registry::get();
	engine::SkillTargetEnv env;
	env.home = files::home();
	env.project = project_root();
	if (!env.project.empty() && files::is_remote(env.project)) env.project.clear();
	env.editor_skills = editor_skills_dir();
	if (const char* c = std::getenv("CODEX_HOME"); c && *c) env.codex_home = c;
	for (const auto& e : reg.all()) {
		const engine::EngineProfile* p = e->profile_of();
		// Claude Code's folders (and the editor's own) are offered whether it is installed or not
		if (e->id() != "claude" && !e->available() && !(p && p->configured)) continue;
		if (!engine::setup_of(e->id())->caps().skills) continue;
		env.engines.emplace_back(e->id(), reg.short_name(e->id()));
	}
	skill_targets_ = engine::skill_targets(env);
	const std::vector<std::string> ticked = engine::default_skill_targets(skill_targets_, reg.default_id());
	std::string boxes;
	for (const engine::SkillTarget& t : skill_targets_)
		boxes += std::format("<Checkbox Name=\"t.{}\" Slot.VAlign=\"Center\">{}</Checkbox>", esc_xml(t.id), esc_xml(t.label));
	const std::string xml = "<HBox Spacing=\"14\"><Label Class=\"muted\" Slot.VAlign=\"Center\">Save into</Label>" +
		(boxes.empty() ? std::string("<Label Class=\"dim\" Slot.VAlign=\"Center\">No engine keeps skills in a folder.</Label>") : boxes) + "</HBox>";
	targets_box_ = Rwidget_create_from_xml(xml.c_str(), xml.size());
	if (targets_box_ == R_INVALID_ID) return;
	Rwidget_add_child(editor_box_, targets_box_);
	for (const engine::SkillTarget& t : skill_targets_) {
		const Rid box = Rwidget_find(targets_box_, ("t." + t.id).c_str());
		if (box == R_INVALID_ID) continue;
		Rwidget_set_tooltip(box, (t.hint + ": " + files::generic(t.dir)).c_str());
		Rcheckbox_set_checked(box, std::find(ticked.begin(), ticked.end(), t.id) != ticked.end() ? R_TRUE : R_FALSE);
		target_boxes_.emplace_back(t.id, box);
	}
}

void Hub::improve_draft() {
	if (improving_) return;
	engine::QuickRequest request;
	request.prompt = hub::skill_prompt(draft_turn_);
	request.tier = engine::Tier::Cheap;
	// the engine that would answer: a stand-in Claude Code (CLAUDE_CMD, the tests') never runs a real prompt
	if (const engine::QuickCommand probe = engine::quick_command_for({}, request); probe.error.empty() && probe.engine_id == "claude") {
		const char* stand_in = brand::env("CLAUDE_CMD");
		if (stand_in && *stand_in) {
			set_status("A stand-in Claude Code is set (CLAUDE_CMD): the template stays.");
			return;
		}
	}
	std::weak_ptr<bool> alive = alive_;
	// the default engine's one-shot mode (another installed engine's when it has none): no tools, no MCP, nothing kept
	const engine::QuickCommand command = engine::quick_prompt_async({}, request, files::config_dir() / "cache" / "skill-draft", [this, alive](engine::QuickResult r) {
		const auto a = alive.lock();
		if (!a || !*a) return;
		improving_ = false;
		if (!drafting_) return;
		const std::string skill = r.ok ? hub::skill_from_reply(r.text) : std::string();
		if (skill.empty()) {
			set_status(std::format("{} did not answer with a skill: the template stays.", r.name));
			return;
		}
		Rtext_editor_set_text(editor_, skill.c_str());
		set_status(std::format("{}'s draft: review it, then save.", r.name));
	});
	if (!command.error.empty()) {
		set_status(command.error + " The template stays.");
		return;
	}
	improving_ = true;
	set_status(std::format("{}{} is writing the skill\xE2\x80\xA6", command.note.empty() ? std::string() : command.note + " ", command.name));
}

void Hub::save_draft() {
	const std::string text = editor_text();
	if (const std::string problem = hub::skill_problem(text); !problem.empty()) {
		set_status(problem);
		app_.toast().show(Toast::Kind::Error, problem, {}, {}, 6.0);
		return;
	}
	const std::string name = hub::skill_header(text).first;
	std::vector<engine::SkillTarget> chosen;
	for (const auto& [id, box] : target_boxes_) {
		if (!Rcheckbox_is_checked(box)) continue;
		const auto t = std::find_if(skill_targets_.begin(), skill_targets_.end(), [&](const engine::SkillTarget& x) { return x.id == id; });
		if (t != skill_targets_.end()) chosen.push_back(*t);
	}
	if (chosen.empty()) {
		set_status(skill_targets_.empty() ? "No engine keeps skills in a folder: nowhere to save it." : "Tick where to save it (under the draft).");
		return;
	}
	std::error_code ec;
	std::string existing;
	for (const engine::SkillTarget& t : chosen)
		if (fs::exists(t.dir / name / "SKILL.md", ec)) existing += "\n" + files::generic(t.dir / name);
	if (!existing.empty() && !ask("Replace skill", "A skill named " + name + " exists in:" + existing + "\n\nReplace it?")) return;
	std::string saved, failed;
	bool project = false, editor = false;
	fs::path first_file;
	for (const engine::SkillTarget& t : chosen) {
		const fs::path dir = t.dir / name;
		fs::create_directories(dir, ec);
		if (!files::write(dir / "SKILL.md", text)) {
			failed += (failed.empty() ? "" : ", ") + files::generic(dir / "SKILL.md");
			continue;
		}
		saved += (saved.empty() ? "" : ", ") + t.label;
		project = project || t.id == "claude-project";
		editor = editor || t.id == "editor";
		if (first_file.empty()) first_file = dir / "SKILL.md";
	}
	if (saved.empty()) {
		set_status("Cannot write " + failed);
		return;
	}
	drafting_ = false;
	engine_skills_loaded_ = false; // the other engines' lists show it too
	fill();
	std::string line = "Skill " + name + " saved: " + saved + ".";
	if (!failed.empty()) line += " Cannot write " + failed + ".";
	set_status(line);
	// the editor's own skills reach the engine in use: Claude Code with its plugin, another one a copy in its skills folder
	if (editor && offer_publish(line)) {}
	else if (project)
		app_.toast().show(Toast::Kind::Info, line + " Commit the project's .claude/skills to share it.", "Open", [this, first_file] { app_.docs().open(first_file); }, 8.0);
	else
		app_.toast().show(Toast::Kind::Info, line, "Open", [this, first_file] { app_.docs().open(first_file); }, 6.0);
}

// ------------------------------------------------------------------ memory

void Hub::fill_memory() {
	const auto& team = app_.team().members();
	const std::string q = filter();
	std::vector<RichList::Row> rows;
	shown_.clear();
	for (size_t i = 0; i < team.size(); ++i) {
		const team::Teammate& t = team[i];
		if (t.scope == team::Scope::Plugin || !t.enabled) continue;
		const std::string notes = app_.team().notes(t);
		if (!matches(q, { t.name, t.id, t.role, notes })) continue;
		size_t lines = 0;
		for (char c : notes) lines += c == '\n';
		RichList::Row r;
		r.key = t.id;
		RichList::Seg name = seg((t.emoji.empty() ? "" : t.emoji + " ") + (t.name.empty() ? t.id : t.name));
		name.bold = true;
		name.fill = true;
		r.line1.push_back(name);
		r.line1.push_back(chip(notes.empty() ? "no notes" : std::format("{} line{}", lines, lines == 1 ? "" : "s"), notes.empty() ? RichList::Tone::Faint : RichList::Tone::Accent));
		RichList::Seg role = seg(t.role.empty() ? t.description.substr(0, 80) : t.role, RichList::Tone::Dim);
		role.fill = true;
		r.line2.push_back(role);
		rows.push_back(std::move(r));
		shown_.push_back(i);
	}
	list_->set_empty_text("No bot matches.");
	list_->set_rows(std::move(rows));
	set_status("What each bot keeps between sessions: lines it saved (the remember tool) and yours. It is added to its instructions.");
	global_actions_ = {};
	if (list_->selected() < 0 && !shown_.empty()) list_->select(0);
	select_changed();
}

void Hub::memory_detail(size_t index) {
	const auto& team = app_.team().members();
	if (index >= team.size()) return;
	const team::Teammate t = team[index];
	const fs::path file = app_.team().notes_file(t);
	show_editor((t.name.empty() ? t.id : t.name) + " \xC2\xB7 " + files::generic(file), app_.team().notes(t));
	set_actions({ { "Save", "Keep these notes (its next session reads them)", [this, t, file] {
					  std::error_code ec;
					  fs::create_directories(file.parent_path(), ec);
					  if (files::write(file, editor_text())) {
						  set_status("Saved " + files::generic(file));
						  fill();
					  } else {
						  set_status("Cannot write " + files::generic(file));
					  }
				  }, true },
					{ "Revert", "Read the file again", [this, index] { memory_detail(index); } },
					{ "Clear\xE2\x80\xA6", "Forget everything it learned (asks first)", [this, t, file] {
						 if (!ask("Clear memory", "Forget every note of " + t.name + "?")) return;
						 files::write(file, "");
						 fill();
					 } } },
		{});
}

// ------------------------------------------------------------------ packs

std::map<std::string, std::string> Hub::existing_agents() const {
	std::map<std::string, std::string> out;
	for (const team::Teammate& t : app_.team().members())
		if (team::editor_own(t)) out[t.id] = team::to_markdown(t);
	return out;
}

std::map<std::string, std::string> Hub::existing_skills() const {
	std::map<std::string, std::string> out;
	std::error_code error;
	if (!fs::is_directory(editor_skills_dir(), error)) return out;
	for (fs::directory_iterator it(editor_skills_dir(), error), end; !error && it != end; it.increment(error)) {
		std::string text;
		if (files::read(it->path() / "SKILL.md", text)) out[it->path().filename().string()] = text;
	}
	return out;
}

void Hub::fill_packs() {
	const std::string q = filter();
	std::vector<RichList::Row> rows;
	shown_.clear();
	if (exporting_) {
		rows.push_back(header_row("h-agents", "BOTS TO EXPORT"));
		shown_.push_back(kHeader);
		for (size_t i = 0; i < export_agents_.size(); ++i) {
			const team::Teammate* t = app_.team().find(export_agents_[i].first);
			if (!t || !matches(q, { t->name, t->id })) continue;
			RichList::Row r;
			r.key = "a:" + t->id;
			RichList::Seg tick = seg(export_agents_[i].second ? "\xE2\x98\x91" : "\xE2\x98\x90", export_agents_[i].second ? RichList::Tone::Accent : RichList::Tone::Dim);
			tick.action = "tick";
			r.line1.push_back(tick);
			RichList::Seg name = seg((t->emoji.empty() ? "" : t->emoji + " ") + (t->name.empty() ? t->id : t->name));
			name.fill = true;
			r.line1.push_back(name);
			r.line1.push_back(chip(t->scope == team::Scope::Project ? "project" : t->scope == team::Scope::User ? "~/.claude" : "editor", RichList::Tone::Faint));
			rows.push_back(std::move(r));
			shown_.push_back(i);
		}
		rows.push_back(header_row("h-skills", "SKILLS TO EXPORT"));
		shown_.push_back(kHeader);
		for (size_t i = 0; i < export_skills_.size(); ++i) {
			const std::string from = i < export_skill_from_.size() ? export_skill_from_[i] : std::string();
			if (!matches(q, { fs::path(export_skills_[i].first).filename().string(), from })) continue;
			RichList::Row r;
			r.key = "s:" + export_skills_[i].first;
			RichList::Seg tick = seg(export_skills_[i].second ? "\xE2\x98\x91" : "\xE2\x98\x90", export_skills_[i].second ? RichList::Tone::Accent : RichList::Tone::Dim);
			tick.action = "tick";
			r.line1.push_back(tick);
			RichList::Seg name = seg(fs::path(export_skills_[i].first).filename().string());
			name.fill = true;
			r.line1.push_back(name);
			if (!from.empty()) r.line1.push_back(chip(from, RichList::Tone::Faint));
			rows.push_back(std::move(r));
			shown_.push_back(export_agents_.size() + i);
		}
		// "Into the project": the engines whose project format it is written in
		rows.push_back(header_row("h-targets", "INTO THE PROJECT FOR"));
		shown_.push_back(kHeader);
		for (size_t i = 0; i < export_targets_.size(); ++i) {
			const hub::ProjectLayout* l = hub::project_layout(export_targets_[i].first);
			if (!l) continue;
			RichList::Row r;
			r.key = "e:" + l->engine;
			RichList::Seg tick = seg(export_targets_[i].second ? "\xE2\x98\x91" : "\xE2\x98\x90", export_targets_[i].second ? RichList::Tone::Accent : RichList::Tone::Dim);
			tick.action = "tick";
			r.line1.push_back(tick);
			RichList::Seg name = seg(engine::Registry::get().short_name(l->engine));
			name.fill = true;
			r.line1.push_back(name);
			RichList::Seg hint = seg(l->hint, RichList::Tone::Dim);
			hint.fill = true;
			r.line2.push_back(hint);
			rows.push_back(std::move(r));
			shown_.push_back(export_agents_.size() + export_skills_.size() + i);
		}
		list_->set_rows(std::move(rows));
		size_t n = 0;
		for (const auto& a : export_agents_) n += a.second;
		for (const auto& s : export_skills_) n += s.second;
		set_status(std::format("{} ticked \xC2\xB7 a click on the box ticks it", n));
		show_markdown("Export", "Tick the bots (with their mascot, color and tone) and skills to put in the pack.\n\n"
								"- **Save pack\xE2\x80\xA6**: one `.cedpack` file (JSON, text only) to send or keep.\n"
								"- **Into the project**: in the format of each engine ticked under *Into the project for* (Claude Code: `.claude/agents`, "
								"`.claude/skills`; Codex: `.agents/skills`; OpenCode: `.opencode/skill`), so everyone who clones it has them (commit them). "
								"Bots go only where the engine reads agents from a project.");
		set_actions({ { "Save pack\xE2\x80\xA6", "Write a .cedpack file", [this] { export_pack(false); }, true },
						{ "Into the project", "Write them into the project, in the format of the engines ticked (asks first)", [this] { export_pack(true); } },
						{ "Cancel", "", [this] {
							 exporting_ = false;
							 fill();
						 } } },
			{});
		return;
	}
	// the starter pack, then the templates
	rows.push_back(header_row("h-starter", "STARTER PACK"));
	shown_.push_back(kHeader);
	{
		RichList::Row r;
		r.key = "starter";
		RichList::Seg name = seg("Revi, Fixo, N\xC3\xB3, Bugsy, Testa, Lancha");
		name.bold = true;
		name.fill = true;
		r.line1.push_back(name);
		r.line1.push_back(chip(app_.team().starter_pack() ? "on" : "off", app_.team().starter_pack() ? RichList::Tone::Success : RichList::Tone::Faint));
		RichList::Seg d = seg("reviewer, build fixer, conflict resolver, investigator, test writer, release", RichList::Tone::Dim);
		d.fill = true;
		r.line2.push_back(d);
		rows.push_back(std::move(r));
		shown_.push_back(1000000);
	}
	rows.push_back(header_row("h-templates", "TEMPLATES"));
	shown_.push_back(kHeader);
	const auto& list = hub::templates();
	for (size_t i = 0; i < list.size(); ++i) {
		const team::Teammate& t = list[i].teammate;
		if (!matches(q, { t.name, t.role, list[i].why })) continue;
		RichList::Row r;
		r.key = "t:" + t.id;
		RichList::Seg name = seg(t.emoji + " " + t.name + " \xC2\xB7 " + t.role);
		name.bold = true;
		name.fill = true;
		r.line1.push_back(name);
		const bool added = app_.team().find(t.id) != nullptr;
		r.line1.push_back(chip(added ? "added" : "off", added ? RichList::Tone::Success : RichList::Tone::Faint));
		RichList::Seg d = seg(list[i].why, RichList::Tone::Dim);
		d.fill = true;
		r.line2.push_back(d);
		rows.push_back(std::move(r));
		shown_.push_back(i);
	}
	list_->set_empty_text("Nothing matches the filter.");
	list_->set_rows(std::move(rows));
	set_status("Templates are off until you add one. A pack is text only: importing never runs anything.");
	global_actions_ = {
		{ "Export\xE2\x80\xA6", "Bots and skills to a .cedpack file or into the project", [this] {
			 exporting_ = true;
			 export_agents_.clear();
			 export_skills_.clear();
			 for (const team::Teammate& t : app_.team().members())
				 if (t.scope != team::Scope::Plugin && !t.orchestrator && t.enabled) export_agents_.emplace_back(t.id, t.scope == team::Scope::Personal);
			 export_skill_from_.clear();
			 export_targets_.clear();
			 // every engine's own skills (its Setup's: files only), the editor's ticked; a plugin's and the
			 // editor's copies in another engine (publish_odin_skills) left out
			 engine::Registry& reg = engine::Registry::get();
			 const engine::SetupContext ctx = app_.engines().context();
			 std::set<std::string> seen;
			 for (const auto& e : reg.all()) {
				 const engine::EngineProfile* p = e->profile_of();
				 const bool usable = e->id() == "claude" || e->available() || (p && p->configured);
				 if (usable && hub::project_layout(e->id())) export_targets_.emplace_back(e->id(), e->id() == reg.default_id());
				 const auto setup = engine::setup_of(e->id());
				 if (!usable || !setup->caps().skills) continue;
				 for (const engine::SetupItem& i : setup->skills(ctx)) {
					 std::error_code ec;
					 const bool claude_own = e->id() == "claude" && (i.scope == "user" || i.scope == "project" || i.scope == "editor");
					 const bool other_own = e->id() != "claude" && !fs::is_regular_file(i.file / engine::kOdinSkillMark, ec);
					 if (!(claude_own || other_own) || !seen.insert(files::generic(i.file)).second) continue;
					 export_skills_.emplace_back(files::generic(i.file), i.scope == "editor");
					 export_skill_from_.push_back(i.scope == "editor" ? std::string(brand::kName) : reg.short_name(e->id()) + (i.scope.empty() ? "" : " \xC2\xB7 " + i.scope));
				 }
			 }
			 if (!export_targets_.empty() && std::none_of(export_targets_.begin(), export_targets_.end(), [](const auto& t) { return t.second; }))
				 export_targets_.front().second = true;
			 fill();
		 } },
		{ "Import file\xE2\x80\xA6", "A .cedpack file", [this] { import_from_file(); } },
		{ "Import URL\xE2\x80\xA6", "A .cedpack at an https address", [this] { import_from_url(false); } },
		{ "Import git\xE2\x80\xA6", "A git repository's bots and skills in any engine's format: .claude, .agents, .opencode, .kiro (cloned to a temporary folder)", [this] { import_from_url(true); } },
	};
	if (list_->selected() < 0 || list_->selected() >= static_cast<int>(shown_.size())) list_->select(1);
	select_changed();
}

void Hub::template_detail(size_t index) {
	if (index == 1000000) {
		const bool on = app_.team().starter_pack();
		show_markdown("Starter pack", "Six specialists that come with the editor, each doing one thing: **Revi** reviews, **Fixo** fixes builds, "
									  "**N\xC3\xB3** resolves conflicts, **Bugsy** investigates, **Testa** writes tests, **Lancha** prepares releases.\n\n"
									  "Off by default: your own bots and Maestro are the team until you turn it on.");
		set_actions({ { on ? "Turn off" : "Turn on", "", [this, on] {
						  app_.team().set_starter_pack(!on);
						  fill();
					  }, !on } },
			global_actions_);
		return;
	}
	const auto& list = hub::templates();
	if (index >= list.size()) return;
	const hub::Template tpl = list[index];
	const bool added = app_.team().find(tpl.teammate.id) != nullptr;
	show_markdown(tpl.teammate.name + " \xC2\xB7 " + tpl.teammate.role,
		"*" + tpl.why + "*\n\n**When the agent delegates to it:** " + tpl.teammate.description + "\n\n**Tools:** " +
			[&] {
				std::string s;
				for (const auto& t : tpl.teammate.tools) s += (s.empty() ? "" : ", ") + t;
				return s;
			}() + "\n\n---\n\n" +
			tpl.teammate.instructions);
	set_actions({ { added ? "Added" : "Add to my team", "A personal bot (<config>/teammates): edit it in Team afterwards", [this, tpl, added] {
					  if (added) return;
					  std::string error;
					  team::Teammate t = tpl.teammate;
					  t.enabled = true;
					  if (!app_.team().save(t, error)) {
						  app_.toast().show(Toast::Kind::Error, "Cannot add " + t.name + ": " + error, {}, {}, 6.0);
						  return;
					  }
					  app_.toast().show(Toast::Kind::Info, t.emoji + " " + t.name + " joined the team: Maestro can delegate to it from the next session.", {}, {}, 6.0);
					  fill();
				  }, !added } },
		global_actions_);
}

void Hub::export_pack(bool into_project) {
	hub::Pack pack;
	pack.name = app_.workspace().current_root().filename().string() + " team";
	for (const auto& [id, on] : export_agents_) {
		if (!on) continue;
		const team::Teammate* t = app_.team().find(id);
		if (!t) continue;
		std::string text;
		// the user's / project's agent file as it is; the editor's with its look
		if (!team::editor_own(*t) && !t->file.empty() && files::read(t->file, text)) {}
		else text = team::to_markdown(*t);
		pack.agents.push_back({ t->id, text });
	}
	for (const auto& [dir, on] : export_skills_) {
		if (!on) continue;
		hub::PackSkill s = hub::read_skill_folder(dir, fs::path(dir).filename().string());
		if (!s.files.empty() && s.files.front().first == "SKILL.md") pack.skills.push_back(std::move(s));
	}
	if (pack.agents.empty() && pack.skills.empty()) {
		set_status("Tick at least one bot or skill.");
		return;
	}
	if (into_project) {
		const fs::path root = project_root();
		if (root.empty()) {
			set_status("No project is open.");
			return;
		}
		std::vector<const hub::ProjectLayout*> layouts;
		std::string where, names;
		for (const auto& [id, on] : export_targets_)
			if (const hub::ProjectLayout* l = hub::project_layout(id); on && l) {
				layouts.push_back(l);
				where += "\n\xE2\x80\xA2 " + engine::Registry::get().short_name(id) + ": " + l->hint;
				names += (names.empty() ? "" : ", ") + engine::Registry::get().short_name(id);
			}
		if (layouts.empty()) {
			set_status("Tick the engines to write it for (under Into the project for).");
			return;
		}
		const bool agents_go = std::any_of(layouts.begin(), layouts.end(), [](const hub::ProjectLayout* l) { return !l->agents.empty(); });
		if (!ask("Into the project",
				std::format("Write {} bot(s) and {} skill(s) into {}, for:{}\n\n{}Existing files of the same name are replaced.", agents_go ? pack.agents.size() : 0,
					pack.skills.size(), files::generic(root), where,
					!agents_go && !pack.agents.empty() ? "None of these engines reads bots from a project: the bots are left out. " : "")))
			return;
		std::error_code ec;
		for (const hub::ProjectLayout* l : layouts) {
			if (!l->agents.empty())
				for (const hub::PackAgent& a : pack.agents) {
					fs::create_directories(root / l->agents, ec);
					files::write(root / l->agents / (a.id + ".md"), a.text);
				}
			if (!l->skills.empty())
				for (const hub::PackSkill& s : pack.skills)
					for (const auto& [path, text] : s.files) {
						const fs::path f = root / l->skills / s.name / path;
						fs::create_directories(f.parent_path(), ec);
						files::write(f, text);
					}
		}
		exporting_ = false;
		engine_skills_loaded_ = false;
		app_.team().reload();
		fill();
		app_.toast().show(Toast::Kind::Info, "Written into the project for " + names + ": commit it to share the team.", {}, {}, 8.0);
		return;
	}
	RFileDialogDesc desc{};
	const std::string name = hub::skill_slug(pack.name) + ".cedpack";
	desc.parent = app_.window();
	desc.title = "Save the pack";
	desc.file_name = name.c_str();
	static const RFileFilter filter{ "Odin pack", "*.cedpack" };
	desc.filters = &filter;
	desc.filter_count = 1;
	const crash::UiWait ui_wait; // a native modal: no hang report while it is open
	const char* chosen = test_export_path_.empty() ? Rfile_dialog_save(&desc) : test_export_path_.c_str();
	if (!chosen) return;
	if (!files::write(chosen, hub::pack_to_json(pack))) {
		set_status(std::string("Cannot write ") + chosen);
		return;
	}
	exporting_ = false;
	fill();
	app_.toast().show(Toast::Kind::Info, std::format("Pack saved: {} bot(s), {} skill(s).", pack.agents.size(), pack.skills.size()), {}, {}, 6.0);
}

void Hub::import_from_file() {
	RFileDialogDesc desc{};
	desc.parent = app_.window();
	desc.title = "Import a pack";
	static const RFileFilter filter{ "Odin pack", "*.cedpack;*.json" };
	desc.filters = &filter;
	desc.filter_count = 1;
	const crash::UiWait ui_wait; // a native modal: no hang report while it is open
	const char* chosen = Rfile_dialog_open(&desc);
	if (!chosen) return;
	std::string text, error;
	if (!files::read(chosen, text)) {
		set_status(std::string("Cannot read ") + chosen);
		return;
	}
	auto pack = hub::pack_from_json(text, error);
	if (!pack) {
		app_.toast().show(Toast::Kind::Error, error, {}, {}, 8.0);
		return;
	}
	load_pack(std::move(*pack), fs::path(chosen).filename().string());
}

void Hub::import_from_url(bool git) {
	const auto url = prompt_text(app_.window(), git ? "Import from git" : "Import from a URL",
		git ? "Repository (https or ssh): its bots and skills in any engine's format (.claude, .agents, .opencode, .kiro) are read" : "Address of a .cedpack file (https)", "");
	if (!url || url->empty()) return;
	const std::string address = *url;
	if (!git && !address.starts_with("https://")) {
		set_status("Only https addresses.");
		return;
	}
	set_status((git ? "Cloning " : "Downloading ") + address + "\xE2\x80\xA6");
	std::weak_ptr<bool> alive = alive_;
	run_async_slow([this, alive, address, git] {
		std::optional<hub::Pack> pack;
		std::string error;
		if (git) {
			const fs::path tmp = fs::temp_directory_path() / std::format("ced-pack-{}", std::chrono::steady_clock::now().time_since_epoch().count());
			// a shallow clone: files only (a clone runs none of the repository's hooks)
			const ProcessResult r = Process::run({ "git", "clone", "--depth", "1", "--quiet", "--no-tags", address, files::generic(tmp) }, fs::temp_directory_path());
			if (!r.started) error = "git is not installed.";
			else if (r.exit_code != 0) error = "git clone failed: " + r.err.substr(0, 300);
			else {
				hub::Pack p = hub::pack_from_repo(tmp, fs::path(address).stem().string());
				if (p.agents.empty() && p.skills.empty()) error = "The repository has no bots or skills in any engine's format (.claude, .agents, .opencode, .kiro; agents/, skills/).";
				else pack = std::move(p);
			}
			std::error_code ec;
			fs::remove_all(tmp, ec);
		} else {
			const ProcessResult r = Process::run({ "curl", "-fsSL", "--max-time", "30", "--max-filesize", "8388608", "--proto", "=https", address }, fs::temp_directory_path());
			if (!r.started) error = "curl is not installed.";
			else if (r.exit_code != 0) error = "Download failed: " + r.err.substr(0, 300);
			else pack = hub::pack_from_json(r.out, error);
		}
		post_ui([this, alive, pack = std::move(pack), error, address]() mutable {
			const auto a = alive.lock();
			if (!a || !*a) return;
			if (!pack) {
				set_status(error);
				app_.toast().show(Toast::Kind::Error, error, {}, {}, 8.0);
				return;
			}
			load_pack(std::move(*pack), address);
		});
	});
}

void Hub::load_pack(hub::Pack pack, std::string origin) {
	pack_ = std::move(pack);
	pack_origin_ = std::move(origin);
	plan_ = hub::plan_import(pack_, existing_agents(), existing_skills());
	include_.assign(plan_.size(), true);
	for (size_t i = 0; i < plan_.size(); ++i) include_[i] = plan_[i].action != hub::ImportItem::Action::Same;
	importing_ = true;
	exporting_ = false;
	if (!build()) return;
	tab_ = Tab::Packs;
	for (const auto& [b, t] : tabs_) set_class(b, "active", t == Tab::Packs);
	if (!modal_->visible()) modal_->open();
	list_->select(-1);
	fill();
}

void Hub::fill_import() {
	std::vector<RichList::Row> rows;
	shown_.clear();
	rows.push_back(header_row("h-pack", (pack_.name.empty() ? std::string("PACK") : pack_.name) + " \xC2\xB7 " + pack_origin_));
	shown_.push_back(kHeader);
	size_t n = 0;
	for (size_t i = 0; i < plan_.size(); ++i) {
		const hub::ImportItem& item = plan_[i];
		RichList::Row r;
		r.key = std::format("{}:{}", static_cast<int>(item.kind), item.name);
		RichList::Seg tick = seg(include_[i] ? "\xE2\x98\x91" : "\xE2\x98\x90", include_[i] ? RichList::Tone::Accent : RichList::Tone::Dim);
		tick.action = "include";
		tick.tip = "Import it or not";
		r.line1.push_back(tick);
		RichList::Seg name = seg((item.kind == hub::ImportItem::Kind::Agent ? "\xF0\x9F\xA4\x96 " : "\xF0\x9F\x93\x98 ") + item.name);
		name.bold = true;
		name.fill = true;
		r.line1.push_back(name);
		const bool replace = item.action == hub::ImportItem::Action::Replace;
		r.line1.push_back(chip(item.action == hub::ImportItem::Action::New ? "new" : replace ? "replaces" : "same",
			item.action == hub::ImportItem::Action::New ? RichList::Tone::Success : replace ? RichList::Tone::Warning : RichList::Tone::Faint));
		RichList::Seg note = seg(item.note, item.note.find("scripts") != std::string::npos ? RichList::Tone::Warning : RichList::Tone::Dim);
		note.fill = true;
		r.line2.push_back(note);
		rows.push_back(std::move(r));
		shown_.push_back(i);
		n += include_[i];
	}
	list_->set_rows(std::move(rows));
	set_status(std::format("{} of {} ticked \xC2\xB7 bots go to your personal ones, skills to the editor's (published with its plugin). Nothing is run.", n, plan_.size()));
	if (list_->selected() < 1 && shown_.size() > 1) list_->select(1);
	select_changed();
	set_actions({ { "Import ticked", "Write them (asks first)", [this] { apply_import(); }, true },
					{ "Cancel", "", [this] {
						 importing_ = false;
						 fill();
					 } } },
		{});
}

void Hub::apply_import() {
	size_t agents = 0, skills = 0, replaced = 0;
	for (size_t i = 0; i < plan_.size(); ++i) {
		if (!include_[i]) continue;
		(plan_[i].kind == hub::ImportItem::Kind::Agent ? agents : skills)++;
		replaced += plan_[i].action == hub::ImportItem::Action::Replace;
	}
	if (agents + skills == 0) {
		set_status("Nothing ticked.");
		return;
	}
	if (!ask("Import",
			std::format("Import {} bot(s) and {} skill(s){}? Nothing of the pack is run.", agents, skills,
				replaced ? std::format(" ({} replace yours)", replaced) : std::string())))
		return;
	std::error_code ec;
	for (size_t i = 0; i < plan_.size(); ++i) {
		if (!include_[i]) continue;
		const hub::ImportItem& item = plan_[i];
		if (item.kind == hub::ImportItem::Kind::Agent) {
			fs::create_directories(personal_agents_dir(), ec);
			files::write(personal_agents_dir() / (item.name + ".md"), pack_.agents[item.index].text);
		} else {
			const hub::PackSkill& s = pack_.skills[item.index];
			for (const auto& [path, text] : s.files) {
				const fs::path f = editor_skills_dir() / s.name / path;
				fs::create_directories(f.parent_path(), ec);
				files::write(f, text);
			}
		}
	}
	importing_ = false;
	app_.team().reload();
	fill();
	// the skills go to the editor's own: offered to the engine in use (Claude Code with its plugin)
	const std::string line = std::format("Imported {} bot(s) and {} skill(s).", agents, skills);
	if (!skills || !offer_publish(line)) app_.toast().show(Toast::Kind::Info, line, {}, {}, 10.0);
}

// ------------------------------------------------------------------ previews

// ------------------------------------------------------------------ Kiro

void Hub::fill_kiro() {
	const fs::path home = files::home(), kdir = engine::kiro::kiro_dir(home);
	const std::vector<fs::path> roots = project_roots();
	kiro_specs_ = engine::kiro::specs(roots);
	kiro_steering_ = engine::kiro::steering(kdir, roots);
	kiro_agents_ = engine::kiro::agents(kdir, roots);
	const std::string q = filter();
	std::vector<RichList::Row> rows;
	shown_.clear();
	kiro_rows_.clear();
	auto add = [&](RichList::Row r, KiroRow k) {
		rows.push_back(std::move(r));
		shown_.push_back(kiro_rows_.size());
		kiro_rows_.push_back(k);
	};
	if (!kiro_specs_.empty()) {
		rows.push_back(header_row("h-specs", "SPECS (.kiro/specs)"));
		shown_.push_back(kHeader);
	}
	for (size_t i = 0; i < kiro_specs_.size(); ++i) {
		const engine::kiro::Spec& sp = kiro_specs_[i];
		if (!matches(q, { sp.name, sp.project.filename().string() })) {
			bool any = false;
			for (const auto& t : sp.task_list) any = any || matches(q, { t.text });
			if (!any) continue;
		}
		RichList::Row r;
		r.key = "spec:" + files::generic(sp.dir);
		RichList::Seg name = seg(sp.name);
		name.bold = true;
		name.fill = true;
		r.line1.push_back(name);
		r.line1.push_back(chip(std::format("{}/{}", sp.done, sp.total), sp.total > 0 && sp.done == sp.total ? RichList::Tone::Success : RichList::Tone::Accent));
		RichList::Seg where = seg(sp.project.filename().string(), RichList::Tone::Dim);
		where.fill = true;
		r.line2.push_back(where);
		if (sp.requirements.empty()) r.line2.push_back(chip("no requirements", RichList::Tone::Faint));
		if (sp.design.empty()) r.line2.push_back(chip("no design", RichList::Tone::Faint));
		add(std::move(r), { KiroRow::Kind::Spec, i, 0 });
		for (size_t t = 0; t < sp.task_list.size(); ++t) {
			const engine::kiro::SpecTask& task = sp.task_list[t];
			if (!matches(q, { task.text, sp.name })) continue;
			RichList::Row tr;
			tr.key = r.key + ":" + std::to_string(t);
			RichList::Seg dot = seg("", task.done ? RichList::Tone::Success : task.in_progress ? RichList::Tone::Warning : RichList::Tone::Faint);
			dot.dot = true;
			dot.tip = task.done ? "done" : task.in_progress ? "in progress" : "to do";
			tr.line1.push_back(dot);
			RichList::Seg text = seg(std::string(static_cast<size_t>(task.depth) * 3, ' ') + task.id + "  " + task.text, task.done ? RichList::Tone::Dim : RichList::Tone::Text);
			text.fill = true;
			tr.line1.push_back(text);
			if (task.optional) tr.line1.push_back(chip("optional", RichList::Tone::Faint));
			add(std::move(tr), { KiroRow::Kind::Task, i, t });
		}
	}
	if (!kiro_steering_.empty()) {
		rows.push_back(header_row("h-steering", "STEERING"));
		shown_.push_back(kHeader);
	}
	for (size_t i = 0; i < kiro_steering_.size(); ++i) {
		const auto& st = kiro_steering_[i];
		if (!matches(q, { st.name, st.scope })) continue;
		RichList::Row r;
		r.key = "steer:" + files::generic(st.file);
		RichList::Seg name = seg(st.name);
		name.fill = true;
		r.line1.push_back(name);
		r.line1.push_back(chip(st.scope, RichList::Tone::Faint));
		if (!st.inclusion.empty() && st.inclusion != "always") r.line1.push_back(chip(st.inclusion, RichList::Tone::Dim));
		add(std::move(r), { KiroRow::Kind::Steering, i, 0 });
	}
	// the user's Kiro agents, and the editor's teammates as published for Kiro
	std::vector<team::Teammate> published;
	{
		std::error_code ec;
		for (const team::Teammate& t : app_.team().members()) {
			if (fs::exists(kdir / "agents" / engine::kiro::agent_file_name(t.id), ec)) published.push_back(t);
		}
	}
	if (!kiro_agents_.empty() || !published.empty()) {
		rows.push_back(header_row("h-agents", "KIRO AGENTS"));
		shown_.push_back(kHeader);
	}
	const size_t own = kiro_agents_.size();
	for (const team::Teammate& t : published) {
		team::Teammate copy = t;
		copy.id = std::string(engine::kiro::kAgentPrefix) + t.id;
		copy.scope = team::Scope::Personal;
		kiro_agents_.push_back(std::move(copy));
	}
	for (size_t i = 0; i < kiro_agents_.size(); ++i) {
		const team::Teammate& a = kiro_agents_[i];
		if (!matches(q, { a.id, a.description })) continue;
		RichList::Row r;
		r.key = "agent:" + a.id;
		RichList::Seg name = seg(a.id);
		name.bold = i >= own;
		name.fill = true;
		r.line1.push_back(name);
		r.line1.push_back(chip(i >= own ? "editor team" : a.scope == team::Scope::Project ? "project" : "yours", i >= own ? RichList::Tone::Accent : RichList::Tone::Faint));
		RichList::Seg d = seg(a.description, RichList::Tone::Dim);
		d.fill = true;
		r.line2.push_back(d);
		add(std::move(r), { KiroRow::Kind::Agent, i, 0 });
	}
	const engine::Engine& kiro = engine::Registry::get().engine("kiro");
	const bool installed = kiro.id() == "kiro" && kiro.available();
	list_->set_empty_text("No Kiro spec, steering file or agent in these projects yet.");
	list_->set_rows(std::move(rows));
	set_status(std::format("{} spec{} \xC2\xB7 {} steering file{} \xC2\xB7 {} agent{} \xC2\xB7 Kiro CLI {}", kiro_specs_.size(), kiro_specs_.size() == 1 ? "" : "s",
		kiro_steering_.size(), kiro_steering_.size() == 1 ? "" : "s", kiro_agents_.size(), kiro_agents_.size() == 1 ? "" : "s",
		installed ? "found" : "not on the PATH"));
	global_actions_ = {
		{ published.empty() ? "Publish team to Kiro" : "Update team in Kiro",
			"Your bots (Maestro and the others) as Kiro agents: odin-*.json in ~/.kiro/agents (only those files)",
			[this] { publish_kiro_team(true); } },
	};
	if (!published.empty())
		global_actions_.push_back({ "Remove team from Kiro", "Deletes the editor's odin-*.json (and custom-editor-*.json of before the rename) from ~/.kiro/agents (nothing else)", [this] { publish_kiro_team(false); } });
	if (list_->selected() < 0) {
		for (size_t r = 0; r < shown_.size(); ++r)
			if (shown_[r] != kHeader) {
				list_->select(static_cast<int>(r));
				break;
			}
	}
	select_changed();
	if (shown_.empty() || kiro_rows_.empty()) {
		set_actions({}, global_actions_);
		show_markdown("Kiro",
			"Kiro's specs (`.kiro/specs/<name>/requirements.md`, `design.md`, `tasks.md`), steering files (`.kiro/steering`, "
			"`~/.kiro/steering`) and agents (`.kiro/agents`, `~/.kiro/agents`) of your projects show here.\n\n"
			"A session on Kiro: make it the default engine (Settings \xE2\x80\xBA AI), then **AI: New Session...** (it runs `kiro-cli acp`; sign in once with `kiro-cli login`).");
	}
}

void Hub::kiro_detail(size_t index) {
	if (index >= kiro_rows_.size()) return;
	const KiroRow row = kiro_rows_[index];
	auto file_text = [](const fs::path& p) {
		std::string t;
		if (!p.empty()) files::read(p, t);
		return t;
	};
	std::vector<Action> item;
	auto open_action = [&](const char* label, fs::path p) {
		if (!p.empty()) item.push_back({ label, files::generic(p), [this, p] {
											app_.docs().open(p);
											modal_->close();
										} });
	};
	if (row.kind == KiroRow::Kind::Spec || row.kind == KiroRow::Kind::Task) {
		const engine::kiro::Spec sp = kiro_specs_[row.index];
		std::string md;
		if (row.kind == KiroRow::Kind::Task && row.task < sp.task_list.size()) {
			const engine::kiro::SpecTask t = sp.task_list[row.task];
			md += std::format("**Task {}** \xC2\xB7 {}\n\n{}\n\n", t.id, t.done ? "done" : t.in_progress ? "in progress" : "to do", t.text);
			if (!t.details.empty()) md += t.details + "\n\n";
			md += "---\n\n";
			item.push_back({ "Run with agent", "The task, with the spec's files, drafted in the composer of the session in front (you send it)", [this, sp, t] {
								app_.sessions().draft_prompt(engine::kiro::task_prompt(sp, t), sp.project);
								modal_->close();
							}, !t.done });
		} else {
			// the next task to do
			for (const auto& t : sp.task_list) {
				if (t.done || t.optional) continue;
				item.push_back({ "Run next task", std::format("Task {}: {}", t.id, t.text), [this, sp, t] {
									app_.sessions().draft_prompt(engine::kiro::task_prompt(sp, t), sp.project);
									modal_->close();
								}, true });
				break;
			}
		}
		md += std::format("# {} \xC2\xB7 {}/{} tasks done\n\n", sp.name, sp.done, sp.total);
		if (const std::string r = file_text(sp.requirements); !r.empty()) md += r + "\n\n---\n\n";
		if (const std::string d = file_text(sp.design); !d.empty()) md += d + "\n\n---\n\n";
		if (const std::string t = file_text(sp.tasks); !t.empty()) md += t;
		show_markdown(sp.name, md);
		open_action("Open tasks", sp.tasks);
		open_action("Open design", sp.design);
		open_action("Open requirements", sp.requirements);
	} else if (row.kind == KiroRow::Kind::Steering) {
		const auto st = kiro_steering_[row.index];
		show_markdown(st.name + " \xC2\xB7 steering (" + st.scope + ")", file_text(st.file));
		open_action("Open file", st.file);
	} else {
		const team::Teammate a = kiro_agents_[row.index];
		std::string md = "| Agent | `" + a.id + "` |\n| --- | --- |\n| What for | " + md_escape(a.description) + " |\n";
		if (!a.model.empty()) md += "| Model | " + a.model + " |\n";
		if (!a.file.empty()) md += "| File | `" + files::generic(a.file) + "` |\n";
		md += "\n" + a.instructions.substr(0, 20000);
		show_markdown(a.id, md);
		open_action("Open file", a.file);
	}
	set_actions(std::move(item), global_actions_);
}

void Hub::publish_kiro_team(bool publish) {
	const fs::path dir = engine::kiro::kiro_dir(files::home()) / "agents";
	Team& team = app_.team();
	std::error_code ec;
	if (!publish) {
		int removed = 0;
		std::vector<fs::path> owned;
		for (fs::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec))
			if (engine::kiro::own_agent_file(it->path().filename().string())) owned.push_back(it->path());
		for (const fs::path& f : owned) {
			std::error_code rm;
			if (fs::remove(f, rm)) ++removed;
		}
		app_.toast().show(Toast::Kind::Info, std::format("Removed {} of the editor's agents from {}", removed, files::generic(dir)), {}, {}, 4.0);
		if (modal_ && modal_->visible() && tab_ == Tab::Kiro) fill();
		return;
	}
	std::vector<const team::Teammate*> own;
	for (const team::Teammate& t : team.members()) {
		if (t.enabled && (t.scope == team::Scope::BuiltIn || t.scope == team::Scope::Personal)) own.push_back(&t);
	}
	if (!ask("Publish the team to Kiro",
			std::format("Write {} agent file{} (odin-*.json) into {}?\n\nOnly those files are written; your own Kiro agents are not touched.",
				own.size(), own.size() == 1 ? "" : "s", files::generic(dir))))
		return;
	fs::create_directories(dir, ec);
	const std::vector<fs::path> roots = project_roots();
	const std::vector<team::Teammate> user_agents = engine::kiro::agents(engine::kiro::kiro_dir(files::home()), roots);
	int written = 0;
	for (const team::Teammate* t : own) {
		std::string prompt = team::full_prompt(*t, team.notes_file(*t), team.notes(*t));
		if (t->orchestrator) prompt += engine::kiro::maestro_kiro_section(team.members(), user_agents);
		const Json j = engine::kiro::agent_json(*t, prompt);
		if (files::write(dir / engine::kiro::agent_file_name(t->id), session::pretty_json(j))) {
			++written;
			fs::remove(dir / engine::kiro::legacy_agent_file_name(t->id), ec); // its file of before the rename
		}
	}
	app_.toast().show(Toast::Kind::Info,
		std::format("{} bot{} published to Kiro ({}); a Kiro session as Maestro uses odin-maestro", written, written == 1 ? "" : "s", files::generic(dir)), {}, {}, 6.0);
	if (modal_ && modal_->visible() && tab_ == Tab::Kiro) fill();
}


// ------------------------------------------------------------------ team workspace

namespace {

constexpr size_t kTeamRow = 2000000, kMemberRow = 3000000, kAssetRow = 4000000, kLocalRow = 5000000;

const char* kTeamUpsell =
	"**Team Workspace** is for companies: one place for your team's shared setup, so every developer starts with the same bots and guardrails.\n\n"
	"- **Bots**: their instructions, mascot, color and tone\n"
	"- **Skills**: the team's SKILL.md folders\n"
	"- **Approval rules**: what the agent may run without asking, the same for everyone\n"
	"- **Routine templates**: the routines the team relies on (they arrive turned off)\n\n"
	"Admins publish, members pull, every version is kept. It comes with a **Team plan**; everything else in Odin stays free, with or without an account.";

std::string role_chip(const std::string& role) { return role == "admin" ? "admin" : "member"; }

} // namespace

void Hub::load_team(bool force) {
	if (team_loading_ || (team_loaded_ && !force)) return;
	team_loading_ = true;
	team_error_.clear();
	app_.account().team_info([this](account::CallResult r, account::TeamInfo info) {
		team_loading_ = false;
		team_loaded_ = true;
		if (r.ok) team_ = std::move(info);
		else {
			team_ = {};
			team_error_ = r.message.empty() ? r.status : r.message;
		}
		if (modal_ && modal_->visible() && tab_ == Tab::Team) fill();
	});
}

void Hub::pull_team() {
	Account& acct = app_.account();
	if (!acct.entitled("team_workspace")) {
		open(Tab::Team);
		return;
	}
	if (team_busy_) return;
	team_busy_ = true;
	set_status("Pulling the team's assets\xE2\x80\xA6");
	acct.team_pull([this](account::CallResult r, account::ApplyReport report) {
		team_busy_ = false;
		if (!r.ok) {
			team_note_ = "Pull failed: " + (r.message.empty() ? r.status : r.message);
			app_.toast().show(Toast::Kind::Error, team_note_);
		} else {
			team_note_ = "Pulled: " + report.summary();
			for (const std::string& n : report.notes) team_note_ += "\n- " + n;
			// what changed on disk, read again
			app_.team().reload();
			app_.sessions().approvals().reload();
			app_.routines().reload();
			app_.toast().show(Toast::Kind::Info, "Team Workspace: " + report.summary());
		}
		team_loaded_ = false;
		if (modal_ && modal_->visible() && tab_ == Tab::Team) fill();
	});
}

void Hub::publish_team() {
	std::vector<account::TeamAsset> chosen;
	for (size_t i = 0; i < team_local_.size() && i < team_ticks_.size(); ++i) {
		if (!team_ticks_[i]) continue;
		account::TeamAsset a = team_local_[i];
		// the version this computer last saw: the backend refuses to overwrite a newer one
		for (const account::TeamAsset& t : team_.assets)
			if (t.kind == a.kind && t.name == a.name) a.version = t.version;
		chosen.push_back(std::move(a));
	}
	if (chosen.empty()) {
		set_status("Tick what to publish first (a click on its box).");
		return;
	}
	if (!confirm(app_.window(), "Publish to the team", std::format("Publish {} item{} to the Team Workspace of {}? Every member gets them on their next pull.",
														chosen.size(), chosen.size() == 1 ? "" : "s", team_.name)))
		return;
	team_busy_ = true;
	set_status("Publishing\xE2\x80\xA6");
	app_.account().team_push(std::move(chosen), [this](account::CallResult r) {
		team_busy_ = false;
		if (!r.ok) {
			team_note_ = r.status == "FAILED_PRECONDITION" ? "Someone published a newer version meanwhile: pull first, then publish again."
														   : "Publish failed: " + (r.message.empty() ? r.status : r.message);
			app_.toast().show(Toast::Kind::Error, team_note_);
		} else {
			const size_t pushed = r.result["pushed"].size(), skipped = r.result["skipped"].size();
			team_note_ = std::format("Published {} item{}{}.", pushed, pushed == 1 ? "" : "s", skipped ? std::format(" ({} unchanged)", skipped) : "");
			app_.toast().show(Toast::Kind::Info, "Team Workspace: " + team_note_);
			std::fill(team_ticks_.begin(), team_ticks_.end(), false);
		}
		team_loaded_ = false;
		if (modal_ && modal_->visible() && tab_ == Tab::Team) fill();
	});
}

void Hub::fill_team() {
	Account& acct = app_.account();
	std::vector<RichList::Row> rows;
	shown_.clear();
	auto account_action = Action{ "Account\xE2\x80\xA6", "Settings \xE2\x80\xBA Account", [this] {
									 modal_->close();
									 app_.layout().open_settings(SettingsModal::kAccountSection);
								 } };
	// not for this account: what it is, and nothing else (no nagging elsewhere)
	if (!acct.entitled("team_workspace")) {
		list_->set_empty_text(acct.signed_in() ? "No Team plan on this account." : "Sign in to use your team's workspace.");
		list_->set_rows({});
		std::string md;
		const account::LicenseState& l = acct.license();
		if (acct.signed_in() && !l.message.empty()) md += "> **" + l.message + "**\n\n";
		md += kTeamUpsell;
		if (!acct.signed_in())
			md += "\n\nAlready in a team? **Sign in** with the account your admin added (Settings \xE2\x80\xBA Account).";
		else
			md += std::format("\n\nSigned in as **{}** on the **{}** plan. Your team's admin adds you with this e-mail; ask them, or write to us for a Team plan.",
				acct.session().email, l.allows("team_workspace") ? "Team" : (l.verified.license.plan == "pro" ? "Pro" : "Free"));
		show_markdown("Team Workspace", md);
		set_status(acct.signed_in() ? "Only the Team Workspace needs a Team plan: the rest of Odin is free." : "Odin works without an account.");
		set_actions({}, acct.signed_in() ? std::vector<Action>{ { "Refresh License", "Ask Odin Cloud again (a plan just bought)", [this] { app_.account().refresh_license(); } }, account_action }
										 : std::vector<Action>{ { "Sign In\xE2\x80\xA6", "Settings \xE2\x80\xBA Account", account_action.run, true } });
		return;
	}
	load_team(false);
	if (!team_loaded_) {
		list_->set_empty_text("Loading the team\xE2\x80\xA6");
		list_->set_rows({});
		show_markdown("Team Workspace", "Loading\xE2\x80\xA6");
		set_actions({}, {});
		return;
	}
	if (!team_error_.empty() || !team_.in_team) {
		list_->set_empty_text(team_error_.empty() ? "You are not in a team." : "The team could not be loaded.");
		list_->set_rows({});
		show_markdown("Team Workspace", team_error_.empty() ? "This account is not in a team yet: your team's admin adds you with your e-mail." : "> " + team_error_);
		set_actions({}, { { "Retry", "", [this] { load_team(true); } }, account_action });
		return;
	}
	const std::string q = filter();
	// the team
	rows.push_back(header_row("h-team", "TEAM"));
	shown_.push_back(kHeader);
	{
		RichList::Row r;
		r.key = "team";
		RichList::Seg name = seg(team_.name.empty() ? team_.id : team_.name);
		name.bold = true;
		name.fill = true;
		r.line1.push_back(name);
		r.line1.push_back(chip(team_.plan == "team" ? "Team plan" : team_.plan, RichList::Tone::Success));
		RichList::Seg d = seg(std::format("{} of {} seats \xC2\xB7 billing {} \xC2\xB7 you are {}", team_.seats_used, team_.seats,
								  team_.billing_status.empty() ? "?" : team_.billing_status, team_.admin() ? "an admin" : "a member"),
			RichList::Tone::Dim);
		d.fill = true;
		r.line2.push_back(d);
		if (team_.billing_status == "past_due") r.line2.push_back(chip("payment due", RichList::Tone::Warning));
		rows.push_back(std::move(r));
		shown_.push_back(kTeamRow);
	}
	// members (the backend lists them for admins only)
	if (team_.admin() && !team_.members.empty()) {
		rows.push_back(header_row("h-members", std::format("MEMBERS \xC2\xB7 {}/{}", team_.seats_used, team_.seats)));
		shown_.push_back(kHeader);
		for (size_t i = 0; i < team_.members.size(); ++i) {
			const account::TeamMember& m = team_.members[i];
			if (!matches(q, { m.email, m.role })) continue;
			RichList::Row r;
			r.key = "m:" + m.uid;
			RichList::Seg e = seg(m.email.empty() ? m.uid : m.email);
			e.fill = true;
			r.line1.push_back(e);
			r.line1.push_back(chip(role_chip(m.role), m.role == "admin" ? RichList::Tone::Accent : RichList::Tone::Faint));
			rows.push_back(std::move(r));
			shown_.push_back(kMemberRow + i);
		}
	}
	// what the team shares
	rows.push_back(header_row("h-assets", "IN THE TEAM WORKSPACE"));
	shown_.push_back(kHeader);
	const account::SyncState sync = account::SyncState::load(account::LocalPaths::in(files::config_dir()).state_file());
	size_t live = 0;
	for (size_t i = 0; i < team_.assets.size(); ++i) {
		const account::TeamAsset& a = team_.assets[i];
		if (a.deleted || !matches(q, { a.name, a.kind })) continue;
		++live;
		RichList::Row r;
		r.key = "a:" + a.key();
		RichList::Seg name = seg(a.name);
		name.fill = true;
		r.line1.push_back(name);
		const auto have = sync.assets.find(a.key());
		const bool current = have != sync.assets.end() && have->second.first >= a.version;
		r.line1.push_back(chip(current ? "pulled" : "new", current ? RichList::Tone::SuccessDim : RichList::Tone::Warning));
		r.line1.push_back(chip(std::format("v{}", a.version), RichList::Tone::Faint));
		RichList::Seg d = seg(std::string(account::kind_label(a.kind)) + (a.updated_at > 0 ? " \xC2\xB7 updated " + ago(a.updated_at / 1000) : ""), RichList::Tone::Dim);
		d.fill = true;
		r.line2.push_back(d);
		rows.push_back(std::move(r));
		shown_.push_back(kAssetRow + i);
	}
	// admins: what this computer can publish
	if (team_.admin()) {
		if (team_local_.empty() || team_ticks_.size() != team_local_.size()) {
			team_local_ = account::collect_local(account::LocalPaths::in(files::config_dir()));
			team_ticks_.assign(team_local_.size(), false);
		}
		rows.push_back(header_row("h-local", "PUBLISH FROM THIS COMPUTER"));
		shown_.push_back(kHeader);
		for (size_t i = 0; i < team_local_.size(); ++i) {
			const account::TeamAsset& a = team_local_[i];
			if (!matches(q, { a.name, a.kind })) continue;
			RichList::Row r;
			r.key = "l:" + a.key();
			RichList::Seg tick = seg(team_ticks_[i] ? "\xE2\x98\x91" : "\xE2\x98\x90", team_ticks_[i] ? RichList::Tone::Accent : RichList::Tone::Dim);
			tick.action = "tick";
			r.line1.push_back(tick);
			RichList::Seg name = seg(a.name);
			name.fill = true;
			r.line1.push_back(name);
			r.line1.push_back(chip(std::string(account::kind_label(a.kind)), RichList::Tone::Faint));
			rows.push_back(std::move(r));
			shown_.push_back(kLocalRow + i);
		}
	}
	list_->set_empty_text("Nothing matches the filter.");
	list_->set_rows(std::move(rows));
	size_t ticked = 0;
	for (bool t : team_ticks_) ticked += t;
	set_status(team_busy_ ? std::string("Working\xE2\x80\xA6")
						  : std::format("{} shared item{}{}", live, live == 1 ? "" : "s", team_.admin() ? std::format(" \xC2\xB7 {} ticked to publish", ticked) : std::string()));
	std::vector<Action> global = { { "Pull Team Assets", "Bots, skills, approval rules and routine templates of the team, onto this computer", [this] { pull_team(); }, true } };
	if (team_.admin()) global.push_back({ "Publish Ticked", "The ticked items, as a new version in the Team Workspace", [this] { publish_team(); } });
	global.push_back({ "Refresh", "Read the team again", [this] {
						  team_local_.clear();
						  load_team(true);
					  } });
	global.push_back(account_action);
	global_actions_ = global;
	if (list_->selected() < 0 || list_->selected() >= static_cast<int>(shown_.size())) list_->select(1);
	select_changed();
}

void Hub::team_detail(size_t index) {
	if (index == kTeamRow || index == kHeader) {
		std::string md = "**" + team_.name + "** \xC2\xB7 Team plan \xC2\xB7 " + std::format("{} of {} seats used", team_.seats_used, team_.seats) + "\n\n";
		if (team_.billing_status == "past_due") md += "> The team's payment is due: the workspace stays on for now. Your admin can fix it in billing.\n\n";
		md += team_.admin() ? "As an **admin**, tick bots, skills, approval rules or routines under *Publish from this computer*, then **Publish Ticked**. "
							  "Each publish is a new version; older ones are kept.\n\n"
							: "As a **member**, **Pull Team Assets** brings what your admins published onto this computer.\n\n";
		md += "Pulled items go where yours are: bots into the team, skills into the editor's skills, approval rules added to yours (never removing any), "
			  "routines as templates turned off. What a pull replaces is backed up first.";
		if (!team_note_.empty()) md += "\n\n---\n\n" + team_note_;
		show_markdown("Team Workspace", md);
		set_actions({}, global_actions_);
		return;
	}
	if (index >= kLocalRow && index - kLocalRow < team_local_.size()) {
		const account::TeamAsset& a = team_local_[index - kLocalRow];
		std::string md = "```" + std::string(a.kind == "approval_rules" ? "json" : a.kind == "routine" ? "toml" : "markdown") + "\n" + a.content + "\n```\n";
		for (const auto& [path, text] : a.files) md += "\n### " + path + "\n\n```\n" + text + "\n```\n";
		show_markdown(std::string(account::kind_label(a.kind)) + " \xC2\xB7 " + a.name, md);
		const size_t i = index - kLocalRow;
		set_actions({ { team_ticks_[i] ? "Untick" : "Tick to Publish", "", [this, i] {
						   team_ticks_[i] = !team_ticks_[i];
						   fill();
					   } } },
			global_actions_);
		return;
	}
	if (index >= kAssetRow && index - kAssetRow < team_.assets.size()) {
		const account::TeamAsset& a = team_.assets[index - kAssetRow];
		std::string by = a.updated_by;
		for (const account::TeamMember& m : team_.members)
			if (m.uid == a.updated_by && !m.email.empty()) by = m.email;
		show_markdown(std::string(account::kind_label(a.kind)) + " \xC2\xB7 " + a.name,
			std::format("Version **{}**{}{}.\n\n**Pull Team Assets** brings the latest version of everything onto this computer.", a.version,
				a.updated_at > 0 ? ", updated " + ago(a.updated_at / 1000) : std::string(), by.empty() ? std::string() : " by " + by));
		set_actions({}, global_actions_);
		return;
	}
	if (index >= kMemberRow && index - kMemberRow < team_.members.size()) {
		const account::TeamMember& m = team_.members[index - kMemberRow];
		show_markdown(m.email, std::format("**{}** \xC2\xB7 {}\n\nMembers are added and removed by the team's admins (`cloud/scripts/admin.ts`, or the billing portal).", m.email,
								   role_chip(m.role)));
		set_actions({}, global_actions_);
	}
}

bool Hub::preview(const fs::path& path) {
	const hub::PreviewKind kind = hub::preview_kind(path);
	if (kind == hub::PreviewKind::Pdf || kind == hub::PreviewKind::Office) return open_binary_deliverable(path);
	if (kind == hub::PreviewKind::None) return false;
	if (!preview_) preview_ = std::make_unique<hub::Preview>(app_);
	return preview_->open(path);
}

bool Hub::open_binary_deliverable(const fs::path& path) {
	const hub::PreviewKind kind = hub::preview_kind(path);
	if (kind != hub::PreviewKind::Pdf && kind != hub::PreviewKind::Office) return false;
	std::error_code ec;
	if (!fs::exists(path, ec)) return false;
	Ropen_url(files::generic(path).c_str());
	app_.toast().show(Toast::Kind::Info, path.filename().string() + " opened with the system's program.", {}, {}, 4.0);
	return true;
}

// ------------------------------------------------------------------ events, tests

void Hub::on_filter(Rid, const char*, void* user_data) {
	auto* self = static_cast<Hub*>(user_data);
	if (!self->drafting_) self->fill();
}

void Hub::on_button(Rid button, void* user_data) {
	auto* self = static_cast<Hub*>(user_data);
	for (const auto& [b, tab] : self->tabs_) {
		if (b != button) continue;
		self->drafting_ = self->importing_ = self->exporting_ = false;
		self->list_->select(-1);
		self->show_tab(tab);
		return;
	}
	if (button != R_INVALID_ID && button == self->f_add_) {
		self->add_mcp();
		return;
	}
	if (button != R_INVALID_ID && button == self->f_cancel_) {
		self->fill();
		return;
	}
	if (button == Rwidget_find(self->root_, "hub.refresh")) {
		self->app_.team().reload();
		if (self->tab_ == Tab::Team) self->team_loaded_ = false;
		if (self->tab_ == Tab::Connectors) self->mcp_loaded_ = false;
		if (self->tab_ == Tab::Skills) self->engine_skills_loaded_ = false;
		self->fill();
		return;
	}
	for (size_t i = 0; i < self->item_buttons_.size(); ++i)
		if (self->item_buttons_[i] == button && i < self->item_actions_.size()) {
			const auto run = self->item_actions_[i].run;
			if (run) run();
			return;
		}
	for (size_t i = 0; i < self->global_buttons_.size(); ++i)
		if (self->global_buttons_[i] == button && i < self->global_actions_.size()) {
			const auto run = self->global_actions_[i].run;
			if (run) run();
			return;
		}
}

std::string Hub::test_dump() const {
	std::string out = std::format("hub tab={} rows={} drafting={} importing={} exporting={}\n", static_cast<int>(tab_), list_ ? list_->size() : 0,
		drafting_, importing_, exporting_);
	if (list_)
		for (const auto& r : list_->rows()) {
			std::string line;
			for (const auto& s : r.line1) line += s.text + " ";
			out += "  " + line + "\n";
		}
	out += "  actions:";
	for (const auto& a : item_actions_) out += " [" + a.label + "]";
	for (const auto& a : global_actions_) out += " {" + a.label + "}";
	out += "\n";
	if (drafting_) out += editor_text().substr(0, 300) + "\n";
	return out;
}

void Hub::test_action(const std::string& label) {
	for (const auto& list : { item_actions_, global_actions_ })
		for (const auto& a : list)
			if (a.label == label && a.run) {
				a.run();
				return;
			}
}

void Hub::test_select(int index) {
	if (list_) list_->select(index, true);
}

void Hub::test_import(const std::string& path) {
	std::string text, error;
	if (!files::read(path, text)) return;
	if (auto pack = hub::pack_from_json(text, error)) load_pack(std::move(*pack), fs::path(path).filename().string());
	else std::fprintf(stderr, "import: %s\n", error.c_str());
}

void Hub::test_export(const std::string& path) {
	test_export_path_ = path;
	export_pack(false);
	test_export_path_.clear();
}

} // namespace ed
