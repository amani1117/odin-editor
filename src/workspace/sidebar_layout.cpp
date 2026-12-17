#include "workspace/sidebar_layout.hpp"

#include <algorithm>

namespace ed::sidebar {

namespace {

std::string trimmed(std::string_view s) {
	while (!s.empty() && (s.front() == ' ' || s.front() == '\t')) s.remove_prefix(1);
	while (!s.empty() && (s.back() == ' ' || s.back() == '\t')) s.remove_suffix(1);
	return std::string(s);
}

// the ids of older versions
std::string renamed(std::string id) {
	if (id == "panel.claude" || id == "claude") return kLive;
	return id;
}

std::vector<std::string> clean(std::vector<std::string> ids) {
	std::vector<std::string> out;
	for (std::string& raw : ids) {
		std::string id = renamed(trimmed(raw));
		// PLACES is a group of the FILE EXPLORER now ("Session places"): an older order / hidden list
		// naming it is read without it
		if (id == kPlaces) continue;
		if (id.empty() || std::find(out.begin(), out.end(), id) != out.end()) continue;
		out.push_back(std::move(id));
	}
	return out;
}

bool contains(const std::vector<std::string>& list, std::string_view id) { return std::find(list.begin(), list.end(), id) != list.end(); }

} // namespace

const std::vector<PanelInfo>& builtin_panels() {
	static const std::vector<PanelInfo> panels = {
		{ kTeam, "Team & Bots", "Your bots and what each one does now" },
		{ kFiles, "File Explorer", "The project's folders, its filter and the new file / folder buttons" },
		{ kWorkspaces, "Workspaces", "This window's workspaces (folders, tabs, AI sessions): a click switches to one" },
		{ kAi, "AI Sessions", "The sessions of this workspace, on every engine" },
		{ kLive, "Live Bots", "Bots running outside this window (a terminal, another window), on every engine" },
		{ kOutline, "Outline / Symbols", "The symbols of the current file" },
	};
	return panels;
}

const PanelInfo* builtin(std::string_view id) {
	for (const PanelInfo& p : builtin_panels()) {
		if (p.id == id) return &p;
	}
	return nullptr;
}

std::string external_id(std::string_view panel_id) { return "panel." + std::string(panel_id); }

std::vector<std::string> default_order(const std::vector<std::string>& externals) {
	std::vector<std::string> out;
	for (const PanelInfo& p : builtin_panels()) {
		if (p.id == kOutline) {
			for (const std::string& x : externals) {
				if (!contains(out, x) && x != kOutline) out.push_back(x);
			}
		}
		out.push_back(p.id);
	}
	return out;
}

bool Layout::is_hidden(std::string_view id) const { return contains(hidden, id); }

bool Layout::set_hidden(std::string_view id, bool hide) {
	if (id.empty() || is_hidden(id) == hide) return false;
	if (hide) hidden.emplace_back(id);
	else std::erase(hidden, std::string(id));
	return true;
}

std::vector<std::string> Layout::arrange(const std::vector<std::string>& present) const {
	std::vector<std::string> out;
	for (const std::string& id : order) {
		if (contains(present, id) && !contains(out, id)) out.push_back(id);
	}
	// the ones the order does not name: after the panel before them by default (else first)
	for (size_t i = 0; i < present.size(); ++i) {
		const std::string& id = present[i];
		if (contains(out, id)) continue;
		size_t at = 0;
		for (size_t j = i; j-- > 0;) {
			const auto it = std::find(out.begin(), out.end(), present[j]);
			if (it != out.end()) {
				at = static_cast<size_t>(it - out.begin()) + 1;
				break;
			}
		}
		out.insert(out.begin() + static_cast<std::ptrdiff_t>(at), id);
	}
	return out;
}

bool Layout::move(const std::vector<std::string>& present, std::string_view id, size_t to) {
	std::vector<std::string> list = arrange(present);
	const auto it = std::find(list.begin(), list.end(), id);
	if (it == list.end()) return false;
	const size_t from = static_cast<size_t>(it - list.begin());
	to = std::min(to, list.size() - 1);
	std::vector<std::string> next = list;
	std::string moved = std::move(next[from]);
	next.erase(next.begin() + static_cast<std::ptrdiff_t>(from));
	next.insert(next.begin() + static_cast<std::ptrdiff_t>(to), std::move(moved));
	if (next == list) return false;
	// the ids of panels not there now keep their place at the end
	for (const std::string& kept : order) {
		if (!contains(next, kept)) next.push_back(kept);
	}
	const bool changed = next != order;
	order = std::move(next);
	return changed;
}

Layout normalized(std::vector<std::string> order, std::vector<std::string> hidden) {
	Layout l;
	l.order = clean(std::move(order));
	l.hidden = clean(std::move(hidden));
	return l;
}

} // namespace ed::sidebar
