#include "team/team_window.hpp"

#include "engine/engine.hpp"
#include "engine/engine_quick.hpp"
#include "flow/flow_center.hpp"
#include "agentmsg/agentmsg_center.hpp"

#include "app/editor_app.hpp"
#include "session/agent_view.hpp"
#include "session/sessions.hpp"
#include "core/files.hpp"
#include "editor/document_manager.hpp"
#include "core/json.hpp"
#include "core/modal_panel.hpp"
#include "core/process.hpp"
#include "core/raven.hpp"
#include "core/toast.hpp"
#include "core/ui_kit.hpp"
#include "team/persona.hpp"
#include "team/presence.hpp"
#include "team/team.hpp"
#include "engine/engine_detect.hpp"
#include "terminal/terminal_panel.hpp"

#include <algorithm>
#include <cctype>
#include <format>

namespace ed {

namespace {

enum Action {
	kNew,
	kEdit,
	kDuplicate,
	kToggle,
	kRemove,
	kTone,
	kModelRefresh,
	kScope,
	kMascot,
	kSwatch,
	kSave,
	kCancel,
	kDraft,
	kStarter,
	kQueue,   // the teammate's queue (agentmsg): the Agents Board's Queue tab
	kCardRun, // a card's engine · model popup
	kModelLogin, // the form's engine: its sign-in in a terminal
	kUseAgy,     // the form's engine: Antigravity instead of the legacy Gemini CLI
	kOpenFile,       // the form's "Open file": the definition of an agent the editor did not make
	kPublish,        // Odin's bots written into the engine in use as its own agents (Kiro, Antigravity, OpenCode)
};


std::string esc(std::string_view text) {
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

std::string cut(std::string s, size_t n) {
	if (s.size() <= n) return s;
	size_t at = n;
	while (at > 0 && (static_cast<unsigned char>(s[at]) & 0xC0) == 0x80) --at;
	return s.substr(0, at) + "\xE2\x80\xA6";
}

const char* const kTools[] = { "Read", "Grep", "Glob", "Edit", "Write", "Bash", "WebFetch", "WebSearch", "Agent" };
const char* const kSwatches[] = { "#a78bfa", "#f5b947", "#fb923c", "#f472b6", "#f87171", "#4ade80", "#38bdf8", "#818cf8", "#a3e635",
	"#2dd4bf", "#e879f9", "#94a3b8" };

const char* scope_name(team::Scope s) {
	switch (s) {
	case team::Scope::BuiltIn: return "built-in";
	case team::Scope::Personal: return "personal";
	case team::Scope::Project: return "project";
	case team::Scope::User: return "yours";
	case team::Scope::Plugin: return "plugin";
	}
	return "";
}

} // namespace

TeamWindow::TeamWindow(EditorApp& app, Team& team) : app_(app), team_(team) {
	auto& c = app_.commands();
	c.add("team.show", "Team...", "Mod+Shift+T", [this] { open(); });
	c.add("team.new", "Team: New Bot...", "", [this] { edit_new(); });
	team_.listen([this] {
		if (roster_modal_ && roster_modal_->visible()) fill_roster();
	});
	// Maestro's reading of the user's setup stays under the hood (it adapts on its own; the Odin Assistant's
	// workflow_get / workflow_set change it when asked): a read-only copy here, for debugging
	c.add("dev.workflow_profile", "Developer: Show Maestro's workflow profile", "", [this] { show_profile(); });
}

TeamWindow::~TeamWindow() { *alive_ = false; }

void TeamWindow::build_roster() {
	if (roster_ != R_INVALID_ID) return;
	const Rid find = app_.widget("findwidget");
	overlay_ = find != R_INVALID_ID ? Rwidget_get_parent(find) : R_INVALID_ID;
	if (overlay_ == R_INVALID_ID) return;
	roster_modal_ = std::make_unique<ModalPanel>(overlay_, files::generic(app_.ui_dir()), "Team", "sparkle", "team.content");
	roster_modal_->set_drawer(true); // the team at a glance
	roster_modal_->set_size_policy("drawer.team", 0.50f, 1.0f);
	const std::string xml = R"x(<HBox Spacing="14" Slot.Padding="14,10,14,12">
		<VBox Slot.Fill="3" Spacing="8">
			<HBox Spacing="8">
				<Label Class="section" Slot.VAlign="Center" Slot.Fill="1">YOUR TEAM</Label>
				<Button Name="team.starter" Style="Flat" Tooltip="The editor's starter specialists (Revi, Fixo, Nó, Bugsy, Testa, Lancha): on or off. Maestro always stays.">Starter pack</Button>
				<Button Name="team.publish" Style="Flat" Visibility="Collapsed">Publish bots</Button>
				<Button Name="team.new" Style="Primary">New Bot...</Button>
			</HBox>
			<TextInput Name="team.filter" Placeholder="Filter bots (name, what it does, where it comes from)..."/>
			<Label Name="team.intro" Class="dim" Wrap="true"/>
			<ScrollBox Slot.Fill="1"><VBox Name="team.cards" Spacing="6"/></ScrollBox>
		</VBox>
		<VBox Slot.Fill="2" Spacing="8">
			<Label Class="section">NOW, IN THE SESSION IN FRONT</Label>
			<Border Class="plate" Padding="8"><VBox Name="team.now" Spacing="4"/></Border>
			<Label Class="section">DECISIONS</Label>
			<Border Class="plate" Padding="8" Slot.Fill="1"><ScrollBox><VBox Name="team.decisions" Spacing="4"/></ScrollBox></Border>
			<Label Class="section">GOOD PRACTICES</Label>
			<Border Class="plate" Padding="8"><VBox Spacing="3">
				<Label Class="dim" Wrap="true">• One bot = one responsibility. Two jobs? Two bots.</Label>
				<Label Class="dim" Wrap="true">• Maestro plans and hands work out; the others do one thing well.</Label>
				<Label Class="dim" Wrap="true">• A precise description: the agent reads it to choose who gets the work.</Label>
				<Label Class="dim" Wrap="true">• Least privilege: only the tools the job needs (a reviewer reads).</Label>
				<Label Class="dim" Wrap="true">• Small tasks with clear inputs and outputs; decisions written as "Decision: …".</Label>
			</VBox></Border>
		</VBox>
	</HBox>)x";
	roster_ = Rwidget_create_from_xml(xml.c_str(), xml.size());
	if (roster_ == R_INVALID_ID) return;
	Rwidget_add_child(roster_modal_->content(), roster_);
	Rslot_set_fill(roster_, 1.0f);
	cards_ = Rwidget_find(roster_, "team.cards");
	now_ = Rwidget_find(roster_, "team.now");
	decisions_ = Rwidget_find(roster_, "team.decisions");
	bindings_.push_back({ this, kNew, {} });
	Rbutton_set_clicked_callback(Rwidget_find(roster_, "team.new"), &TeamWindow::on_click, &bindings_.back());
	bindings_.push_back({ this, kStarter, {} });
	starter_ = Rwidget_find(roster_, "team.starter");
	Rbutton_set_clicked_callback(starter_, &TeamWindow::on_click, &bindings_.back());
	bindings_.push_back({ this, kPublish, {} });
	Rbutton_set_clicked_callback(Rwidget_find(roster_, "team.publish"), &TeamWindow::on_click, &bindings_.back());
	filter_ = Rwidget_find(roster_, "team.filter");
	if (filter_ != R_INVALID_ID)
		Rtext_input_set_changed_callback(filter_, [](Rid, const char* text, void* user_data) {
			auto* self = static_cast<TeamWindow*>(user_data);
			self->filter_text_ = text ? text : "";
			std::transform(self->filter_text_.begin(), self->filter_text_.end(), self->filter_text_.begin(),
				[](unsigned char c) { return static_cast<char>(std::tolower(c)); });
			self->fill_roster();
		}, this);
}

void TeamWindow::open() {
	build_roster();
	if (!roster_modal_) return;
	fill_roster();
	roster_modal_->open();
}

void TeamWindow::fill_roster() {
	if (cards_ == R_INVALID_ID) return;
	Team& team = team_;
	Rwidget_clear_children(cards_);
	card_runs_.clear();
	// the bindings of the cards go with them (the New, Starter and Publish buttons' stay: the first three)
	while (bindings_.size() > 3) bindings_.pop_back();
	if (starter_ != R_INVALID_ID) Rbutton_set_text(starter_, team.starter_pack() ? "Starter pack: on" : "Starter pack: off");
	// the engine in use takes Odin's bots as its own agents (Kiro, Antigravity, OpenCode): offered
	if (const Rid publish = Rwidget_find(roster_, "team.publish"); publish != R_INVALID_ID) {
		const auto setup = engine::setup_of(team.config_engine_id());
		set_visible(publish, setup->caps().publish);
		const std::string name = engine::Registry::get().short_name(team.config_engine_id());
		Rbutton_set_text(publish, std::format("Publish to {}", name).c_str());
		Rwidget_set_tooltip(publish, std::format("Write Odin's bots into {} as its own agents (odin-<id> files in {}): its sessions can then run them natively",
			name, team.user_agents_label()).c_str());
	}
	// grouped by where they come from: Maestro and the editor's, then the user's, the project's, the plugins'
	struct Group {
		const char* title;
		std::vector<const team::Teammate*> list;
	};
	// the folders of the engine in use (Claude Code's, Kiro's, Antigravity's...)
	const std::string user_dir = team.user_agents_label(), project_dir = team.project_agents_label();
	const std::string user_title = user_dir.empty() ? std::string("YOUR BOTS") : "YOUR BOTS \xC2\xB7 " + user_dir;
	const std::string project_title = "THIS PROJECT'S BOTS \xC2\xB7 " + project_dir;
	if (roster_ != R_INVALID_ID)
		set_text(Rwidget_find(roster_, "team.intro"),
			std::format("Every agent your {} has (yours, the project's{}) is a bot on the team: Maestro orchestrates them all. Their files are never changed by Odin.",
				team.config_engine_name(), team.config_engine_id() == "claude" ? ", your plugins'" : ""));
	Group groups[] = { { "MAESTRO AND ODIN'S BOTS", {} }, { user_title.c_str(), {} }, { project_title.c_str(), {} }, { "FROM YOUR PLUGINS", {} } };
	for (const auto& t : team.members()) {
		if (!filter_text_.empty()) {
			std::string hay = t.id + " " + t.name + " " + t.role + " " + t.description + " " + scope_name(t.scope) + " " + t.plugin;
			std::transform(hay.begin(), hay.end(), hay.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
			if (hay.find(filter_text_) == std::string::npos) continue;
		}
		const size_t g = team::editor_own(t) ? 0 : t.scope == team::Scope::User ? 1 : t.scope == team::Scope::Project ? 2 : 3;
		groups[g].list.push_back(&t);
	}
	for (const Group& group : groups) {
		if (group.list.empty()) continue;
		const std::string head = std::format(R"x(<Label Class="section" FontSize="11" Slot.Padding="2,8,0,2">{} ({})</Label>)x", esc(group.title), group.list.size());
		if (const Rid h = Rwidget_create_from_xml(head.c_str(), head.size()); h != R_INVALID_ID) Rwidget_add_child(cards_, h);
	for (const team::Teammate* tp : group.list) {
		const team::Teammate& t = *tp;
		std::string tools = t.tools.empty() ? std::string("every tool") : std::format("{} tools", t.tools.size());
		std::string meta = std::format("{} \xC2\xB7 {} \xC2\xB7 {}", team::tone_key(t.tone), tools, scope_name(t.scope));
		// the skills it relies on, each its engine lacks flagged (a warning: it still runs)
		if (!t.skills.empty()) {
			const auto& by_engine = team.engine_skills();
			meta += std::format(" \xC2\xB7 {}skills: {}", team.missing_skills(t).empty() ? "" : "\xE2\x9A\xA0 ",
				team::declared_skills_text(t, team::skills_of(by_engine, team.skills_engine(t))));
		}
		// engine · model: one popup button on a row of its own (every engine, each with its models); an
		// agent the editor did not make gets an override for Odin, its own file untouched
		const bool own = team.owns_file(t);
		const std::string badge = cut(run_badge(t), 40) + " \xE2\x96\xBE";
		const std::string override_note = !own && team.overridden(t.id) ? "Odin override \xC2\xB7 its file is unchanged" : "";
		const std::string switch_tip = own ? "Its engine and model (saved in its file)"
										   : "Its engine and model in Odin: an override kept in Odin's settings, its own file stays as it is";
		// only the editor's own go (or back to how they come); the user's, a project's or a plugin's agents are disabled instead
		const bool removable = team::editor_own(t) && !t.file.empty() && !(t.orchestrator && t.scope == team::Scope::BuiltIn);
		// who it is on an engine other than Claude Code: "Persona on Antigravity · persona: agy/revisor"
		std::string persona;
		if (const std::string eng = t.engine.empty() ? engine::Registry::get().default_id() : t.engine; eng != "claude" && !(t.orchestrator && t.persona.empty()))
			persona = "Persona on " + engine::Registry::get().short_name(eng) + " \xC2\xB7 " + team_.persona_plan(t, eng).label;
		const std::string xml = std::format(
			R"x(<Border Class="plate" Padding="8"><VBox Spacing="6" Opacity="{}"><HBox Spacing="10">
				<Image Name="c.img" Width="52" Height="52" Slot.VAlign="Top"/>
				<VBox Spacing="2" Slot.Fill="1">
					<WrapBox Spacing="6"><Label FontSize="14" Slot.VAlign="Center">{}{}</Label><Label Class="dim" Slot.VAlign="Center">{}</Label><Label Class="chip" FontSize="10" Slot.VAlign="Center">{}</Label></WrapBox>
					<Label Class="dim" Wrap="true">{}</Label>
					<Label Class="muted" FontSize="11" Wrap="true">{}</Label>
					<HBox Name="c.queue.box" Spacing="6" Visibility="Collapsed">
						<Border Class="chip-amber" Padding="6,0" Slot.VAlign="Center"><Label Name="c.queue.count" Class="t-amber" FontSize="10"/></Border>
						<Label Name="c.queue.next" Class="dim" FontSize="11" Wrap="false" Slot.Fill="1" Slot.VAlign="Center"/>
					</HBox>
				</VBox>
				<VBox Spacing="2">
					<Button Name="c.edit" Style="Flat">Edit...</Button>
					<Button Name="c.queue" Style="Flat" Tooltip="Its queue of tasks: reorder, pause, reassign">Queue</Button>
					<Button Name="c.dup" Style="Flat">Duplicate</Button>
					<Button Name="c.toggle" Style="Flat" Visibility="{}">{}</Button>
					<Button Name="c.remove" Style="Flat" Visibility="{}">{}</Button>
				</VBox>
			</HBox>
			<HBox Spacing="6" Slot.Padding="62,0,0,0">
				<Label Class="dim" FontSize="11" Slot.VAlign="Center">Runs on</Label>
				<Button Name="c.run" Slot.VAlign="Center" Slot.Fill="1"><Label Wrap="true">{}</Label></Button>
				<Label Class="dim" FontSize="11" Slot.VAlign="Center" Wrap="true" MaxWidth="160">{}</Label>
			</HBox>
			<Label Class="dim" FontSize="11" Slot.Padding="62,0,0,0" Wrap="true" Visibility="{}">{}</Label></VBox></Border>)x",
			t.enabled ? "1" : "0.5", "", esc(t.name), esc(t.role), esc(t.scope == team::Scope::Plugin ? std::string("plugin") : t.scope == team::Scope::User ? (user_dir.empty() ? std::string("yours") : user_dir) : std::string(scope_name(t.scope))), esc(cut(t.description, 180)), esc(meta),
			t.orchestrator ? "Collapsed" : "Visible", t.enabled ? "Disable" : "Enable", removable ? "Visible" : "Collapsed",
			t.scope == team::Scope::BuiltIn ? "Reset" : "Remove", esc(badge), esc(override_note), persona.empty() ? "Collapsed" : "Visible", esc(persona));
		const Rid card = Rwidget_create_from_xml(xml.c_str(), xml.size());
		if (card == R_INVALID_ID) continue;
		Rwidget_add_child(cards_, card);
		if (const Rid img = Rwidget_find(card, "c.img"); img != R_INVALID_ID) Rimage_set_texture(img, team.texture(t.mascot, t.color));
		if (const Rid w = Rwidget_find(card, "c.run"); w != R_INVALID_ID) {
			Rwidget_set_tooltip(w, switch_tip.c_str());
			card_runs_[t.id] = w;
		}
		auto bind = [&](const char* name, int action) {
			bindings_.push_back({ this, action, t.id });
			if (const Rid b = Rwidget_find(card, name); b != R_INVALID_ID) Rbutton_set_clicked_callback(b, &TeamWindow::on_click, &bindings_.back());
		};
		bind("c.edit", kEdit);
		bind("c.queue", kQueue);
		bind("c.run", kCardRun);
		// its queue: how many tasks wait, the next one
		if (const size_t n = app_.agentmsg().pending(t.id); n > 0) {
			std::string next;
			if (const agentmsg::QueueFile* q = app_.agentmsg().router().store().find_queue(t.id)) {
				for (const auto& i : q->items) {
					if (agentmsg::finished(i.state) || i.archived) continue;
					next = std::string(i.state == agentmsg::ItemState::Running ? "now: " : "next: ") + i.task.substr(0, i.task.find('\n'));
					break;
				}
			}
			set_visible(Rwidget_find(card, "c.queue.box"), true);
			set_text(Rwidget_find(card, "c.queue.count"), std::format("QUEUE \xC2\xB7 {}", n));
			set_text(Rwidget_find(card, "c.queue.next"), cut(next, 90));
			if (const Rid b = Rwidget_find(card, "c.queue"); b != R_INVALID_ID) Rbutton_set_text(b, std::format("Queue ({})", n).c_str());
		}
		bind("c.dup", kDuplicate);
		bind("c.toggle", kToggle);
		bind("c.remove", kRemove);
	}
	}
	// now: who works in the session in front, and the decisions its teammates wrote
	Rwidget_clear_children(now_);
	Rwidget_clear_children(decisions_);
	session::AgentView* view = app_.sessions().focus_view();
	std::vector<team::Presence> rows;
	std::vector<std::pair<const team::Teammate*, std::string>> decisions;
	if (view) {
		const team::Teammate& main = team.who(view->session().agent());
		rows = team::presence(view->session().conversation().activity(), team.members(), main, session::Activity::now());
		for (const auto& b : view->session().conversation().blocks()) {
			if (b.kind != session::Block::Kind::Text) continue;
			for (auto& d : team::decisions_in(b.text)) decisions.emplace_back(&main, std::move(d));
		}
	}
	auto line = [&](Rid parent, const team::Teammate* who, const std::string& text, int indent) {
		const std::string xml = std::format(
			R"x(<HBox Spacing="6" Slot.Padding="{},0,0,0"><Image Name="i" Width="18" Height="18" Slot.VAlign="Top"/><Label Wrap="true" Slot.Fill="1">{}</Label></HBox>)x",
			indent, esc(text));
		const Rid r = Rwidget_create_from_xml(xml.c_str(), xml.size());
		if (r == R_INVALID_ID) return;
		Rwidget_add_child(parent, r);
		if (who)
			if (const Rid i = Rwidget_find(r, "i"); i != R_INVALID_ID) Rimage_set_texture(i, team.texture(who->mascot, who->color));
	};
	if (rows.empty()) line(now_, nullptr, view ? "Nobody is working right now." : "No session in front.", 0);
	for (size_t i = 0; i < rows.size(); ++i) {
		// the main one (the session's engine and model), then whom it handed work to (its own)
		std::string engine = rows[i].who ? rows[i].who->engine : std::string(), model = rows[i].who ? rows[i].who->model : std::string();
		if (i == 0 && view) {
			engine = view->session().engine_id();
			model = view->session().model();
		}
		// a bot without an engine of its own runs on the session's (a subagent of it), else the default
		if (engine.empty() && view) engine = view->session().engine_id();
		if (engine.empty()) engine = engine::Registry::get().default_id();
		const std::string badge = team::engine_model_badge(engine::Registry::get().engine(engine).name(), model);
		line(now_, rows[i].who, session::compact_step(rows[i].text) + "  [" + badge + "]", i == 0 ? 0 : 18);
	}
	if (decisions.empty()) line(decisions_, nullptr, "No decision written yet (bots write them as \"Decision: …\").", 0);
	for (const auto& [who, d] : decisions) line(decisions_, who, d, 0);
}

void TeamWindow::on_click(Rid, void* user_data) {
	auto* b = static_cast<Binding*>(user_data);
	TeamWindow* self = b->self;
	const int action = b->action;
	const std::string value = b->value;
	std::weak_ptr<bool> alive = self->alive_;
	post_ui([self, alive, action, value] {
		const auto a = alive.lock();
		if (!a || !*a) return;
		Team& team = self->team_;
		std::string error;
		switch (action) {
		case kNew: self->edit_new(); break;
		case kEdit: self->edit(value); break;
		case kCardRun: self->card_menu(value); break;
		case kQueue:
			if (self->roster_modal_) self->roster_modal_->close();
			self->app_.agentmsg().open_queue(value);
			break;
		case kDuplicate:
			if (const team::Teammate* t = team.find(value)) self->edit_new(t);
			break;
		case kToggle:
			if (const team::Teammate* t = team.find(value)) {
				if (!team.set_enabled(value, !t->enabled, error) && !error.empty()) self->app_.status("Team: {}", error);
			}
			break;
		case kStarter:
			team.set_starter_pack(!team.starter_pack());
			break;
		case kPublish: {
			const std::string name = engine::Registry::get().short_name(team.config_engine_id());
			if (!confirm(self->app_.window(), "Team",
					std::format("Write Odin's bots into {} as its own agents (odin-<id> files in {})?\n\nOnly those files are written; your own {} agents are not touched.",
						name, team.user_agents_label(), name)))
				break;
			std::string message;
			team.publish_bots({}, true, message);
			self->app_.status("Team: {}", message);
			self->fill_roster();
			break;
		}
		case kRemove:
			if (const team::Teammate* t = team.find(value)) {
				const std::string what = t->scope == team::Scope::BuiltIn ? std::format("Reset {} to how it comes?", t->name)
																		  : std::format("Remove {} from the team?", t->name);
				if (confirm(self->app_.window(), "Team", what) && !team.remove(value, error) && !error.empty()) self->app_.status("Team: {}", error);
			}
			break;
		case kTone:
			self->editing_.tone = team::tone_from(value);
			self->update_preview();
			break;
		case kModelRefresh: {
			const std::string engine = self->editing_.engine.empty() ? engine::Registry::get().default_id() : self->editing_.engine;
			self->app_.flows().models_of(engine, true);
			self->fill_model_popup();
			break;
		}
		case kModelLogin: {
			const std::string engine = self->editing_.engine.empty() ? engine::Registry::get().default_id() : self->editing_.engine;
			const engine::Engine& eng = engine::Registry::get().engine(engine);
			const auto argv = eng.login_command();
			if (argv.empty()) self->app_.status("{}: sign in with its CLI in a terminal.", eng.name());
			else if (self->app_.terminal().open("Sign in: " + eng.name(), argv, files::home()) == R_INVALID_ID) self->app_.status("Cannot open a terminal.");
			break;
		}
		case kUseAgy: {
			const auto at = std::find(self->f_engine_ids_.begin(), self->f_engine_ids_.end(), std::string("agy"));
			if (at != self->f_engine_ids_.end() && self->f_engine_ != R_INVALID_ID) Rcombo_box_set_selected(self->f_engine_, static_cast<int>(at - self->f_engine_ids_.begin()));
			self->select_engine("agy");
			break;
		}
		case kScope:
			self->editing_.scope = value == "project" ? team::Scope::Project : team::Scope::Personal;
			self->update_preview();
			break;
		case kMascot:
			self->editing_.mascot = value;
			self->update_preview();
			break;
		case kSwatch:
			Rtext_input_set_text(self->f_color_, value.c_str());
			self->update_preview();
			break;
		case kSave: self->save_form(); break;
		case kCancel:
			if (self->form_modal_) self->form_modal_->close();
			break;
		case kDraft: self->draft_with_ai(); break;
		case kOpenFile:
			if (!self->editing_.file.empty()) {
				if (self->form_modal_) self->form_modal_->close();
				if (self->roster_modal_) self->roster_modal_->close();
				self->app_.docs().open(self->editing_.file);
			}
			break;
		default: break;
		}
	});
}

void TeamWindow::on_text(Rid, const char*, void* user_data) { static_cast<TeamWindow*>(user_data)->update_preview(); }

void TeamWindow::build_form() {
	if (form_ != R_INVALID_ID) return;
	build_roster();
	if (overlay_ == R_INVALID_ID) return;
	form_modal_ = std::make_unique<ModalPanel>(overlay_, files::generic(app_.ui_dir()), "Bot", "sparkle", "teammate.content");
	form_modal_->set_size_policy("sheet.bot", 0.72f, 0.94f);
	std::string mascots;
	size_t n = 0;
	for (const auto& m : team::mascots())
		mascots += std::string(n++ == 6 ? R"(</HBox><HBox Spacing="2">)" : "") + std::format(R"x(<Button Name="m.{}" Style="Flat" Tooltip="{}"><Image Name="m.{}.img" Width="26" Height="26"/></Button>)x", m.id, m.animal, m.id);
	std::string swatches;
	for (size_t i = 0; i < std::size(kSwatches); ++i)
		swatches += std::format(R"x(<Button Name="s.{}" Style="Flat" Tooltip="{}"><Label Name="s.{}.dot" FontSize="14">●</Label></Button>)x", i, kSwatches[i], i);
	std::string tools, tools2;
	for (size_t i = 0; i < std::size(kTools); ++i) (i < 5 ? tools : tools2) += std::format(R"x(<Checkbox Name="t.{}" Text="{}"/>)x", kTools[i], kTools[i]);
	const std::string xml = std::format(
		R"x(<HBox Spacing="14" Slot.Padding="14,10,14,12">
			<VBox Spacing="8" Slot.Fill="3">
				<Label Name="f.title" Class="section">NEW BOT</Label>
				<Border Name="f.ro" Class="plate" Padding="8" Visibility="Collapsed"><HBox Spacing="8">
					<Label Name="f.ro.note" Class="dim" FontSize="11" Wrap="true" Slot.Fill="1" Slot.VAlign="Center"/>
					<Button Name="f.ro.open" Style="Flat" Slot.VAlign="Center" Tooltip="Open its definition in the editor (Odin never changes it on its own)">Open file</Button></HBox></Border>
				<HBox Spacing="8"><Label Slot.VAlign="Center" MinWidth="92">Name</Label><TextInput Name="f.name" Placeholder="Revi" Slot.Fill="1"/></HBox>
				<HBox Spacing="8"><Label Slot.VAlign="Center" MinWidth="92">Role</Label><TextInput Name="f.role" Placeholder="one job: code reviewer" Slot.Fill="1"/></HBox>
				<HBox Spacing="8"><Label Slot.VAlign="Center" MinWidth="92">What it is for</Label><TextInput Name="f.description" Placeholder="When to give it work (the orchestrator reads this to choose)" Slot.Fill="1"/></HBox>
				<Label Class="dim">Mascot</Label>
				<VBox Spacing="2"><HBox Spacing="2">{}</HBox></VBox>
				<HBox Spacing="6"><Label Class="dim" Slot.VAlign="Center" MinWidth="60">Color</Label><TextInput Name="f.color" Width="96" Placeholder="#a78bfa" Slot.VAlign="Center" Tooltip="Any color: a swatch or a #hex"/><HBox Spacing="0" Slot.VAlign="Center">{}</HBox></HBox>
				<HBox Spacing="6"><Label Class="dim" Slot.VAlign="Center" MinWidth="60">Tone</Label>
					<Button Name="tone.serious" Style="Flat">serious</Button><Button Name="tone.normal" Style="Flat">normal</Button><Button Name="tone.animated" Style="Flat">animated</Button></HBox>
				<HBox Spacing="6"><Label Class="dim" Slot.VAlign="Center" MinWidth="60">Engine</Label>
					<ComboBox Name="f.engine" Width="240" Slot.VAlign="Center" Tooltip="The engine a session of this bot runs on"/>
					<Label Name="f.engine.note" Class="dim" FontSize="11" Slot.VAlign="Center" Slot.Fill="1" Wrap="true"/></HBox>
				<HBox Spacing="6"><Label Class="dim" Slot.VAlign="Center" MinWidth="60">Model</Label>
					<ComboBox Name="f.model" Width="240" Slot.VAlign="Center" Tooltip="The engine's models (as it lists them); Other... for an id of your own"/>
					<Button Name="f.model.refresh" Style="Flat" Slot.VAlign="Center" Tooltip="Ask the engine for its models again">↻</Button>
					<Label Name="f.model.state" Class="dim" FontSize="11" Slot.VAlign="Center" Slot.Fill="1" Wrap="true"/></HBox>
				<HBox Name="f.model.actions" Spacing="6" Visibility="Collapsed"><Label MinWidth="60"/>
					<Button Name="f.model.retry" Style="Flat" Tooltip="Ask the engine for its models again">Retry</Button>
					<Button Name="f.model.login" Style="Flat" Tooltip="Its sign-in, in a terminal">Open login</Button>
					<Button Name="f.model.agy" Style="Flat" Visibility="Collapsed" Tooltip="Google moved the Gemini CLI's individual accounts to Antigravity (agy)">Use Antigravity</Button></HBox>
				<HBox Name="f.model.custom.row" Spacing="6" Visibility="Collapsed"><Label Class="dim" Slot.VAlign="Center" MinWidth="60"></Label>
					<TextInput Name="f.model.custom" Width="240" Placeholder="the model's id (claude-opus-5-5, gpt-5-codex...)"/></HBox>
				<HBox Spacing="6"><Label Class="dim" Slot.VAlign="Center" MinWidth="60">Persona</Label>
					<ComboBox Name="f.persona" Width="240" Slot.VAlign="Center" Tooltip="Who it is on its engine: one of the engine's own agents, or this bot's definition carried in the first prompt"/>
					<Label Name="f.persona.note" Class="dim" FontSize="11" Slot.VAlign="Center" Slot.Fill="1" Wrap="true"/></HBox>
				<HBox Spacing="6"><Label Class="dim" Slot.VAlign="Center" MinWidth="60">Kept</Label>
					<Button Name="scope.personal" Style="Flat" Tooltip="Yours, in Odin's settings (every project)">personal</Button><Button Name="scope.project" Style="Flat" Tooltip="In the project ({}): everyone on the repository gets it">project</Button>
					<Label Name="f.kept.note" Class="dim" FontSize="11" Slot.VAlign="Center" Slot.Fill="1" Wrap="true"/></HBox>
				<HBox Spacing="8"><Label Class="dim" Slot.VAlign="Center" MinWidth="60">Tools</Label><Checkbox Name="t.all" Text="every tool"/>{}</HBox>
				<HBox Spacing="8" Slot.Padding="68,0,0,0">{}</HBox>
				<HBox Spacing="6"><Label Class="dim" Slot.VAlign="Center" MinWidth="60">Skills</Label>
					<TextInput Name="f.skills" Width="240" Slot.VAlign="Center" Placeholder="comma-separated: lint, deploy" Tooltip="The skills it relies on (comma-separated): checked against its engine's skills and named when it gets work"/>
					<Label Name="f.skills.note" Class="dim" FontSize="11" Slot.VAlign="Center" Slot.Fill="1" Wrap="true"/></HBox>
				<Label Class="dim">Instructions (how it works, what it never does, what it reports back)</Label>
				<Border Class="plate" Padding="2" Slot.Fill="1" MinHeight="160"><VBox Name="f.instructions" Slot.Fill="1"/></Border>
			</VBox>
			<VBox Spacing="8" Slot.Fill="2">
				<Border Class="plate" Padding="12"><VBox Spacing="6">
					<Image Name="f.preview" Width="96" Height="96" Slot.HAlign="Center"/>
					<Label Name="f.status" Slot.HAlign="Center">Revi</Label>
				</VBox></Border>
				<Label Class="section">CHECKS</Label>
				<Border Class="plate" Padding="8" Slot.Fill="1"><ScrollBox><VBox Name="f.lint" Spacing="4"/></ScrollBox></Border>
				<Button Name="f.draft" Tooltip="Write its role, what it is for, tools and instructions from the name and what you typed (a quick call to the default AI engine, its cheapest model)">Draft with AI</Button>
				<HBox Spacing="8"><Spacer Slot.Fill="1"/><Button Name="f.cancel" Style="Flat">Cancel</Button><Button Name="f.save" Style="Primary">Save</Button></HBox>
			</VBox>
		</HBox>)x",
		mascots, swatches, esc(team_.project_agents_label()), tools, tools2);
	form_ = Rwidget_create_from_xml(xml.c_str(), xml.size());
	if (form_ == R_INVALID_ID) return;
	Rwidget_add_child(form_modal_->content(), form_);
	Rslot_set_fill(form_, 1.0f);
	f_title_ = Rwidget_find(form_, "f.title");
	f_name_ = Rwidget_find(form_, "f.name");
	f_role_ = Rwidget_find(form_, "f.role");
	f_description_ = Rwidget_find(form_, "f.description");
	f_color_ = Rwidget_find(form_, "f.color");
	f_preview_ = Rwidget_find(form_, "f.preview");
	f_status_ = Rwidget_find(form_, "f.status");
	f_lint_ = Rwidget_find(form_, "f.lint");
	f_skills_ = Rwidget_find(form_, "f.skills");
	f_skills_note_ = Rwidget_find(form_, "f.skills.note");
	f_all_tools_ = Rwidget_find(form_, "t.all");
	for (Rid input : { f_name_, f_role_, f_description_, f_color_, f_skills_ }) Rtext_input_set_changed_callback(input, &TeamWindow::on_text, this);
	f_instructions_ = Rtext_editor_create(nullptr);
	Rtext_editor_set_line_numbers(f_instructions_, R_FALSE);
	Rtext_editor_set_word_wrap(f_instructions_, R_TRUE);
	Rwidget_add_child(Rwidget_find(form_, "f.instructions"), f_instructions_);
	Rslot_set_fill(f_instructions_, 1.0f);
	auto bind = [&](const std::string& name, int action, const std::string& value, std::vector<std::pair<std::string, Rid>>* group) {
		const Rid b = Rwidget_find(form_, name.c_str());
		if (b == R_INVALID_ID) return;
		form_bindings_.push_back({ this, action, value });
		Rbutton_set_clicked_callback(b, &TeamWindow::on_click, &form_bindings_.back());
		if (group) group->emplace_back(value, b);
	};
	for (const auto& m : team::mascots()) {
		bind(std::string("m.") + m.id, kMascot, m.id, &f_mascot_btns_);
		if (const Rid img = Rwidget_find(form_, std::format("m.{}.img", m.id).c_str()); img != R_INVALID_ID)
			Rimage_set_texture(img, team_.texture(m.id, m.body));
	}
	for (size_t i = 0; i < std::size(kSwatches); ++i) {
		bind(std::format("s.{}", i), kSwatch, kSwatches[i], nullptr);
		if (const Rid dot = Rwidget_find(form_, std::format("s.{}.dot", i).c_str()); dot != R_INVALID_ID)
			if (const auto c = team::parse_hex(kSwatches[i])) Rlabel_set_color(dot, c->r, c->g, c->b, 1.0f);
	}
	for (const char* tone : { "serious", "normal", "animated" }) bind(std::string("tone.") + tone, kTone, tone, &f_tone_btns_);
	bind("f.model.refresh", kModelRefresh, {}, nullptr);
	bind("f.model.retry", kModelRefresh, {}, nullptr);
	bind("f.model.login", kModelLogin, {}, nullptr);
	bind("f.model.agy", kUseAgy, {}, nullptr);
	f_engine_ = Rwidget_find(form_, "f.engine");
	f_engine_note_ = Rwidget_find(form_, "f.engine.note");
	f_model_ = Rwidget_find(form_, "f.model");
	f_model_state_ = Rwidget_find(form_, "f.model.state");
	f_model_custom_ = Rwidget_find(form_, "f.model.custom");
	if (f_model_custom_ != R_INVALID_ID) Rtext_input_set_changed_callback(f_model_custom_, &TeamWindow::on_text, this);
	// the Engine popup: the session's, then every engine of the registry
	f_engine_ids_ = { "" };
	if (f_engine_ != R_INVALID_ID) {
		Rcombo_box_add_item(f_engine_, "Session's engine");
		for (const auto& e : engine::Registry::get().all()) {
			f_engine_ids_.push_back(e->id());
			Rcombo_box_add_item(f_engine_, (e->available() ? e->name() : e->name() + "  (not installed)").c_str());
		}
		Rcombo_box_set_changed_callback(f_engine_, [](Rid, int index, void* user_data) {
			auto* self = static_cast<TeamWindow*>(user_data);
			if (index < 0 || static_cast<size_t>(index) >= self->f_engine_ids_.size()) return;
			const std::string engine = self->f_engine_ids_[static_cast<size_t>(index)];
			std::weak_ptr<bool> alive = self->alive_;
			post_ui([self, alive, engine] {
				if (const auto a = alive.lock(); a && *a) self->select_engine(engine);
			});
		}, this);
	}
	if (f_model_ != R_INVALID_ID)
		Rcombo_box_set_changed_callback(f_model_, [](Rid, int index, void* user_data) {
			auto* self = static_cast<TeamWindow*>(user_data);
			std::weak_ptr<bool> alive = self->alive_;
			post_ui([self, alive, index] {
				if (const auto a = alive.lock(); a && *a) self->select_model(index);
			});
		}, this);
	// the engines' models as they come (the form's popup filled again when its engine's changed)
	if (!models_listening_) {
		models_listening_ = true;
		app_.flows().on_models([this, alive = std::weak_ptr<bool>(alive_)](const std::string& engine) {
			const auto a = alive.lock();
			if (!a || !*a || !form_modal_ || !form_modal_->visible()) return;
			const std::string mine = editing_.engine.empty() ? engine::Registry::get().default_id() : editing_.engine;
			if (engine == mine) fill_model_popup();
		});
	}
	engine::Detector::get().ensure(engine::Registry::get().profiles(), [this, alive = std::weak_ptr<bool>(alive_)] {
		if (const auto a = alive.lock(); a && *a && form_modal_ && form_modal_->visible()) fill_model_popup();
	});
	for (const char* scope : { "personal", "project" }) bind(std::string("scope.") + scope, kScope, scope, &f_scope_btns_);
	bind("f.ro.open", kOpenFile, {}, nullptr);
	f_ro_ = Rwidget_find(form_, "f.ro");
	f_ro_note_ = Rwidget_find(form_, "f.ro.note");
	f_persona_ = Rwidget_find(form_, "f.persona");
	f_persona_note_ = Rwidget_find(form_, "f.persona.note");
	if (f_persona_ != R_INVALID_ID)
		Rcombo_box_set_changed_callback(f_persona_, [](Rid, int index, void* user_data) {
			auto* self = static_cast<TeamWindow*>(user_data);
			std::weak_ptr<bool> alive = self->alive_;
			post_ui([self, alive, index] {
				if (const auto a = alive.lock(); a && *a) self->select_persona(index);
			});
		}, this);
	for (const char* t : kTools) f_tools_.emplace_back(t, Rwidget_find(form_, std::format("t.{}", t).c_str()));
	auto refresh = [](Rid, int, void* user_data) { static_cast<TeamWindow*>(user_data)->update_preview(); };
	Rcheckbox_set_changed_callback(f_all_tools_, refresh, this);
	for (auto& [name, box] : f_tools_) Rcheckbox_set_changed_callback(box, refresh, this);
	bind("f.save", kSave, {}, nullptr);
	bind("f.cancel", kCancel, {}, nullptr);
	bind("f.draft", kDraft, {}, nullptr);
}

