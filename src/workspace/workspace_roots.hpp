// The folders of a workspace and the paths shown for their files.
//
// One folder: paths are relative to it ("src/main.c"), as always. Several
// (a .ced-workspace file): each folder is a root with a name (its folder name,
// made unique) and paths start with it ("api/src/main.rs", "web/app/page.tsx"),
// so the explorer, quick open, search and mentions show which project a file
// belongs to. WorkspaceRoots is a plain value: workers take a copy.
//
// A workspace file is JSON:
//   { "name": "Payments", "folders": [ { "path": "api" }, { "path": "../web", "name": "frontend" } ] }
// with paths relative to the file (absolute paths work too).
#pragma once

#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace ed {

namespace fs = std::filesystem;

struct WorkspaceRoot {
	fs::path path; // absolute
	std::string name;
};

// Where a folder's git data is, read from the files git keeps (no git process):
// a repository has a .git folder; a worktree a .git file "gitdir: <repo>/.git/worktrees/<name>"
// whose "commondir" points back at the repository's .git. Two folders with the
// same common_dir are the same repository (a worktree and its main checkout).
struct GitLocation {
	fs::path common_dir; // the repository's .git folder (canonical)
	fs::path git_dir;    // this checkout's own (a worktree's: .git/worktrees/<name>)
	bool worktree = false;
	std::string branch;  // "main", "fix/xyz"; "" when HEAD is detached
};
std::optional<GitLocation> git_location(const fs::path& toplevel);

class WorkspaceRoots {
public:
	WorkspaceRoots() = default;
	// names: the given ones, else the folder names; made unique ("app", "app (2)")
	explicit WorkspaceRoots(const std::vector<fs::path>& folders, const std::vector<std::string>& names = {});

	const std::vector<WorkspaceRoot>& list() const { return roots_; }
	bool empty() const { return roots_.empty(); }
	size_t size() const { return roots_.size(); }
	// several projects side by side
	bool multi() const;
	const fs::path& primary() const;

	// the root holding a path (the deepest one), -1 outside all of them
	int root_of(const fs::path& path) const;
	// the shown path: relative to its root, prefixed by the root's name when there
	// are several; the whole path ('/' separators) when outside every root
	std::string relative(const fs::path& path) const;
	// back from a shown path
	fs::path absolute(std::string_view shown) const;

	bool operator==(const WorkspaceRoots& other) const;

private:
	std::vector<WorkspaceRoot> roots_;
};

// a .ced-workspace file
struct WorkspaceFile {
	static constexpr const char* kExtension = ".ced-workspace";
	std::vector<fs::path> folders; // absolute
	std::vector<std::string> names; // "" where none was given
	std::string name; // the workspace's own name (the WORKSPACES section, the title); "" none

	static bool is_workspace_file(const fs::path& path);
	// text of the file and the folder it is in (relative paths resolve there)
	static std::optional<WorkspaceFile> parse(std::string_view text, const fs::path& base);
	static std::optional<WorkspaceFile> load(const fs::path& file);
	// paths written relative to the file when below its folder
	std::string to_text(const fs::path& base) const;
	bool save(const fs::path& file) const;
};

// The explorer's PLACES scope as an index path: "" (everything, or the only root itself), the
// shown path of a root / a folder inside one, or the absolute '/' path of a folder outside the roots.
std::string place_scope_key(const WorkspaceRoots& roots, const fs::path& folder);
// an index path in that scope: the folder itself or below it (never a sibling sharing its prefix)
inline bool place_in_scope(std::string_view key, std::string_view path) {
	return key.empty() || path == key || (path.size() > key.size() && path.compare(0, key.size(), key) == 0 && path[key.size()] == '/');
}

} // namespace ed
