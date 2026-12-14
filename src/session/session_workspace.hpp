// A Claude session as the editor's context ("session workspace").
//
// Opening or switching to a session makes its places the workspace: the
// repository / worktree it runs in and every one it touches (added as it works).
// It is an ordinary multi-root workspace saved as a .ced-workspace file in
// <config>/session-workspaces/, named by the session, so everything a workspace
// keeps per workspace (tabs, explorer state, the index cache) is kept per session.
// Places the user removed are remembered next to it (<key>.removed) and never
// come back by themselves.
//
// The editor still opens plain folders and .ced-workspace files (project mode);
// "Back to Project" returns to the last one.
#pragma once

#include <optional>

#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

namespace ed::session {

namespace fs = std::filesystem;

// where session workspaces live: <config>/session-workspaces (created on demand)
fs::path session_workspaces_dir();
// the workspace file of a session (its editor key, made safe for a file name)
fs::path session_workspace_file(std::string_view session_key);
// a workspace file that belongs to a session, and back to the session's key
bool is_session_workspace(const fs::path& file);
std::string session_key_of(const fs::path& file);

// the places a session's context starts with: its own folder's place, then the places
// it already touched, in that order, without duplicates and without the removed ones.
// Places are what place_of_dir accepts (call off the UI thread: it runs git); when none
// is left, the session's folder itself (unless it is the home folder or a drive's root)
// so the explorer is not empty.
std::vector<fs::path> session_places(const fs::path& cwd, const std::vector<fs::path>& touched,
	const std::vector<fs::path>& removed, const fs::path& home);
// the same decision with the place lookup given (tests, and callers that know the places)
using PlaceLookup = fs::path (*)(const fs::path& dir, const fs::path& home);
std::vector<fs::path> session_places_with(PlaceLookup lookup, const fs::path& cwd, const std::vector<fs::path>& touched,
	const std::vector<fs::path>& removed, const fs::path& home);

// the places the user removed from a session (never added back automatically)
std::vector<fs::path> load_removed(std::string_view session_key);
bool save_removed(std::string_view session_key, const std::vector<fs::path>& removed);
// in a folder of the editor's choosing (tests)
std::vector<fs::path> load_removed_from(const fs::path& file);
bool save_removed_to(const fs::path& file, const std::vector<fs::path>& removed);

// The places the editor added by itself (the session worked there), as opposed to the ones the
// user added; nullopt when the session has no such list yet (written before it existed).
std::optional<std::vector<fs::path>> load_auto(std::string_view session_key);
bool save_auto(std::string_view session_key, const std::vector<fs::path>& added);
// Of a session's saved places, the ones it starts with again: those the user added (not in
// `auto_added`). Places added by the editor come back only when the session works there again;
// with no list (an older session), none of the saved places is known to be the user's.
std::vector<fs::path> kept_saved_places(const std::vector<fs::path>& saved, const std::optional<std::vector<fs::path>>& auto_added);

// What the editor shows when it starts: arguments (a folder, files, a .ced-workspace)
// open project mode at once; without any, the session picker (the start screen).
enum class StartMode { Project, Picker };
StartMode start_mode(const std::vector<std::string>& args);

} // namespace ed::session
