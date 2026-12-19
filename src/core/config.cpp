#include "core/config.hpp"

#include "core/files.hpp"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <format>
#include <string_view>

namespace ed {

namespace {

std::string_view trim(std::string_view s) {
	while (!s.empty() && std::isspace(static_cast<unsigned char>(s.front()))) s.remove_prefix(1);
	while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back()))) s.remove_suffix(1);
	return s;
}

// a string, number or bool, without quotes or trailing comment
std::string scalar(std::string_view raw) {
	raw = trim(raw);
	if (!raw.empty() && raw.front() == '"') {
		const size_t close = raw.find('"', 1);
		return std::string(raw.substr(1, close == std::string_view::npos ? std::string_view::npos : close - 1));
	}
	if (const size_t hash = raw.find('#'); hash != std::string_view::npos) raw = trim(raw.substr(0, hash));
	return std::string(raw);
}

// ["a", "b"]
std::vector<std::string> array(std::string_view raw) {
	std::vector<std::string> items;
	raw = trim(raw);
	if (raw.empty() || raw.front() != '[') return items;
	size_t i = 1;
	while (i < raw.size()) {
		const size_t open = raw.find('"', i);
		if (open == std::string_view::npos) break;
		const size_t close = raw.find('"', open + 1);
		if (close == std::string_view::npos) break;
		items.emplace_back(raw.substr(open + 1, close - open - 1));
		i = close + 1;
	}
	return items;
}

bool as_bool(const std::string& v) { return v == "true" || v == "1"; }

} // namespace