void TeamWindow::edit_new(const team::Teammate* from) {
	build_form();
	if (!form_modal_) return;
	team::Teammate t;
	if (from) {
		t = *from;
		t.name = from->name + " 2";
		t.id.clear();
		t.file.clear();
		t.orchestrator = false;
		t.scope = team::Scope::Personal;
	} else {
		t.mascot = "cat";
		t.color = "#818cf8";
		t.emoji = "\xE2\x9C\xA8";
		t.tools = { "Read", "Grep", "Glob" };
		t.scope = team::Scope::Personal;
	}
	editing_existing_ = false;
	fill_form(t);
	set_text(f_title_, from ? std::format("NEW BOT \xC2\xB7 A COPY OF {}", from->name) : std::string("NEW BOT"));
	if (form_modal_) form_modal_->set_title(from ? "Duplicate bot" : "New bot");
	form_modal_->open();
	Rwidget_focus(f_name_);
}

void TeamWindow::edit(const std::string& id) {
	const team::Teammate* t = team_.find(id);
	if (!t) return;
	build_form();
	if (!form_modal_) return;
	editing_existing_ = true;
	fill_form(*t);
	set_text(f_title_, std::format("{} \xC2\xB7 {}", t->name, t->scope == team::Scope::BuiltIn ? "comes with Odin" : t->scope == team::Scope::Personal ? "your Odin bot"
		: t->scope == team::Scope::User ? std::format("your {} agent", team_.config_engine_name()) : t->scope == team::Scope::Plugin ? "from a plugin" : "this project's"));
	form_modal_->set_title("Edit bot");
	form_modal_->open();
}

