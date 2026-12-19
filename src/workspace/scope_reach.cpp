#include "workspace/scope_reach.hpp"

#include "core/files.hpp"

#include <algorithm>
#include <cctype>
#include <format>

namespace ed::scope {

namespace {

// '/' separators, lexically normal, no trailing '/' (but the root's)
std::string clean_abs(const fs::path& p) {
	std::string s = files::generic(p.lexically_normal());
	while (s.size() > 1 && s.back() == '/') s.pop_back();
	return s;
}

std::vector<std::string> sorted_outermost(std::vector<std::string> list) {
	std::sort(list.begin(), list.end());
	list.erase(std::unique(list.begin(), list.end()), list.end());
	std::vector<std::string> out;
	for (std::string& p : list) {
		if (std::any_of(out.begin(), out.end(), [&](const std::string& o) { return is_under(p, o); })) continue;
		out.push_back(std::move(p));
	}
	return out;
}

// "a/b/c" -> "a", "a/b" (and "" first when `with_empty`)
std::vector<std::string> prefixes(std::string_view path, bool with_empty) {
	std::vector<std::string> out;
	if (with_empty) out.emplace_back();
	for (size_t at = path.find('/'); at != std::string_view::npos; at = path.find('/', at + 1)) out.emplace_back(path.substr(0, at));
	return out;
}

std::string trim(std::string_view s) {
	while (!s.empty() && std::isspace(static_cast<unsigned char>(s.front()))) s.remove_prefix(1);
	while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back()))) s.remove_suffix(1);
	return std::string(s);
}

// at most `max` bytes, cut on a character, "…" when cut
std::string cut(std::string s, size_t max) {
	if (s.size() <= max) return s;
	size_t at = max;
	while (at > 0 && (static_cast<unsigned char>(s[at]) & 0xC0) == 0x80) --at;
	return s.substr(0, at) + "\xE2\x80\xA6";
}

std::string read_head(const fs::path& file, size_t max = 16 * 1024) {
	std::error_code ec;
	if (!fs::is_regular_file(file, ec)) return {};
	std::string text;
	if (!files::read(file, text)) return {};
	if (text.size() > max) text.resize(max);
	return text;
}

// `key = "value"` in a TOML section (or anywhere when `section` is empty)
std::string toml_value(std::string_view text, std::string_view section, std::string_view key) {
	std::string current;
	size_t at = 0;
	while (at < text.size()) {
		const size_t nl = text.find('\n', at);
		const std::string line = trim(text.substr(at, nl == std::string_view::npos ? std::string_view::npos : nl - at));
		at = nl == std::string_view::npos ? text.size() : nl + 1;
		if (line.starts_with("[")) {
			current = line;
			continue;
		}
		if (!section.empty() && current != section) continue;
		if (!line.starts_with(key)) continue;
		const std::string rest = trim(std::string_view(line).substr(key.size()));
		if (!rest.starts_with("=")) continue;
		std::string value = trim(std::string_view(rest).substr(1));
		if (value.size() >= 2 && (value.front() == '"' || value.front() == '\'')) {
			const size_t close = value.find(value.front(), 1);
			value = value.substr(1, close == std::string::npos ? std::string::npos : close - 1);
		}
		return value;
	}
	return {};
}

std::string xml_tag(std::string_view text, std::string_view tag) {
	const std::string open = "<" + std::string(tag) + ">", close = "</" + std::string(tag) + ">";
	const size_t a = text.find(open);
	if (a == std::string_view::npos) return {};
	const size_t b = text.find(close, a);
	if (b == std::string_view::npos) return {};
	return trim(text.substr(a + open.size(), b - a - open.size()));
}

// markdown marks out of a line: "**Foo** `bar`" -> "Foo bar"
std::string plain(std::string_view line) {
	std::string out;
	for (char c : line) {
		if (c == '*' || c == '`' || (c == '_' && out.empty())) continue;
		out += c;
	}
	return trim(out);
}

bool noise(std::string_view line) {
	return line.starts_with("[![") || line.starts_with("![") || line.starts_with("<") || line.starts_with("---") || line.starts_with("===") ||
		line.starts_with("```") || line.starts_with("[!") || line.starts_with("|") || line.starts_with("> [!");
}

