// A repository found from the files git keeps, without starting git: where its work tree starts,
// its git folders (a worktree has its own and points at the repository's common one), its branch,
// whether HEAD names a commit. ~/dev with 80 repositories is 80 small reads, not 240 processes
// (each one is tens of milliseconds on Windows). Header only: the places' rule
// (session/session_model) and the status engine (git/status_engine) share it without a library.
// Anything unusual (a reftable repository, core.worktree, an unreadable .git file) answers
// "unknown" (std::nullopt) and the caller asks git.
#pragma once

#include <cctype>
#include <filesystem>
#include <fstream>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>

namespace ed::gitfiles {

namespace fs = std::filesystem;

struct RepoInfo {
	fs::path root;       // the work tree's top folder
	fs::path git_dir;    // its own git folder (a worktree's: <repo>/.git/worktrees/<name>)
	fs::path common_dir; // the repository's .git folder (refs, objects, config)
	bool worktree = false; // a linked worktree (git worktree add)
	bool operator==(const RepoInfo&) const = default;
};

namespace detail {

inline std::string read_head_of(const fs::path& file, size_t limit = 4096) {
	std::ifstream in(file, std::ios::binary);
	if (!in) return {};
	std::string text(limit, '\0');
	in.read(text.data(), static_cast<std::streamsize>(limit));
	text.resize(static_cast<size_t>(in.gcount()));
	return text;
}

inline std::string first_line(const fs::path& file) {
	std::string text = read_head_of(file);
	const size_t end = text.find_first_of("\r\n");
	if (end != std::string::npos) text.resize(end);
	while (!text.empty() && (text.back() == ' ' || text.back() == '\t')) text.pop_back();
	size_t a = 0;
	while (a < text.size() && (text[a] == ' ' || text[a] == '\t')) ++a;
	return text.substr(a);
}

inline bool is_file(const fs::path& p) {
	std::error_code error;
	return fs::is_regular_file(p, error);
}

inline bool is_dir(const fs::path& p) {
	std::error_code error;
	return fs::is_directory(p, error);
}

inline fs::path normal(const fs::path& p) {
	fs::path n = p.lexically_normal();
	// "a/b/" -> "a/b" (a root such as "/" or "C:/" keeps its separator)
	if (n.has_relative_path() && !n.has_filename()) n = n.parent_path();
	return n;
}

// the [section] key of a small git config file ("core", "worktree"): its value, "" when not set
inline std::string config_value(const fs::path& config, std::string_view section, std::string_view key) {
	std::ifstream in(config);
	std::string line, current;
	auto lower = [](std::string s) {
		for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
		return s;
	};
	auto trim = [](std::string s) {
		while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back()))) s.pop_back();
		size_t a = 0;
		while (a < s.size() && std::isspace(static_cast<unsigned char>(s[a]))) ++a;
		return s.substr(a);
	};
	while (std::getline(in, line)) {
		const std::string t = trim(line);
		if (t.empty() || t[0] == '#' || t[0] == ';') continue;
		if (t[0] == '[') {
			const size_t end = t.find(']');
			current = lower(trim(t.substr(1, end == std::string::npos ? std::string::npos : end - 1)));
			continue;
		}
		if (current != section) continue;
		const size_t eq = t.find('=');
		const std::string name = lower(trim(t.substr(0, eq)));
		if (name != key) continue;
		return eq == std::string::npos ? std::string("true") : trim(t.substr(eq + 1));
	}
	return {};
}

// a remote workspace's URI (ssh://, wsl://, ctr://, docs/remote.md): nothing of it is on this disk; git
// runs there (through the routing of Process), never libgit2 / std::filesystem here
inline bool is_remote(const fs::path& p) {
	const std::string s = p.generic_string();
	return s.rfind("ssh:/", 0) == 0 || s.rfind("wsl:/", 0) == 0 || s.rfind("ctr:/", 0) == 0;
}

} // namespace detail

