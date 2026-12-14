// The engine choice of a new session (the folder sheet's segmented control) and of Settings'
// "Default engine" popup, as state: which engines, in which order, which one is picked and what
// each says of itself. Pure (unit tested); session/folder_picker and app/settings_modal draw it.
#pragma once

#include "engine/engine_catalog.hpp"

#include <map>
#include <string>
#include <vector>

namespace ed::engine {

struct PickerItem {
	std::string id, name;  // "codex", "Codex"
	std::string status;    // status_line(): "✓ /usr/local/bin/codex-acp · 0.58.0", "Not installed: …"
	std::string hint;      // what to do before it can run ("" nothing): the install or login command
	bool ready = false;    // installed (logged in or not checked)
	bool missing = false;  // not installed
	bool is_default = false; // [ai] engine
};

class EnginePicker {
public:
	// `preferred`: the engine to start on ("" the default one); an id of no engine falls back
	// to the default, then to the first one
	static EnginePicker make(const std::vector<EngineProfile>& profiles, const std::map<std::string, Detection>& found,
		const std::string& default_id, const std::string& preferred = {});

	const std::vector<PickerItem>& items() const { return items_; }
	int selected() const { return selected_; }
	const PickerItem* current() const;
	std::string selected_id() const;
	bool select(const std::string& id);
	void select_index(int index);
	// ←/→ in the sheet: the next / previous engine (wraps)
	void step(int delta);
	// the segment's text: the name, "Codex  ⚠" when it cannot run as it is
	std::string label(size_t index) const;

private:
	std::vector<PickerItem> items_;
	int selected_ = -1;
};

} // namespace ed::engine
