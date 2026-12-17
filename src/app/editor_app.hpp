// The application: Raven, the workspace window and the modules that fill it.
#pragma once

#include "core/raven.hpp"
#include "core/command_registry.hpp"
#include "core/config.hpp"
#include "core/file_watcher.hpp"
#include "core/ui_kit.hpp"

#include <Raven.h>

#include <filesystem>
#include <map>
#include <format>
#include <memory>
#include <string>
#include <vector>

namespace ed {

namespace fs = std::filesystem;

class Module;
class Layout;
class StatusBar;
class Keymap;
class DocumentManager;
class Workspace;
class Explorer;
class Outline;
class FindWidget;
class GlobalSearch;
class Palette;
class Git;
class TerminalPanel;
class Sessions;
class Team;
class EditorBridge;
class CrashSheet;
class CloneSheet;
class LspManager;
class Debugger;
class RunCenter;
class ContainersCenter;
class CiCenter;
class Hub;
class EnginesWindow;
class EngineSwitcher;
class UsageWindow;
class Account;
class AccountDrawer;
class Assistant;
class Inbox;
class Board;
class Background;
class FlowCenter;
class AgentMessages;
class RoutineCenter;
class Session;
class ExternalPanels;
class Toast;
class RemoteUi;
class WorkspacesPanel;
namespace browser {
class Browser;
}

class EditorApp {
public:
	static constexpr const char* kName = "Odin";

	EditorApp();
	~EditorApp();

	int run(int argc, char** argv);

	Rid window() const { return window_; }
	Config& config() { return config_; }
	CommandRegistry& commands() { return commands_; }
	const fs::path& ui_dir() const { return ui_dir_; }
	Rid code_font() const { return code_font_; }
	// Puts a theme in use ("System": the light or dark one the system asks for), with the system's font; the name used.
	std::string use_theme(const std::string& name);
	// turns the ligatures of a code font on or off ([font] ligatures)
	static void apply_ligatures(Rid font, bool on) { Rfont_set_features(font, on ? "calt,liga" : nullptr); }
	const Icons& icons() const { return icons_; }

	Layout& layout() { return *layout_; }
	StatusBar& status_bar() { return *status_bar_; }
	Keymap& keymap() { return *keymap_; }
	DocumentManager& docs() { return *docs_; }
	Workspace& workspace() { return *workspace_; }
	Explorer& explorer() { return *explorer_; }
	// WORKSPACES: this window's workspaces, the one shown (workspace/workspaces_panel)
	WorkspacesPanel& workspaces() { return *workspaces_; }
	Outline& outline() { return *outline_; }
	FindWidget& find() { return *find_; }
	GlobalSearch& global_search() { return *global_search_; }
	Palette& palette() { return *palette_; }
	Git& git() { return *git_; }
	TerminalPanel& terminal() { return *terminal_; }
	Sessions& sessions() { return *sessions_; }
	Team& team() { return *team_; }
	LspManager& lsp() { return *lsp_; }
	Debugger& debugger() { return *debugger_; }
	RunCenter& run_center() { return *run_; }
	ContainersCenter& containers() { return *containers_; }
	CiCenter& ci() { return *ci_; }
	Hub& hub() { return *hub_; }
	EnginesWindow& engines() { return *engines_; }
	EngineSwitcher& engine_switcher() { return *engine_switcher_; }
	UsageWindow& usage() { return *usage_; }
	Assistant& assistant() { return *assistant_; }
	Account& account() { return *account_; }
	Inbox& inbox() { return *inbox_; }
	Board& board() { return *board_; }
	Background& background() { return *background_; }
	FlowCenter& flows() { return *flows_; }
	AgentMessages& agentmsg() { return *agentmsg_; }
	RoutineCenter& routines() { return *routines_; }
	Session& session() { return *session_; }
	ExternalPanels& panels() { return *panels_; }
	EditorBridge& bridge() { return *bridge_; }
	Toast& toast() { return *toast_; }
	CloneSheet& clone_sheet() { return *clone_sheet_; }
	RemoteUi& remote() { return *remote_; }
	browser::Browser& browser() { return *browser_; }

	// a widget of the window by name (reports a missing one)
	Rid widget(const char* name) const;

	// the message in the status bar
	void status(const std::string& text);
	template <class... Args>
	void status(std::format_string<Args...> format, Args&&... args) {
		status(std::format(format, std::forward<Args>(args)...));
	}

	// header, toolbar, status bar and pane states follow the current document
	void refresh_chrome();

	void quit();

