#include "panels/panels.hpp"
#include "engine/engine.hpp"
#include "engine/engine_setup.hpp"
#include "engine/skill_dirs.hpp"
#include "hub/hub.hpp"

#include "app/editor_app.hpp"
#include "session/sessions.hpp"
#include "core/files.hpp"
#include "core/profile.hpp"
#include "core/process.hpp"
#include "core/toast.hpp"
#include "editor/document_manager.hpp"
#include "panels/claude_integration.hpp"
#include "remote/host.hpp"
#include "workspace/explorer.hpp"
#include "workspace/sidebar_layout.hpp"
#include "workspace/workspace.hpp"

#include <algorithm>
#include <cctype>
#include <ctime>
#include <format>
#include <string>

namespace ed {

namespace {

constexpr double kDebounce = 0.2;
// LIVE AGENTS: a session whose last turn is older is over (not shown)
constexpr long long kLiveMaxAge = 12 * 60 * 60;

const char* state_class(panels::ItemState state) {
	switch (state) {
	case panels::ItemState::Attention: return "t-amber";
	case panels::ItemState::Error: return "t-red";
	case panels::ItemState::Running: return "t-cyan";
	case panels::ItemState::Done: return "t-emerald";
	case panels::ItemState::Idle: return "dim";
	}
	return "dim";
}

const char* state_glyph(panels::ItemState state) {
	switch (state) {
	case panels::ItemState::Attention: return "\xE2\x97\x86"; // ◆
	case panels::ItemState::Error: return "\xE2\x9C\x95";     // ✕
	case panels::ItemState::Running: return "\xE2\x97\x8F";   // ●
	case panels::ItemState::Done: return "\xE2\x9C\x93";      // ✓
	case panels::ItemState::Idle: return "\xE2\x97\x8B";      // ○
	}
	return "\xE2\x97\x8B";
}

Rid make(const char* xml) { return Rwidget_create_from_xml(xml, std::char_traits<char>::length(xml)); }

} // namespace

ExternalPanels::ExternalPanels(EditorApp& app) : Module(app) {}

ExternalPanels::~ExternalPanels() { *alive_ = false; }

void ExternalPanels::init() {
	status_button_ = app_.widget("status.panels"); // its click runs panels.next_attention (the XML)
	const Config& c = app_.config();
	if (c.claude_integration_panel) {
		PanelConfig live;
		live.id = "claude"; // its command stays panels.toggle.claude
		live.title = "Live Bots";
		add_panel(std::move(live), true);
	}
	// Live Bots' "not installed" row: only where Claude Code is installed (its plugin's hooks feed it)
	claude_cli_ = engine::Registry::get().engine("claude").id() == "claude" && engine::Registry::get().engine("claude").available();
	for (const PanelConfig& p : c.panels) {
		if (p.id.empty() || p.id == "claude") continue;
		add_panel(p, false);
	}
	auto& cmds = app_.commands();
	cmds.add("panels.refresh", "Panels: Refresh", "", [this] { refresh_all(); });
	cmds.add("panels.next_attention", "Panels: Next Item Waiting for Me", "", [this] { next_attention(); });
	// Odin's integration in the engine in use (engine::Setup): offered where it has one and is installed.
	// The title names the engine; it follows the engine in use when the palette asks (available runs first).
	auto retitle = [this](const char* id, const std::string& title) {
		for (const auto& command : app_.commands().all()) {
			if (command->id == id && command->title != title) command->title = title;
		}
	};
	cmds.add("ai.integration.install", "AI: Install Odin Integration", "", [this] { install_integration(); }, [this, retitle] {
		retitle("ai.integration.install", std::format("AI: Install Odin Integration ({})", engine::Registry::get().short_name()));
		return integration_offerable();
	});
	cmds.add("ai.integration.uninstall", "AI: Uninstall Odin Integration", "", [this] { uninstall_integration(); }, [this, retitle] {
		retitle("ai.integration.uninstall", std::format("AI: Uninstall Odin Integration ({})", engine::Registry::get().short_name()));
		return integration_offerable();
	});
	// the workspace's remote host: the engine's own setup there gets it (docs/remote.md)
	cmds.add("ai.integration.install_remote", "AI: Install Odin Integration on the Remote Host", "", [this] {
		install_remote_integration(files::remote_base(files::generic(app_.workspace().current_root())), false);
	}, [this] { return files::is_remote(app_.workspace().current_root()); });
	// the ids before (the Hub's skills, keybindings, the assistant's run_editor_command): untitled
	// aliases, still Claude Code's plugin whatever the engine in use (what they always did)
	cmds.add("claude.integration.install", "", "", [this] { install_integration("claude"); });
	cmds.add("claude.integration.uninstall", "", "", [this] { uninstall_integration("claude"); });
	cmds.add("claude.integration.install_remote", "", "", [this] {
		install_remote_integration(files::remote_base(files::generic(app_.workspace().current_root())), false, "claude");
	});
	panels::trim_events_log();
	update_counts();
	offer_integration();
}

void ExternalPanels::shutdown() {
	*alive_ = false;
	for (auto& p : panels_) {
		p->watcher.stop();
		p->debounce.cancel();
	}
}

std::string ExternalPanels::section_of(const Panel& p) { return p.claude ? std::string(sidebar::kLive) : sidebar::external_id(p.config.id); }

void ExternalPanels::set_active(const std::string& section, bool active) {
	for (size_t i = 0; i < panels_.size(); ++i) {
		Panel& p = *panels_[i];
		if (section_of(p) != section || p.active == active) continue;
		p.active = active;
		if (active) {
			p.read_once = false; // drawn again from what is read now
			watch(i);
			schedule_read(i);
		} else {
			p.watcher.stop();
			p.debounce.cancel();
			++p.generation; // a read under way is dropped
		}
		update_counts();
	}
}

std::string ExternalPanels::source_of(const Panel& p) const {
	return p.claude ? files::generic(panels::events_log()) : p.config.source;
}

void ExternalPanels::add_panel(PanelConfig config, bool claude) {
	auto panel = std::make_unique<Panel>();
	panel->config = std::move(config);
	panel->claude = claude;
	if (panel->config.title.empty()) panel->config.title = panel->config.id;
	const size_t index = panels_.size();
	// the section's body: a scrolling list of rows, rebuilt when the file changes
	panel->content = make(R"(<ScrollBox Slot.Fill="1" Slot.Padding="4,0"><VBox Name="list" Spacing="2" Slot.Padding="0,0,0,6"/></ScrollBox>)");
	if (panel->content == R_INVALID_ID) return;
	panel->list = Rwidget_find(panel->content, "list");
	std::string title = panel->config.title;
	std::transform(title.begin(), title.end(), title.begin(), [](unsigned char ch) { return static_cast<char>(std::toupper(ch)); });
	const std::string toggle = "panels.toggle." + panel->config.id;
	const std::string section = section_of(*panel);
	app_.explorer().add_section(section, title, panel->content, toggle);
	app_.commands().add(toggle, std::format("Panels: Toggle {}", panel->config.title), panel->config.shortcut, [this, section] {
		Explorer& ex = app_.explorer();
		if (!ex.panel_shown(section)) ex.set_panel_hidden(section, false); // hidden: shown (open) again
		else ex.set_section_collapsed(section, !ex.section_collapsed(section));
	});
	// hidden by the user (Settings › Sidebar): neither watched nor read until it shows
	panel->active = app_.explorer().panel_shown(section);
	const bool active = panel->active;
	panels_.push_back(std::move(panel));
	if (!active) return;
	watch(index);
	schedule_read(index);
}

void ExternalPanels::watch(size_t index) {
	Panel& p = *panels_[index];
	const std::string source = source_of(p);
	if (source.empty()) return;
	std::error_code error;
	const fs::path path(source);
	if (p.claude) fs::create_directories(path.parent_path(), error); // the log's folder: the editor's own
	std::weak_ptr<bool> alive = alive_;
	// the watcher's thread asks the UI thread to read (debounced there)
	if (!p.watcher.start(path, [this, alive, index] {
			post_ui([this, alive, index] {
				if (const auto a = alive.lock(); a && *a) schedule_read(index);
			});
		}))
		app_.status("Panel {}: cannot watch {} (it is read again when the window is activated)", p.config.title, source);
}

void ExternalPanels::schedule_read(size_t index) {
	if (index >= panels_.size()) return;
	panels_[index]->debounce.start(kDebounce, false, [this, index] { read(index); });
}

void ExternalPanels::refresh_all() {
	for (size_t i = 0; i < panels_.size(); ++i) {
		if (!panels_[i]->active) continue;
		// a folder created after the start can be watched now
		if (!panels_[i]->watcher.watching()) watch(i);
		read(i);
	}
}

void ExternalPanels::read(size_t index) {
	Panel& p = *panels_[index];
	if (!p.active) return;
	const std::string source = source_of(p);
	const int generation = ++p.generation;
	std::weak_ptr<bool> alive = alive_;
	run_async([this, alive, index, source, generation] {
		std::string text;
		const bool ok = !source.empty() && files::read(source, text);
		if (!ok) text = std::string("\x01missing"); // not a JSON text: tells "no file" apart from "empty"
		post_ui([this, alive, index, generation, text = std::move(text)]() mutable {
			const auto a = alive.lock();
			if (!a || !*a || index >= panels_.size() || panels_[index]->generation != generation) return;
			apply(index, std::move(text));
		});
	});
}

void ExternalPanels::apply(size_t index, std::string text) {
	Panel& p = *panels_[index];
	// the same text: nothing to redraw
	if (p.read_once && text == p.text) return;
	p.read_once = true;
	p.text = std::move(text);
	if (p.text == "\x01missing") {
		p.state = {};
		p.state.status = panels::PanelState::Status::Missing;
	} else if (p.claude) {
		p.state = panels::claude_events_panel(p.text, 50, static_cast<long long>(std::time(nullptr)), kLiveMaxAge);
		// the sessions of this workspace are in AI SESSIONS already (with their state): not twice
		std::erase_if(p.state.items, [this](const panels::Item& item) { return app_.sessions().find_record(item.id) != nullptr; });
	} else {
		p.state = panels::parse_panel(p.text);
	}
	// items that are gone leave the expanded / selected sets
	std::set<std::string> ids;
	for (const auto& item : p.state.items) ids.insert(item.id);
	std::erase_if(p.expanded, [&](const std::string& id) { return !ids.count(id); });
	if (!p.selected.empty() && !ids.count(p.selected)) {
		p.selected.clear();
		app_.sessions().set_changes_scope({});
	}
	rebuild(index);
	update_counts();
}

int ExternalPanels::attention_total() const {
	int total = 0;
	for (const auto& p : panels_) total += p->active ? p->state.attention() : 0;
	return total;
}

void ExternalPanels::update_counts() {
	for (const auto& p : panels_) {
		const int n = p->state.attention();
		const size_t items = p->state.items.size();
		app_.explorer().set_section_count(section_of(*p),
			n > 0 ? std::format("\xE2\x97\x86 {}", n) : items > 0 ? std::to_string(items) : std::string());
	}
	const int total = attention_total();
	if (status_button_ != R_INVALID_ID) {
		set_text(status_button_, std::format("\xE2\x97\x86 {} waiting", total));
		set_visible(status_button_, total > 0);
	}
}

void ExternalPanels::rebuild(size_t index) {
	Panel& p = *panels_[index];
	if (p.list == R_INVALID_ID) return;
	profile::Scope time("panels.rebuild"); // EDITOR_PROFILE=1: one line per rebuild (none while the file does not change)
	Rwidget_clear_children(p.list);
	p.bindings.clear();
	auto bind = [&](Rid button, int what, const std::string& item, size_t i) {
		if (button == R_INVALID_ID) return;
		p.bindings.push_back({ this, index, item, what, i });
		Rbutton_set_clicked_callback(button, &ExternalPanels::on_clicked, &p.bindings.back());
	};
	auto note = [&](const std::string& text, const char* cls) {
		const Rid l = make(R"(<Label Wrap="true" FontSize="12" Slot.Padding="8,4"/>)");
		set_text(l, text);
		set_class(l, cls, true);
		Rwidget_add_child(p.list, l);
	};
	const panels::PanelState& st = p.state;
	// LIVE AGENTS stays out of the way while it has nothing (its header in the strip), and
	// opens by itself with the first activity (unless the user opened / closed it meanwhile)
	const bool integrated = p.claude && panels::load_integration_state().installed;
	if (integrated) {
		Explorer& ex = app_.explorer();
		const std::string section = section_of(p);
		const bool empty = st.status == panels::PanelState::Status::Missing || st.items.empty();
		if (empty && !p.auto_collapsed && !ex.section_collapsed(section)) {
			p.auto_collapsed = true;
			ex.set_section_collapsed(section, true);
		} else if (!empty && p.auto_collapsed) {
			p.auto_collapsed = false;
			if (ex.section_collapsed(section)) ex.set_section_collapsed(section, false);
		}
	}
	// LIVE BOTS: Claude Code's Odin plugin, one small row only while it matters (Claude Code is
	// installed and the engine in use: its sessions in a terminal would not show without the
	// plugin's hooks; the other engines have no hooks Odin installs, their Odin sessions show anyway)
	if (p.claude && !integrated && claude_cli_ && engine::Registry::get().default_id() == "claude") {
		const Rid row = make(R"(<HBox Spacing="4" Slot.Padding="8,2,4,2">
				<Label Name="t" Class="dim" FontSize="11" Wrap="true" Slot.Fill="1" Slot.VAlign="Center">Odin integration for Claude Code not installed</Label>
				<Button Name="b" Style="Flat" Slot.VAlign="Center" Tooltip="Odin's plugin for Claude Code: its sessions in a terminal show here, and they get Odin's tools: review, status, questions">Install</Button>
			</HBox>)");
		if (row != R_INVALID_ID) {
			Rwidget_add_child(p.list, row);
			bind(Rwidget_find(row, "b"), kInstall, {}, 0);
		}
	}
	if (p.claude && (st.status == panels::PanelState::Status::Missing || (st.status == panels::PanelState::Status::Ok && st.items.empty()))) {
		note("No bots at work outside this window \xE2\x80\x94 Odin sessions in another window (any engine) and Claude Code in a terminal (its Odin plugin) show up here when they finish or need you.", "muted");
		return;
	}
	if (st.status == panels::PanelState::Status::Missing) {
		note(std::format("No state ({} not found)", p.config.source.empty() ? std::string("no source") : files::name_of(p.config.source)), "muted");
		return;
	}
	if (st.status == panels::PanelState::Status::Invalid) {
		note("Cannot read the panel: " + st.error, "t-red");
		return;
	}
	if (!st.warning.empty()) note(st.warning, "t-amber");
	if (st.items.empty()) note("Nothing here.", "muted");
	for (const panels::Item& item : st.items) {
		const bool open = p.expanded.count(item.id) > 0;
		const Rid row = make(R"(<Button Style="Flat" Slot.HAlign="Fill">
				<HBox Spacing="6">
					<Label Name="g" Slot.VAlign="Top"/>
					<VBox Slot.Fill="1" Spacing="1">
						<HBox Spacing="6">
							<Label Name="l" Wrap="true" Slot.Fill="1"/>
							<Border Name="eb" Class="chip-cyan" Padding="5,0" Slot.VAlign="Center" Visibility="Collapsed"><Label Name="e" Class="t-cyan" FontSize="9"/></Border>
						</HBox>
						<Label Name="s" Class="dim" FontSize="11" Wrap="true"/>
					</VBox>
					<Label Name="d" Class="dim" FontSize="11" Slot.VAlign="Top"/>
				</HBox>
			</Button>)");
		if (row == R_INVALID_ID) continue;
		const Rid glyph = Rwidget_find(row, "g");
		set_text(glyph, state_glyph(item.state));
		set_class(glyph, state_class(item.state), true);
		set_text(Rwidget_find(row, "l"), item.label);
		// the engine it runs on (LIVE AGENTS)
		if (!item.badge.empty()) {
			engine::Engine& eng = engine::Registry::get().engine(item.badge);
			set_text(Rwidget_find(row, "e"), eng.id() == item.badge ? engine::Registry::get().short_name(item.badge) : item.badge);
			set_visible(Rwidget_find(row, "eb"), true);
		}
		set_text(Rwidget_find(row, "s"), item.subtitle);
		set_visible(Rwidget_find(row, "s"), !item.subtitle.empty());
		set_text(Rwidget_find(row, "d"), item.detail);
		set_class(row, "active", item.id == p.selected);
		Rwidget_set_tooltip(row, item.detail.empty() ? item.label.c_str() : (item.label + "\n" + item.detail).c_str());
		Rwidget_add_child(p.list, row);
		bind(row, kRow, item.id, 0);
		if (!open) continue;
		// expanded: what is expected of me, the actions, the files, the link
		const Rid body = make(R"(<VBox Spacing="4" Slot.Padding="24,0,6,8"/>)");
		Rwidget_add_child(p.list, body);
		if (!item.message.empty()) {
			const Rid m = make(R"(<Label Wrap="true" FontSize="12"/>)");
			set_text(m, item.message);
			if (item.state == panels::ItemState::Attention) set_class(m, "t-amber", true);
			Rwidget_add_child(body, m);
		}
		if (!item.actions.empty()) {
			const Rid actions = make(R"(<WrapBox Spacing="4"/>)");
			Rwidget_add_child(body, actions);
			for (size_t i = 0; i < item.actions.size(); ++i) {
				const Rid b = make(R"(<Button Style="Primary"/>)");
				const bool busy = p.running.count(item.id + "\n" + item.actions[i].id) > 0;
				Rbutton_set_text(b, busy ? (item.actions[i].label + " \xE2\x80\xA6").c_str() : item.actions[i].label.c_str());
				Rwidget_set_enabled(b, busy ? R_FALSE : R_TRUE);
				Rwidget_add_child(actions, b);
				bind(b, kAction, item.id, i);
			}
		}
		for (size_t i = 0; i < item.files.size(); ++i) {
			const panels::ItemFile& f = item.files[i];
			const Rid b = make(R"(<Button Style="Flat" Slot.HAlign="Left"/>)");
			const std::string text = f.line > 0 ? std::format("{}:{}{}", f.label, f.line, f.line_end > f.line ? std::format("-{}", f.line_end) : std::string())
												 : f.label;
			Rbutton_set_text(b, text.c_str());
			Rwidget_set_tooltip(b, f.path.c_str());
			set_class(b, "t-cyan", true);
			Rwidget_add_child(body, b);
			bind(b, kFile, item.id, i);
		}
		if (!item.link_url.empty()) {
			const Rid b = make(R"(<Button Style="Flat" Slot.HAlign="Left"/>)");
			Rbutton_set_text(b, ("\xE2\x86\x97 " + item.link_label).c_str()); // ↗
			Rwidget_set_tooltip(b, item.link_url.c_str());
			Rwidget_add_child(body, b);
			bind(b, kLink, item.id, 0);
		}
	}
	// the footer: its label, its entries when opened
	if (!st.footer_label.empty() || !st.footer.empty()) {
		const Rid b = make(R"(<Button Style="Flat" Slot.HAlign="Fill" Slot.Padding="0,6,0,0"/>)");
		const std::string label = st.footer_label.empty() ? std::string("History") : st.footer_label;
		Rbutton_set_text(b, std::format("{}  {}", p.footer_open ? "\xE2\x96\xBE" : "\xE2\x96\xB8", label).c_str());
		set_class(b, "dim", true);
		Rwidget_add_child(p.list, b);
		bind(b, kFooter, {}, 0);
		if (p.footer_open) {
			for (size_t i = 0; i < st.footer.size(); ++i) {
				const Rid e = make(R"(<Button Style="Flat" Slot.HAlign="Left" Slot.Padding="16,0,0,0"/>)");
				Rbutton_set_text(e, st.footer[i].label.c_str());
				if (!st.footer[i].path.empty()) Rwidget_set_tooltip(e, st.footer[i].path.c_str());
				Rwidget_add_child(p.list, e);
				bind(e, kFooterEntry, {}, i);
			}
		}
	}
}

void ExternalPanels::on_clicked(Rid, void* user_data) {
	const Binding b = *static_cast<const Binding*>(user_data); // copied: the rows may be rebuilt
	b.self->clicked(b);
}

void ExternalPanels::clicked(const Binding& b) {
	if (b.panel >= panels_.size()) return;
	Panel& p = *panels_[b.panel];
	const panels::Item* item = nullptr;
	for (const auto& it : p.state.items) {
		if (it.id == b.item) item = &it;
	}
	switch (b.what) {
	case kRow: {
		if (!item) return;
		const bool open = p.expanded.count(item->id) > 0;
		if (open) p.expanded.erase(item->id);
		else p.expanded.insert(item->id);
		// the selected item narrows the Changes to its folders; clicking it again lets go
		if (p.selected == item->id && open) {
			p.selected.clear();
			app_.sessions().set_changes_scope({});
		} else {
			for (auto& other : panels_) other->selected.clear();
			p.selected = item->id;
			std::vector<fs::path> scope(item->scope_paths.begin(), item->scope_paths.end());
			app_.sessions().set_changes_scope(scope);
		}
		for (size_t i = 0; i < panels_.size(); ++i) rebuild(i);
		break;
	}
	case kAction:
		if (item && b.index < item->actions.size()) run_action(b.panel, *item, item->actions[b.index]);
		break;
	case kFile:
		if (item && b.index < item->files.size()) open_file(item->files[b.index]);
		break;
	case kLink:
		if (item && !item->link_url.empty()) Ropen_url(item->link_url.c_str());
		break;
	case kFooter:
		p.footer_open = !p.footer_open;
		rebuild(b.panel);
		break;
	case kFooterEntry:
		if (b.index < p.state.footer.size() && !p.state.footer[b.index].path.empty()) app_.docs().open(fs::path(p.state.footer[b.index].path));
		break;
	case kInstall: install_integration("claude"); break;
	default: break;
	}
}

void ExternalPanels::open_file(const panels::ItemFile& file) {
	const fs::path path(file.path);
	if (file.line <= 0) {
		app_.docs().open(path);
		return;
	}
	Document* doc = app_.docs().open_at(path, { file.line - 1, 0 }, 0);
	if (!doc) return;
	// line..line_end selected: the place the panel points at
	const int last = std::max(file.line, file.line_end) - 1;
	if (last < doc->line_count()) {
		doc->select({ file.line - 1, 0 }, { last, static_cast<int>(doc->line(last).size()) });
		doc->scroll_to_line(file.line - 1);
	}
}

void ExternalPanels::show_output(const std::string& title, const std::string& text) {
	Document* doc = app_.docs().create_untitled();
	if (!doc) return;
	doc->set_text(text);
	doc->set_modified(false);
	app_.status("{}", title);
}

void ExternalPanels::run_action(size_t index, const panels::Item& item, const panels::ItemAction& action) {
	Panel& p = *panels_[index];
	// LIVE AGENTS' own action: the session's tab
	if (p.claude) {
		if (action.id == "focus") app_.sessions().focus_session(item.id, item.scope_paths.empty() ? fs::path() : fs::path(item.scope_paths.front()));
		return;
	}
	if (p.config.action.empty()) {
		app_.toast().show(Toast::Kind::Error, std::format("Panel {} has no action command (editor.toml: action = [...])", p.config.title));
		return;
	}
	const std::string key = item.id + "\n" + action.id;
	if (p.running.count(key)) return; // its button is disabled; a second press waits
	p.running.insert(key);
	rebuild(index);
	const std::vector<std::string> argv = panels::action_argv(p.config.action, action.id, item.id);
	const fs::path cwd = item.scope_paths.empty() ? files::home() : fs::path(item.scope_paths.front());
	const std::string scope = item.scope_paths.empty() ? std::string() : item.scope_paths.front();
	const std::string label = action.label;
	std::weak_ptr<bool> alive = alive_;
	run_async([this, alive, index, key, argv, cwd, scope, label] {
		std::error_code error;
		const fs::path where = fs::is_directory(cwd, error) ? cwd : files::home();
		ProcessResult r = Process::run(argv, where);
		post_ui([this, alive, index, key, scope, label, r = std::move(r)] {
			const auto a = alive.lock();
			if (!a || !*a || index >= panels_.size()) return;
			Panel& p = *panels_[index];
			p.running.erase(key);
			rebuild(index);
			const panels::ActionOutcome outcome = panels::classify_action(r.started, r.exit_code, r.out, r.err);
			switch (outcome.kind) {
			case panels::ActionOutcome::Kind::Done:
				app_.toast().show(Toast::Kind::Info, outcome.text.empty() ? label + ": done" : outcome.text);
				break;
			case panels::ActionOutcome::Kind::Conversation:
				// "needs a conversation": the Claude session of that folder, with the text in its prompt
				app_.sessions().prompt_in(scope.empty() ? fs::path() : fs::path(scope), outcome.text);
				app_.toast().show(Toast::Kind::Info, label + ": the prompt is ready in the AI session");
				break;
			case panels::ActionOutcome::Kind::Failed: {
				const std::string full = std::format("{} (exit {})\n\n--- stdout ---\n{}\n--- stderr ---\n{}", label, r.started ? r.exit_code : -1, r.out, r.err);
				const std::string first = outcome.text.substr(0, outcome.text.find('\n'));
				app_.toast().show(Toast::Kind::Error, std::format("{} failed: {}", label, first), "View output", [this, label, full] { show_output(label + " output", full); });
				break;
			}
			}
			schedule_read(index); // the program most likely wrote its new state
		});
	});
}

void ExternalPanels::next_attention() {
	for (size_t i = 0; i < panels_.size(); ++i) {
		Panel& p = *panels_[i];
		if (!p.active) continue; // hidden by the user
		for (const auto& item : p.state.items) {
			if (item.state != panels::ItemState::Attention || p.expanded.count(item.id)) continue;
			p.expanded.insert(item.id);
			app_.explorer().set_section_collapsed(section_of(p), false);
			rebuild(i);
			app_.status("{}: {}", p.config.title, item.label);
			return;
		}
	}
	app_.status("Nothing waits for you in the panels.");
}

namespace {

// what the engine's Setup needs here: the projects open (this computer's), the editor's own skills
engine::SetupContext local_context(EditorApp& app) {
	std::vector<fs::path> roots;
	for (const WorkspaceRoot& r : app.workspace().roots().list()) {
		if (!files::is_remote(r.path)) roots.push_back(r.path);
	}
	return engine::default_context(std::move(roots), Hub::editor_skills_dir());
}

// a remote host's: its home, the remote server as Odin's MCP server, its CLIs (Process routes a remote cwd)
engine::SetupContext remote_context(const fs::path& home, const std::string& server_exe) {
	engine::SetupContext ctx;
	ctx.home = home;
	ctx.exe = fs::path(server_exe);
	ctx.run = [](const std::vector<std::string>& argv, const fs::path& cwd) { return Process::run(argv, cwd); };
	return ctx;
}

std::string engine_name(const std::string& id) {
	engine::Engine& e = engine::Registry::get().engine(id);
	return e.id() == id ? e.name() : id;
}

bool offered(const std::string& place, const std::string& engine_id) {
	std::string text;
	files::read(panels::integration_offers_file(), text);
	return panels::integration_offered(text, place, engine_id);
}

void mark_offered(const std::string& place, const std::string& engine_id) {
	std::string text;
	files::read(panels::integration_offers_file(), text);
	std::error_code error;
	fs::create_directories(panels::integration_offers_file().parent_path(), error);
	files::write(panels::integration_offers_file(), panels::with_integration_offered(std::move(text), place, engine_id));
}

// after an install / uninstall: the editor's own skills in the engine's skills folder, where it
// has one (Codex, Antigravity; Claude Code's plugin carries them already). Worker thread.
void publish_skills(const std::string& engine_id, bool publish) {
	if (engine_id == "claude") return;
	if (publish) engine::publish_odin_skills(engine_id);
	else engine::unpublish_odin_skills(engine_id);
}

} // namespace

bool ExternalPanels::integration_offerable() const {
	const std::string id = engine::Registry::get().default_id();
	engine::Engine& e = engine::Registry::get().engine(id);
	return e.id() == id && engine::setup_of(id)->caps().integration && e.available();
}

void ExternalPanels::install_integration(const std::string& engine_id) {
	const std::string id = engine::choice_engine(engine_id);
	const std::shared_ptr<const engine::Setup> setup = engine::setup_of(id);
	const std::string name = engine_name(id);
	if (!setup->caps().integration) {
		app_.status("{}: Odin has nothing to install into it (its sessions get Odin's tools from Odin itself).", name);
		return;
	}
	if (integration_busy_) return;
	integration_busy_ = true;
	app_.status("{}: installing Odin's integration...", name);
	const engine::SetupContext ctx = local_context(app_);
	std::weak_ptr<bool> alive = alive_;
	run_async([this, alive, setup, ctx, id, name] {
		const engine::OpResult r = setup->install_integration(ctx);
		if (r.ok) publish_skills(id, true);
		post_ui([this, alive, r, id, name] {
			const auto a = alive.lock();
			if (!a || !*a) return;
			integration_busy_ = false;
			const std::string log = r.command + "\n" + r.error;
			if (!r.ok) {
				app_.toast().show(Toast::Kind::Error, name + ": Odin integration failed", "View output", [this, log] { show_output("Odin integration", log); });
			} else if (id == "claude") {
				app_.toast().show(Toast::Kind::Info, "Odin integration installed in Claude Code: its sessions get Odin's tools (review, status, questions), and the ones in a terminal that end or wait for you show in Live Bots.");
			} else {
				app_.toast().show(Toast::Kind::Info, std::format("Odin integration installed in {}: its sessions, Odin's or a terminal's, get Odin's tools (review, status, questions).", name));
			}
			if (id != "claude") mark_offered({}, id); // installed: never offered again
			refresh_all();
			for (size_t i = 0; i < panels_.size(); ++i) {
				if (panels_[i]->claude) rebuild(i);
			}
		});
	});
}

void ExternalPanels::update_integration_quietly() {
	if (integration_busy_) return;
	integration_busy_ = true;
	std::weak_ptr<bool> alive = alive_;
	run_async([this, alive] {
		std::string log;
		// Claude Code's plugin (versioned), whatever the engine in use
		const bool ok = panels::install_integration(log);
		post_ui([this, alive, ok, log] {
			const auto a = alive.lock();
			if (!a || !*a) return;
			integration_busy_ = false;
			if (ok) app_.status("Odin integration for Claude Code updated (plugin {}).", panels::kPluginVersion);
			else app_.toast().show(Toast::Kind::Error, "Odin integration for Claude Code: update failed", "View output", [this, log] { show_output("claude plugin install", log); });
		});
	});
}

void ExternalPanels::uninstall_integration(const std::string& engine_id) {
	const std::string id = engine::choice_engine(engine_id);
	const std::shared_ptr<const engine::Setup> setup = engine::setup_of(id);
	const std::string name = engine_name(id);
	if (!setup->caps().integration || integration_busy_) return;
	integration_busy_ = true;
	const engine::SetupContext ctx = local_context(app_);
	std::weak_ptr<bool> alive = alive_;
	run_async([this, alive, setup, ctx, id, name] {
		const engine::OpResult r = setup->uninstall_integration(ctx);
		if (r.ok) publish_skills(id, false);
		post_ui([this, alive, r, name] {
			const auto a = alive.lock();
			if (!a || !*a) return;
			integration_busy_ = false;
			const std::string log = r.command + "\n" + r.error;
			if (r.ok) app_.toast().show(Toast::Kind::Info, name + ": Odin integration removed.");
			else app_.toast().show(Toast::Kind::Error, name + ": removing Odin's integration failed", "View output", [this, log] { show_output("Odin integration", log); });
			for (size_t i = 0; i < panels_.size(); ++i) {
				if (panels_[i]->claude) {
					panels_[i]->read_once = false; // its "not installed" note
					read(i);
				}
			}
		});
	});
}

void ExternalPanels::offer_remote_integration(const std::string& key) {
	if (!app_.config().claude_integration_panel) return;
	// Claude Code's plugin there, once installed: kept up to date whatever the engine in use
	const fs::path file = panels::remote_integration_file(key);
	panels::IntegrationState state = panels::load_integration_state(file);
	if (panels::integration_outdated(state) && state.attempted != panels::kPluginVersion) {
		state.attempted = panels::kPluginVersion;
		panels::save_integration_state(state, file);
		install_remote_integration(key, true, "claude");
		return;
	}
	if (state.installed && !panels::plugin_agents_hash().empty() && state.agents != panels::plugin_agents_hash() &&
		state.attempted != "agents:" + panels::plugin_agents_hash()) {
		state.attempted = "agents:" + panels::plugin_agents_hash();
		panels::save_integration_state(state, file);
		install_remote_integration(key, true, "claude");
		return;
	}
	// the engine in use (asked again for another one), when Odin has an integration for it
	const std::string id = engine::Registry::get().default_id();
	const std::shared_ptr<const engine::Setup> setup = engine::setup_of(id);
	if (!setup->caps().integration) return;
	if (id == "claude" ? (state.offered || state.installed) : offered(key, id)) return;
	// only where its CLI is installed (asked there, off the UI thread)
	const std::shared_ptr<remote::Host> host = remote::host_by_key(key);
	if (!host || host->home().empty()) return;
	const fs::path home(remote::join(host->target(), host->home()));
	const std::string cli = setup->tool_command();
	std::weak_ptr<bool> alive = alive_;
	run_async([this, alive, key, home, cli, id] {
		const ProcessResult r = Process::run({ cli, "--version" }, home);
		const bool has_cli = r.started && r.exit_code == 0;
		post_ui([this, alive, key, has_cli, id] {
			const auto a = alive.lock();
			if (!a || !*a || !has_cli || engine::Registry::get().default_id() != id) return;
			if (id == "claude") {
				const fs::path f = panels::remote_integration_file(key);
				panels::IntegrationState s = panels::load_integration_state(f);
				if (s.offered) return;
				s.offered = true;
				panels::save_integration_state(s, f);
			} else {
				if (offered(key, id)) return;
				mark_offered(key, id);
			}
			const std::shared_ptr<remote::Host> h = remote::host_by_key(key);
			const std::string where = h ? h->target().label() : key;
			const std::string question = id == "claude"
				? std::format("Claude Code on {}: install Odin's plugin there too (its hooks, tools and bots, in that host's ~/.claude)?", where)
				: std::format("{} on {}: give it Odin's tools there too (Odin's MCP server, through its own CLI)?", engine_name(id), where);
			app_.toast().show(Toast::Kind::Info, question, "Install", [this, key, id] { install_remote_integration(key, false, id); }, 15.0);
		});
	});
}

void ExternalPanels::install_remote_integration(const std::string& key, bool quiet, const std::string& engine_id) {
	const std::string id = engine::choice_engine(engine_id);
	const std::string name = engine_name(id);
	const std::shared_ptr<const engine::Setup> setup = engine::setup_of(id);
	if (!setup->caps().integration) {
		app_.status("{}: Odin has nothing to install into it.", name);
		return;
	}
	const std::shared_ptr<remote::Host> host = remote::host_by_key(key);
	if (!host || !host->connected()) {
		app_.status("Odin integration: {} is not connected.", key);
		return;
	}
	const fs::path home(remote::join(host->target(), host->home()));
	const std::string exe = host->server_executable();
	const std::string label = host->target().label();
	if (!quiet) app_.status("{}: installing Odin's integration on {}...", name, label);
	std::weak_ptr<bool> alive = alive_;
	run_async([this, alive, key, home, exe, label, quiet, id, name, setup] {
		std::string log;
		bool ok = false;
		if (id == "claude") {
			ok = panels::install_remote_integration(key, home, exe, log); // the plugin, written there first
		} else {
			const engine::OpResult r = setup->install_integration(remote_context(home, exe));
			ok = r.ok;
			log = r.command + "\n" + r.error;
		}
		post_ui([this, alive, ok, log, label, quiet, name] {
			const auto a = alive.lock();
			if (!a || !*a) return;
			if (ok && quiet) app_.status("{}: Odin integration on {} updated (plugin {}).", name, label, panels::kPluginVersion);
			else if (ok) app_.toast().show(Toast::Kind::Info, std::format("{}: Odin integration installed on {}.", name, label));
			else app_.toast().show(Toast::Kind::Error, std::format("{} on {}: Odin integration failed", name, label), "View output", [this, log] { show_output("Odin integration", log); });
		});
	});
}

void ExternalPanels::offer_integration() {
	if (!app_.config().claude_integration_panel) return;
	panels::IntegrationState state = panels::load_integration_state();
	// Claude Code's plugin installed by an older editor (or from another folder): updated quietly, so
	// Claude Code gets the current MCP tools and the program path its MCP server runs
	// once per plugin version (never every start: the `claude` CLI is run for it)
	if (panels::integration_outdated(state) && state.attempted != panels::kPluginVersion) {
		state.attempted = panels::kPluginVersion;
		panels::save_integration_state(state);
		update_integration_quietly();
		return;
	}
	// the teammates changed since the plugin was installed: published again (once per change)
	if (state.installed && !panels::integration_outdated(state) && !panels::plugin_agents_hash().empty() &&
		state.agents != panels::plugin_agents_hash() && state.attempted != "agents:" + panels::plugin_agents_hash()) {
		state.attempted = "agents:" + panels::plugin_agents_hash();
		panels::save_integration_state(state);
		update_integration_quietly();
		return;
	}
	// this copy of the program is not the one Claude Code's MCP server runs: ask, don't do it behind your back
	if (panels::integration_moved(state)) {
		app_.toast().show(Toast::Kind::Info, "Odin's plugin for Claude Code runs another copy of Odin (moved or a new download).",
			"Update", [this] { install_integration("claude"); }, 20.0);
		return;
	}
	// the engine in use (asked again once another one is), where Odin has an integration for it and
	// its CLI is installed
	if (!integration_offerable()) return;
	const std::string id = engine::Registry::get().default_id();
	if (id == "claude") {
		if (state.offered || state.installed) return;
		state.offered = true;
		panels::save_integration_state(state);
		app_.toast().show(Toast::Kind::Info, "Give Claude Code Odin's tools, and show its sessions of your terminals that end or wait for you in the sidebar (Live Bots)?",
			"Install", [this] { install_integration("claude"); }, 15.0);
		return;
	}
	if (offered({}, id)) return;
	// already there (installed by hand, another copy of Odin): nothing to ask
	const std::shared_ptr<const engine::Setup> setup = engine::setup_of(id);
	const engine::SetupContext ctx = local_context(app_);
	std::weak_ptr<bool> alive = alive_;
	run_async([this, alive, setup, ctx, id] {
		std::string error;
		const bool installed = setup->integration(ctx, setup->mcp_servers(ctx, error)).installed;
		post_ui([this, alive, id, installed] {
			const auto a = alive.lock();
			if (!a || !*a || engine::Registry::get().default_id() != id || offered({}, id)) return;
			mark_offered({}, id);
			if (installed) return;
			app_.toast().show(Toast::Kind::Info,
				std::format("Give {} Odin's tools (review, status, questions, the bots)? Odin's MCP server is added through its own CLI.", engine_name(id)),
				"Install", [this, id] { install_integration(id); }, 15.0);
		});
	});
}

} // namespace ed