void TeamWindow::fill_form(const team::Teammate& t) {
	editing_ = t;
	Rtext_input_set_text(f_name_, t.name.c_str());
	Rtext_input_set_text(f_role_, t.role.c_str());
	Rtext_input_set_text(f_description_, t.description.c_str());
	Rtext_input_set_text(f_color_, t.color.c_str());
	Rtext_editor_set_text(f_instructions_, t.instructions.c_str());
	Rcheckbox_set_checked(f_all_tools_, t.tools.empty() ? R_TRUE : R_FALSE);
	for (auto& [name, box] : f_tools_)
		Rcheckbox_set_checked(box, std::find(t.tools.begin(), t.tools.end(), name) != t.tools.end() ? R_TRUE : R_FALSE);
	std::string skills;
	for (const auto& skill : t.skills) skills += (skills.empty() ? "" : ", ") + skill;
	Rtext_input_set_text(f_skills_, skills.c_str());
	// its engine and model, preselected (an engine the registry does not know: listed by its id)
	asked_engines_.clear();
	f_model_other_ = false;
	if (f_engine_ != R_INVALID_ID) {
		auto at = std::find(f_engine_ids_.begin(), f_engine_ids_.end(), t.engine);
		if (at == f_engine_ids_.end()) {
			f_engine_ids_.push_back(t.engine);
			Rcombo_box_add_item(f_engine_, (t.engine + "  (unknown engine)").c_str());
			at = f_engine_ids_.end() - 1;
		}
		Rcombo_box_set_selected(f_engine_, static_cast<int>(at - f_engine_ids_.begin()));
	}
	if (f_model_custom_ != R_INVALID_ID) Rtext_input_set_text(f_model_custom_, t.model.c_str());
	const bool own = team_.owns_file(t) || !editing_existing_;
	set_text(f_engine_note_, own ? std::string("saved in its file") : std::string("kept by Odin: its own file stays as it is"));
	set_form_readonly(!own);
	select_engine(t.engine);
	update_preview();
}

