#include "engine/engines_window.hpp"

#include "app/editor_app.hpp"
#include "app/layout.hpp"
#include "app/settings_modal.hpp"
#include "session/agent_session.hpp"
#include "session/agent_view.hpp"
#include "session/sessions.hpp"
#include "core/config.hpp"
#include "core/files.hpp"
#include "core/modal_panel.hpp"
#include "core/raven.hpp"
#include "engine/engine.hpp"
#include "engine/engine_detect.hpp"
#include "flow/flow_center.hpp"
#include "hub/hub.hpp"
#include "team/team.hpp"
#include "workspace/workspace.hpp"

#include <algorithm>
#include <cstdio>
#include <format>

namespace ed {

namespace {

std::string esc(std::string_view text) {
	std::string out;
	for (char ch : text) {
		if (ch == '<') out += "&lt;";
		else if (ch == '>') out += "&gt;";
		else if (ch == '&') out += "&amp;";
		else if (ch == '"') out += "&quot;";
		else if (ch == '\n' || ch == '\r') out += ' ';
		else out += ch;
	}
	return out;
}

std::string text_of(Rid input) {
	const char* t = input != R_INVALID_ID ? Rtext_input_get_text(input) : nullptr;
	std::string v = t ? t : "";
	while (!v.empty() && (v.back() == ' ' || v.back() == '\n')) v.pop_back();
	while (!v.empty() && v.front() == ' ') v.erase(0, 1);
	return v;
}

// "a b 'c d'" -> words (quotes keep spaces)
std::vector<std::string> words_of(std::string_view s) {
	std::vector<std::string> out;
	std::string cur;
	char quote = 0;
	bool any = false;
	for (char c : s) {
		if (quote) {
			if (c == quote) quote = 0;
			else cur += c;
		} else if (c == '"' || c == '\'') {
			quote = c;
			any = true;
		} else if (c == ' ' || c == '\t') {
			if (!cur.empty() || any) out.push_back(cur);
			cur.clear();
			any = false;
		} else {
			cur += c;
		}
	}
	if (!cur.empty() || any) out.push_back(cur);
	return out;
}

std::string chip(const std::string& text, const char* tone = "") {
	return std::format("<Border Class=\"chip{}{}\" Padding=\"6,0\" Slot.VAlign=\"Center\"><Label FontSize=\"10\">{}</Label></Border>", *tone ? "-" : "", tone,
		esc(text));
}

std::string section(const std::string& title) { return "<Label Class=\"section\" Slot.Padding=\"0,6,0,0\">" + esc(title) + "</Label>"; }

std::string muted(const std::string& text) { return "<Label Class=\"muted\" FontSize=\"12\" Wrap=\"true\">" + esc(text) + "</Label>"; }

} // namespace

EnginesWindow::EnginesWindow(EditorApp& app) : Module(app) {}
EnginesWindow::~EnginesWindow() {
	*alive_ = false;
	engine::set_models_source({});
}

void EnginesWindow::init() {
	auto& c = app_.commands();
	c.add("ai.engines", "AI: Engines\xE2\x80\xA6 (each engine's MCP servers, agents, skills, integration, permissions)", "", [this] { open(); });
	// the models a Setup lists: the flows' cache (what the engines' sessions reported)
	engine::set_models_source([this](const std::string& id) {
		std::vector<engine::SetupModel> out;
		for (const auto& m : app_.flows().models_of(id)) out.push_back({ m.value, m.label.empty() ? m.value : m.label });
		return out;
	});
	app_.flows().on_models([this, alive = std::weak_ptr<bool>(alive_)](const std::string& engine) {
		const auto a = alive.lock();
		if (a && *a && modal_ && modal_->visible() && engine == current_) render();
	});
}

engine::SetupContext EnginesWindow::context() const {
	std::vector<fs::path> roots;
	for (const WorkspaceRoot& r : app_.workspace().roots().list()) roots.push_back(r.path);
	if (session::AgentView* v = app_.sessions().focus_view()) {
		const fs::path& cwd = v->session().cwd();
		if (!cwd.empty() && std::find(roots.begin(), roots.end(), cwd) == roots.end()) roots.push_back(cwd);
	}
	// a remote folder is not this computer's (its tools are the host's)
	std::erase_if(roots, [](const fs::path& p) { return files::is_remote(p); });
	return engine::default_context(std::move(roots), Hub::editor_skills_dir());
}

bool EnginesWindow::build() {
	if (root_ != R_INVALID_ID) return true;
	const Rid find = app_.widget("findwidget");
	const Rid overlay = find != R_INVALID_ID ? Rwidget_get_parent(find) : R_INVALID_ID;
	if (overlay == R_INVALID_ID) return false;
	modal_ = std::make_unique<ModalPanel>(overlay, files::generic(app_.ui_dir()), "Engines", "sparkle", "engines.content");
	modal_->set_size_policy("engines", 0.72f, 0.82f);
	root_ = Rwidget_create_from_xml_file(files::generic(app_.ui_dir() / "panels" / "engines.xml").c_str());
	if (root_ == R_INVALID_ID) return false;
	Rwidget_add_child(modal_->content(), root_);
	Rslot_set_fill(root_, 1.0f);
	tabs_box_ = find_widget(root_, "eng.tabs");
	body_ = find_widget(root_, "eng.body");
	status_ = find_widget(root_, "eng.status");
	Rbutton_set_clicked_callback(find_widget(root_, "eng.refresh"), [](Rid, void* u) {
		auto* self = static_cast<EnginesWindow*>(u);
		post_ui([self] {
			engine::Detector::get().refresh(engine::Registry::get().profiles(), [self, alive = std::weak_ptr<bool>(self->alive_)] {
				if (const auto a = alive.lock(); a && *a) self->render();
			});
			const auto& e = engine::Registry::get().engine(self->current_);
			if (e.id() == self->current_ && e.available()) self->app_.flows().models_of(self->current_, true);
			self->load(self->current_, true);
		});
	}, this);
	return true;
}

std::vector<std::string> EnginesWindow::tab_ids() const {
	// installed first, in the registry's order; a legacy engine only when it is there
	std::vector<std::string> installed, missing;
	for (const auto& e : engine::Registry::get().all()) {
		const engine::EngineProfile* p = e->profile_of();
		const bool there = e->available();
		if (p && !p->legacy.empty() && !there && !p->configured) continue;
		(there ? installed : missing).push_back(e->id());
	}
	installed.insert(installed.end(), missing.begin(), missing.end());
	return installed;
}

void EnginesWindow::open(const std::string& engine) {
	if (!build()) return;
	engine::Detector::get().ensure(engine::Registry::get().profiles(), [this, alive = std::weak_ptr<bool>(alive_)] {
		if (const auto a = alive.lock(); a && *a && modal_ && modal_->visible()) render(); // the status, the tabs' order
	});
	std::string id = engine;
	const std::vector<std::string> ids = tab_ids();
	if (id.empty()) id = current_.empty() ? engine::Registry::get().default_id() : current_;
	if (std::find(ids.begin(), ids.end(), id) == ids.end()) id = ids.empty() ? std::string() : ids.front();
	modal_->open();
	adding_ = false;
	pending_remove_.clear();
	cache_.clear(); // read again each time it opens
	select(id);
}

void EnginesWindow::fill_tabs() {
	if (tabs_box_ == R_INVALID_ID) return;
	Rwidget_clear_children(tabs_box_);
	for (const std::string& id : tab_ids()) {
		const engine::Engine& e = engine::Registry::get().engine(id);
		const engine::Detection d = engine::Detector::get().of(id);
		const bool missing = !e.available() || d.state == engine::Detection::State::Missing;
		const std::string label = engine::Registry::get().short_name(id) + (missing ? "  \xC2\xB7 not installed" : "");
		const std::string xml = std::format("<Button Style=\"Flat\"{} Tooltip=\"{}\">{}</Button>", id == current_ ? " Class=\"active\"" : "",
			esc(e.name() + (missing ? " is not installed" : "")), esc(label));
		const Rid b = add_xml(tabs_box_, xml);
		if (b != R_INVALID_ID) on_click(b, [this, id] { select(id); });
	}
}

void EnginesWindow::select(const std::string& id) {
	if (id != current_) {
		adding_ = false;
		pending_remove_.clear();
		form_error_.clear();
	}
	current_ = id;
	if (modal_) modal_->set_title("Engines \xC2\xB7 " + engine::Registry::get().engine(id).name());
	render();
	load(id, false);
}

void EnginesWindow::load(const std::string& id, bool force) {
	if (id.empty() || loading_.count(id)) return;
	if (!force && cache_.count(id)) return;
	loading_.insert(id);
	set_text(status_, "Reading " + engine::Registry::get().engine(id).name() + "'s setup\xE2\x80\xA6");
	std::shared_ptr<const engine::Setup> setup = engine::setup_of(id);
	engine::SetupContext ctx = context();
	run_async_slow([this, alive = std::weak_ptr<bool>(alive_), setup, ctx, id] {
		engine::SetupSnapshot s = engine::read_setup(*setup, ctx);
		post_ui([this, alive, id, setup, s = std::move(s)]() mutable {
			const auto a = alive.lock();
			if (!a || !*a) return;
			loading_.erase(id);
			// the team's skills by engine follow what was read (the roster, the bots' checks)
			if (s.caps.skills) app_.team().set_engine_skills(engine::engine_skills(*setup, s.skills));
			cache_[id] = std::move(s);
			if (id == current_) {
				set_text(status_, "");
				render();
			}
		});
	});
}

Rid EnginesWindow::add_xml(Rid parent, const std::string& xml) {
	const Rid w = Rwidget_create_from_xml(xml.c_str(), xml.size());
	if (w != R_INVALID_ID) Rwidget_add_child(parent, w);
	return w;
}

void EnginesWindow::on_click(Rid button, std::function<void()> fn) {
	if (button == R_INVALID_ID) return;
	hits_.push_back(std::make_unique<Hit>(Hit{ this, std::move(fn) }));
	Rbutton_set_clicked_callback(button, &EnginesWindow::on_hit, hits_.back().get());
}

void EnginesWindow::on_hit(Rid, void* user_data) {
	auto* h = static_cast<Hit*>(user_data);
	// later: the click may rebuild what holds this button
	if (h->fn) post_ui([fn = h->fn] { fn(); });
}

void EnginesWindow::on_mode(Rid, int index, void* user_data) {
	auto* self = static_cast<EnginesWindow*>(user_data);
	if (self->filling_ || index < 0 || static_cast<size_t>(index) >= self->mode_values_.size()) return;
	const std::string mode = self->mode_values_[static_cast<size_t>(index)];
	post_ui([self, mode] { self->set_mode(mode); });
}

void EnginesWindow::render() {
	if (body_ == R_INVALID_ID || current_.empty()) return;
	Rwidget_clear_children(body_);
	hits_.clear();
	fill_tabs();
	shown_sections_.clear();
	f_name_ = f_command_ = f_args_ = f_env_ = f_scope_ = mode_combo_ = R_INVALID_ID;
	const std::string id = current_;
	std::shared_ptr<const engine::Setup> setup = engine::setup_of(id);
	const engine::EngineProfile& p = setup->profile();
	const engine::SetupCaps caps = setup->caps();
	const engine::SetupStatus st = setup->status(engine::Detector::get().of(id));
	const auto cached = cache_.find(id);
	const engine::SetupSnapshot* snap = cached != cache_.end() ? &cached->second : nullptr;
	const bool reading = !snap;

	// ---- Status ----
	shown_sections_.push_back("status");
	{
		const char* tone = st.state == "ready" ? "t-emerald" : st.state == "needs-login" ? "t-amber" : st.state == "missing" ? "muted" : "dim";
		std::string kind = p.kind == engine::EngineKind::Claude ? "stream-json" : p.builtin ? "ACP" : "ACP \xC2\xB7 yours";
		if (!p.legacy.empty()) kind += " \xC2\xB7 " + p.legacy;
		std::string xml = "<Border Class=\"card\" Padding=\"10,6,8,6\"><VBox Spacing=\"3\"><HBox Spacing=\"8\"><Label Class=\"name\" Slot.VAlign=\"Center\">" +
			esc(p.name) + "</Label><Label Class=\"dim\" FontSize=\"11\" Slot.VAlign=\"Center\">" + esc(kind) + "</Label>";
		if (id == engine::Registry::get().default_id()) xml += chip("DEFAULT", "violet");
		xml += "<Spacer Slot.Fill=\"1\"/><Button Name=\"settings\" Class=\"pill\" Tooltip=\"Its command, arguments, environment, default model, the default engine (Settings \xE2\x80\xBA AI)\">Settings\xE2\x80\xA6</Button></HBox>";
		xml += std::string("<Label Class=\"") + tone + "\" FontSize=\"12\" Wrap=\"true\">" + esc(st.line) + "</Label>";
		const std::string hint = st.state == "missing" ? st.install : st.state == "needs-login" ? st.login : std::string();
		if (!hint.empty())
			xml += "<HBox Spacing=\"6\"><Label Class=\"dim\" FontSize=\"11\" Slot.VAlign=\"Center\">" + std::string(st.state == "missing" ? "Install:" : "Log in:") +
				"</Label>" + chip(hint) + "<Button Name=\"copy\" Style=\"Flat\" Tooltip=\"Copy the command (run it in a terminal)\">Copy</Button><Spacer Slot.Fill=\"1\"/></HBox>";
		xml += "</VBox></Border>";
		const Rid card = add_xml(body_, xml);
		if (card != R_INVALID_ID) {
			on_click(Rwidget_find(card, "settings"), [this] {
				modal_->close();
				app_.layout().open_settings(SettingsModal::kAiSection);
			});
			if (!hint.empty()) {
				on_click(Rwidget_find(card, "copy"), [this, hint] {
					Rclipboard_set_text(hint.c_str());
					app_.status("Copied: {}", hint);
				});
			}
		}
	}

	// ---- Models ----
	shown_sections_.push_back("models");
	{
		add_xml(body_, section("MODELS"));
		const std::vector<engine::SetupModel> models = setup->models();
		const FlowCenter::ModelsState ms = app_.flows().models_state(id);
		std::string line = "Default: " + (p.model.empty() ? std::string("the engine's own") : p.model);
		std::string list;
		for (size_t i = 0; i < models.size() && i < 24; ++i) list += (i ? " \xC2\xB7 " : "") + models[i].label;
		if (models.size() > 24) list += std::format(" \xC2\xB7 and {} more", models.size() - 24);
		std::string xml = "<VBox Spacing=\"4\"><Label FontSize=\"12\">" + esc(line) + "</Label>";
		if (!list.empty()) xml += "<Label Class=\"dim\" FontSize=\"12\" Wrap=\"true\">" + esc(list) + "</Label>";
		else xml += muted(ms.loading ? "Asking the engine for its models\xE2\x80\xA6" : !ms.error.empty() ? ms.error : "Not listed yet: \xE2\x86\xBB Refresh asks the engine.");
		xml += "</VBox>";
		add_xml(body_, xml);
	}

	// ---- MCP servers ----
	if (caps.mcp) {
		shown_sections_.push_back("mcp");
		std::string head = "<HBox Spacing=\"8\">" + section("MCP SERVERS") + "<Spacer Slot.Fill=\"1\"/>";
		if (caps.mcp_write && !adding_) head += "<Button Name=\"add\" Style=\"Flat\" Slot.VAlign=\"Bottom\" Tooltip=\"Add an MCP server through the engine's own CLI\">Add\xE2\x80\xA6</Button>";
		if (p.kind == engine::EngineKind::Claude)
			head += "<Button Name=\"connectors\" Style=\"Flat\" Slot.VAlign=\"Bottom\" Tooltip=\"Every engine's MCP servers in one view: live status, sign-in, tools\">MCP Servers\xE2\x80\xA6</Button>";
		head += "</HBox>";
		const Rid h = add_xml(body_, head);
		if (h != R_INVALID_ID) {
			on_click(Rwidget_find(h, "add"), [this] {
				adding_ = true;
				form_error_.clear();
				render();
				if (f_name_ != R_INVALID_ID) Rwidget_focus(f_name_);
			});
			on_click(Rwidget_find(h, "connectors"), [this] {
				modal_->close();
				app_.hub().open(Hub::Tab::Connectors);
			});
		}
		if (!caps.mcp_write)
			add_xml(body_, muted("Read only: Odin reads " + p.name + "'s own configuration and does not change it (no CLI to add or remove a server). Edit it with " + p.name + " itself."));
		if (adding_) {
			std::string scopes;
			std::string xml = "<Border Class=\"card\" Padding=\"10,8,10,8\"><VBox Spacing=\"6\">"
				"<HBox Spacing=\"8\"><Label Width=\"120\" Slot.VAlign=\"Center\">Name</Label><TextInput Name=\"f.name\" Placeholder=\"github\" Slot.Fill=\"1\"/></HBox>"
				"<HBox Spacing=\"8\"><Label Width=\"120\" Slot.VAlign=\"Center\">Command or URL</Label><TextInput Name=\"f.command\" Placeholder=\"npx  \xC2\xB7  https://mcp.example.com/mcp\" Slot.Fill=\"1\"/></HBox>"
				"<HBox Spacing=\"8\"><Label Width=\"120\" Slot.VAlign=\"Center\">Arguments</Label><TextInput Name=\"f.args\" Placeholder=\"-y @modelcontextprotocol/server-github\" Slot.Fill=\"1\"/></HBox>"
				"<HBox Spacing=\"8\"><Label Width=\"120\" Slot.VAlign=\"Center\">Environment</Label><TextInput Name=\"f.env\" Placeholder=\"KEY=value KEY2=value\" Slot.Fill=\"1\"/></HBox>"
				"<HBox Spacing=\"8\"><Label Width=\"120\" Slot.VAlign=\"Center\">Scope</Label><ComboBox Name=\"f.scope\" Width=\"220\"/><Spacer Slot.Fill=\"1\"/>"
				"<Button Name=\"f.cancel\" Style=\"Flat\">Cancel</Button><Button Name=\"f.add\" Style=\"Primary\">Add Server</Button></HBox>";
			if (!form_error_.empty()) xml += "<Label Class=\"t-red\" FontSize=\"12\" Wrap=\"true\">" + esc(form_error_) + "</Label>";
			xml += "</VBox></Border>";
			const Rid form = add_xml(body_, xml);
			if (form != R_INVALID_ID) {
				f_name_ = Rwidget_find(form, "f.name");
				f_command_ = Rwidget_find(form, "f.command");
				f_args_ = Rwidget_find(form, "f.args");
				f_env_ = Rwidget_find(form, "f.env");
				f_scope_ = Rwidget_find(form, "f.scope");
				for (const std::string& s : caps.mcp_scopes) Rcombo_box_add_item(f_scope_, s.c_str());
				Rcombo_box_set_selected(f_scope_, 0);
				on_click(Rwidget_find(form, "f.cancel"), [this] {
					adding_ = false;
					render();
				});
				on_click(Rwidget_find(form, "f.add"), [this] { add_mcp(); });
			}
		}
		if (reading) add_xml(body_, muted("Reading\xE2\x80\xA6"));
		else {
			if (!snap->mcp_error.empty()) add_xml(body_, "<Label Class=\"t-amber\" FontSize=\"12\" Wrap=\"true\">" + esc(snap->mcp_error) + "</Label>");
			if (snap->mcp.empty()) add_xml(body_, muted("No MCP server."));
			for (const engine::McpEntry& e : snap->mcp) {
				std::string xml = "<Border Class=\"card\" Padding=\"10,5,8,5\"><VBox Spacing=\"2\"><HBox Spacing=\"6\"><Label Class=\"name\" Slot.VAlign=\"Center\">" + esc(e.name) + "</Label>";
				xml += chip(e.transport, "cyan") + chip(e.scope);
				if (!e.enabled) xml += chip("off", "amber");
				if (e.odin) xml += chip("Odin", "violet");
				if (!e.status.empty()) xml += chip(e.status, e.status == "connected" ? "emerald" : e.status == "failed" ? "red" : "amber");
				xml += "<Spacer Slot.Fill=\"1\"/>";
				const bool can_remove = caps.mcp_write && e.removable && !e.odin;
				if (can_remove) {
					const bool confirm = pending_remove_ == e.name + "\n" + e.scope;
					xml += std::string("<Button Name=\"remove\" Style=\"Flat\"") + (confirm ? " Class=\"danger\"" : "") + " Tooltip=\"Remove it through the engine's own CLI\">" +
						(confirm ? "Remove for Good" : "Remove") + "</Button>";
				}
				xml += "</HBox><Label Class=\"dim\" FontSize=\"11\" Wrap=\"false\">" + esc(e.target) + "</Label>";
				if (!e.env_keys.empty()) {
					std::string keys;
					for (const std::string& k : e.env_keys) keys += (keys.empty() ? "" : ", ") + k;
					xml += "<Label Class=\"dim\" FontSize=\"11\" Wrap=\"true\">env: " + esc(keys) + "</Label>";
				}
				xml += "</VBox></Border>";
				const Rid row = add_xml(body_, xml);
				if (row != R_INVALID_ID && can_remove) on_click(Rwidget_find(row, "remove"), [this, e] { remove_mcp(e); });
			}
		}
	}

	auto item_list = [&](const char* title, const std::vector<engine::SetupItem>& items, const char* empty, const char* link, std::function<void()> open_link) {
		std::string head = "<HBox Spacing=\"8\">" + section(title) + "<Spacer Slot.Fill=\"1\"/>";
		if (link) head += std::string("<Button Name=\"link\" Style=\"Flat\" Slot.VAlign=\"Bottom\">") + link + "</Button>";
		head += "</HBox>";
		const Rid h = add_xml(body_, head);
		if (h != R_INVALID_ID && link) on_click(Rwidget_find(h, "link"), std::move(open_link));
		if (reading) {
			add_xml(body_, muted("Reading\xE2\x80\xA6"));
			return;
		}
		if (items.empty()) add_xml(body_, muted(empty));
		const size_t limit = 60;
		for (size_t i = 0; i < items.size() && i < limit; ++i) {
			const engine::SetupItem& it = items[i];
			std::string xml = "<HBox Spacing=\"6\"><Label FontSize=\"12\" Slot.VAlign=\"Center\">" + esc(it.name) + "</Label>" + chip(it.scope) +
				"<Label Class=\"dim\" FontSize=\"11\" Slot.VAlign=\"Center\" Slot.Fill=\"1\" Wrap=\"false\">" + esc(it.description) + "</Label></HBox>";
			add_xml(body_, xml);
		}
		if (items.size() > limit) add_xml(body_, muted(std::format("and {} more", items.size() - limit)));
	};

	// ---- Agents ----
	if (caps.agents) {
		shown_sections_.push_back("agents");
		item_list("AGENTS", snap ? snap->agents : std::vector<engine::SetupItem>{},
			"None of its own: a bot runs on it with its definition carried into the first prompt.", nullptr, {});
	}
	// ---- Skills ----
	if (caps.skills) {
		shown_sections_.push_back("skills");
		const bool claude = p.kind == engine::EngineKind::Claude;
		item_list("SKILLS", snap ? snap->skills : std::vector<engine::SetupItem>{}, "No skill.", claude ? "Skills\xE2\x80\xA6" : nullptr, [this] {
			modal_->close();
			app_.hub().open(Hub::Tab::Skills);
		});
	}

	// ---- Integration ----
	if (snap && snap->integration.supported) {
		shown_sections_.push_back("integration");
		const engine::SetupIntegration& in = snap->integration;
		add_xml(body_, section("INTEGRATION"));
		std::string xml = "<HBox Spacing=\"8\"><VBox Spacing=\"2\" Slot.Fill=\"1\"><Label FontSize=\"12\" Wrap=\"true\">" + esc(in.what) + "</Label>";
		xml += "<HBox Spacing=\"6\">" + (in.outdated ? chip("outdated", "amber") : in.installed ? chip("installed", "emerald") : chip("not installed"));
		if (!in.detail.empty()) xml += "<Label Class=\"dim\" FontSize=\"11\" Slot.VAlign=\"Center\" Wrap=\"false\">" + esc(in.detail) + "</Label>";
		xml += "</HBox></VBox>";
		if (in.can_change) {
			if (!in.installed || in.outdated) xml += std::string("<Button Name=\"install\" Style=\"Flat\" Slot.VAlign=\"Center\">") + (in.outdated ? "Update" : "Install") + "</Button>";
			if (in.installed) xml += "<Button Name=\"uninstall\" Style=\"Flat\" Slot.VAlign=\"Center\">Remove</Button>";
		}
		xml += "</HBox>";
		const Rid row = add_xml(body_, xml);
		if (row != R_INVALID_ID && in.can_change && !busy_) {
			on_click(Rwidget_find(row, "install"), [this] { integration(true); });
			on_click(Rwidget_find(row, "uninstall"), [this] { integration(false); });
		}
		if (!in.can_change) add_xml(body_, muted("Read only: register it with " + p.name + "'s own configuration (Odin gives its sessions its tools either way)."));
	}

	// ---- Permissions ----
	const engine::SetupPermissions perms = setup->permissions();
	if (perms.supported) {
		shown_sections_.push_back("permissions");
		add_xml(body_, section("PERMISSIONS"));
		const Rid row = add_xml(body_, "<HBox Spacing=\"8\"><Label Slot.VAlign=\"Center\" Width=\"220\">New sessions start in</Label><ComboBox Name=\"mode\" Width=\"320\"/></HBox>");
		add_xml(body_, muted("Odin's own setting ([ai.engines." + id + "] permission_mode in editor.toml): " + p.name +
			"'s configuration is not changed. A session's header still switches it; bypass is never a default."));
		mode_combo_ = row != R_INVALID_ID ? Rwidget_find(row, "mode") : R_INVALID_ID;
		if (mode_combo_ != R_INVALID_ID) {
			filling_ = true;
			mode_values_.clear();
			int pick = 0;
			for (const engine::PermissionChoice& c : perms.choices) {
				if (c.value == perms.current) pick = static_cast<int>(mode_values_.size());
				mode_values_.push_back(c.value);
				Rcombo_box_add_item(mode_combo_, c.label.c_str());
			}
			Rcombo_box_set_selected(mode_combo_, pick);
			Rcombo_box_set_changed_callback(mode_combo_, &EnginesWindow::on_mode, this);
			filling_ = false;
		}
	}
}

void EnginesWindow::add_mcp() {
	if (busy_) return;
	engine::McpSpec spec;
	spec.name = text_of(f_name_);
	spec.command = text_of(f_command_);
	spec.args = words_of(text_of(f_args_));
	spec.env = words_of(text_of(f_env_));
	spec.transport = spec.command.starts_with("http://") || spec.command.starts_with("https://") ? "http" : "stdio";
	const engine::SetupCaps caps = engine::setup_of(current_)->caps();
	const int scope = f_scope_ != R_INVALID_ID ? Rcombo_box_get_selected(f_scope_) : 0;
	if (scope >= 0 && static_cast<size_t>(scope) < caps.mcp_scopes.size()) spec.scope = caps.mcp_scopes[static_cast<size_t>(scope)];
	busy_ = true;
	const std::string id = current_;
	set_text(status_, "Adding " + spec.name + "\xE2\x80\xA6");
	std::shared_ptr<const engine::Setup> setup = engine::setup_of(id);
	engine::SetupContext ctx = context();
	run_async_slow([this, alive = std::weak_ptr<bool>(alive_), setup, ctx, spec, id] {
		const engine::OpResult r = setup->add_mcp(ctx, spec);
		post_ui([this, alive, r, id, name = spec.name] {
			const auto a = alive.lock();
			if (!a || !*a) return;
			busy_ = false;
			if (!r.ok) {
				form_error_ = r.error;
				set_text(status_, "");
				if (id == current_) render();
				return;
			}
			adding_ = false;
			form_error_.clear();
			app_.status("{}: added MCP server {} ({}).", engine::Registry::get().engine(id).name(), name, r.command);
			set_text(status_, "Added " + name + ".");
			load(id, true);
		});
	});
}

void EnginesWindow::remove_mcp(const engine::McpEntry& e) {
	const std::string key = e.name + "\n" + e.scope;
	if (pending_remove_ != key) { // a second click removes it
		pending_remove_ = key;
		render();
		return;
	}
	if (busy_) return;
	pending_remove_.clear();
	busy_ = true;
	const std::string id = current_;
	set_text(status_, "Removing " + e.name + "\xE2\x80\xA6");
	std::shared_ptr<const engine::Setup> setup = engine::setup_of(id);
	engine::SetupContext ctx = context();
	run_async_slow([this, alive = std::weak_ptr<bool>(alive_), setup, ctx, e, id] {
		const engine::OpResult r = setup->remove_mcp(ctx, e.name, e.scope, e.project);
		post_ui([this, alive, r, id, name = e.name] {
			const auto a = alive.lock();
			if (!a || !*a) return;
			busy_ = false;
			set_text(status_, r.ok ? "Removed " + name + "." : "Could not remove " + name + ": " + r.error);
			if (r.ok) app_.status("{}: removed MCP server {} ({}).", engine::Registry::get().engine(id).name(), name, r.command);
			load(id, true);
		});
	});
}

void EnginesWindow::integration(bool install) {
	if (busy_) return;
	busy_ = true;
	const std::string id = current_;
	set_text(status_, install ? "Installing\xE2\x80\xA6" : "Removing\xE2\x80\xA6");
	std::shared_ptr<const engine::Setup> setup = engine::setup_of(id);
	engine::SetupContext ctx = context();
	run_async_slow([this, alive = std::weak_ptr<bool>(alive_), setup, ctx, id, install] {
		const engine::OpResult r = install ? setup->install_integration(ctx) : setup->uninstall_integration(ctx);
		post_ui([this, alive, r, id, install] {
			const auto a = alive.lock();
			if (!a || !*a) return;
			busy_ = false;
			const std::string name = engine::Registry::get().engine(id).name();
			set_text(status_, r.ok ? std::format("{}: {}.", name, install ? "installed" : "removed") : std::format("{}: {}", name, r.error));
			load(id, true);
		});
	});
}

void EnginesWindow::set_mode(const std::string& mode) {
	const std::string id = current_;
	Config& c = app_.config();
	Config::write_default(c); // the file exists from here on (never overwritten)
	std::string text;
	files::read(Config::user_file(), text);
	files::write(Config::user_file(), engine::with_permission_mode(std::move(text), id, mode));
	auto it = std::find_if(c.ai_engines.begin(), c.ai_engines.end(), [&](const Config::AiEngine& e) { return e.id == id; });
	if (it == c.ai_engines.end()) {
		c.ai_engines.push_back(Config::AiEngine{});
		c.ai_engines.back().id = id;
		it = c.ai_engines.end() - 1;
	}
	it->permission_mode = mode;
	// sessions started from now on use it
	for (const engine::EngineProfile& p : engine::resolve_profiles(c.engine_overrides())) {
		if (p.id == id) engine::Registry::get().engine(id).set_profile(p);
	}
	app_.status("{}: new sessions start in {}.", engine::Registry::get().engine(id).name(), mode.empty() ? std::string("the engine's default mode") : mode);
	render();
}

std::string EnginesWindow::dump() const {
	std::string out = "engines tabs:";
	for (const std::string& id : tab_ids()) out += " " + id + (id == current_ ? "*" : "");
	out += "\nengines shown: " + current_ + " sections:";
	for (const std::string& s : shown_sections_) out += " " + s;
	const auto it = cache_.find(current_);
	if (it != cache_.end()) {
		out += std::format(" mcp={} agents={} skills={}", it->second.mcp.size(), it->second.agents.size(), it->second.skills.size());
		for (const engine::McpEntry& e : it->second.mcp) out += "\n  mcp " + e.name + " (" + e.scope + ") " + e.target;
		if (!it->second.mcp_error.empty()) out += "\n  mcp error: " + it->second.mcp_error;
	} else {
		out += " (reading)";
	}
	if (!form_error_.empty()) out += "\n  form error: " + form_error_;
	return out + "\n";
}

void EnginesWindow::test(const std::string& what) {
	if (what == "open" || what.starts_with("open:")) open(what.size() > 5 ? what.substr(5) : std::string());
	else if (what.starts_with("tab:")) select(what.substr(4));
	else if (what == "refresh") load(current_, true);
	else if (what == "dump") std::fprintf(stderr, "%s", dump().c_str());
	else if (what.starts_with("add:")) { // add:<name>=<command or url> [args]
		const std::string rest = what.substr(4);
		const size_t eq = rest.find('=');
		adding_ = true;
		render();
		Rtext_input_set_text(f_name_, rest.substr(0, eq).c_str());
		const std::vector<std::string> words = words_of(eq == std::string::npos ? std::string() : rest.substr(eq + 1));
		std::string args;
		for (size_t i = 1; i < words.size(); ++i) args += (i > 1 ? " " : "") + words[i];
		Rtext_input_set_text(f_command_, words.empty() ? "" : words[0].c_str());
		Rtext_input_set_text(f_args_, args.c_str());
		add_mcp();
	} else if (what.starts_with("remove:")) {
		const auto it = cache_.find(current_);
		if (it == cache_.end()) return;
		for (const engine::McpEntry& e : it->second.mcp) {
			if (e.name != what.substr(7)) continue;
			pending_remove_ = e.name + "\n" + e.scope;
			remove_mcp(e);
			return;
		}
	} else if (what.starts_with("mode:")) set_mode(what.substr(5));
	else if (what == "addform") {
		adding_ = true;
		render();
	}
}

} // namespace ed