	// <config>/keybindings.json into the command registry (at startup, and when the file
	// changes on disk); a file that is not JSON (being edited) keeps the shortcuts in use
	void reload_keybindings(bool report);

private:
	// the shortcuts shown outside the registry's lists: the header's keycaps, the tooltips
	// of the buttons that run a command ("Toggle Explorer (⌘B)")
	void refresh_shortcut_hints();
	std::map<Rid, std::pair<std::string, std::string>> tooltip_bases_; // widget -> its text without keys, the tooltip set last
	std::unique_ptr<FileWatcher> keybindings_watcher_;
	Timer hang_beat_; // the UI thread's heartbeat for the hang watchdog (core/crash watch_ui)
	void find_paths();
	void load_theme_and_fonts();
	void follow_system_appearance();
	void register_commands();
	static int on_close(Rid window, void* user_data);
	static int on_drop(Rid target, const RDropEvent* event, void* user_data);
	static void on_frame(double delta_seconds, void* user_data);
	static int on_window_event(Rid window, const REvent* event, void* user_data);
	int run_automated(int frames);
	void save_capture(const std::string& path);

	Rid window_ = R_INVALID_ID;
	bool window_active_ = true;
	Rid code_font_ = R_INVALID_ID;
	Rid ui_font_ = R_INVALID_ID; // the system's interface font (appearance::system_ui_font)
	std::string applied_theme_;  // the theme in use ("System" resolved)
	Icons icons_;
	Config config_;
	CommandRegistry commands_;
	fs::path ui_dir_;
	bool embedded_ui_ = false;

	// in init order; shut down in reverse
	std::vector<Module*> modules_;
	std::unique_ptr<Layout> layout_;
	std::unique_ptr<StatusBar> status_bar_;
	std::unique_ptr<Keymap> keymap_;
	std::unique_ptr<DocumentManager> docs_;
	std::unique_ptr<Workspace> workspace_;
	std::unique_ptr<Explorer> explorer_;
	std::unique_ptr<WorkspacesPanel> workspaces_;
	std::unique_ptr<Outline> outline_;
	std::unique_ptr<FindWidget> find_;
	std::unique_ptr<GlobalSearch> global_search_;
	std::unique_ptr<Palette> palette_;
	std::unique_ptr<Git> git_;
	std::unique_ptr<TerminalPanel> terminal_;
	std::unique_ptr<Sessions> sessions_;
	std::unique_ptr<Team> team_;
	std::unique_ptr<LspManager> lsp_;
	std::unique_ptr<Debugger> debugger_;
	std::unique_ptr<RunCenter> run_;
	std::unique_ptr<ContainersCenter> containers_;
	std::unique_ptr<CiCenter> ci_;
	std::unique_ptr<Hub> hub_;
	std::unique_ptr<EnginesWindow> engines_;
	std::unique_ptr<EngineSwitcher> engine_switcher_;
	std::unique_ptr<UsageWindow> usage_; // "AI: Token Usage…" (src/analytics)
	std::unique_ptr<Account> account_;
	std::unique_ptr<AccountDrawer> account_drawer_; // the toolbar's avatar and the Account drawer
	std::unique_ptr<Assistant> assistant_; // the Odin Assistant: a chat about the app (src/assistant)
	std::unique_ptr<Inbox> inbox_;
	std::unique_ptr<Board> board_;
	std::unique_ptr<Background> background_;
	bool wait_flows_ = false; // EDITOR_RUN's flowwait: the list waits for the flows to end
	std::unique_ptr<FlowCenter> flows_; // multi-engine orchestration (src/flow)
	std::unique_ptr<AgentMessages> agentmsg_; // agent-to-agent messages and queues (src/agentmsg)
	std::unique_ptr<RoutineCenter> routines_;
	std::unique_ptr<Session> session_;
	std::unique_ptr<ExternalPanels> panels_;
	std::unique_ptr<Toast> toast_;
	std::unique_ptr<RemoteUi> remote_;
	std::unique_ptr<browser::Browser> browser_; // the embedded browser (src/browser)
	std::unique_ptr<EditorBridge> bridge_;
	std::unique_ptr<CrashSheet> crash_sheet_;
	std::unique_ptr<CloneSheet> clone_sheet_;

	// EDITOR_FRAMES runs: a wheel held for some frames, the CPU time of the frames (EDITOR_PROFILE)
	float wheel_ = 0.0f;
	int wheel_frames_ = 0;
	std::vector<double> frame_samples_;
	uint64_t last_frame_index_ = 0;
};

} // namespace ed
