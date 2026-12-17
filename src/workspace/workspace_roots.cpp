#include "workspace/workspace_roots.hpp"

#include "core/files.hpp"
#include "core/json.hpp"
#include "remote/target.hpp"

#include <algorithm>
#include <cctype>
#include <format>

namespace ed {

namespace {

const fs::path kNone;

// "/a/b" inside "/a": true; "/ab" inside "/a": false
bool inside(const std::string& path, const std::string& root) {
	if (path.size() < root.size()) return false;
#if defined(_WIN32) || defined(__APPLE__)
	const bool same = std::equal(root.begin(), root.end(), path.begin(), [](char a, char b) {
		return std::tolower(static_cast<unsigned char>(a)) == std::tolower(static_cast<unsigned char>(b));
	});
#else
	const bool same = path.compare(0, root.size(), root) == 0;
#endif
	return same && (path.size() == root.size() || path[root.size()] == '/' || (!root.empty() && root.back() == '/'));
}

} // namespace

WorkspaceRoots::WorkspaceRoots(const std::vector<fs::path>& folders, const std::vector<std::string>& names) {
	for (size_t i = 0; i < folders.size(); ++i) {
		// a remote folder (ssh://host/path) keeps its URI spelling: lexically_normal would fold its "//"
		const fs::path path = remote::is_remote_path(folders[i]) ? fs::path(remote::canonical(files::generic(folders[i]))) : folders[i].lexically_normal();
		const std::string g = files::generic(path);
		if (std::any_of(roots_.begin(), roots_.end(), [&](const WorkspaceRoot& r) { return files::same_path(r.path, path); })) continue;
		std::string base = i < names.size() && !names[i].empty() ? names[i] : path.filename().string();
		if (base.empty()) base = g; // "/" or "C:/"
		std::replace(base.begin(), base.end(), '/', '_');
		std::string name = base;
		for (int n = 2; std::any_of(roots_.begin(), roots_.end(), [&](const WorkspaceRoot& r) { return r.name == name; }); ++n)
			name = std::format("{} ({})", base, n);
		roots_.push_back({ fs::path(g), name });
	}
}

bool WorkspaceRoots::multi() const { return roots_.size() > 1; }

namespace {

std::string first_line(const fs::path& file) {
	std::string text;
	if (!files::read(file, text)) return {};
	const size_t end = text.find_first_of("\r\n");
	return end == std::string::npos ? text : text.substr(0, end);
}

std::string trim(std::string s) {
	while (!s.empty() && (s.back() == ' ' || s.back() == '\t')) s.pop_back();
	size_t a = 0;
	while (a < s.size() && (s[a] == ' ' || s[a] == '\t')) ++a;
	return s.substr(a);
}

} // namespace

std::optional<GitLocation> git_location(const fs::path& toplevel) {
	std::error_code error;
	const fs::path dot_git = toplevel / ".git";
	GitLocation out;
	if (fs::is_directory(dot_git, error)) {
		out.git_dir = fs::weakly_canonical(dot_git, error);
		out.common_dir = out.git_dir;
	} else if (fs::is_regular_file(dot_git, error)) {
		// "gitdir: /repo/.git/worktrees/name" (relative to the checkout when not absolute)
		std::string line = first_line(dot_git);
		if (line.rfind("gitdir:", 0) != 0) return std::nullopt;
		fs::path gitdir(trim(line.substr(7)));
		if (gitdir.is_relative()) gitdir = toplevel / gitdir;
		out.git_dir = fs::weakly_canonical(gitdir, error);
		const std::string common = trim(first_line(out.git_dir / "commondir"));
		if (common.empty()) {
			out.common_dir = out.git_dir; // a submodule-style .git file: its own repository
		} else {
			fs::path c(common);
			if (c.is_relative()) c = out.git_dir / c;
			out.common_dir = fs::weakly_canonical(c, error);
			out.worktree = true;
		}
	} else {
		return std::nullopt;
	}
	const std::string head = trim(first_line(out.git_dir / "HEAD"));
	if (head.rfind("ref: refs/heads/", 0) == 0) out.branch = head.substr(16);
	return out;
}

const fs::path& WorkspaceRoots::primary() const { return roots_.empty() ? kNone : roots_.front().path; }

int WorkspaceRoots::root_of(const fs::path& path) const {
	const std::string p = files::generic(path);
	int best = -1;
	size_t best_length = 0;
	for (size_t i = 0; i < roots_.size(); ++i) {
		const std::string r = files::generic(roots_[i].path);
		if (inside(p, r) && (best < 0 || r.size() > best_length)) {
			best = static_cast<int>(i);
			best_length = r.size();
		}
	}
	return best;
}

std::string WorkspaceRoots::relative(const fs::path& path) const {
	if (roots_.empty()) return files::generic(path);
	const int root = root_of(path);
	if (!multi()) return files::relative_to(path, roots_.front().path);
	if (root < 0) return files::generic(path);
	const WorkspaceRoot& r = roots_[static_cast<size_t>(root)];
	const std::string rel = files::relative_to(path, r.path);
	return rel == files::generic(path) ? r.name : r.name + "/" + rel;
}

fs::path WorkspaceRoots::absolute(std::string_view shown) const {
	if (roots_.empty()) return fs::path(std::string(shown));
	const size_t slash = shown.find('/');
	const std::string_view head = shown.substr(0, slash);
	if (!multi()) return roots_.front().path / fs::path(std::string(shown));
	for (const WorkspaceRoot& r : roots_) {
		if (r.name != head) continue;
		return slash == std::string_view::npos ? r.path : r.path / fs::path(std::string(shown.substr(slash + 1)));
	}
	// an absolute path, or one shown before the roots changed
	const fs::path direct(std::string{ shown });
	return direct.is_absolute() ? direct : roots_.front().path / direct;
}

bool WorkspaceRoots::operator==(const WorkspaceRoots& other) const {
	if (roots_.size() != other.roots_.size()) return false;
	for (size_t i = 0; i < roots_.size(); ++i) {
		if (!files::same_path(roots_[i].path, other.roots_[i].path) || roots_[i].name != other.roots_[i].name) return false;
	}
	return true;
}

// ---------------------------------------------------------------------------

bool WorkspaceFile::is_workspace_file(const fs::path& path) { return path.extension() == kExtension; }

std::optional<WorkspaceFile> WorkspaceFile::parse(std::string_view text, const fs::path& base) {
	const std::optional<Json> json = Json::parse(text);
	if (!json || !json->is_object() || !(*json)["folders"].is_array()) return std::nullopt;
	WorkspaceFile out;
	for (const Json& f : (*json)["folders"].items()) {
		const std::string p = f.is_string() ? f.as_string() : f["path"].as_string();
		if (p.empty()) continue;
		fs::path path(p);
		if (path.is_relative()) path = base / path;
		out.folders.push_back(path.lexically_normal());
		out.names.push_back(f.is_object() ? f["name"].as_string() : std::string());
	}
	if (out.folders.empty()) return std::nullopt;
	out.name = (*json)["name"].as_string();
	return out;
}

std::optional<WorkspaceFile> WorkspaceFile::load(const fs::path& file) {
	std::string text;
	if (!files::read(file, text)) return std::nullopt;
	return parse(text, file.parent_path());
}

std::string WorkspaceFile::to_text(const fs::path& base) const {
	Json folders_json = Json::array();
	for (size_t i = 0; i < folders.size(); ++i) {
		std::string p = files::relative_to(folders[i], base);
		if (p == files::generic(folders[i])) {
			// outside the file's folder: "../web" when on the same drive, else absolute
			std::error_code error;
			const fs::path rel = fs::relative(folders[i], base, error);
			p = !error && !rel.empty() ? files::generic(rel) : files::generic(folders[i]);
		}
		if (p.empty() || files::same_path(folders[i], base)) p = ".";
		Json entry = Json::object({ { "path", p } });
		if (i < names.size() && !names[i].empty()) entry.set("name", names[i]);
		folders_json.push(std::move(entry));
	}
	Json out = Json::object();
	if (!name.empty()) out.set("name", name);
	out.set("folders", std::move(folders_json));
	return out.dump() + "\n";
}

bool WorkspaceFile::save(const fs::path& file) const { return files::write(file, to_text(file.parent_path())); }

std::string place_scope_key(const WorkspaceRoots& roots, const fs::path& folder) {
	if (folder.empty()) return {};
	if (roots.root_of(folder) >= 0) {
		if (!roots.multi() && files::same_path(folder, roots.primary())) return {};
		return roots.relative(folder);
	}
	return files::generic(folder); // a Claude project: its entries have absolute paths
}

} // namespace ed
