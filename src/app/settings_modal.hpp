// Settings (Mod+,): a modal over the editor with every option of editor.toml the
// editor knows — editor, appearance (theme with a live preview, font, size, UI
// scale), keymap, files and search, review bases, Claude, external panels.
// A change applies at once and is written back to the user's editor.toml with
// core/toml_edit, which keeps comments and keys the editor does not know.
// Keys a workspace's own editor.toml sets win over the user file: they are named
// at the top. "Open editor.toml" still opens the file in a tab.
#pragma once

#include <Raven.h>

#include <deque>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace ed {

class EditorApp;
class ModalPanel;
class ShortcutsPage;
class SidebarPage;

class SettingsModal {
public:
	SettingsModal(EditorApp& app, Rid overlay);
	~SettingsModal();
	SettingsModal(const SettingsModal&) = delete;
	SettingsModal& operator=(const SettingsModal&) = delete;

	// `section`: the page shown (kShortcuts...); -1 the one shown last
	void open(int section = -1);
	static constexpr int kShortcutsSection = 3;
	static constexpr int kAiSection = 6;
	static constexpr int kClaudeSection = 7; // Sessions: engine integrations, the approval rules (the id keeps its old name)
	static constexpr int kSidebarSection = 9;  // the sidebar's panels: shown / hidden, their order
	static constexpr int kPrivacySection = 11;
	static constexpr int kAccountSection = 12; // Odin account (docs/cloud.md)

private:
	enum Field {
		kTab2, kTab4, kTab8, kTab, kIndent, kNumbers, kWrap, kFormat, kTrim, kNewline,
		kThemeApply, kThemeCancel, kFontBrowse, kFontDefault, kLigatures, kSize, kScale, kContrast,
		kKeymap, kMaxFile, kMaxIndex, kBasesSave, kClaudeExplorer, kClaudePanel, kClaudeInstall, kClaudeUninstall, kKeepAwake, kStallMinutes, kAutoResume, kRuleRemove,
		kPanelAdd, kPanelRemove, kPanelSave, kOpenFile,
		kAiDefault, kAiBypass, kAiScope, kAiRefresh, kAiEdit, kAiSave, kAiSetup,
		kRemoteSsh, kRemoteArgs, kRemoteDir, kRemoteKeep, kRemoteForward, kRemoteMaster, kRemoteCli, kRemoteForget, kRemoteClear,
		kPrivacySend, kPrivacyFolder, kPrivacyLast, kPrivacyReport,
		kAcctGoogle, kAcctGithub, kAcctSignIn, kAcctCreate, kAcctLink, kAcctPasteGo, kAcctCancel, kAcctSignOut, kAcctRefresh, kAcctTeam,
		kAcctDeviceName, kAcctDevicesRefresh,
	};
	struct Binding {
		SettingsModal* self;
		Field field;
	};

	bool build();
	void fill();             // widgets from the configuration
	void fill_panels();
	void fill_rules();
	void fill_remote_hosts(); // Remote: the recent hosts, each forgettable
	void fill_privacy();      // Privacy: the crash reports' consent, what is sent
	void fill_account();      // Account: signed out (the ways to sign in), waiting, signed in (plan, license)
	void fill_devices();      // Account: this computer's name, the account's devices (each with Sign Out)
	struct DeviceRow {
		SettingsModal* self;
		std::string hash, name;
	};
	std::vector<std::unique_ptr<DeviceRow>> device_rows_;
	std::string devices_shown_; // what the list shows (rebuilt only when it changed)
	std::string input_text(const char* name) const;
	// AI: the default engine, a card per engine (what is found of it), the chosen one's settings
	void fill_ai();
	void show_ai_engine(int index);
	void save_ai_engine();
	std::vector<std::string> ai_ids_;
	int ai_edit_ = 0;
	struct EngineRow {
		SettingsModal* self;
		std::string id, text; // text: what its Copy button copies
	};
	std::vector<std::unique_ptr<EngineRow>> engine_rows_;
	std::vector<std::string> remote_hosts_;
	void bind_text(const char* name, Field field);
	static void on_text_committed(Rid input, const char* text, void* user_data);
	void fill_muted(); // Review / Git: the repositories muted in Pipelines & MRs, each with Unmute
	struct MutedRow {
		SettingsModal* self;
		std::string dir;
	};
	std::vector<std::unique_ptr<MutedRow>> muted_rows_;
	void show_panel(int index);
	void preview_theme(int index);
	void restore_theme();
	void set_font(const std::string& path);
	void refresh_integration();
	void changed(Field field, double number, int checked, int index);
	// writes section.key = literal into the user's editor.toml
	void write(std::string_view section, std::string_view key, const std::string& literal);
	void write_panels();
	void apply_editor_options();

	Rid find(const char* name) const;
	void bind_button(const char* name, Field field);
	void bind_check(const char* name, Field field);
	void bind_spin(const char* name, Field field, double min, double max, double step, int decimals);
	void bind_combo(const char* name, Field field, std::initializer_list<const char*> items);

	static void on_button(Rid button, void* user_data);
	static void on_check(Rid checkbox, int checked, void* user_data);
	static void on_spin(Rid spin, double value, void* user_data);
	static void on_combo(Rid combo, int index, void* user_data);
	static void on_section(Rid list, int index, void* user_data);
	static void on_theme(Rid list, int index, void* user_data);
	static void on_panel(Rid list, int index, void* user_data);
	static void on_font_committed(Rid input, const char* text, void* user_data);
	static void on_resume_committed(Rid input, const char* text, void* user_data);

	EditorApp& app_;
	std::unique_ptr<ModalPanel> modal_;
	std::unique_ptr<ShortcutsPage> shortcuts_;
	std::unique_ptr<SidebarPage> sidebar_;
	Rid root_ = R_INVALID_ID, sections_ = R_INVALID_ID, pages_ = R_INVALID_ID, themes_ = R_INVALID_ID;
	Rid preview_ = R_INVALID_ID, bases_ = R_INVALID_ID, panels_ = R_INVALID_ID, rules_ = R_INVALID_ID;
	std::vector<std::string> rule_ids_;
	std::deque<Binding> bindings_;
	bool filling_ = false;          // widgets being set from the configuration: no write back
	std::vector<std::string> theme_names_;
	std::string theme_before_;      // the theme when the modal opened (Cancel goes back to it)
	int panel_index_ = -1;
	std::shared_ptr<bool> alive_ = std::make_shared<bool>(true);
};

} // namespace ed