// "~/.claude/agents/impl.md" (the home folder as ~)
static std::string home_relative(const fs::path& file) {
	const std::string home = files::generic(files::home()), path = files::generic(file);
	return !home.empty() && path.starts_with(home + "/") ? "~" + path.substr(home.size()) : path;
}

void TeamWindow::set_form_readonly(bool readonly) {
	f_readonly_ = readonly;
	const team::Teammate& t = editing_;
	if (readonly) {
		std::string note;
		if (t.scope == team::Scope::Plugin)
			note = std::format("Comes with the {} plugin ({}). Its name, role, what it is for, tools and instructions are the plugin's: "
							   "Duplicate it to change them. Here: its look, engine, model and persona, kept by Odin.",
				t.plugin, home_relative(t.file));
		else
			note = std::format("Defined in {}. Its name, role, what it is for, tools and instructions are read from that file: Odin never "
							   "changes it on its own (Open file to edit it). Here: its look, engine, model and persona, kept by Odin.",
				home_relative(t.file));
		set_text(f_ro_note_, note);
	}
	set_visible(f_ro_, readonly);
	set_visible(Rwidget_find(form_, "f.ro.open"), readonly && !t.file.empty());
	for (Rid input : { f_name_, f_role_, f_description_, f_skills_ }) {
		Rtext_input_set_read_only(input, readonly ? R_TRUE : R_FALSE);
		Rwidget_set_opacity(input, readonly ? 0.55f : 1.0f);
	}
	Rtext_editor_set_read_only(f_instructions_, readonly ? R_TRUE : R_FALSE);
	Rwidget_set_opacity(f_instructions_, readonly ? 0.55f : 1.0f);
	Rwidget_set_enabled(f_all_tools_, readonly ? R_FALSE : R_TRUE);
	for (auto& [name, box] : f_tools_) Rwidget_set_enabled(box, readonly ? R_FALSE : R_TRUE);
	for (auto& [value, button] : f_scope_btns_) Rwidget_set_enabled(button, readonly ? R_FALSE : R_TRUE);
	Rwidget_set_enabled(Rwidget_find(form_, "f.draft"), readonly ? R_FALSE : R_TRUE);
	// where it is kept: a new one's choice; an agent the editor did not make stays where it is
	std::string kept;
	if (readonly) {
		// its own folder, as the engine names it ("~/.claude/agents", ".agents/agents")
		const std::string folder = t.file.empty() ? std::string() : files::generic(t.file.parent_path().parent_path().filename() / t.file.parent_path().filename());
		const std::string user_dir = team_.user_agents_label(), project_dir = team_.project_agents_label();
		kept = t.scope == team::Scope::Plugin ? std::string("in its plugin")
			: t.scope == team::Scope::User    ? "yours, in " + (user_dir.empty() ? "~/" + folder : user_dir)
											  : "the project's " + (folder.empty() ? project_dir : folder);
	}
	else if (editing_existing_ && t.scope == team::Scope::BuiltIn) kept = "comes with Odin: your changes are kept in Odin's settings";
	set_text(Rwidget_find(form_, "f.kept.note"), kept);
}

