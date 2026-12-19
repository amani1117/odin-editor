// The search scope (workspace/search_scope) as the AI sessions' reach (docs/features.md, "Search scope"):
//
// 1. Where a session runs: with a scope narrower than everything, a new session runs in the first
//    in-scope top folder (the chosen one, else the current file's) and gets the other ones as extra
//    folders (Claude Code: --add-dir; ACP: additionalDirectories); the excluded folders are not passed.
// 2. The workspace map: a short "Workspace" section of the first-turn instructions (every engine) that
//    lists the in-scope folders with one line each and sums up the excluded ones.
// 3. Enforcement: a file tool (Read, Grep, Glob, LS, Edit, Write, NotebookEdit, and the ACP tools mapped
//    onto these names) whose path is in an out-of-scope folder is denied by Odin's approver.
//
// Pure: no UI, no app; tested in tests/unit_scope.cpp.
#pragma once

#include "core/json.hpp"
#include "workspace/search_scope.hpp"
#include "workspace/workspace_roots.hpp"

#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace ed::scope {

// The index paths of the roots: {""} for one folder, the roots' names for several
std::vector<std::string> root_paths(const WorkspaceRoots& roots);
// an index path as an absolute path ('/' separators, no trailing one)
std::string absolute_of(const WorkspaceRoots& roots, std::string_view index_path);
// an absolute path as an index path; nullopt outside every root
std::optional<std::string> index_of(const WorkspaceRoots& roots, std::string_view absolute);

// The outermost folders in scope (index paths, sorted): each root in scope, else the included folders
// in it whose parents are out of scope (an include inside an excluded parent counts; one nested in
// another in-scope folder collapses into it). No rule: the roots themselves.
std::vector<std::string> top_in_scope(const SearchScope& scope, const std::vector<std::string>& roots);
// The out-of-scope folders among `candidates` (the tree's top folders, the rules' folders) that hold no
// in-scope folder: outermost first, sorted. "" (everything) is never one.
std::vector<std::string> excluded_folders(const SearchScope& scope, const std::vector<std::string>& candidates);

// Where a session runs and what else it may work in
struct Reach {
	std::string cwd;                   // absolute
	std::vector<std::string> add_dirs; // absolute, without cwd nor what is inside it
	bool operator==(const Reach&) const = default;
};
// `tops`: the absolute in-scope top folders (top_in_scope, made absolute). With can_move: `chosen` when
// it is inside one of them, else the top folder holding `prefer` (the current file), else the first one;
// without (a resumed session: its folder stays): `chosen`. add_dirs: the other tops (none inside cwd).
// nullopt: no tops.
std::optional<Reach> session_reach(const std::vector<std::string>& tops, std::string_view chosen, std::string_view prefer, bool can_move);

// ---- enforcement (Odin's approver) ----

// The paths a file tool works on, absolute: Read / Edit / Write / MultiEdit / Delete / Move file_path,
// NotebookEdit notebook_path, LS / Grep / Glob path (relative ones against `cwd`), Glob's absolute
// pattern (its folder before the first wildcard). `searching`: Grep / Glob (they walk what is under it).
// Grep / Glob without a path (the session's folder) and other tools: none.
struct ToolPath {
	std::string path;
	bool searching = false;
};
std::vector<ToolPath> tool_paths(std::string_view tool, const Json& input, std::string_view cwd);
// The excluded folder (absolute) that `path` is in, when it is out of scope; a folder out of scope that
// holds in-scope folders (the parent of the included ones) only when `searching`. nullopt: allowed
// (in scope, outside every root, no scope).
std::optional<std::string> out_of_scope(const SearchScope& scope, const WorkspaceRoots& roots, std::string_view path, bool searching);
// The approver's reason to deny a tool call ("outside the workspace's search scope (<folder>); change it
// in the Explorer"), nullopt to let it through
std::optional<std::string> scope_denial(const SearchScope& scope, const WorkspaceRoots& roots, std::string_view tool, const Json& input,
	std::string_view cwd);

// ---- the workspace map (the first-turn instructions) ----

// One line about a folder: its README's first heading (else first sentence), else the name of its
// package.json / Cargo.toml / go.mod / pyproject.toml / pom.xml; "" none (reads a few small files)
std::string folder_about(const std::string& dir);
struct MapFolder {
	std::string path; // absolute
	std::string about;
};
// The "## Workspace" section: the in-scope folders (at most `cap`, "+N more"), the excluded ones summed
// up, a line on Odin's `search` / `find_files` tools. "" when `in` is empty.
std::string workspace_map(const std::vector<MapFolder>& in, const std::vector<std::string>& excluded, size_t cap = 40);

} // namespace ed::scope