void Config::load_file(const fs::path& path) {
	std::string text;
	if (!files::read(path, text)) return;
	std::string section;
	LspServerConfig* server = nullptr;
	PanelConfig* panel = nullptr;
	bool sessions_explorer = false, sessions_panel = false; // set by [sessions] (the old [claude] then loses)
	size_t start = 0;
	while (start <= text.size()) {
		size_t end = text.find('\n', start);
		if (end == std::string::npos) end = text.size();
		std::string_view line = trim(std::string_view(text).substr(start, end - start));
		start = end + 1;
		if (line.empty() || line.front() == '#') continue;
		if (line.front() == '[') {
			const bool table_array = line.size() > 1 && line[1] == '[';
			const size_t close = line.find(']');
			section = std::string(line.substr(table_array ? 2 : 1, close == std::string_view::npos ? 0 : close - (table_array ? 2 : 1)));
			server = nullptr;
			panel = nullptr;
			if (table_array && section == "lsp.servers") {
				lsp_servers.emplace_back();
				server = &lsp_servers.back();
			} else if (table_array && section == "panels") {
				panels.emplace_back();
				panel = &panels.back();
			}
			continue;
		}
		const size_t eq = line.find('=');
		if (eq == std::string_view::npos) continue;
		const std::string key(trim(line.substr(0, eq)));
		const std::string_view raw = line.substr(eq + 1);
		const std::string value = scalar(raw);
		if (section.empty()) {
			if (key == "theme") theme = value;
			else if (key == "theme_light") theme_light = value;
			else if (key == "theme_dark") theme_dark = value;
			else if (key == "appearance") appearance_version = std::atoi(value.c_str());
		} else if (section == "editor") {
			if (key == "tab_size") tab_size = std::max(1, std::atoi(value.c_str()));
			else if (key == "use_spaces") use_spaces = as_bool(value);
			else if (key == "line_numbers") line_numbers = as_bool(value);
			else if (key == "word_wrap") word_wrap = as_bool(value);
			else if (key == "format_on_save") format_on_save = as_bool(value);
			else if (key == "trim_trailing_whitespace") trim_trailing_whitespace = as_bool(value);
			else if (key == "insert_final_newline") insert_final_newline = as_bool(value);
			else if (key == "keymap_mode") keymap = value == "vim" ? KeymapMode::Vim : value == "emacs" ? KeymapMode::Emacs : KeymapMode::Default;
		} else if (section == "zen") {
			if (key == "max_width") zen_max_width = std::clamp(std::atoi(value.c_str()), 40, 400);
		} else if (section == "ui") {
			if (key == "scale") ui_scale = std::clamp(static_cast<float>(std::atof(value.c_str())), 0.5f, 3.0f);
		} else if (section == "font") {
			if (key == "size") font_size = std::max(6.0f, static_cast<float>(std::atof(value.c_str())));
			else if (key == "path") font_path = value;
			else if (key == "ligatures") ligatures = as_bool(value);
			else if (key == "contrast") text_contrast = std::clamp(static_cast<float>(std::atof(value.c_str())), 0.0f, 2.0f);
		} else if (section == "sessions") {
			if (key == "show_in_explorer") {
				claude_show_in_explorer = as_bool(value);
				sessions_explorer = true;
			} else if (key == "integration_panel") {
				claude_integration_panel = as_bool(value);
				sessions_panel = true;
			}
		} else if (section == "claude") {
			// the section's name before [sessions] (read still, never written; [sessions] wins in the same file).
			// (auto_link_roots of an older version is ignored)
			if (key == "show_in_explorer" && !sessions_explorer) claude_show_in_explorer = as_bool(value);
			else if (key == "integration_panel" && !sessions_panel) claude_integration_panel = as_bool(value);
		} else if (section == "sidebar") {
			if (key == "order") sidebar_order = array(raw);
			else if (key == "hidden") sidebar_hidden = array(raw);
		} else if (section == "review") {
			if (key == "base_branches") {
				std::vector<std::string> list = array(raw);
				if (!list.empty()) review_base_branches = std::move(list);
			}
		} else if (section == "remote") {
			if (key == "control_master") remote_control_master = as_bool(value);
			else if (key == "ssh") remote_ssh = value;
			else if (key == "ssh_args") remote_ssh_args = array(raw);
			else if (key == "server_dir") remote_server_dir = value;
			else if (key == "auto_forward") remote_auto_forward = as_bool(value);
			else if (key == "keep_terminals_minutes") remote_keep_terminals = std::clamp(std::atoi(value.c_str()), 0, 24 * 60);
			else if (key == "devcontainer_cli") remote_devcontainer_cli = as_bool(value);
		} else if (section == "builds") {
			if (key == "patterns") build_patterns = array(raw);
		} else if (section == "ai") {
			if (key == "engine") ai_engine = value;
			else if (key == "bypass_permissions") ai_bypass_permissions = as_bool(value);
			else if (key == "enforce_scope") ai_enforce_scope = as_bool(value);
			else if (key == "keep_awake") ai_keep_awake = as_bool(value);
			else if (key == "stall_minutes") ai_stall_minutes = std::clamp(std::atoi(value.c_str()), 0, 24 * 60);
			else if (key == "auto_resume") ai_auto_resume = as_bool(value);
			else if (key == "resume_message") ai_resume_message = value;
		} else if (section.starts_with("ai.engines.") && section.size() > 11) {
			const std::string id = section.substr(11);
			auto it = std::find_if(ai_engines.begin(), ai_engines.end(), [&](const AiEngine& e) { return e.id == id; });
			if (it == ai_engines.end()) {
				ai_engines.push_back(AiEngine{});
				ai_engines.back().id = id;
				it = ai_engines.end() - 1;
			}
			if (key == "name") it->name = value;
			else if (key == "command") it->command = value;
			else if (key == "args") {
				it->args = array(raw);
				it->has_args = true;
			} else if (key == "env") {
				it->env = array(raw);
				it->has_env = true;
			} else if (key == "client_fs") {
				it->client_fs = as_bool(value);
				it->has_client_fs = true;
			} else if (key == "model") it->model = value;
			else if (key == "permission_mode") it->permission_mode = value;
		} else if (section == "team") {
			if (key == "orchestrator" && (value == "auto" || value == "claude-md" || value == "maestro")) team_orchestrator = value;
			else if (key == "review_model" && !value.empty()) team_review_model = value;
		} else if (section == "flows") {
			if (key == "max_parallel") flows_max_parallel = std::clamp(std::atoi(value.c_str()), 1, 16);
		} else if (section == "agents") {
			if (key == "queue_concurrency") agents_queue_concurrency = std::clamp(std::atoi(value.c_str()), 1, 16);
			else if (key == "max_depth") agents_max_depth = std::clamp(std::atoi(value.c_str()), 1, 20);
			else if (key == "messages_per_thread") agents_per_thread = std::clamp(std::atoi(value.c_str()), 2, 1000);
			else if (key == "messages_per_minute") agents_per_minute = std::clamp(std::atoi(value.c_str()), 1, 600);
			else if (key == "ping_pong") agents_ping_pong = std::clamp(std::atoi(value.c_str()), 2, 1000);
		} else if (section == "routines") {
			if (key == "background") routines_background = as_bool(value);
		} else if (section == "performance") {
			if (key == "max_file_size_kb") max_file_size_kb = std::atoi(value.c_str());
			else if (key == "max_index_entries") max_index_entries = std::max(1000, std::atoi(value.c_str()));
		} else if (panel) {
			if (key == "id") panel->id = value;
			else if (key == "title") panel->title = value;
			else if (key == "source") panel->source = value;
			else if (key == "shortcut") panel->shortcut = value;
			else if (key == "action") panel->action = array(raw);
		} else if (server) {
			if (key == "id") server->id = value;
			else if (key == "name") server->name = value;
			else if (key == "command") server->command = value;
			else if (key == "args") server->args = array(raw);
			else if (key == "languages") server->languages = array(raw);
			else if (key == "enabled") server->enabled = as_bool(value);
			else if (key == "priority") server->priority = std::atoi(value.c_str());
		}
	}
}

