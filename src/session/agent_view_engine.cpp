// An agent tab and what its engine offers beyond turns (engine/engine.hpp: Command, Capabilities):
// the composer's slash commands (session/slash_picker), the interactive ones done with the editor's
// own UI, the MCP servers' sign-in / reconnect / on-off, the engine's sign-in, the status sheet.
// Nothing here knows a CLI: the session says what it can, the engine says its terminal fallbacks.
#include "session/agent_view.hpp"

#include "app/editor_app.hpp"
#include "app/layout.hpp"
#include "app/settings_modal.hpp"
#include "session/sessions.hpp"
#include "session/slash_picker.hpp"
#include "session/status_sheet.hpp"
#include "core/raven.hpp"
#include "core/toast.hpp"
#include "engine/slash_commands.hpp"
#include "hub/hub.hpp"
#include "team/team.hpp"
#include "terminal/terminal_panel.hpp"

#include <cstdio>
#include <cstdlib>
#include <format>

namespace ed::session {

namespace {

// "sentry" or "plugin:sentry:sentry" -> the server's full name as the session knows it
std::string resolve_server(const std::vector<engine::McpServerState>& servers, const std::string& typed) {
	for (const auto& s : servers) {
		if (s.name == typed) return s.name;
	}
	for (const auto& s : servers) {
		if (engine::slash::display_name(s.name) == typed) return s.name;
	}
	return typed;
}

std::string with_commas(int64_t n) {
	std::string digits = std::to_string(n), out;
	for (size_t i = 0; i < digits.size(); ++i) {
		if (i > 0 && (digits.size() - i) % 3 == 0) out += ',';
		out += digits[i];
	}
	return out;
}

} // namespace

void AgentView::wire_engine() {
	// the "/" list over the composer
	slash_ = std::make_unique<SlashPicker>(composer_, find_widget(root_, "agent.slash.box"), find_widget(root_, "agent.slash"));
	slash_->commands = [this]() -> const std::vector<engine::Command>& { return session_->commands(); };
	// the engine lists its own commands once it runs: started on the first "/" (a handshake, no turn)
	slash_->on_open = [this] {
		if (!session_->running() && session_->state() != AgentSession::State::Exited) session_->start();
	};
	slash_->on_run = [this] {
		post_ui([this, alive = std::weak_ptr<bool>(alive_)] {
			if (const auto a = alive.lock(); a && *a) send();
		});
	};
	session_->on_commands = [this] {
		if (slash_ && slash_->visible()) slash_->update();
	};
	session_->on_mcp = [this] {
		hub::note_mcp_states(engine::record_engine(session_->engine_id()), session_->mcp_servers());
		app_.hub().mcp_changed();
		update_activity(); // the "needs sign-in" notice
		if (status_sheet_ && status_sheet_->is_open()) status_sheet_->show("Session status", status_markdown());
	};
	session_->on_auth_url = [this](const std::string& server, const std::string& url) {
		if (url.empty()) return;
		// automated runs (tests, screenshots) never open a browser: the URL is printed
		if (std::getenv("EDITOR_FRAMES")) std::fprintf(stderr, "auth url (%s): %s\n", server.c_str(), url.c_str());
		else Ropen_url(url.c_str());
		const std::string who = server.empty() ? engine::Registry::get().short_name(session_->engine_id()) : engine::slash::display_name(server);
		app_.toast().show(Toast::Kind::Info,
			server.empty() ? std::format("Sign in to {} in your browser: the session goes on once it is done.", who)
						   : std::format("Sign in to {} in your browser: it reconnects by itself once you are done.", who),
			"Copy link", [url] { Rclipboard_set_text(url.c_str()); }, 12.0);
	};
	session_->on_op_result = [this](const engine::Event& e) {
		const std::string who = e.id.empty() ? std::string() : engine::slash::display_name(e.id);
		if (e.name == "mcp_authenticate" && e.error) {
			const std::string server = e.id;
			app_.toast().show(Toast::Kind::Error, std::format("{}: the sign-in did not start ({})", who, e.text), "Sign in in a terminal",
				[this, alive = std::weak_ptr<bool>(alive_), server] {
					if (const auto a = alive.lock(); a && *a) mcp_login_in_terminal(server);
				},
				12.0);
		} else if (e.name == "mcp_authenticate") {
			app_.toast().show(Toast::Kind::Info, std::format("{} is signed in.", who), {}, {}, 4.0);
		} else if (e.name == "mcp_reconnect") {
			if (e.error) app_.toast().show(Toast::Kind::Error, std::format("{} did not reconnect: {}", who, e.text), {}, {}, 8.0);
		} else if (e.name == "mcp_toggle") {
			app_.toast().show(e.error ? Toast::Kind::Error : Toast::Kind::Info, e.error ? std::format("{}: {}", who, e.text) : std::format("{} changed (the engine keeps it for this project).", who), {}, {}, 5.0);
		} else if (e.name == "login") {
			if (e.error) {
				app_.toast().show(Toast::Kind::Error, "The sign-in did not finish: " + e.text, "Sign in in a terminal",
					[this, alive = std::weak_ptr<bool>(alive_)] {
						if (const auto a = alive.lock(); a && *a) {
							const auto argv = engine::Registry::get().engine(session_->engine_id()).login_command();
							if (!argv.empty()) app_.terminal().open("Sign in", argv, session_->cwd());
						}
					},
					12.0);
			} else {
				app_.toast().show(Toast::Kind::Info, "Signed in: " + e.text, {}, {}, 5.0);
			}
		}
	};
	session_->on_status = [this] {
		if (status_wanted_ || (status_sheet_ && status_sheet_->is_open())) {
			if (!status_sheet_) status_sheet_ = std::make_unique<StatusSheet>(app_);
			status_sheet_->show("Session status", status_markdown());
		}
	};
}

bool AgentView::run_slash(const std::string& text) {
	const engine::slash::Route r = engine::slash::route(text, session_->commands());
	using A = engine::slash::Route::Action;
	if (r.action == A::Send) return false;
	if (r.action == A::Terminal) {
		// the engine's own terminal UI: its CLI with the command typed
		const auto argv = engine::Registry::get().engine(session_->engine_id()).login_command();
		const std::string program = argv.empty() ? std::string() : argv.front();
		if (program.empty()) return false;
		const Rid t = app_.terminal().open("/" + r.name, {}, session_->cwd());
		if (t == R_INVALID_ID) return false;
		app_.terminal().paste(t, program + "\n");
		app_.toast().show(Toast::Kind::Info, std::format("/{} needs {}'s own screen: type it there.", r.name, program), {}, {}, 8.0);
		return true;
	}
	const std::string& ui = r.ui;
	if (ui == "connectors") {
		const engine::slash::McpArgs m = engine::slash::mcp_args(r.args);
		const std::string server = resolve_server(session_->mcp_servers(), m.server);
		if (m.verb.empty() || server.empty()) app_.hub().open(Hub::Tab::Connectors);
		else if (m.verb == "reconnect") mcp_reconnect(server);
		else if (m.verb == "enable" || m.verb == "disable") mcp_toggle(server, m.verb == "enable");
		else if (m.verb == "auth" || m.verb == "authenticate" || m.verb == "login") mcp_authenticate(server);
		else app_.hub().open(Hub::Tab::Connectors);
		return true;
	}
	if (ui == "login") {
		engine_login();
		return true;
	}
	if (ui == "permissions") {
		app_.layout().open_settings(SettingsModal::kClaudeSection);
		return true;
	}
	if (ui == "team") {
		app_.commands().run("team.show");
		return true;
	}
	if (ui == "plugins") {
		app_.hub().open(Hub::Tab::Packs);
		return true;
	}
	if (ui == "settings") {
		if (!r.args.empty()) return false; // "/config key=value": the engine's own setting, sent as typed
		app_.layout().open_settings(SettingsModal::kAiSection);
		return true;
	}
	if (ui == "model") {
		if (r.args.empty()) choose_model();
		else {
			session_->set_model(r.args);
			sync_record();
			update_header();
		}
		return true;
	}
	if (ui == "resume") {
		app_.commands().run("claude.switch");
		return true;
	}
	if (ui == "status") {
		show_status();
		return true;
	}
	if (ui == "clear") {
		app_.sessions().new_session(session_->cwd(), session_->agent(), session_->engine_id());
		return true;
	}
	return false;
}

void AgentView::mcp_authenticate(const std::string& server) {
	if (server.empty()) return;
	if (!session_->running()) session_->start();
	if (session_->capabilities().mcp_auth) {
		session_->mcp_authenticate(server);
		app_.toast().show(Toast::Kind::Info, std::format("Opening the sign-in page of {}\xE2\x80\xA6", engine::slash::display_name(server)), {}, {}, 4.0);
		return;
	}
	mcp_login_in_terminal(server);
}

void AgentView::mcp_login_in_terminal(const std::string& server) {
	const engine::Engine& eng = engine::Registry::get().engine(session_->engine_id());
	std::vector<std::string> argv = eng.mcp_login_command(server);
	const Rid t = app_.terminal().open("Sign in: " + engine::slash::display_name(server), argv, session_->cwd());
	if (t == R_INVALID_ID) {
		app_.status("Cannot open a terminal.");
		return;
	}
	if (argv.empty()) {
		// no sign-in command of its own: its interactive screen (/mcp, pick the server, Authenticate)
		const auto login = eng.login_command();
		if (!login.empty()) app_.terminal().paste(t, login.front() + "\n");
		app_.toast().show(Toast::Kind::Info, "Type /mcp there, pick the server and Authenticate.", {}, {}, 10.0);
	} else {
		app_.toast().show(Toast::Kind::Info,
			std::format("Finish the sign-in of {} in the terminal: this session reconnects it once it is done.", engine::slash::display_name(server)), {}, {},
			10.0);
	}
	// the token is stored where every session of the engine reads it: reconnected until it connects
	if (session_->running()) session_->watch_auth(server, true);
}

void AgentView::mcp_reconnect(const std::string& server) {
	if (!session_->running()) session_->start();
	if (!session_->capabilities().mcp_reconnect) {
		app_.status("This engine cannot reconnect a server from the editor.");
		return;
	}
	session_->mcp_reconnect(server);
}

void AgentView::mcp_toggle(const std::string& server, bool enabled) {
	if (!session_->running()) session_->start();
	if (!session_->capabilities().mcp_toggle) {
		app_.status("This engine cannot turn a server on or off from the editor.");
		return;
	}
	session_->mcp_toggle(server, enabled);
}

void AgentView::engine_login() {
	const engine::Engine& eng = engine::Registry::get().engine(session_->engine_id());
	if (!session_->running()) session_->start();
	if (session_->capabilities().login) {
		session_->login();
		return;
	}
	const auto argv = eng.login_command();
	if (argv.empty()) {
		app_.status(std::format("{} needs no sign-in from the editor.", eng.name()));
		return;
	}
	if (app_.terminal().open("Sign in: " + eng.name(), argv, session_->cwd()) == R_INVALID_ID) app_.status("Cannot open a terminal.");
}

void AgentView::show_status() {
	if (!status_sheet_) status_sheet_ = std::make_unique<StatusSheet>(app_);
	if (!session_->running()) session_->start();
	const engine::Capabilities caps = session_->capabilities();
	if (caps.status) {
		status_wanted_ = true;
		session_->request_status();
	}
	if (caps.mcp_status) session_->mcp_refresh();
	status_sheet_->show("Session status", status_markdown());
}

std::string AgentView::status_markdown() const {
	const AgentSession& s = *session_;
	const engine::Engine& eng = engine::Registry::get().engine(s.engine_id());
	std::string md = std::format("| Engine | {} |\n| --- | --- |\n", eng.name());
	std::string model = s.model();
	if (const Json& m = s.status()["model"]; m.is_string() && !m.as_string().empty()) model = m.as_string();
	md += std::format("| Model | {} |\n", model.empty() ? std::string("its default") : "`" + model + "`");
	md += std::format("| Permission mode | {} |\n", s.permission_mode().empty() ? std::string("default") : s.permission_mode());
	md += std::format("| Folder | `{}` |\n", s.cwd().generic_string());
	if (const std::string id = s.session_id(); !id.empty()) md += std::format("| Session | `{}` |\n", id);
	const Json& ctx = s.status()["context"];
	if (ctx.is_object()) {
		const int64_t total = static_cast<int64_t>(ctx["totalTokens"].as_number());
		const int64_t max = static_cast<int64_t>(ctx["maxTokens"].as_number());
		md += std::format("| Context | {} / {} tokens ({}%) |\n", with_commas(total), with_commas(max), static_cast<int>(ctx["percentage"].as_number()));
	}
	md += "\n";
	if (ctx.is_object() && !ctx["categories"].items().empty()) {
		md += "### Context by category\n\n| Category | Tokens |\n| --- | ---: |\n";
		for (const Json& c : ctx["categories"].items()) {
			if (c["isDeferred"].as_bool()) continue;
			md += std::format("| {} | {} |\n", c["name"].as_string(), with_commas(static_cast<int64_t>(c["tokens"].as_number())));
		}
		md += "\n";
	}
	if (const Json& cost = s.status()["cost_text"]; cost.is_string() && !cost.as_string().empty()) md += "### Cost\n\n```\n" + cost.as_string() + "\n```\n\n";
	else if (const double c = s.conversation().last_turn().cost_usd; c > 0.0) md += std::format("### Cost\n\n${:.4f} (the last turn's total)\n\n", c);
	if (s.mcp_reported()) {
		md += "### MCP servers\n\n";
		if (s.mcp_servers().empty()) md += "None.\n";
		else {
			md += "| Server | Status | Tools |\n| --- | --- | ---: |\n";
			for (const auto& m : s.mcp_servers()) {
				const int tools = m.tool_count >= 0 ? m.tool_count : static_cast<int>(m.tools.size());
				md += std::format("| {} | {}{} | {} |\n", m.name, engine::slash::status_label(m.status), m.error.empty() ? "" : " \xC2\xB7 " + m.error, tools);
			}
		}
	} else if (!s.capabilities().mcp_status) {
		md += "*This engine does not report its MCP servers.*\n";
	} else {
		md += "*Asking the session for its MCP servers\xE2\x80\xA6*\n";
	}
	if (!s.capabilities().status) md += "\n*This engine does not report its context or cost.*\n";
	return md;
}

void AgentView::add_mcp_notice() {
	std::vector<std::string> waiting;
	for (const auto& m : session_->mcp_servers()) {
		if (engine::slash::needs_auth(m.status) && !mcp_dismissed_.count(m.name)) waiting.push_back(m.name);
	}
	if (waiting.empty()) return;
	auto it = std::find_if(live_rows_.begin(), live_rows_.end(), [](const ChatView::LiveRow& r) { return r.main; });
	if (it != live_rows_.end() && !it->notice.empty()) return; // a stall / a usage limit says more
	if (it == live_rows_.end()) {
		Team& team = app_.team();
		const team::Teammate& main = team.who(session_->agent());
		ChatView::LiveRow r;
		const team::Rgb c = team::parse_hex(main.color).value_or(team::Rgb{ 0.65f, 0.55f, 0.98f });
		r.texture = team.texture(main.mascot, main.color);
		r.name = main.name;
		r.r = c.r;
		r.g = c.g;
		r.b = c.b;
		r.main = true;
		r.state = ChatView::LiveRow::State::Done;
		r.line = "idle";
		live_rows_.insert(live_rows_.begin(), std::move(r));
		it = live_rows_.begin();
	}
	std::string names;
	for (size_t i = 0; i < waiting.size(); ++i) {
		if (i == 3) {
			names += std::format(" +{}", waiting.size() - 3);
			break;
		}
		names += (i ? ", " : "") + engine::slash::display_name(waiting[i]);
	}
	it->notice_icon = "\xF0\x9F\x94\x91"; // 🔑
	it->notice = std::format("{} need{} sign-in", names, waiting.size() == 1 ? "s" : "");
	it->actions.clear();
	it->actions.push_back({ "mcp:later", "Later", false, false });
	if (waiting.size() > 1) it->actions.push_back({ "mcp:connectors", "Connectors", false, false });
	it->actions.push_back({ "mcp:auth:" + waiting.front(), waiting.size() > 1 ? "Authenticate " + engine::slash::display_name(waiting.front()) : "Authenticate", false, true });
}

bool AgentView::mcp_notice_action(const std::string& id) {
	if (!id.starts_with("mcp:")) return false;
	if (id == "mcp:later") {
		for (const auto& m : session_->mcp_servers()) {
			if (engine::slash::needs_auth(m.status)) mcp_dismissed_.insert(m.name);
		}
		update_activity();
	} else if (id == "mcp:connectors") {
		app_.hub().open(Hub::Tab::Connectors);
	} else if (id.starts_with("mcp:auth:")) {
		mcp_authenticate(id.substr(9));
	}
	return true;
}

std::string AgentView::test_engine_dump() const {
	std::string out = slash_ ? slash_->test_dump() : std::string("slash: none\n");
	out += std::format("commands: {}\n", session_->commands().size());
	for (const auto& m : session_->mcp_servers()) out += std::format("mcp: {} {} tools={} error={}\n", m.name, m.status, m.tools.size(), m.error);
	if (status_sheet_ && status_sheet_->is_open()) out += "status sheet:\n" + status_sheet_->text();
	return out;
}

} // namespace ed::session