void TeamWindow::fill_persona_popup() {
	if (f_persona_ == R_INVALID_ID) return;
	const std::string engine = editing_.engine.empty() ? engine::Registry::get().default_id() : editing_.engine;
	const std::string name = engine::Registry::get().short_name(engine);
	f_persona_values_.clear();
	Rcombo_box_clear_items(f_persona_);
	auto add = [&](const std::string& label, const std::string& value) {
		Rcombo_box_add_item(f_persona_, label.c_str());
		f_persona_values_.push_back(value);
	};
	if (engine == "claude") {
		add("Auto (itself, --agent)", "");
	} else {
		add("Auto", "");
		add("Carry its definition", "carry");
	}
	for (const team::NativeAgent& a : team_.native_agents(engine)) {
		if (engine == "claude" && a.name == editing_.id) continue; // itself: Auto
		add(std::format("{} agent: {}", name, a.name), "native:" + a.name);
	}
	// chosen earlier, gone now (or another engine's): kept as it is, said so
	const auto at = std::find(f_persona_values_.begin(), f_persona_values_.end(), editing_.persona);
	if (at == f_persona_values_.end()) {
		const team::PersonaSetting s = team::parse_persona(editing_.persona);
		add(std::format("{} agent: {}  (not found)", name, s.native), editing_.persona);
	}
	Rcombo_box_set_selected(f_persona_, static_cast<int>(std::find(f_persona_values_.begin(), f_persona_values_.end(), editing_.persona) - f_persona_values_.begin()));
	// what a session of it gets there, now
	const team::PersonaPlan plan = team_.persona_plan(read_form(), engine);
	std::string note = "\xE2\x86\x92 " + plan.label;
	if (!plan.note.empty()) note += " \xC2\xB7 " + plan.note;
	if (!engine::runs_native_agents(engine::setup_of(engine)->profile())) note += std::format(" ({} has no agents of its own)", name);
	set_text(f_persona_note_, note);
}