std::vector<engine::EngineOverride> Config::engine_overrides() const {
	std::vector<engine::EngineOverride> out;
	for (const AiEngine& e : ai_engines) {
		engine::EngineOverride o;
		o.id = e.id;
		o.name = e.name;
		o.command = e.command;
		o.model = e.model;
		o.permission_mode = e.permission_mode;
		o.args = e.args;
		o.env = e.env;
		o.has_args = e.has_args;
		o.has_env = e.has_env;
		o.has_client_fs = e.has_client_fs;
		o.client_fs = e.client_fs;
		out.push_back(std::move(o));
	}
	return out;
}

// editor.toml beside the executable when there is one (a portable copy carries its settings);
// on Windows the first run also writes it there, so it sits next to odin-editor.exe.
// Elsewhere, or when that folder is not writable (Program Files), the user's config folder.
fs::path Config::user_file() {
	static const fs::path chosen = [] {
		const fs::path exe = files::executable_dir();
		std::error_code error;
		const fs::path beside = exe / "editor.toml";
		// inside a macOS .app bundle the folder belongs to the bundle: never there
		const bool bundle = files::generic(exe).find(".app/Contents/") != std::string::npos;
		if (!bundle && fs::exists(beside, error)) return beside;
#ifdef _WIN32
		// writable? (a probe file, removed at once)
		const fs::path probe = exe / ".odin_write_test";
		if (files::write(probe, "")) {
			fs::remove(probe, error);
			return beside;
		}
#endif
		return files::config_dir() / "editor.toml";
	}();
	return chosen;
}

bool Config::write_default(const Config& c) {
	const fs::path path = user_file();
	std::error_code error;
	if (fs::exists(path, error)) return false;
	const char* keymap = c.keymap == KeymapMode::Vim ? "vim" : c.keymap == KeymapMode::Emacs ? "emacs" : "default";
	files::write(path, std::format(
		"# Odin settings\n"
		"theme = \"{}\"   # System follows macOS / Windows light and dark (theme_light, theme_dark)\nappearance = 2\n\n"
		"[editor]\ntab_size = {}\nuse_spaces = {}\nline_numbers = {}\nword_wrap = {}\n"
		"keymap_mode = \"{}\"   # default, vim, emacs\n\n"
		"[font]\nsize = {}\nligatures = true   # -> != === drawn as one sign (fonts with calt / liga: Fira Code, JetBrains Mono)\n# path = \"/path/to/font.ttf\"\n\n"
		"[performance]\nmax_file_size_kb = {}\n# files and folders the workspace index keeps (big monorepos: raise it)\nmax_index_entries = {}\n\n"
		"[sessions]\nshow_in_explorer = true   # the explorer's session places: projects the sessions work in\n\n"
		"# [[lsp.servers]]\n# id = \"clangd\"\n# command = \"clangd\"\n# args = []\n# languages = [\"c\", \"cpp\"]\n\n"
		"# A sidebar panel drawn from a JSON file another program writes (README: External panels);\n"
		"# its actions run `action` + <action id> <item id>.\n"
		"# [[panels]]\n# id = \"tickets\"\n# title = \"Tickets\"\n# source = \"C:/path/to/state.json\"\n"
		"# action = [\"node\", \"C:/path/to/action.js\"]\n# shortcut = \"Mod+Shift+E\"\n",
		c.theme, c.tab_size, c.use_spaces, c.line_numbers, c.word_wrap, keymap, c.font_size, c.max_file_size_kb, c.max_index_entries));
	return fs::exists(path, error);
}

} // namespace ed
