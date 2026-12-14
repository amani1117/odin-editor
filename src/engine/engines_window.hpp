// "AI: Engines…": one modal, one tab per engine (Claude · Codex · Antigravity · Kiro · OpenCode; the
// legacy Gemini CLI when it is there; a user's ACP agent), each with the same sections filled by
// engine::Setup (engine/engine_setup.hpp): Status · Models · MCP servers · Agents · Skills ·
// Integration · Permissions. A section the engine does not have is not shown; Add… / Remove show
// only where the engine's own CLI makes the change.
//
// What is read (files, `codex mcp list`) is read when the modal opens on a tab or on ↻ Refresh, on
// a worker, and kept; nothing runs while it is closed. The Claude tab links to the hub's Connectors
// (sign-in, live status, tools) and Skills (the skill editor) views.
#pragma once

#include "app/module.hpp"
#include "engine/engine_setup.hpp"

#include <Raven.h>

#include <functional>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <vector>

namespace ed {

class ModalPanel;

class EnginesWindow : public Module {
public:
	explicit EnginesWindow(EditorApp& app);
	~EnginesWindow() override;
	void init() override;

	// opened on `engine`'s tab ("" the one shown last, else the default engine)
	void open(const std::string& engine = {});
	// tests (EDITOR_RUN engines:<what>): open[:id], tab:<id>, refresh, add:<name>=<command or url>,
	// remove:<name>, mode:<value>, dump (the tabs and the shown sections, on stderr)
	void test(const std::string& what);

	// the context of a Setup now: the workspace's folders, the session in front's
	engine::SetupContext context() const;

private:
	struct Hit {
		EnginesWindow* self = nullptr;
		std::function<void()> fn;
	};
	bool build();
	std::vector<std::string> tab_ids() const;
	void fill_tabs();
	void select(const std::string& id);
	void load(const std::string& id, bool force);
	void render();
	void add_mcp();
	void remove_mcp(const engine::McpEntry& e);
	void integration(bool install);
	void set_mode(const std::string& mode);
	Rid add_xml(Rid parent, const std::string& xml);
	void on_click(Rid button, std::function<void()> fn);
	static void on_hit(Rid button, void* user_data);
	static void on_mode(Rid combo, int index, void* user_data);
	std::string dump() const;

	std::unique_ptr<ModalPanel> modal_;
	Rid root_ = R_INVALID_ID, tabs_box_ = R_INVALID_ID, body_ = R_INVALID_ID, status_ = R_INVALID_ID;
	std::vector<std::unique_ptr<Hit>> hits_;
	std::string current_;
	std::map<std::string, engine::SetupSnapshot> cache_;
	std::set<std::string> loading_;
	std::vector<std::string> shown_sections_; // what the tab shows (tests)
	// the MCP form
	bool adding_ = false, busy_ = false;
	std::string form_error_, pending_remove_;
	Rid f_name_ = R_INVALID_ID, f_command_ = R_INVALID_ID, f_args_ = R_INVALID_ID, f_env_ = R_INVALID_ID, f_scope_ = R_INVALID_ID;
	Rid mode_combo_ = R_INVALID_ID;
	std::vector<std::string> mode_values_;
	bool filling_ = false;
	std::shared_ptr<bool> alive_ = std::make_shared<bool>(true);
};

} // namespace ed