void TeamWindow::select_persona(int index) {
	if (index < 0 || static_cast<size_t>(index) >= f_persona_values_.size()) return;
	editing_.persona = f_persona_values_[static_cast<size_t>(index)];
	fill_persona_popup();
}

team::Teammate TeamWindow::read_form() const {
	team::Teammate t = editing_;
	auto text = [](Rid input) {
		const char* s = Rtext_input_get_text(input);
		return std::string(s ? s : "");
	};
	t.name = text(f_name_);
	t.role = text(f_role_);
	t.description = text(f_description_);
	if (f_model_other_ && f_model_custom_ != R_INVALID_ID) {
		t.model = text(f_model_custom_);
		while (!t.model.empty() && std::isspace(static_cast<unsigned char>(t.model.back()))) t.model.pop_back();
		while (!t.model.empty() && std::isspace(static_cast<unsigned char>(t.model.front()))) t.model.erase(0, 1);
	}
	const std::string color = text(f_color_);
	if (team::parse_hex(color)) t.color = color;
	const char* body = Rtext_editor_get_text(f_instructions_);
	t.instructions = body ? body : "";
	t.tools.clear();
	if (!Rcheckbox_is_checked(f_all_tools_))
		for (const auto& [name, box] : f_tools_) {
			if (Rcheckbox_is_checked(box)) t.tools.push_back(name);
		}
	t.skills.clear();
	std::string word;
	for (const char c : text(f_skills_) + ",") {
		if (c != ',') {
			word += c;
			continue;
		}
		while (!word.empty() && std::isspace(static_cast<unsigned char>(word.back()))) word.pop_back();
		while (!word.empty() && std::isspace(static_cast<unsigned char>(word.front()))) word.erase(0, 1);
		if (!word.empty() && std::find(t.skills.begin(), t.skills.end(), word) == t.skills.end()) t.skills.push_back(word);
		word.clear();
	}
	if (!editing_existing_ || t.id.empty()) t.id = team::make_id(t.name);
	return t;
}

void TeamWindow::update_preview() {
	if (form_ == R_INVALID_ID) return;
	const team::Teammate t = read_form();
	// a color being typed (#f, #f0...) is no color yet: the preview waits for a complete one
	const bool complete = (t.color.size() == 4 || t.color.size() == 7) && t.color[0] == '#' &&
		std::all_of(t.color.begin() + 1, t.color.end(), [](unsigned char c) { return std::isxdigit(c) != 0; });
	if (complete) Rimage_set_texture(f_preview_, team_.texture(t.mascot, t.color));
	set_text(f_status_, std::format("{} \xC2\xB7 {}", t.name.empty() ? std::string("?") : t.name, t.role.empty() ? std::string("its job") : t.role));
	auto mark = [](const std::vector<std::pair<std::string, Rid>>& group, const std::string& on) {
		for (const auto& [value, button] : group) set_class(button, "active", value == on);
	};
	mark(f_tone_btns_, std::string(team::tone_key(t.tone)));
	mark(f_scope_btns_, f_readonly_ ? "" : t.scope == team::Scope::Project ? "project" : "personal");
	mark(f_mascot_btns_, t.mascot);
	// its skills against its engine's: a missing one is a warning, never an error
	{
		const std::string engine = team_.skills_engine(t);
		const team::EngineSkills* on = team::skills_of(team_.engine_skills(), engine);
		const std::vector<std::string> missing = team::missing_skills(t, on);
		std::string note;
		if (!missing.empty()) {
			for (const auto& m : missing) note += (note.empty() ? "" : ", ") + m;
			note = std::format("\xE2\x9A\xA0 not on {}: {} (it is told to do that part another way)", on->name, note);
		} else if (!t.skills.empty()) {
			note = on ? std::format("all on {}", on->name) : std::format("{}'s skills are not read yet", engine::Registry::get().short_name(engine));
		}
		set_text(f_skills_note_, note);
	}
	// the lint: good practices, as the definition is written
	Rwidget_clear_children(f_lint_);
	const auto issues = team::lint(t);
	if (issues.empty()) {
		const std::string ok = R"(<Label Class="t-emerald" Wrap="true">✓ Looks good: one job, a clear description, its own tools.</Label>)";
		if (const Rid l = Rwidget_create_from_xml(ok.c_str(), ok.size()); l != R_INVALID_ID) Rwidget_add_child(f_lint_, l);
	}
	for (const auto& issue : issues) {
		const std::string xml = std::format(R"x(<Label Class="{}" Wrap="true">{} {}</Label>)x", issue.serious ? "t-red" : "t-amber",
			issue.serious ? "\xE2\x9C\x95" : "\xE2\x9A\xA0", esc(issue.message));
		if (const Rid l = Rwidget_create_from_xml(xml.c_str(), xml.size()); l != R_INVALID_ID) Rwidget_add_child(f_lint_, l);
	}
}

void TeamWindow::save_form() {
	team::Teammate t = read_form();
	const team::Teammate* found = editing_existing_ ? team_.find(t.id) : nullptr;
	const team::Teammate before = found ? *found : team::Teammate{};
	// an agent the editor did not make: its definition is its file's (read-only here); its look, engine,
	// model and persona are Odin's (looks.json), never written into that file
	const bool readonly = found && !team_.owns_file(before);
	if (!readonly) {
		if (t.name.empty()) {
			app_.status("Bot: give it a name first.");
			Rwidget_focus(f_name_);
			return;
		}
		const auto issues = team::lint(t);
		if (std::any_of(issues.begin(), issues.end(), [](const team::Lint& l) { return l.serious; })) {
			app_.status("Bot: fix the checks in red first (CHECKS, on the right).");
			return;
		}
	}
	if (!editing_existing_) {
		// a new one never takes another's name (revi, revi-2, revi-3...)
		const std::string base = t.id;
		for (int n = 2; team_.find(t.id); ++n) t.id = std::format("{}-{}", base, n);
	}
	if (t.emoji.empty()) t.emoji = "\xE2\x9C\xA8";
	std::string error;
	if (!team_.save(t, error, !readonly)) {
		app_.status("Bot: {}", error);
		return;
	}
	if (readonly && (before.engine != t.engine || before.model != t.model) && !team_.set_engine_model(t.id, t.engine, t.model, error)) {
		app_.status("Bot: {}", error);
		return;
	}
	if (editing_existing_) app_.status("{} is saved.", t.name);
	else app_.status("{} is on the team.", t.name);
	if (form_modal_) form_modal_->close();
}

// a first definition from the name, role and purpose: a short call to the default engine's cheapest model
void TeamWindow::draft_with_ai() {
	const team::Teammate t = read_form();
	if (t.name.empty() && t.role.empty() && t.description.empty()) {
		app_.status("Bot: write a name, a role or what it is for first (Draft with AI starts from them).");
		return;
	}
	engine::QuickRequest request;
	request.prompt = std::format(
		"Write a subagent definition for an AI coding agent: a bot named \"{}\" whose job is \"{}\" ({}). One responsibility only. "
		"Reply with JSON only, no prose: {{\"role\": \"2-4 words\", \"description\": \"when to delegate to it, 1-2 sentences\", "
		"\"tools\": [least-privilege subset of Read, Grep, Glob, Edit, Write, Bash, WebFetch, WebSearch], \"instructions\": \"its system "
		"prompt: how it works step by step, what it must never do, what it reports back\"}}",
		t.name, t.role, t.description);
	request.tier = engine::Tier::Cheap;
	std::weak_ptr<bool> alive = alive_;
	const engine::QuickCommand command = engine::quick_prompt_async({}, request, files::config_dir() / "cache" / "bot-draft", [this, alive](engine::QuickResult r) {
			const auto a = alive.lock();
			if (!a || !*a) return;
			if (const Rid b = Rwidget_find(form_, "f.draft"); b != R_INVALID_ID) {
				Rbutton_set_text(b, "Draft with AI");
				Rwidget_set_enabled(b, f_readonly_ ? R_FALSE : R_TRUE);
			}
			const size_t open = r.text.find('{'), close = r.text.rfind('}');
			const auto json = open != std::string::npos && close > open ? Json::parse(std::string_view(r.text).substr(open, close - open + 1)) : std::nullopt;
			if (!json || !json->is_object()) {
				app_.status("Bot: {}'s draft could not be read{}. Try again, or write it yourself.", r.name,
					r.started ? std::string() : std::format(" (is {} installed and signed in?)", r.name));
				return;
			}
			if (!(*json)["role"].as_string().empty()) Rtext_input_set_text(f_role_, (*json)["role"].as_string().c_str());
			if (!(*json)["description"].as_string().empty()) Rtext_input_set_text(f_description_, (*json)["description"].as_string().c_str());
			if (!(*json)["instructions"].as_string().empty()) Rtext_editor_set_text(f_instructions_, (*json)["instructions"].as_string().c_str());
			if ((*json)["tools"].is_array()) {
				Rcheckbox_set_checked(f_all_tools_, R_FALSE);
				for (auto& [name, box] : f_tools_) {
					bool on = false;
					for (const auto& item : (*json)["tools"].items()) on = on || item.as_string() == name;
					Rcheckbox_set_checked(box, on ? R_TRUE : R_FALSE);
				}
			}
			update_preview();
			app_.status("Bot: drafted. Read it, change what you want, then Save.");
		});
	if (!command.error.empty()) {
		app_.status("Bot: {}", command.error);
		return;
	}
	app_.status("Bot: drafting with {}\xE2\x80\xA6", command.name);
	if (const Rid b = Rwidget_find(form_, "f.draft"); b != R_INVALID_ID) {
		Rbutton_set_text(b, "Drafting\xE2\x80\xA6");
		Rwidget_set_enabled(b, R_FALSE);
	}
}

} // namespace ed