// `dir` itself is a work tree's top: it holds a .git folder (with a HEAD) or a .git file
// ("gitdir: ..." of a worktree / submodule). std::nullopt when it is none (or an odd one).
inline std::optional<RepoInfo> repo_at(const fs::path& dir) {
	if (detail::is_remote(dir)) return std::nullopt;
	const fs::path dot_git = dir / ".git";
	RepoInfo out;
	out.root = detail::normal(dir);
	std::error_code error;
	const fs::file_status st = fs::status(dot_git, error);
	if (error) return std::nullopt;
	if (fs::is_directory(st)) {
		if (!detail::is_file(dot_git / "HEAD")) return std::nullopt; // not a repository git would accept
		out.git_dir = detail::normal(dot_git);
		out.common_dir = out.git_dir;
	} else if (fs::is_regular_file(st)) {
		const std::string line = detail::first_line(dot_git);
		if (line.rfind("gitdir:", 0) != 0) return std::nullopt;
		std::string target = line.substr(7);
		while (!target.empty() && target.front() == ' ') target.erase(target.begin());
		fs::path gitdir(target);
		if (gitdir.is_relative()) gitdir = dir / gitdir;
		out.git_dir = detail::normal(gitdir);
		if (!detail::is_file(out.git_dir / "HEAD")) return std::nullopt;
		const std::string common = detail::first_line(out.git_dir / "commondir");
		if (common.empty()) {
			out.common_dir = out.git_dir; // a submodule's .git file: a repository of its own
		} else {
			fs::path c(common);
			if (c.is_relative()) c = out.git_dir / c;
			out.common_dir = detail::normal(c);
			out.worktree = true;
		}
	} else {
		return std::nullopt;
	}
	return out;
}

// The repository holding `dir`: `dir` or the nearest folder above it with a .git, as
// `git rev-parse --show-toplevel` finds it. std::nullopt: none (or one git must be asked about:
// a work tree moved elsewhere by core.worktree).
inline std::optional<RepoInfo> locate(const fs::path& dir) {
	if (detail::is_remote(dir)) return std::nullopt;
	std::error_code error;
	fs::path d = dir.is_absolute() ? dir : fs::absolute(dir, error);
	d = detail::normal(d);
	for (int up = 0; up < 64 && !d.empty(); ++up) {
		if (auto r = repo_at(d)) {
			if (!detail::config_value(r->common_dir / "config", "core", "worktree").empty()) return std::nullopt;
			return r;
		}
		const fs::path parent = d.parent_path();
		if (parent == d) break;
		d = parent;
	}
	return std::nullopt;
}

// a .git (folder or file) in `dir` or a folder above it: git might see a repository where
// locate() answered "unknown" (false: certainly no repository, no need to ask git); a remote
// folder: always "ask git" (there)
inline bool any_git_above(const fs::path& dir) {
	if (detail::is_remote(dir)) return true;
	std::error_code error;
	fs::path d = detail::normal(dir.is_absolute() ? dir : fs::absolute(dir, error));
	for (int up = 0; up < 64 && !d.empty(); ++up) {
		if (fs::exists(d / ".git", error)) return true;
		const fs::path parent = d.parent_path();
		if (parent == d) break;
		d = parent;
	}
	return false;
}

// What HEAD points at: "refs/heads/main" (a branch, maybe with no commit yet), a commit id
// (detached), "" when unreadable.
inline std::string head_target(const RepoInfo& repo) {
	const std::string head = detail::first_line(repo.git_dir / "HEAD");
	if (head.rfind("ref:", 0) == 0) {
		std::string ref = head.substr(4);
		while (!ref.empty() && ref.front() == ' ') ref.erase(ref.begin());
		return ref;
	}
	return head;
}

// the branch checked out ("main", "fix/x"), "" when HEAD is detached or unreadable
inline std::string branch(const RepoInfo& repo) {
	const std::string target = head_target(repo);
	return target.rfind("refs/heads/", 0) == 0 ? target.substr(11) : std::string();
}

// Does HEAD name a commit (false: a repository with no commit yet)? std::nullopt when the files
// cannot tell (a reftable repository): ask git.
inline std::optional<bool> head_resolves(const RepoInfo& repo) {
	if (detail::is_dir(repo.common_dir / "reftable")) return std::nullopt;
	const std::string target = head_target(repo);
	if (target.empty()) return std::nullopt;
	if (target.rfind("refs/", 0) != 0) {
		// detached: a commit id
		return target.size() >= 40 && target.find_first_not_of("0123456789abcdef") == std::string::npos;
	}
	// a loose ref (per-worktree refs live in the worktree's own folder), else a packed one
	if (detail::is_file(repo.common_dir / target) || detail::is_file(repo.git_dir / target)) return true;
	std::ifstream packed(repo.common_dir / "packed-refs");
	for (std::string line; std::getline(packed, line);) {
		if (!line.empty() && line.back() == '\r') line.pop_back();
		if (line.size() > target.size() + 1 && line.compare(line.size() - target.size(), target.size(), target) == 0 &&
			line[line.size() - target.size() - 1] == ' ')
			return true;
	}
	return false;
}

} // namespace ed::gitfiles
