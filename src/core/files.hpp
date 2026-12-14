// File system helpers on std::filesystem (portable: Windows, macOS, Linux).
#pragma once

#include <cstdint>
#include <filesystem>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

namespace ed {

namespace fs = std::filesystem;

namespace files {

// Entries of a folder: folders first, then by name (case-insensitive). Errors give an empty list.
std::vector<fs::directory_entry> list(const fs::path& folder);
// A remote path (ssh://, wsl://) goes through the remote routing (remote/routing: worker threads
// only, blocking on the target's server); without it, or on the UI thread, read / write fail.
bool read(const fs::path& path, std::string& out);
bool write(const fs::path& path, std::string_view data);
// adds `data` at the end of a local file (created when missing). fs::path all the way (never
// path.string() into fopen: on Windows that is the ANSI code page and an accent breaks it).
bool append(const fs::path& path, std::string_view data);
// the names of a folder's entries ("name" or "name/" for a folder), a remote one too (as read)
std::vector<std::string> names(const fs::path& folder);
// a ssh:// / wsl:// path (docs/remote.md)
bool is_remote(const fs::path& path);
// "ssh://acme-dev" of a remote path (any of its spellings: "ssh:/acme-dev/x" too); "" for others
std::string remote_base(std::string_view path);
// one spelling of a remote path: "ssh://acme-dev/a/b" (".", "..", "//" resolved); others unchanged
std::string remote_canonical(std::string_view path);
struct RemoteFileRouting {
	std::function<bool(const fs::path& path, std::string& out)> read;
	std::function<bool(const fs::path& path, std::string_view data)> write;
	std::function<std::vector<std::string>(const fs::path& folder)> names;
	// a folder's entries with their size and time (Unix seconds); false: it cannot be listed
	std::function<bool(const fs::path& folder, std::vector<struct RemoteEntry>& out)> entries;
	// at most `length` bytes from `offset` (one request: a transcript's head or tail)
	std::function<bool(const fs::path& path, uint64_t offset, size_t length, std::string& out)> read_range;
};
struct RemoteEntry {
	std::string name;
	bool is_dir = false;
	uint64_t size = 0;
	int64_t mtime_ns = 0;
};
// a remote folder's entries (worker threads; false without routing / not connected / the UI thread)
bool remote_entries(const fs::path& folder, std::vector<RemoteEntry>& out);
// a part of a remote file (worker threads)
bool remote_read_range(const fs::path& path, uint64_t offset, size_t length, std::string& out);
void set_remote_routing(RemoteFileRouting routing);
// Windows: the C runtime's narrow strings are UTF-8 (setlocale ".UTF-8"), as the manifest makes the
// ANSI code page: fs::path from a std::string of the editor's (UTF-8 everywhere) decodes accents
// instead of failing (MinGW's libstdc++ throws length_error on them in the "C" locale). First thing
// in every main(); elsewhere nothing.
void utf8_process();
fs::path home();
fs::path executable_dir();
// this program's own file (symlinks resolved)
fs::path executable_path();
// the per-user configuration folder (~/.config/odin, %APPDATA%\odin). The first time it is
// asked for and does not exist yet, the folder of before the rename (custom_editor, same base)
// is copied into it (migrate_config).
fs::path config_dir();

// What a migration did.
enum class Migration { NothingToDo, Migrated, Failed };
// Copies the configuration folder of before the rename (`old_dir`) into `new_dir` when `new_dir`
// does not exist yet and `old_dir` does: everything but what is only of a running editor or can be
// made again (logs, sockets / endpoints, caches, old backups, the generated Claude plugin). Copied
// into "<new_dir>.migrating-<n>" first, then renamed: an interrupted copy is started again next
// time. `old_dir` stays as it was (a backup) with a README-MOVED-TO-ODIN.txt note. Idempotent: once `new_dir`
// exists nothing is done.
Migration migrate_config(const fs::path& old_dir, const fs::path& new_dir);
// '/' separators on every platform
std::string generic(const fs::path& path);
// A Windows path written any way a tool may write it, as "C:/dir/file": Git Bash's "/c/dir",
// WSL's "/mnt/c/dir", Cygwin's "/cygdrive/c/dir", "\\?\C:\dir", backslashes, a lower-case
// drive letter. Other text comes back with only its backslashes turned to '/'. Pure text: the
// callers apply it where paths are Windows paths (a Windows build).
std::string windows_path(std::string_view path);
// The path to give the OS on Windows: long absolute paths get the "\\?\" prefix that lifts the
// 260-character limit (elsewhere: the path itself).
fs::path os_path(const fs::path& path);
// path relative to root ('/' separators), or the whole path when outside it
std::string relative_to(const fs::path& path, const fs::path& root);
std::string name_of(std::string_view path);
bool same_path(const fs::path& a, const fs::path& b);

} // namespace files
} // namespace ed
