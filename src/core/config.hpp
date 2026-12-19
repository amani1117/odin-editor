// editor.toml, the subset the editor reads. Same layout as the Odin editor's
// file, so one editor.toml serves both. Layers: defaults < user file <
// workspace file (<folder>/editor.toml).
#pragma once

#include "engine/engine_catalog.hpp"
#include <filesystem>
#include <string>
#include <vector>

namespace ed {

namespace fs = std::filesystem;

enum class KeymapMode { Default, Vim, Emacs };

struct LspServerConfig {
	std::string id, name, command;
	std::vector<std::string> args, languages;
	bool enabled = true;
	int priority = 0;
};

// [[panels]]: a section of the sidebar drawn from a JSON file another program writes,
// and the command its actions run (+ <action id> <item id>)
struct PanelConfig {
	std::string id, title, source, shortcut;
	std::vector<std::string> action;
};

struct Config {
	int tab_size = 4;
	bool use_spaces = false;
	bool line_numbers = true;
	bool word_wrap = false;
	// on save: the language server formats the file, trailing spaces go, the file ends with a newline
	bool format_on_save = false;
	bool trim_trailing_whitespace = false;
	bool insert_final_newline = false;
	float ui_scale = 1.0f; // [ui] scale: the whole interface (Rset_ui_scale)
	int zen_max_width = 100; // [zen] max_width: the text's width in columns in Zen mode
	float font_size = 14.0f;
	// [font] contrast: small text on 1x screens darkened and placed by thirds of a pixel (0 off, 1, up to 2)
	float text_contrast = 1.0f;
	float zoom = 1.0f;
	KeymapMode keymap = KeymapMode::Default;
	// "System" (the default): the light or the dark theme below, as the system's appearance asks
	std::string theme = "System";
	std::string theme_light = "CupertinoLight";
	std::string theme_dark = "MidnightCupertino";
	// "appearance = 2" in the file: its theme was chosen after the macOS-style default came; before it,
	// the ObsidianGlass the old default file wrote is read as "System"
	int appearance_version = 0;
	std::string ai_engine = "claude"; // [ai] engine: the engine new sessions run on (engine/engine.hpp)
	// [ai] bypass_permissions: start sessions on every engine in bypass mode and auto-approve tool
	// requests (questions and destructive commands like git reset --hard / push --force still ask)
	bool ai_bypass_permissions = false;
	// [ai] enforce_scope: Odin's approver denies the file tools (Read, Grep, Glob, Edit...) of a session that
	// reach into a folder out of the workspace's search scope (workspace/scope_reach)
	bool ai_enforce_scope = true;
	// [ai] keep_awake: the computer does not go to sleep on its own while a session works (core/power)
	bool ai_keep_awake = true;
	// [remote] control_master: ssh shares one connection per host (ControlMaster=auto, its socket in
	// <config>/remote/; not on Windows)
	bool remote_control_master = false;
	// [remote] the rest of Settings › Remote (docs/remote.md):
	//   ssh = "ssh"                     the ssh program ("" the default: ssh, Windows' System32\OpenSSH\ssh.exe)
	//   ssh_args = ["-o", "…"]           extra options given to every ssh
	//   server_dir = "~/.odin-server"   where the server is installed on a host
	//   auto_forward = true             a new host's ports are forwarded as programs open them
	//   keep_terminals_minutes = 30     a host keeps its terminals this long after the connection drops (0: off)
	//   devcontainer_cli = true         `devcontainer up` creates Dev Containers when that CLI is installed
	std::string remote_ssh;
	std::vector<std::string> remote_ssh_args;
	std::string remote_server_dir;
	bool remote_auto_forward = true;
	int remote_keep_terminals = 30;
	bool remote_devcontainer_cli = true;
	// [ai] stall_minutes: a session that works with no word from it for that long is said to be stalled (0: never)
	int ai_stall_minutes = 10;
	// [ai] auto_resume: a session stopped by a usage limit goes on by itself once the limit resets
	// (session/usage_limit); resume_message: what it is told then ("" the default)
	bool ai_auto_resume = true;
	std::string ai_resume_message;
	// [ai.engines.<id>]: a built-in engine changed (codex, gemini, opencode, kiro; claude: its model)
	// or an agent of the user's that speaks the Agent Client Protocol (engine/engine_catalog.hpp)
	struct AiEngine {
		std::string id, name, command, model;
		std::string permission_mode; // the mode new sessions on it start in ("" the engine's default)
		std::vector<std::string> args, env;
		bool has_args = false, has_env = false, has_client_fs = false, client_fs = false;
	};
	std::vector<AiEngine> ai_engines;
	// ai_engines as engine_catalog's overrides (resolve_profiles)
	std::vector<engine::EngineOverride> engine_overrides() const;
	std::string font_path;
	bool ligatures = true; // [font] ligatures: the OpenType contextual forms of the font (Fira Code -> != ===)
	int max_file_size_kb = 16 * 1024;
	int max_index_entries = 300000; // files and folders the workspace index keeps
	// [sessions] show_in_explorer (the older [claude] read too): the explorer's sessions group (the projects sessions work in)
	bool claude_show_in_explorer = true;
	// [review] base_branches: what a branch / worktree is compared with in the Changes of a
	// session (the newest merge-base wins); "origin/release/*" takes the highest version
	std::vector<std::string> review_base_branches = { "origin/master", "origin/main", "origin/develop",
		"origin/release/*", "origin/HEAD" };
	// [builds] patterns: the commands of Claude that are builds or tests ("go build|test", "mvn",
	// "gradlew"...: session/builds.hpp); empty: the built-in list
	std::vector<std::string> build_patterns;
	// [team] orchestrator: "auto" (the review of the user's setup decides), "claude-md" (Maestro
	// follows the user's own CLAUDE.md workflow), "maestro" (the editor's Maestro and its rules)
	std::string team_orchestrator = "auto";
	// [team] review_model: the model that reviews the user's setup once (a cheap one). Claude Code only
	// (the review runs on the default engine): another engine answers with its cheapest (engine_quick Tier::Cheap)
	std::string team_review_model = "haiku";
	// [flows] max_parallel: delegated teammates / flow steps running at once (docs/flows.md); more wait in a queue
	int flows_max_parallel = 3;
	// [agents] agent-to-agent messages and queues (docs/flows.md, "Agent messages & queues"): queued
	// tasks running at once per teammate, the hops of a message chain, messages / tasks per
	// conversation before the user is asked, per minute from one teammate, back-and-forth in a row
	int agents_queue_concurrency = 1;
	int agents_max_depth = 4;
	int agents_per_thread = 24;
	int agents_per_minute = 12;
	int agents_ping_pong = 10;
	// [routines] background: the routines run in a background service (`odin-editor --daemon`)
	// the editor starts, which goes on after the editor closes; false: in the editor while it is open
	bool routines_background = true;
	std::vector<LspServerConfig> lsp_servers;
	std::vector<PanelConfig> panels;
	// [sessions] integration_panel (the older [claude] read too): the Live Bots panel fed by the editor's
	// own sessions (every engine, every window) and Claude Code's Odin plugin hooks
	bool claude_integration_panel = true;
	// [sidebar] order / hidden: the sidebar's panels, in the user's order, and the ones hidden
	// (workspace/sidebar_layout.hpp; Settings › Sidebar)
	std::vector<std::string> sidebar_order, sidebar_hidden;

	void load_file(const fs::path& path); // lays the file over the current values
	static fs::path user_file();
	static bool write_default(const Config& config); // never overwrites; true when it wrote the file
};

} // namespace ed
