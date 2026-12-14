#include "session/session_workspace.hpp"

#include "session/session_model.hpp"
#include "core/files.hpp"

#include <algorithm>
#include <cctype>
#include <sstream>

namespace ed::session {

namespace {

// a session key as a file name: letters, digits, '-', '_' kept; the rest '_'
std::string safe_name(std::string_view key) {
	std::string out;
	out.reserve(key.size());
	for (char c : key) {
		const unsigned char u = static_cast<unsigned char>(c);
		out += (std::isalnum(u) || c == '-' || c == '_') ? c : '_';
	}
	return out.empty() ? std::string("session") : out;
}

bool contains(const std::vector<fs::path>& list, const fs::path& p) {
	return std::any_of(list.begin(), list.end(), [&](const fs::path& q) { return same_folder(files::generic(q), files::generic(p)); });
}

// the home folder or a drive's root ("/", "C:/"): never a context's folder
bool is_home_or_root(const fs::path& dir, const fs::path& home) {
	const std::string d = files::generic(dir);
	if (same_folder(d, files::generic(home))) return true;
	const fs::path root = dir.root_path();
	return dir == root || same_folder(d, files::generic(root)) || (d.size() <= 3 && d.find(':') != std::string::npos);
}

} // namespace

fs::path session_workspaces_dir() { return files::config_dir() / "session-workspaces"; }

fs::path session_workspace_file(std::string_view session_key) {
	return session_workspaces_dir() / (safe_name(session_key) + ".ced-workspace");
}

bool is_session_workspace(const fs::path& file) {
	if (file.empty()) return false;
	return same_folder(files::generic(file.parent_path()), files::generic(session_workspaces_dir())) &&
		file.extension() == ".ced-workspace";
}

std::string session_key_of(const fs::path& file) { return is_session_workspace(file) ? file.stem().string() : std::string(); }

std::vector<fs::path> session_places_with(PlaceLookup lookup, const fs::path& cwd, const std::vector<fs::path>& touched,
	const std::vector<fs::path>& removed, const fs::path& home) {
	std::vector<fs::path> places;
	auto add = [&](const fs::path& dir) {
		if (dir.empty()) return;
		const fs::path place = lookup(dir, home);
		if (place.empty() || contains(removed, place) || contains(places, place)) return;
		places.push_back(place);
	};
	add(cwd);
	for (const fs::path& t : touched) add(t);
	if (places.empty() && !cwd.empty() && !is_home_or_root(cwd, home)) {
		std::error_code error;
		if (fs::is_directory(cwd, error)) places.push_back(cwd);
	}
	return places;
}

std::vector<fs::path> session_places(const fs::path& cwd, const std::vector<fs::path>& touched, const std::vector<fs::path>& removed,
	const fs::path& home) {
	return session_places_with(&place_of_dir, cwd, touched, removed, home);
}

std::vector<fs::path> load_removed_from(const fs::path& file) {
	std::vector<fs::path> out;
	std::string text;
	if (!files::read(file, text)) return out;
	std::istringstream in(text);
	std::string line;
	while (std::getline(in, line)) {
		while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) line.pop_back();
		if (!line.empty()) out.emplace_back(line);
	}
	return out;
}

bool save_removed_to(const fs::path& file, const std::vector<fs::path>& removed) {
	std::string text;
	for (const fs::path& p : removed) text += files::generic(p) + "\n";
	std::error_code error;
	fs::create_directories(file.parent_path(), error);
	return files::write(file, text);
}

std::vector<fs::path> load_removed(std::string_view session_key) {
	return load_removed_from(session_workspaces_dir() / (safe_name(session_key) + ".removed"));
}

std::optional<std::vector<fs::path>> load_auto(std::string_view session_key) {
	const fs::path file = session_workspaces_dir() / (safe_name(session_key) + ".auto");
	std::error_code error;
	if (!fs::exists(file, error)) return std::nullopt;
	return load_removed_from(file); // the same format: one path a line
}

bool save_auto(std::string_view session_key, const std::vector<fs::path>& added) {
	return save_removed_to(session_workspaces_dir() / (safe_name(session_key) + ".auto"), added);
}

std::vector<fs::path> kept_saved_places(const std::vector<fs::path>& saved, const std::optional<std::vector<fs::path>>& auto_added) {
	std::vector<fs::path> out;
	if (!auto_added) return out;
	for (const fs::path& p : saved) {
		const bool by_editor = std::any_of(auto_added->begin(), auto_added->end(), [&](const fs::path& a) { return files::same_path(a, p); });
		if (!by_editor) out.push_back(p);
	}
	return out;
}

bool save_removed(std::string_view session_key, const std::vector<fs::path>& removed) {
	return save_removed_to(session_workspaces_dir() / (safe_name(session_key) + ".removed"), removed);
}

StartMode start_mode(const std::vector<std::string>& args) {
	for (const std::string& a : args) {
		if (!a.empty() && a[0] != '-') return StartMode::Project; // a folder, a file, a workspace file
	}
	return StartMode::Picker;
}

} // namespace ed::session
