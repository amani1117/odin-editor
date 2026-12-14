#include "session/skill_use.hpp"

#include <algorithm>
#include <cctype>
#include <fstream>
#include <sstream>

namespace ed::session {

namespace {

// a path as text with forward slashes (Windows' backslashes too), no trailing slash
std::string slashed(std::string_view path) {
	std::string out(path);
	std::replace(out.begin(), out.end(), '\\', '/');
	while (out.size() > 1 && out.back() == '/') out.pop_back();
	return out;
}

bool under(const std::string& path, const fs::path& root) {
	if (root.empty()) return false;
	const std::string r = slashed(root.generic_string());
	return !r.empty() && path.size() > r.size() && path.starts_with(r) && path[r.size()] == '/';
}

std::string_view trim(std::string_view s) {
	while (!s.empty() && std::isspace(static_cast<unsigned char>(s.front()))) s.remove_prefix(1);
	while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back()))) s.remove_suffix(1);
	return s;
}

std::string unquote(std::string_view s) {
	s = trim(s);
	if (s.size() >= 2 && (s.front() == '"' || s.front() == '\'') && s.back() == s.front()) s = s.substr(1, s.size() - 2);
	return std::string(s);
}

// "Bash(git add:*), Read Grep" -> the tools (spaces and commas inside parentheses kept)
void split_tools(std::string_view s, std::vector<std::string>& out) {
	s = trim(s);
	if (s.size() >= 2 && s.front() == '[' && s.back() == ']') s = s.substr(1, s.size() - 2);
	std::string cur;
	int depth = 0;
	auto flush = [&] {
		const std::string t = unquote(cur);
		if (!t.empty()) out.push_back(t);
		cur.clear();
	};
	for (char c : s) {
		if (c == '(') ++depth;
		else if (c == ')' && depth > 0) --depth;
		if (depth == 0 && (c == ',' || c == ' ' || c == '\t')) {
			flush();
			continue;
		}
		cur += c;
	}
	flush();
}

bool read_text(const fs::path& path, std::string& out, size_t limit = 1u << 20) {
	std::error_code error;
	if (!fs::is_regular_file(path, error) || fs::file_size(path, error) > limit) return false;
	std::ifstream in(path, std::ios::binary);
	if (!in) return false;
	std::ostringstream s;
	s << in.rdbuf();
	out = s.str();
	return true;
}

std::string base_name(std::string_view path) {
	const std::string p = slashed(path);
	const size_t slash = p.rfind('/');
	return slash == std::string::npos ? p : p.substr(slash + 1);
}

} // namespace

std::string SkillScope::label() const {
	if (kind == "plugin") return plugin.empty() ? std::string("plugin") : "plugin " + plugin;
	return kind;
}

SkillScope skill_scope(std::string_view name, std::string_view dir_text, const fs::path& claude_dir, const fs::path& editor_dir) {
	SkillScope s;
	const std::string dir = slashed(dir_text);
	const size_t colon = name.find(':');
	if (colon != std::string_view::npos && colon > 0) {
		s.kind = "plugin";
		s.plugin = std::string(name.substr(0, colon));
		return s;
	}
	if (dir.empty()) return s;
	if (dir.find("/bundled-skills/") != std::string::npos) s.kind = "built-in";
	else if (under(dir, editor_dir)) s.kind = "editor";
	else if (under(dir, claude_dir / "skills")) s.kind = "user";
	else if (under(dir, claude_dir / "plugins") || dir.find("/.claude/plugins/") != std::string::npos) {
		s.kind = "plugin";
		// .../<plugin>/<version>/skills/<name> or .../plugins/<plugin>/skills/<name>
		const size_t skills = dir.rfind("/skills/");
		if (skills != std::string::npos) {
			std::vector<std::string> parts;
			std::istringstream in(dir.substr(0, skills));
			for (std::string part; std::getline(in, part, '/');) {
				if (!part.empty()) parts.push_back(part);
			}
			auto versionish = [](const std::string& p) {
				return !p.empty() && (std::isdigit(static_cast<unsigned char>(p.front())) || p.size() >= 12);
			};
			if (!parts.empty() && versionish(parts.back()) && parts.size() >= 2) s.plugin = parts[parts.size() - 2];
			else if (!parts.empty()) s.plugin = parts.back();
		}
	} else if (const size_t at = dir.find("/.claude/skills/"); at != std::string::npos) {
		// a home's (another machine's, a remote session's): /home/x, /Users/x, /root, C:/Users/x
		const std::string owner = dir.substr(0, at);
		const size_t slash = owner.rfind('/');
		const std::string parent = slash == std::string::npos ? std::string() : owner.substr(0, slash);
		const bool home = owner == "/root" || parent == "/home" || parent == "/Users" || (parent.size() == 8 && parent.ends_with(":/Users"));
		s.kind = home ? "user" : "project";
	}
	return s;
}

