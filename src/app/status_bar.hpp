// Header breadcrumb, toolbar chips, the bottom status bar and the status line of each pane.
#pragma once

#include "app/module.hpp"
#include "core/raven.hpp"

#include <Raven.h>

#include <string>

namespace ed {

class StatusBar : public Module {
public:
	using Module::Module;
	void init() override;

	void set_message(const std::string& text);
	// what follows the current document (file, language, mode, branch...)
	void refresh();
	// the cursor position: called once per drawn frame, cheap when nothing moved
	void refresh_position();
	void set_lsp(const std::string& text, bool ok);
	// the sessions' state ("✦ Claude working"), followed by how much of the default engine's limit
	// is used ("· 50%", engine/engine_usage): amber from 80%, red from 95%
	void set_claude(const std::string& text);
	const std::string& claude_text() const { return claude_text_; }

private:
	Rid header_crumbs_{}, header_file_{}, badge_lsp_{};
	Rid tb_folder_{}, tb_file_{}, tb_dirty_{}, tb_symbol_{};
	Rid branch_{}, position_{}, lsp_{}, message_{}, claude_{}, language_{}, indent_{};
	Rid last_editor_ = R_INVALID_ID;
	int last_line_ = -1, last_column_ = -1;
	std::string claude_text_;
	bool started_ = false; // show_claude ran once (at init, before the sessions exist): the sessions are there after it
	void show_claude();
	Timer usage_timer_; // the usage read again now and then (an engine's files change without an event)
};

} // namespace ed