namespace ed {

// ---- the engine and the model ----

std::vector<team::ModelEntry> TeamWindow::model_entries_of(const std::string& engine) {
	const std::string id = engine.empty() ? engine::Registry::get().default_id() : engine;
	std::vector<team::EngineModel> listed;
	for (const auto& m : app_.flows().models_of(id)) listed.push_back({ m.value, m.label, m.resolved });
	const engine::EngineProfile* profile = engine::Registry::get().engine(id).profile_of();
	return profile ? team::model_entries(id, listed, profile->models, profile->model_aliases) : team::model_entries(id, listed);
}

std::string TeamWindow::run_badge(const team::Teammate& t) {
	const std::string engine = t.engine.empty() ? std::string("Session's engine") : engine::Registry::get().engine(t.engine).name();
	return engine + " \xC2\xB7 " + team::model_display(model_entries_of(t.engine), t.model);
}

void TeamWindow::fill_model_popup() {
	if (f_model_ == R_INVALID_ID) return;
	const std::string engine = editing_.engine.empty() ? engine::Registry::get().default_id() : editing_.engine;
	const std::string name = engine::Registry::get().engine(engine).name();
	f_model_entries_ = model_entries_of(engine);
	Rcombo_box_clear_items(f_model_);
	for (const auto& e : f_model_entries_) Rcombo_box_add_item(f_model_, e.label.c_str());
	Rcombo_box_add_item(f_model_, "Other\xE2\x80\xA6");
	const int at = team::model_index(f_model_entries_, editing_.model);
	if (at < 0 && !editing_.model.empty()) f_model_other_ = true; // an id of the user's own
	if (f_model_other_) {
		Rcombo_box_set_selected(f_model_, static_cast<int>(f_model_entries_.size()));
	} else {
		Rcombo_box_set_selected(f_model_, std::max(at, 0));
	}
	set_visible(Rwidget_find(form_, "f.model.custom.row"), f_model_other_);
	// where the list stands: asked now, could not be asked, as the engine listed it
	const FlowCenter::ModelsState st = app_.flows().models_state(engine);
	const bool listed = !app_.flows().models_of(engine).empty();
	std::string state;
	if (st.loading) state = std::format("Asking {} for its models\xE2\x80\xA6", name);
	else if (!st.error.empty()) state = st.error;
	else if (listed) state = std::format("{} models from {}", f_model_entries_.size() - 1, name);
	else state = std::format("{} has not listed its models yet (\xE2\x86\xBB asks it)", name);
	set_text(f_model_state_, state);
	set_class(f_model_state_, "t-red", !st.loading && !st.error.empty());
	// could not list them: retry, its sign-in; the legacy Gemini CLI: Antigravity instead
	const engine::EngineProfile* profile = engine::Registry::get().engine(engine).profile_of();
	const bool legacy = profile && !profile->legacy.empty();
	set_visible(Rwidget_find(form_, "f.model.actions"), (!st.loading && !st.error.empty()) || legacy);
	set_visible(Rwidget_find(form_, "f.model.agy"), legacy && engine::Registry::get().engine("agy").id() == "agy");
	if (legacy && st.error.empty() && !st.loading) set_text(f_model_state_, state + " \xC2\xB7 " + profile->legacy);
}

void TeamWindow::select_engine(const std::string& engine) {
	const std::string before = editing_.engine;
	editing_.engine = engine;
	const std::string id = engine.empty() ? engine::Registry::get().default_id() : engine;
	// another engine: a model of the old one's list is not one of its own (an id typed in Other… stays)
	if (before != engine && !f_model_other_ && team::model_index(model_entries_of(id), editing_.model) < 0) editing_.model.clear();
	// the list from the cache now; the engine asked again in the background (once per form)
	if (asked_engines_.insert(id).second) app_.flows().models_of(id, true);
	fill_model_popup();
	// a native agent of the old engine is none of the new one's: back to Auto
	if (before != engine && editing_.persona.starts_with("native:")) editing_.persona.clear();
	fill_persona_popup();
	update_preview();
}

void TeamWindow::select_model(int index) {
	if (index < 0) return;
	if (static_cast<size_t>(index) >= f_model_entries_.size()) {
		// Other…: the id typed in the field below
		f_model_other_ = true;
		if (f_model_custom_ != R_INVALID_ID) {
			const char* text = Rtext_input_get_text(f_model_custom_);
			if (!text || !*text) Rtext_input_set_text(f_model_custom_, editing_.model.c_str());
		}
		set_visible(Rwidget_find(form_, "f.model.custom.row"), true);
		if (f_model_custom_ != R_INVALID_ID) Rwidget_focus(f_model_custom_);
	} else {
		f_model_other_ = false;
		editing_.model = f_model_entries_[static_cast<size_t>(index)].value;
		set_visible(Rwidget_find(form_, "f.model.custom.row"), false);
	}
	update_preview();
}

std::string TeamWindow::short_badge(const std::string& engine, const std::string& model) {
	const std::string id = engine.empty() ? engine::Registry::get().default_id() : engine;
	const std::string m = model.empty() ? std::string("default") : team::model_display(model_entries_of(id), model);
	return engine::Registry::get().short_name(id) + " \xC2\xB7 " + m;
}

// ---- the popups (a card's engine · model, a stage's, the agents a stage can add) ----

Rid TeamWindow::menu_begin(std::function<void(const std::string&)> pick) {
	if (menu_ != R_INVALID_ID && Rwidget_is_valid(menu_)) Rwidget_destroy(menu_);
	menu_ = Rwidget_create(R_WIDGET_MENU);
	menu_values_.clear();
	menu_pick_ = std::move(pick);
	return menu_;
}

Rid TeamWindow::menu_add(Rid parent, const std::string& label, const std::string& value, bool checkable, bool checked) {
	const Rid item = Rmenu_add_item(parent, label.c_str());
	if (checkable) {
		Rmenu_item_set_checkable(item, R_TRUE);
		Rmenu_item_set_checked(item, checked ? R_TRUE : R_FALSE);
	}
	menu_values_.push_back(value);
	Rwidget_set_user_handle(item, reinterpret_cast<void*>(static_cast<uintptr_t>(menu_values_.size())));
	Rmenu_item_set_clicked_callback(item, [](Rid it, void* ud) {
		auto* self = static_cast<TeamWindow*>(ud);
		const size_t i = reinterpret_cast<uintptr_t>(Rwidget_get_user_handle(it));
		if (i == 0 || i > self->menu_values_.size()) return;
		const std::string v = self->menu_values_[i - 1];
		auto pick = self->menu_pick_;
		std::weak_ptr<bool> alive = self->alive_;
		post_ui([alive, pick, v] {
			const auto a = alive.lock();
			if (a && *a && pick) pick(v);
		});
	}, this);
	return item;
}

// every engine a submenu of its models ("<engine>\n<model>" the value); `session`: the session's engine first
void TeamWindow::menu_engines(Rid parent, const std::string& engine, const std::string& model, bool session, bool other) {
	std::vector<std::pair<std::string, std::string>> engines;
	if (session) engines.emplace_back("", "Session's engine");
	for (const auto& e : engine::Registry::get().all()) engines.emplace_back(e->id(), e->available() ? e->name() : e->name() + "  (not installed)");
	for (const auto& [id, title] : engines) {
		const bool current = id == engine;
		const Rid sub = Rmenu_add_menu(parent, (current ? title + "  \xE2\x9C\x93" : title).c_str());
		const auto entries = model_entries_of(id);
		const int at = current ? team::model_index(entries, model) : -2;
		for (size_t i = 0; i < entries.size(); ++i) menu_add(sub, entries[i].label, id + "\n" + entries[i].value, true, current && at == static_cast<int>(i));
		// no list of its own yet: say why (being asked, not logged in, not installed) instead of a bare Default
		const std::string eid = id.empty() ? engine::Registry::get().default_id() : id;
		if (!id.empty() && app_.flows().models_of(eid).empty()) {
			const FlowCenter::ModelsState st = app_.flows().models_state(eid);
			const std::string name = engine::Registry::get().engine(eid).name();
			const std::string why = st.loading ? std::format("Asking {} for its models\xE2\x80\xA6 (open again in a moment)", name)
				: !st.error.empty() ? st.error
				: std::format("{} has not listed its models yet", name);
			const Rid note = Rmenu_add_item(sub, why.c_str());
			Rwidget_set_enabled(note, R_FALSE);
		}
		if (current && at == -1) menu_add(sub, model, id + "\n" + model, true, true); // an id of the user's own
		if (other) {
			Rmenu_add_separator(sub);
			menu_add(sub, "Other\xE2\x80\xA6 (Edit)", "edit", false, false);
		}
	}
	// every installed engine without a list yet is asked in the background (once while the window is
	// open): its submenu has its models the next time the menu opens
	const std::string current = engine.empty() ? engine::Registry::get().default_id() : engine;
	if (app_.flows().models_of(current).empty()) app_.flows().models_of(current, true);
	for (const auto& e : engine::Registry::get().all()) {
		if (!e->available() || !app_.flows().models_of(e->id()).empty()) continue;
		if (asked_engines_.insert(e->id()).second) app_.flows().models_of(e->id(), true);
	}
}

void TeamWindow::menu_open(Rid anchor) {
	float x = 0, y = 0, w = 0, h = 0;
	if (anchor != R_INVALID_ID && Rwidget_is_valid(anchor)) {
		Rwidget_get_rect(anchor, &x, &y, &w, &h);
		Rmenu_open(menu_, app_.window(), x, y + h + 2.0f);
	} else {
		Rwindow_get_mouse_position(app_.window(), &x, &y);
		Rmenu_open(menu_, app_.window(), x, y + 4.0f);
	}
}

// a teammate's engine · model popup (its card, its row in the Workflow form): the session's engine and
// every engine, each a submenu of its models
void TeamWindow::card_menu(const std::string& id, Rid anchor) {
	const team::Teammate* t = team_.find(id);
	if (!t) return;
	const bool own = team_.owns_file(*t);
	const Rid menu = menu_begin([this, who = t->id](const std::string& v) {
		if (v == "edit") {
			edit(who);
			return;
		}
		std::string engine, model, error;
		if (v != "reset") {
			const size_t nl = v.find('\n');
			engine = v.substr(0, nl);
			model = nl == std::string::npos ? std::string() : v.substr(nl + 1);
		}
		if (!team_.set_engine_model(who, engine, model, error)) {
			app_.status("Team: {}", error);
		} else if (const team::Teammate* now = team_.find(who)) {
			app_.status("Team: {} runs on {}{}", now->name, run_badge(*now), team_.owns_file(*now) ? "" : " (an override for Odin; its own file is unchanged)");
		}
		fill_roster();
	});
	if (!own) {
		const Rid note = Rmenu_add_item(menu, "An override for Odin (its own file stays as it is)");
		Rwidget_set_enabled(note, R_FALSE);
		Rmenu_add_separator(menu);
	}
	menu_engines(menu, t->engine, t->model, true, true);
	if (!own && team_.overridden(id)) {
		Rmenu_add_separator(menu);
		menu_add(menu, "Use its own file's (remove Odin's override)", "reset", false, false);
	}
	if (anchor == R_INVALID_ID) {
		const auto run = card_runs_.find(id);
		if (run != card_runs_.end()) anchor = run->second;
	}
	menu_open(anchor);
}

// ---- tests and screenshots (EDITOR_RUN "team:...") ----
void TeamWindow::test(const std::string& command) {
	auto click = [&](Rid w) {
		if (w == R_INVALID_ID) return;
		float x = 0, y = 0, width = 0, height = 0;
		Rwidget_get_rect(w, &x, &y, &width, &height);
		// the pointer over it; "down,up" in EDITOR_RUN then clicks it (a frame between them)
		Rwindow_inject_mouse_move(app_.window(), x + width / 2, y + height / 2);
	};
	if (command == "open") open();
	else if (command == "new") edit_new();
	else if (command.starts_with("edit:")) edit(command.substr(5));
	else if (command.starts_with("engine:")) {
		const std::string id = command.substr(7) == "session" ? std::string() : command.substr(7);
		const auto at = std::find(f_engine_ids_.begin(), f_engine_ids_.end(), id);
		if (at != f_engine_ids_.end() && f_engine_ != R_INVALID_ID) Rcombo_box_set_selected(f_engine_, static_cast<int>(at - f_engine_ids_.begin()));
		select_engine(id);
	} else if (command.starts_with("model:")) {
		const std::string v = command.substr(6);
		int at = v == "other" ? static_cast<int>(f_model_entries_.size()) : team::model_index(f_model_entries_, v == "default" ? std::string() : v);
		if (at >= 0 && f_model_ != R_INVALID_ID) Rcombo_box_set_selected(f_model_, at);
		select_model(at);
	} else if (command == "modelpopup") click(f_model_);
	else if (command == "enginepopup") click(f_engine_);
	else if (command.starts_with("card:")) card_menu(command.substr(5));
	else if (command.starts_with("run:")) {
		// run:<id>:<engine>:<model> (what a pick in its engine · model popup does)
		const std::string rest = command.substr(4);
		const size_t a = rest.find(':'), b = rest.find(':', a + 1);
		std::string error;
		if (a != std::string::npos) team_.set_engine_model(rest.substr(0, a), rest.substr(a + 1, b == std::string::npos ? std::string::npos : b - a - 1), b == std::string::npos ? std::string() : rest.substr(b + 1), error);
	}
	else if (command.starts_with("persona:")) {
		// persona:<value> ("auto", "carry", "native:<name>"): what a pick in the form's Persona popup does
		const std::string v = command.substr(8) == "auto" ? std::string() : command.substr(8);
		const auto at = std::find(f_persona_values_.begin(), f_persona_values_.end(), v);
		if (at != f_persona_values_.end()) {
			Rcombo_box_set_selected(f_persona_, static_cast<int>(at - f_persona_values_.begin()));
			select_persona(static_cast<int>(at - f_persona_values_.begin()));
		}
	} else if (command == "personapopup") click(f_persona_);
	else if (command == "save") save_form();
	else if (command == "review") team_.review_workflow(true);
	else if (command == "profile") show_profile();
	else if (command.starts_with("filter:")) { // the roster's filter (screenshots)
		filter_text_ = command.substr(7);
		Rtext_input_set_text(filter_, filter_text_.c_str());
		fill_roster();
	}
	else if (command == "dump") {
		const team::Teammate t = form_ != R_INVALID_ID ? read_form() : team::Teammate{};
		std::string entries;
		for (const auto& e : f_model_entries_) entries += (entries.empty() ? "" : "|") + e.value + "=" + e.label;
		const char* state = f_model_state_ != R_INVALID_ID ? Rlabel_get_text(f_model_state_) : nullptr;
		std::fprintf(stderr, "[team] form id=%s engine=%s model=%s other=%d entries=%s state=%s persona=%s readonly=%d\n", t.id.c_str(), t.engine.c_str(), t.model.c_str(),
			f_model_other_ ? 1 : 0, entries.c_str(), state ? state : "", t.persona.c_str(), f_readonly_ ? 1 : 0);
		for (const auto& v : f_persona_values_) std::fprintf(stderr, "[team] persona item %s\n", v.c_str());
		if (f_persona_note_ != R_INVALID_ID) std::fprintf(stderr, "[team] persona note %s\n", Rlabel_get_text(f_persona_note_));
		for (const auto& m : team_.members()) {
			std::fprintf(stderr, "[team] member %s engine=%s model=%s own=%d override=%d badge=%s\n", m.id.c_str(), m.engine.c_str(), m.model.c_str(),
				team_.owns_file(m) ? 1 : 0, team_.overridden(m.id) ? 1 : 0, run_badge(m).c_str());
		}
	}
}

} // namespace ed