SkillScope scope_of(const hub::SkillFile& skill) {
	SkillScope s;
	if (skill.source == "user" || skill.source == "project" || skill.source == "editor") s.kind = skill.source;
	else {
		s.kind = "plugin";
		s.plugin = skill.source;
	}
	return s;
}

SkillDoc parse_skill_md(std::string_view text) {
	SkillDoc d;
	std::string_view rest = text;
	if (rest.starts_with("\xEF\xBB\xBF")) rest.remove_prefix(3);
	if (!rest.starts_with("---")) {
		d.body = std::string(rest);
		return d;
	}
	const size_t first_eol = rest.find('\n');
	if (first_eol == std::string_view::npos) {
		d.body = std::string(rest);
		return d;
	}
	// the closing --- on a line of its own
	size_t close = std::string_view::npos, after = std::string_view::npos;
	for (size_t at = first_eol + 1; at < rest.size();) {
		size_t eol = rest.find('\n', at);
		const std::string_view line = trim(rest.substr(at, eol == std::string_view::npos ? std::string_view::npos : eol - at));
		if (line == "---") {
			close = at;
			after = eol == std::string_view::npos ? rest.size() : eol + 1;
			break;
		}
		if (eol == std::string_view::npos) break;
		at = eol + 1;
	}
	if (close == std::string_view::npos) {
		d.body = std::string(rest);
		return d;
	}
	d.has_frontmatter = true;
	const std::string_view head = rest.substr(first_eol + 1, close - first_eol - 1);
	std::string_view body = rest.substr(after);
	while (!body.empty() && (body.front() == '\n' || body.front() == '\r')) body.remove_prefix(1);
	d.body = std::string(body);
	// key: value lines; a value "|" / ">" / empty continues on the indented lines under it
	std::vector<std::string_view> lines;
	for (size_t at = 0; at <= head.size();) {
		const size_t eol = head.find('\n', at);
		std::string_view line = head.substr(at, eol == std::string_view::npos ? std::string_view::npos : eol - at);
		if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
		lines.push_back(line);
		if (eol == std::string_view::npos) break;
		at = eol + 1;
	}
	for (size_t i = 0; i < lines.size(); ++i) {
		const std::string_view line = lines[i];
		if (line.empty() || line.front() == ' ' || line.front() == '\t' || line.front() == '#') continue;
		const size_t colon = line.find(':');
		if (colon == std::string_view::npos) continue;
		std::string key(trim(line.substr(0, colon)));
		std::transform(key.begin(), key.end(), key.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
		std::string_view value = trim(line.substr(colon + 1));
		std::vector<std::string_view> more;
		while (i + 1 < lines.size() && (lines[i + 1].empty() || lines[i + 1].front() == ' ' || lines[i + 1].front() == '\t')) {
			more.push_back(trim(lines[i + 1]));
			++i;
		}
		if (key == "allowed-tools" || key == "allowed_tools") {
			split_tools(value, d.allowed_tools);
			for (std::string_view m : more) {
				if (m.starts_with("- ")) d.allowed_tools.push_back(unquote(m.substr(2)));
				else if (!m.empty()) split_tools(m, d.allowed_tools);
			}
			continue;
		}
		std::string joined;
		const bool block = value == "|" || value == ">" || value == "|-" || value == ">-" || value.empty();
		if (!block) joined = unquote(value);
		for (std::string_view m : more) {
			if (m.empty()) continue;
			joined += (joined.empty() ? "" : " ") + std::string(m);
		}
		if (key == "name") d.name = joined;
		else if (key == "description") d.description = joined;
	}
	return d;
}

std::vector<std::string> skill_files(const fs::path& dir, size_t max) {
	std::vector<std::string> out;
	std::error_code error;
	if (dir.empty() || !fs::is_directory(dir, error)) return out;
	fs::recursive_directory_iterator it(dir, fs::directory_options::skip_permission_denied, error), end;
	size_t seen = 0;
	for (; it != end && !error; it.increment(error)) {
		if (++seen > 5000) break; // a folder that is no skill's (a whole tree)
		const fs::path& p = it->path();
		const std::string leaf = p.filename().string();
		if (!leaf.empty() && leaf.front() == '.') {
			if (it->is_directory(error)) it.disable_recursion_pending();
			continue;
		}
		if (it->is_directory(error)) {
			if (it.depth() >= 4 || leaf == "node_modules" || leaf == "__pycache__") it.disable_recursion_pending();
			continue;
		}
		const std::string rel = fs::relative(p, dir, error).generic_string();
		if (error || rel.empty() || rel == "SKILL.md") {
			error.clear();
			continue;
		}
		out.push_back(rel);
		if (out.size() >= max) break;
	}
	std::sort(out.begin(), out.end());
	return out;
}

const hub::SkillFile* find_skill(const std::vector<hub::SkillFile>& index, std::string_view name, std::string_view dir) {
	const std::string d = slashed(dir);
	if (!d.empty()) {
		for (const hub::SkillFile& s : index) {
			if (slashed(s.dir.generic_string()) == d) return &s;
		}
	}
	if (name.empty()) return nullptr;
	// the plugin's "plugin:name", the frontmatter's name, the folder's name
	const size_t colon = name.find(':');
	const std::string_view plugin = colon == std::string_view::npos ? std::string_view() : name.substr(0, colon);
	const std::string_view bare = colon == std::string_view::npos ? name : name.substr(colon + 1);
	for (const hub::SkillFile& s : index) {
		if (s.name == name) return &s;
	}
	for (const hub::SkillFile& s : index) {
		const std::string folder = s.dir.filename().string();
		const bool plugin_ok = plugin.empty() ? (s.source == "user" || s.source == "project" || s.source == "editor") : s.source == plugin;
		if (plugin_ok && (folder == bare || s.name == bare)) return &s;
	}
	return nullptr;
}

SkillDetails skill_details(const Block& b, const std::vector<hub::SkillFile>& index, const fs::path& claude_dir, const fs::path& editor_dir) {
	SkillDetails d;
	d.name = b.tool_arg;
	d.args = b.skill_args;
	d.agent = b.agent;
	d.agent_task = b.agent_task;
	d.slash = b.skill_slash;
	d.state = b.state == Block::State::Running ? "loading" : b.state == Block::State::Failed ? "failed" : "loaded";
	if (b.state == Block::State::Failed) d.error = b.result;
	d.scope = skill_scope(d.name, b.skill_dir, claude_dir, editor_dir);
	// the folder: the one the stream named when it is here, else the index's
	std::error_code error;
	fs::path dir = b.skill_dir.empty() ? fs::path() : fs::path(b.skill_dir);
	if (!dir.empty() && !fs::is_regular_file(dir / "SKILL.md", error)) dir.clear();
	const hub::SkillFile* known = find_skill(index, d.name, b.skill_dir);
	if (known) {
		if (dir.empty() && fs::is_regular_file(known->dir / "SKILL.md", error)) dir = known->dir;
		if (d.scope.kind.empty() || (b.skill_dir.empty() && !known->source.empty())) d.scope = scope_of(*known);
		d.description = known->description;
	}
	d.dir = dir.empty() ? fs::path(b.skill_dir) : dir;
	std::string text;
	if (!dir.empty() && read_text(dir / "SKILL.md", text)) {
		d.local = true;
		d.skill_md = dir / "SKILL.md";
		SkillDoc doc = parse_skill_md(text);
		if (!doc.description.empty()) d.description = doc.description;
		d.allowed_tools = std::move(doc.allowed_tools);
		d.markdown = std::move(doc.body);
		d.files = skill_files(dir);
	}
	if (d.markdown.empty() && !b.text.empty()) {
		d.markdown = b.text;
		d.from_stream = true;
	}
	if (!b.skill_tools.empty()) d.allowed_tools = b.skill_tools;
	if (d.name.empty()) d.name = base_name(b.skill_dir);
	return d;
}

} // namespace ed::session