std::string readme_line(std::string_view text, std::string_view folder_name) {
	std::string heading, sentence;
	size_t at = 0;
	auto same_as_folder = [&](const std::string& s) {
		std::string a = fold(s), b = fold(folder_name);
		std::erase_if(a, [](char c) { return c == ' ' || c == '-' || c == '_'; });
		std::erase_if(b, [](char c) { return c == ' ' || c == '-' || c == '_'; });
		return a == b;
	};
	while (at < text.size()) {
		const size_t nl = text.find('\n', at);
		const std::string line = trim(text.substr(at, nl == std::string_view::npos ? std::string_view::npos : nl - at));
		at = nl == std::string_view::npos ? text.size() : nl + 1;
		if (line.empty() || noise(line)) continue;
		if (line.starts_with("#")) {
			if (!heading.empty()) continue; // a later heading: still looking for a sentence
			std::string h = line;
			while (!h.empty() && h.front() == '#') h.erase(0, 1);
			heading = plain(h);
			continue;
		}
		if (heading.empty()) {
			// no heading first (rst, plain text): the first line is the title
			heading = plain(line);
			continue;
		}
		std::string s = plain(line);
		if (const size_t dot = s.find(". "); dot != std::string::npos) s = s.substr(0, dot + 1);
		sentence = s;
		break;
	}
	// a heading that only repeats the folder's name says nothing: the sentence after it
	if (heading.empty() || (same_as_folder(heading) && !sentence.empty())) return sentence;
	return heading;
}

} // namespace

std::vector<std::string> root_paths(const WorkspaceRoots& roots) {
	if (!roots.multi()) return { std::string() };
	std::vector<std::string> out;
	for (const WorkspaceRoot& r : roots.list()) out.push_back(r.name);
	return out;
}

std::string absolute_of(const WorkspaceRoots& roots, std::string_view index_path) {
	if (roots.empty()) return clean_abs(fs::path(std::string(index_path)));
	if (index_path.empty() && !roots.multi()) return clean_abs(roots.primary());
	return clean_abs(roots.absolute(index_path));
}

std::optional<std::string> index_of(const WorkspaceRoots& roots, std::string_view absolute) {
	if (roots.empty() || absolute.empty()) return std::nullopt;
	fs::path p = fs::path(std::string(absolute)).lexically_normal();
	int root = roots.root_of(p);
	if (root < 0) {
		// through a symbolic link (/tmp -> /private/tmp, a linked ~/dev): its real place
		std::error_code ec;
		const fs::path real = fs::weakly_canonical(p, ec);
		if (ec || real == p || (root = roots.root_of(real)) < 0) return std::nullopt;
		p = real;
	}
	// a root itself (relative() gives its whole path back): "" or its name
	const WorkspaceRoot& r = roots.list()[static_cast<size_t>(root)];
	if (clean_abs(p) == clean_abs(r.path)) return roots.multi() ? r.name : std::string();
	return normalize(roots.relative(p));
}

std::vector<std::string> top_in_scope(const SearchScope& scope, const std::vector<std::string>& roots) {
	std::vector<std::string> candidates;
	for (const std::string& r : roots) candidates.push_back(normalize(r));
	if (!scope.active()) {
		std::sort(candidates.begin(), candidates.end());
		return candidates;
	}
	const bool single = candidates.size() == 1 && candidates.front().empty();
	auto under_a_root = [&](const std::string& p) {
		return std::any_of(candidates.begin(), candidates.end(), [&](const std::string& r) { return is_under(p, r); });
	};
	std::vector<std::string> all = candidates;
	for (const Rule& r : scope.rules()) {
		if (r.include && under_a_root(r.path)) all.push_back(r.path);
	}
	std::vector<std::string> out;
	for (const std::string& c : all) {
		if (!scope.in_scope(c)) continue;
		// an ancestor in scope holds it (a root's own ancestors are not the workspace's)
		bool held = false;
		if (std::find(candidates.begin(), candidates.end(), c) == candidates.end()) {
			for (const std::string& a : prefixes(c, single)) {
				if (scope.in_scope(a)) held = true;
			}
		}
		if (!held) out.push_back(c);
	}
	return sorted_outermost(std::move(out));
}

std::vector<std::string> excluded_folders(const SearchScope& scope, const std::vector<std::string>& candidates) {
	if (!scope.active()) return {};
	std::vector<std::string> out;
	for (const std::string& raw : candidates) {
		const std::string c = normalize(raw);
		if (c.empty()) continue;
		if (!scope.in_scope(c) && !scope.has_included_below(c)) out.push_back(c);
	}
	return sorted_outermost(std::move(out));
}

