#include "engine/engine_switcher.hpp"
#include "engine/engine_usage.hpp"

#include "app/editor_app.hpp"
#include "app/status_bar.hpp"
#include "session/sessions.hpp"
#include "core/command_registry.hpp"
#include "core/config.hpp"
#include "core/files.hpp"
#include "core/modal_panel.hpp"
#include "core/raven.hpp"
#include "core/toml_edit.hpp"
#include "engine/engine.hpp"
#include "engine/engine_detect.hpp"
#include "engine/engine_picker.hpp"
#include "engine/engines_window.hpp"
#include "analytics/usage_window.hpp"

#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <format>

namespace ed {

namespace {

std::string esc(std::string_view text) {
	std::string out;
	for (char ch : text) out += ch == '<' ? std::string("&lt;") : ch == '&' ? std::string("&amp;") : ch == '"' ? std::string("&quot;") : std::string(1, ch);
	return out;
}

} // namespace

bool engine_switch::set_default(EditorApp& app, const std::string& id) {
	engine::Registry& registry = engine::Registry::get();
	if (id.empty() || registry.engine(id).id() != id) return false;
	app.config().ai_engine = id;
	const fs::path path = Config::user_file();
	Config::write_default(app.config()); // the file exists from here on (never overwritten)
	std::string text;
	files::read(path, text);
	files::write(path, toml_edit::set(std::move(text), "ai", "engine", toml_edit::quote(id)));
	registry.set_default(id);
	app.sessions().engine_changed();
	app.status("Odin runs on {}: every session goes on there.", registry.engine(id).name());
	return true;
}

EngineSwitcher::EngineSwitcher(EditorApp& app) : Module(app) {}

EngineSwitcher::~EngineSwitcher() { *alive_ = false; }

void EngineSwitcher::init() {
	app_.commands().add("ai.engine", "AI: Switch Engine... (every session goes on there)", "Mod+Alt+E", [this] { open(); });
}

bool EngineSwitcher::build() {
	if (root_ != R_INVALID_ID) return true;
	const Rid find = app_.widget("findwidget");
	const Rid overlay = find != R_INVALID_ID ? Rwidget_get_parent(find) : R_INVALID_ID;
	if (overlay == R_INVALID_ID) return false;
	modal_ = std::make_unique<ModalPanel>(overlay, files::generic(app_.ui_dir()), "Engine", "sparkle", "engine_switch.content");
	modal_->set_size_policy("engine_switch", 0.42f, 0.62f);
	root_ = Rwidget_create_from_xml_file(files::generic(app_.ui_dir() / "panels" / "engine_switch.xml").c_str());
	if (root_ == R_INVALID_ID) return false;
	Rwidget_add_child(modal_->content(), root_);
	Rslot_set_fill(root_, 1.0f);
	list_ = find_widget(root_, "esw.list");
	note_ = find_widget(root_, "esw.note");
	if (const Rid usage = find_widget(root_, "esw.usage"); usage != R_INVALID_ID)
		on_click(usage, [this] {
			modal_->close();
			app_.usage().open();
		});
	if (const Rid all = find_widget(root_, "esw.engines"); all != R_INVALID_ID)
		on_click(all, [this] {
			modal_->close();
			app_.engines().open();
		});
	return true;
}

void EngineSwitcher::open() {
	if (!build()) return;
	modal_->open();
	render();
	// what is installed: looked up again in the background, the cards say it when it is known
	engine::Detector::get().refresh(engine::Registry::get().profiles(), [this, alive = std::weak_ptr<bool>(alive_)] {
		if (const auto a = alive.lock(); a && *a && modal_ && modal_->visible()) render();
	});
}

void EngineSwitcher::render() {
	if (list_ == R_INVALID_ID) return;
	// every open session runs on the engine in use: how many there are, said under the intro
	const size_t open = app_.sessions().open_session_count();
	set_visible(note_, open > 0);
	if (open > 0)
		set_text(note_, std::format("{} open session{} move{} along, each in its own tab with its whole conversation (a busy one once its turn ends).",
			open, open == 1 ? "" : "s", open == 1 ? "s" : ""));
	hits_.clear();
	shown_.clear();
	Rwidget_clear_children(list_);
	const engine::Registry& registry = engine::Registry::get();
	const std::vector<engine::EngineProfile> profiles = registry.profiles();
	const engine::EnginePicker picker = engine::EnginePicker::make(profiles, engine::Detector::get().all(), registry.default_id());
	// the default first, then the installed ones, then the rest; a legacy engine only when it is there
	std::vector<size_t> order;
	for (int pass = 0; pass < 3; ++pass)
		for (size_t i = 0; i < picker.items().size(); ++i) {
			const engine::PickerItem& item = picker.items()[i];
			if (i < profiles.size() && !profiles[i].legacy.empty() && item.missing && !profiles[i].configured) continue;
			const int rank = item.is_default ? 0 : !item.missing ? 1 : 2;
			if (rank == pass) order.push_back(i);
		}
	for (size_t i : order) {
		const engine::PickerItem& item = picker.items()[i];
		const char* tone = item.missing ? "muted" : !item.hint.empty() ? "t-amber" : item.ready ? "t-emerald" : "dim";
		const std::string kind = i < profiles.size() && profiles[i].kind == engine::EngineKind::Claude ? "stream-json" : "ACP";
		std::string xml = std::format("<Border Class=\"card{}\" Padding=\"12,8,10,8\"><VBox Spacing=\"3\"><HBox Spacing=\"8\">", item.is_default ? " selected" : "");
		xml += "<Label Class=\"name\" FontSize=\"14\" Slot.VAlign=\"Center\">" + esc(item.name) + "</Label>";
		xml += "<Label Class=\"dim\" FontSize=\"11\" Slot.VAlign=\"Center\">" + esc(kind) + "</Label>";
		if (item.is_default) xml += "<Border Class=\"chip\" Padding=\"6,0\" Slot.VAlign=\"Center\"><Label FontSize=\"10\" Class=\"t-violet\">IN USE</Label></Border>";
		xml += "<Spacer Slot.Fill=\"1\"/>";
		xml += "<Button Name=\"setup\" Style=\"Flat\" Tooltip=\"Its MCP servers, agents, skills and permissions (the Engines window)\">Setup\xE2\x80\xA6</Button>";
		if (!item.is_default)
			xml += std::string("<Button Name=\"use\" Class=\"pill\"") + (item.missing ? " IsEnabled=\"false\"" : "") +
				" Tooltip=\"Every session runs on it from here on: the open ones go on in place, with their whole conversation\">Use</Button>";
		xml += "</HBox>";
		xml += std::string("<Label Class=\"") + tone + "\" FontSize=\"12\" Wrap=\"true\">" + esc(item.status) + "</Label>";
		if (!item.hint.empty())
			xml += "<HBox Spacing=\"6\"><Label Class=\"dim\" FontSize=\"11\" Slot.VAlign=\"Center\">" + std::string(item.missing ? "Install:" : "Log in:") +
				"</Label><Border Class=\"chip\" Padding=\"6,1\" Slot.VAlign=\"Center\"><Label FontSize=\"11\">" + esc(item.hint) +
				"</Label></Border><Button Name=\"copy\" Style=\"Flat\" Tooltip=\"Copy the command (run it in a terminal)\">Copy</Button><Spacer Slot.Fill=\"1\"/></HBox>";
		xml += "</VBox></Border>";
		const Rid card = Rwidget_create_from_xml(xml.c_str(), xml.size());
		if (card == R_INVALID_ID) continue;
		Rwidget_add_child(list_, card);
		shown_.push_back(item.id + (item.is_default ? "*" : ""));
		const std::string id = item.id, hint = item.hint;
		if (const Rid b = find_widget(card, "use"); b != R_INVALID_ID) on_click(b, [this, id] { use(id); });
		if (const Rid b = find_widget(card, "setup"); b != R_INVALID_ID)
			on_click(b, [this, id] {
				modal_->close();
				app_.engines().open(id);
			});
		if (const Rid b = find_widget(card, "copy"); b != R_INVALID_ID)
			on_click(b, [this, hint] {
				Rclipboard_set_text(hint.c_str());
				app_.status("Copied: {}", hint);
			});
	}
}

void EngineSwitcher::use(const std::string& id) {
	if (!engine_switch::set_default(app_, id)) return;
	render();
}

void EngineSwitcher::on_click(Rid button, std::function<void()> fn) {
	hits_.push_back(std::make_unique<Hit>(Hit{ this, std::move(fn) }));
	Rbutton_set_clicked_callback(button, &EngineSwitcher::on_hit, hits_.back().get());
}

void EngineSwitcher::on_hit(Rid, void* user_data) {
	// run after the click: the handler may rebuild the cards (and this button)
	auto fn = static_cast<Hit*>(user_data)->fn;
	post_ui([fn] { fn(); });
}

void EngineSwitcher::test(const std::string& what) {
	if (what == "open") open();
	else if (what.starts_with("use:")) use(what.substr(4));
	else if (what.starts_with("usage:")) {
		// usage:<engine>=<percent> (screenshots): as if the engine had reported it
		const std::string rest = what.substr(6);
		const size_t eq = rest.find('=');
		if (eq != std::string::npos) {
			engine::Usage u;
			u.percent = std::atof(rest.c_str() + eq + 1);
			u.window = "5h";
			u.resets_at = static_cast<int64_t>(std::time(nullptr)) + 3600;
			engine::UsageStore::get().report(rest.substr(0, eq), u);
		}
	}
	else if (what == "dump") {
		std::string out = "[engine-switch] default=" + engine::Registry::get().default_id() + " cards=";
		for (const std::string& s : shown_) out += s + ' ';
		std::fprintf(stderr, "%s\n", out.c_str());
	}
}

} // namespace ed
