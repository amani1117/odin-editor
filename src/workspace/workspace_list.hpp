// The workspaces of a window (the WORKSPACES section): each one is a set of folders with its own
// editor tabs and its own AI sessions, and the window shows one of them at a time (the active
// one). Clicking another switches the window to it in place: its folders become the explorer's
// roots, its tabs come back, AI SESSIONS lists its sessions. Sessions of the other workspaces go
// on running in the background.
//
// Kept in <config>/workspaces.json:
//   { "version": 1, "active": "w1a2b3-1",
//     "workspaces": [ { "id": "w1a2b3-1", "name": "Workspace 1", "custom": false,
//                       "roots": ["/src/api", "/src/web"], "file": "",
//                       "sessions": ["1765960000-1", "h-abc"], "front": "h-abc" } ] }
// `sessions`: its AI session tabs (open when it was left), in order; `front`: the one in front
// ("" an editor tab was). A session record names its workspace (sessions.tsv "ws" line); an
// older record without one belongs to the workspace whose folders hold it, else the active one.
//
// Names: the user's (renamed), else "Workspace N" with the smallest N no other workspace has,
// given when it is made and kept.
//
// Pure (no files, no UI): unit-tested in tests/unit_workspaces.cpp.
#pragma once

#include "core/json.hpp"

#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace ed::wslist {

struct Entry {
	std::string id;
	std::string name;        // "Workspace 2", "Payments"
	bool custom = false;     // the user named it
	std::vector<std::string> roots; // its folders ('/' separators), the first the primary one
	std::string file;        // its .ced-workspace file ("" none)
	std::vector<std::string> sessions; // its AI session tabs, in order
	std::string front;       // the session tab that was in front ("" an editor tab)

	bool operator==(const Entry&) const = default;
};

struct List {
	std::vector<Entry> items;
	std::string active; // "" none (a window without a workspace yet)

	Entry* find(std::string_view id);
	const Entry* find(std::string_view id) const;
	int index_of(std::string_view id) const; // -1 none
	Entry* active_entry() { return find(active); }
	const Entry* active_entry() const { return find(active); }
	bool operator==(const List&) const = default;
};

// "Workspace N": the smallest N >= 1 no name in `used` has
std::string default_name(const std::vector<std::string>& used);
// N of "Workspace N" (0: not such a name)
int default_number(std::string_view name);
// a name the user typed: one line, trimmed, control characters out, at most 60 bytes (cut on a character)
std::string clean_name(std::string_view text);
// the names the workspaces have, but `except`'s
std::vector<std::string> names(const List& list, std::string_view except = {});

// a path in the list's form: '/' separators, no trailing '/' (but the root's)
std::string normal(std::string_view path);
// `path` is `root` or inside it
bool path_in(std::string_view root, std::string_view path);
// same folders, same order
bool same_roots(const std::vector<std::string>& a, const std::vector<std::string>& b);

// an id no workspace of the list has ("w<ms in base 36>-<n>")
std::string new_id(const List& list, int64_t now_ms);
// a new workspace with these folders and the next free default name, put last; its id (not made active)
std::string add(List& list, const std::vector<std::string>& roots, int64_t now_ms);
// the user names it; "" back to a default name (the smallest free one). false: no such workspace
bool rename(List& list, std::string_view id, std::string_view text);
// out of the list; the active one gone: the next (else the previous) becomes active ("" none left)
bool remove(List& list, std::string_view id);
// a folder joins it (already there: false)
bool add_root(List& list, std::string_view id, std::string_view path);
// a folder leaves it (its last folder stays: false)
bool remove_root(List& list, std::string_view id, size_t index);

// the workspace with exactly these folders ("" none); the active one first when several have them
std::string with_roots(const List& list, const std::vector<std::string>& roots);
// The workspace a folder belongs to: the one with the deepest folder holding `cwd`, else one of
// whose folders' repositories `repo` is (`repos_of`: an entry's repository roots; may be empty).
// The active one wins a tie. "" none.
using ReposOf = std::function<std::vector<std::string>(const Entry&)>;
std::string owner_of(const List& list, std::string_view cwd, std::string_view repo, const ReposOf& repos_of = {});

// Which workspace a session belongs to: the one its record names (when it still exists), else the
// one whose folders hold it, else the active one (an older record, a session from elsewhere).
enum class Why { Named, Folder, Active };
struct Assignment {
	std::string id;
	Why why = Why::Active;
};
Assignment assign(const List& list, std::string_view named, std::string_view cwd, std::string_view repo, const ReposOf& repos_of = {});

// a session opened or closed in a workspace: its tabs' list (no duplicates; a session belongs to one)
void add_session(List& list, std::string_view id, const std::string& key);
void remove_session(List& list, const std::string& key);

// a row's second line: its folders ("api", "api + 2 folders", "No folder")
std::string folders_line(const Entry& e);
// its AI sessions, open now: "" none, "1 session", "3 sessions · working", "2 sessions · needs you"
struct Activity {
	int sessions = 0, working = 0, waiting = 0;
	bool operator==(const Activity&) const = default;
};
std::string sessions_line(const Activity& a);

Json to_json(const List& list);
// a list read back (a workspace without an id is dropped; an active id that is not there: the first)
std::optional<List> parse(std::string_view text);

} // namespace ed::wslist