std::optional<Reach> session_reach(const std::vector<std::string>& tops, std::string_view chosen, std::string_view prefer, bool can_move) {
	if (tops.empty()) return std::nullopt;
	auto top_holding = [&](std::string_view path) -> const std::string* {
		if (path.empty()) return nullptr;
		for (const std::string& t : tops) {
			if (is_under(path, t)) return &t;
		}
		return nullptr;
	};
	Reach reach;
	if (!can_move || top_holding(chosen)) reach.cwd = std::string(chosen);
	else if (const std::string* t = top_holding(prefer)) reach.cwd = *t;
	else reach.cwd = tops.front();
	for (const std::string& t : tops) {
		if (is_under(reach.cwd, t) || is_under(t, reach.cwd)) continue; // holds the session's folder, or is in it
		if (std::find(reach.add_dirs.begin(), reach.add_dirs.end(), t) == reach.add_dirs.end()) reach.add_dirs.push_back(t);
	}
	return reach;
}

std::vector<ToolPath> tool_paths(std::string_view tool, const Json& input, std::string_view cwd) {
	std::vector<ToolPath> out;
	auto resolve = [&](std::string p) -> std::string {
		p = trim(p);
		if (p.empty()) return {};
		if (p == "~" || p.starts_with("~/")) p = files::generic(files::home()) + p.substr(1);
		fs::path path(p);
		if (path.is_relative()) {
			if (cwd.empty()) return {};
			path = fs::path(std::string(cwd)) / path;
		}
		return clean_abs(path);
	};
	auto add = [&](const char* key, bool searching) {
		if (!input[key].is_string()) return;
		if (std::string p = resolve(input[key].as_string()); !p.empty()) out.push_back({ std::move(p), searching });
	};
	if (tool == "Read" || tool == "Edit" || tool == "Write" || tool == "MultiEdit" || tool == "Delete" || tool == "Move") add("file_path", false);
	else if (tool == "NotebookEdit" || tool == "NotebookRead") add("notebook_path", false);
	else if (tool == "LS") add("path", false);
	else if (tool == "Grep") add("path", true);
	else if (tool == "Glob") {
		add("path", true);
		// an absolute pattern ("/Users/me/dev/other/**/*.ts"): the folder before its first wildcard
		if (input["pattern"].is_string()) {
			std::string pattern = input["pattern"].as_string();
			if (pattern.starts_with("~/")) pattern = files::generic(files::home()) + pattern.substr(1);
			// (a root directory, not is_absolute: on Windows "/dev/x" has no drive and still is one)
			if (fs::path(pattern).has_root_directory()) {
				const size_t wild = pattern.find_first_of("*?[{");
				std::string head = pattern.substr(0, wild);
				if (wild != std::string::npos) {
					const size_t slash = head.rfind('/');
					head = slash == std::string::npos ? std::string() : head.substr(0, slash == 0 ? 1 : slash);
				}
				if (std::string p = resolve(head); !p.empty()) out.push_back({ std::move(p), true });
			}
		}
	}
	return out;
}

std::optional<std::string> out_of_scope(const SearchScope& scope, const WorkspaceRoots& roots, std::string_view path, bool searching) {
	if (!scope.active()) return std::nullopt;
	const std::optional<std::string> idx = index_of(roots, path);
	if (!idx) return std::nullopt;
	if (scope.in_scope(*idx)) return std::nullopt;
	if (scope.has_included_below(*idx)) {
		// the parent of included folders (the workspace's root): listed, read, not searched as a whole
		if (!searching) return std::nullopt;
		return absolute_of(roots, *idx);
	}
	// the outermost folder of it that the scope leaves out
	std::vector<std::string> chain = prefixes(*idx, !roots.multi());
	chain.push_back(*idx);
	for (const std::string& p : chain) {
		if (!scope.walk(p)) return absolute_of(roots, p);
	}
	return absolute_of(roots, *idx);
}

std::optional<std::string> scope_denial(const SearchScope& scope, const WorkspaceRoots& roots, std::string_view tool, const Json& input,
	std::string_view cwd) {
	if (!scope.active()) return std::nullopt;
	for (const ToolPath& t : tool_paths(tool, input, cwd)) {
		const std::optional<std::string> folder = out_of_scope(scope, roots, t.path, t.searching);
		if (!folder) continue;
		const std::optional<std::string> idx = index_of(roots, *folder);
		const bool parent = idx && scope.has_included_below(*idx) && !scope.in_scope(*idx);
		return parent ? std::format("outside the workspace's search scope ({}: it holds excluded folders, search inside the in-scope ones); "
									"change it in the Explorer",
							*folder)
					  : std::format("outside the workspace's search scope ({}); change it in the Explorer", *folder);
	}
	return std::nullopt;
}