namespace ed {

namespace {

// the profile as JSON a person reads (two spaces; short arrays of words on one line)
void pretty(const Json& j, std::string& out, int depth) {
	const std::string pad(static_cast<size_t>(depth + 1) * 2, ' '), end(static_cast<size_t>(depth) * 2, ' ');
	if (j.is_object() && j.size() > 0) {
		out += "{\n";
		size_t i = 0;
		for (const auto& [key, value] : j.members()) {
			out += pad;
			append_quoted(out, key);
			out += ": ";
			pretty(value, out, depth + 1);
			out += ++i < j.size() ? ",\n" : "\n";
		}
		out += end + "}";
	} else if (j.is_array() && j.size() > 0) {
		const bool flat = std::all_of(j.items().begin(), j.items().end(), [](const Json& v) { return !v.is_object() && !v.is_array(); });
		if (flat) {
			out += j.dump();
			return;
		}
		out += "[\n";
		for (size_t i = 0; i < j.size(); ++i) {
			out += pad;
			pretty(j[i], out, depth + 1);
			out += i + 1 < j.size() ? ",\n" : "\n";
		}
		out += end + "]";
	} else {
		out += j.dump();
	}
}

std::string pretty_profile(const team::WorkflowProfile& p) {
	std::string out;
	if (const auto j = Json::parse(team::profile_json(p))) pretty(*j, out, 0);
	return out;
}

} // namespace

void TeamWindow::show_profile() {
	const team::WorkflowProfile* p = team_.read_workflow();
	if (!p) {
		app_.status("Maestro has not read your setup yet (it does when a session starts).");
		return;
	}
	const fs::path file = files::config_dir() / "cache" / "workflow-profile.json";
	std::error_code ec;
	fs::create_directories(file.parent_path(), ec);
	if (!files::write(file, pretty_profile(*p) + "\n")) {
		app_.status("Cannot write {}", files::generic(file));
		return;
	}
	app_.docs().open(file);
	app_.status("Maestro's workflow profile (a read-only copy: it is read again from your setup on its own).");
}

} // namespace ed
