// External panels in the explorer's sidebar: each [[panels]] of editor.toml is
// a section drawn from a JSON file another program writes (panels/panel_model.hpp),
// with actions that run its command (+ <action id> <item id>). Plus LIVE BOTS (it was
// "Claude"): the sessions running outside this window, fed by the editor's own sessions (every
// engine, every window) and, for Claude Code in a terminal, its Odin plugin's hooks
// (panels/claude_integration.hpp); the ones
// AI SESSIONS lists already (this workspace's) are left out. A panel the user hides
// (Settings › Sidebar) is neither watched nor read.
// Files are watched (core/file_watcher), re-read on a worker ~200 ms after the
// last change, and the section is rebuilt only when the file's text changed.
#pragma once

#include "app/module.hpp"
#include "core/config.hpp"
#include "core/file_watcher.hpp"
#include "core/raven.hpp"
#include "panels/panel_model.hpp"

#include <Raven.h>

#include <deque>
#include <memory>
#include <set>
#include <string>
#include <vector>

namespace ed {

class ExternalPanels : public Module {
public:
	explicit ExternalPanels(EditorApp& app);
	~ExternalPanels() override;
	void init() override;
	void shutdown() override;

	// every panel read again (window activation, the palette)
	void refresh_all();
	// expands the next item waiting for the user, across the panels
	void next_attention();
	int attention_total() const;
	// a remote target connected (docs/remote.md): Odin's integration for the engine in use there
	// (Claude Code: its plugin, updated quietly once per version; Codex, Antigravity, Kiro: Odin's
	// MCP server through their CLI), with the local rules (offered once per host and engine)
	void offer_remote_integration(const std::string& target_key);
	// `engine`: "" the engine in use
	void install_remote_integration(const std::string& target_key, bool quiet, const std::string& engine = {});
	// Odin's integration in an engine ("" the engine in use) through engine::setup_of(id): Claude
	// Code's plugin, the others' Odin MCP server (and the editor's skills where the engine has them)
	void install_integration(const std::string& engine = {});
	void uninstall_integration(const std::string& engine = {});
	// a panel shown / hidden in the sidebar (its section id: "live", "panel.<id>"): its file watched and read, or not
	void set_active(const std::string& section, bool active);

private:
	struct Binding {
		ExternalPanels* self;
		size_t panel;
		std::string item;
		int what;  // kRow, kAction, kFile, kLink, kFooter, kFooterEntry, kInstall
		size_t index;
	};
	struct Panel {
		PanelConfig config;
		bool claude = false; // LIVE AGENTS (its file is the event log of the plugin's hooks and the editor's sessions)
		bool active = true;  // shown in the sidebar (hidden: no watch, no read)
		panels::PanelState state;
		std::string text;     // what was last read: the section is rebuilt only when it changes
		bool read_once = false;
		FileWatcher watcher;
		Timer debounce;
		int generation = 0;
		Rid content = R_INVALID_ID, list = R_INVALID_ID;
		std::set<std::string> expanded;
		std::string selected;          // the item whose scope filters the Changes
		std::set<std::string> running; // "<item>\n<action>" while its command runs
		bool footer_open = false;
		bool auto_collapsed = false; // LIVE AGENTS closed itself while empty (reopens with activity)
		std::deque<Binding> bindings; // the callbacks' user data of its rows (rebuilt with them)
	};
	enum { kRow, kAction, kFile, kLink, kFooter, kFooterEntry, kInstall };

	void add_panel(PanelConfig config, bool claude);
	void watch(size_t index);
	void schedule_read(size_t index);
	void read(size_t index);
	void apply(size_t index, std::string text);
	void rebuild(size_t index);
	void update_counts();
	void clicked(const Binding& b);
	void run_action(size_t panel, const panels::Item& item, const panels::ItemAction& action);
	void open_file(const panels::ItemFile& file);
	void show_output(const std::string& title, const std::string& text);
	std::string source_of(const Panel& p) const;
	static std::string section_of(const Panel& p); // its id in the sidebar ("live", "panel.<id>")
	void update_integration_quietly();
	void offer_integration();
	// the engine in use, when Odin has an integration for it and it is installed here
	bool integration_offerable() const;
	static void on_clicked(Rid button, void* user_data);

	std::vector<std::unique_ptr<Panel>> panels_;
	Rid status_button_ = R_INVALID_ID;
	bool integration_busy_ = false;
	bool claude_cli_ = false; // `claude` is on the PATH: LIVE AGENTS offers the integration when it is not installed
	std::shared_ptr<bool> alive_ = std::make_shared<bool>(true);
};

} // namespace ed
