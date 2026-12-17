// The sidebar's panels (Settings › Sidebar): which ones show, in what order. Kept in the
// user's editor.toml:
//   [sidebar]
//   order = ["team", "files", "workspaces", "ai", "live", "outline"]
//   hidden = ["outline"]
// A hidden panel leaves the layout and does no work (no refresh, no watch). Ids the editor
// does not know (an external panel not configured any more, one of a newer version) are
// kept as they are written; a panel missing from `order` takes its default place.
//
// Pure code (no Raven): unit-tested.
#pragma once

#include <string>
#include <string_view>
#include <vector>

namespace ed::sidebar {

inline constexpr const char* kFiles = "files";     // FILE EXPLORER (the project's folders, its filter)
inline constexpr const char* kTeam = "team";       // TEAM & AGENTS
inline constexpr const char* kPlaces = "places";   // (retired: SESSION PLACES is part of FILE EXPLORER; dropped from old lists)
inline constexpr const char* kWorkspaces = "workspaces"; // WORKSPACES (this window's workspaces, one shown)
inline constexpr const char* kAi = "ai";           // AI SESSIONS
inline constexpr const char* kLive = "live";       // LIVE AGENTS (was "Claude", section "panel.claude")
inline constexpr const char* kOutline = "outline"; // OUTLINE / SYMBOLS

struct PanelInfo {
	std::string id, title, description;
};

// the built-in panels, in their default order (external panels go before OUTLINE / SYMBOLS)
const std::vector<PanelInfo>& builtin_panels();
const PanelInfo* builtin(std::string_view id);
// an external panel's id in the layout ([[panels]] id = "x" -> "panel.x")
std::string external_id(std::string_view panel_id);
// the default order of the panels there are: the built-in ones, `externals` before OUTLINE
std::vector<std::string> default_order(const std::vector<std::string>& externals);

struct Layout {
	std::vector<std::string> order;  // as written (unknown ids kept); empty: the default order
	std::vector<std::string> hidden; // ids hidden

	bool is_hidden(std::string_view id) const;
	// true when it changed
	bool set_hidden(std::string_view id, bool hidden);
	// the panels there are (`present`, in their default order) in the user's order: the ones the
	// order names first as it names them, each other one after the panel before it by default
	std::vector<std::string> arrange(const std::vector<std::string>& present) const;
	// `id` moved to position `to` of arrange(present) (clamped); the order is written out in full
	// from then on, the unknown ids it held kept at the end. True when it changed.
	bool move(const std::vector<std::string>& present, std::string_view id, size_t to);
	bool is_default() const { return order.empty() && hidden.empty(); }
	bool operator==(const Layout&) const = default;
};

// from the editor.toml lists: blanks and repeats dropped, older ids renamed ("panel.claude" -> "live")
Layout normalized(std::vector<std::string> order, std::vector<std::string> hidden);

} // namespace ed::sidebar