std::string folder_about(const std::string& dir) {
	const fs::path base(dir);
	const std::string name = base.filename().string();
	for (const char* readme : { "README.md", "readme.md", "Readme.md", "README.markdown", "README.rst", "README.txt", "README" }) {
		const std::string text = read_head(base / readme);
		if (text.empty()) continue;
		if (std::string line = readme_line(text, name); !line.empty()) return cut(line, 120);
	}
	if (const std::string text = read_head(base / "package.json"); !text.empty()) {
		if (const auto j = Json::parse(text); j && j->is_object()) {
			const std::string pkg = (*j)["name"].as_string_or(""), desc = (*j)["description"].as_string_or("");
			if (!pkg.empty() || !desc.empty()) return cut(!pkg.empty() && !desc.empty() ? pkg + " (npm): " + desc : !desc.empty() ? desc : pkg + " (npm)", 120);
		}
	}
	if (const std::string text = read_head(base / "Cargo.toml"); !text.empty()) {
		const std::string pkg = toml_value(text, "[package]", "name"), desc = toml_value(text, "[package]", "description");
		if (!pkg.empty()) return cut(pkg + " (Rust)" + (desc.empty() ? "" : ": " + desc), 120);
	}
	if (const std::string text = read_head(base / "go.mod"); !text.empty()) {
		const size_t at = text.find("module ");
		if (at != std::string::npos) {
			const size_t nl = text.find('\n', at);
			const std::string module = trim(std::string_view(text).substr(at + 7, nl == std::string::npos ? std::string::npos : nl - at - 7));
			if (!module.empty()) return cut(module + " (Go)", 120);
		}
	}
	if (const std::string text = read_head(base / "pyproject.toml"); !text.empty()) {
		std::string pkg = toml_value(text, "[project]", "name");
		if (pkg.empty()) pkg = toml_value(text, "[tool.poetry]", "name");
		const std::string desc = toml_value(text, "[project]", "description");
		if (!pkg.empty()) return cut(pkg + " (Python)" + (desc.empty() ? "" : ": " + desc), 120);
	}
	if (const std::string text = read_head(base / "pom.xml"); !text.empty()) {
		std::string pkg = xml_tag(text, "name");
		if (pkg.empty()) pkg = xml_tag(text, "artifactId");
		if (!pkg.empty()) return cut(pkg + " (Maven)", 120);
	}
	return {};
}

std::string workspace_map(const std::vector<MapFolder>& in, const std::vector<std::string>& excluded, size_t cap) {
	if (in.empty()) return {};
	std::string out = "## Workspace\nThe user's search scope in Odin narrows this workspace to these folders; work in them:\n";
	for (size_t i = 0; i < in.size() && i < cap; ++i) {
		out += "- " + in[i].path;
		if (!in[i].about.empty()) out += ": " + in[i].about;
		out += "\n";
	}
	if (in.size() > cap) out += std::format("- +{} more (Odin's search_scope_get lists them)\n", in.size() - cap);
	if (!excluded.empty()) {
		// their common parent once, then the names
		std::string parent = excluded.front();
		for (const std::string& e : excluded) {
			while (!parent.empty() && !is_under(e, parent)) {
				const size_t slash = parent.rfind('/');
				parent = slash == std::string::npos || slash == 0 ? std::string() : parent.substr(0, slash);
			}
		}
		if (excluded.size() == 1 || parent == excluded.front()) {
			const size_t slash = excluded.front().rfind('/');
			parent = slash == std::string::npos || slash == 0 ? std::string() : excluded.front().substr(0, slash);
		}
		constexpr size_t kNames = 15;
		std::string names;
		for (size_t i = 0; i < excluded.size() && i < kNames; ++i) {
			const std::string& e = excluded[i];
			names += (i ? ", " : "") + (parent.empty() ? e : e.substr(parent.size() + 1));
		}
		if (excluded.size() > kNames) names += ", \xE2\x80\xA6";
		out += std::format("Out of scope, do not search or read{}: {} ({} folder{})\n", parent.empty() ? "" : " (in " + parent + ")", names,
			excluded.size(), excluded.size() == 1 ? "" : "s");
	}
	out += "To find code, prefer Odin's MCP tools `search` (text or regex over the in-scope files, file:line results) and `find_files` "
		   "(file names, fuzzy) to grep / find over the folders: they skip what is out of scope and build output.\n";
	return out;
}

} // namespace ed::scope
