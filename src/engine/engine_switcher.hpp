// "AI: Switch Engine…" (Mod+Alt+E, or a click on the engine in the status bar): the engine every
// session runs on ([ai] engine), switched in one click. One card per engine with what
// engine::Detector found of it (installed, version, a login it needs, with the command to copy);
// Setup… opens its tab of the Engines window. Every open session follows in place (AgentView::
// follow_engine): same tab, same conversation, the new engine gets all of it with the next message.
#pragma once

#include "app/module.hpp"

#include <Raven.h>

#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace ed {

class ModalPanel;

namespace engine_switch {
// makes `id` the default engine: [ai] engine in editor.toml, the registry, what shows it (the
// status bar, the AI sessions panel). False when no engine has that id.
bool set_default(EditorApp& app, const std::string& id);
} // namespace engine_switch

class EngineSwitcher : public Module {
public:
	explicit EngineSwitcher(EditorApp& app);
	~EngineSwitcher() override;
	void init() override;
	void open();
	// tests (EDITOR_RUN engine-switch:<what>): open, use:<id>, usage:<id>=<percent>, dump (the cards, on stderr)
	void test(const std::string& what);

private:
	struct Hit {
		EngineSwitcher* self = nullptr;
		std::function<void()> fn;
	};
	bool build();
	void render();
	void use(const std::string& id);
	void on_click(Rid button, std::function<void()> fn);
	static void on_hit(Rid button, void* user_data);

	std::unique_ptr<ModalPanel> modal_;
	Rid root_ = R_INVALID_ID, list_ = R_INVALID_ID, note_ = R_INVALID_ID;
	std::vector<std::unique_ptr<Hit>> hits_;
	std::vector<std::string> shown_; // the cards' engine ids (tests)
	std::shared_ptr<bool> alive_ = std::make_shared<bool>(true);
};

} // namespace ed
