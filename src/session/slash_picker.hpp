// "/" at the start of a message in an agent tab's composer: the slash commands of the session's
// engine (engine::Command: its own, the skills and the user's commands it lists, and the ones the
// editor does itself: /mcp, /login, /model...), filtered as the user types, shown above the
// composer. Up / Down move; Tab writes "/name " in place of what was typed; Enter does too and,
// for a command that takes no arguments, sends it at once (on_run); Esc closes; a click chooses.
#pragma once

#include "engine/engine.hpp"

#include <Raven.h>

#include <functional>
#include <string>
#include <vector>

namespace ed {

class SlashPicker {
public:
	// box: what is shown / hidden around list (a ListView)
	SlashPicker(Rid composer, Rid box, Rid list);
	SlashPicker(const SlashPicker&) = delete;
	SlashPicker& operator=(const SlashPicker&) = delete;

	// the session's commands now
	std::function<const std::vector<engine::Command>&()> commands;
	// the list opened (the session is started, so its engine lists its own commands)
	std::function<void()> on_open;
	// a command without arguments chosen with Enter: the message is ready, send it
	std::function<void()> on_run;

	// the composer's text changed: open, filter or close
	void update();
	// keys while open (Up, Down, PgUp, PgDn, Enter, Tab, Esc); true when taken
	bool handle_key(const REvent& event);
	bool visible() const { return visible_; }
	void hide();
	// tests: the rows shown, one per line
	std::string test_dump() const;

private:
	bool query_at_caret(std::string& query, int& to) const;
	void accept(int index, bool run);
	static void on_activated(Rid list, int index, void* user_data);

	Rid composer_, box_, list_;
	bool visible_ = false;
	int to_ = 0; // the caret's column (bytes) on the first line
	std::vector<engine::Command> shown_;
	std::vector<std::string> rows_;
};

} // namespace ed
