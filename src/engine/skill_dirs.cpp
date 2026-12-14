// Where a new skill can go, per engine (skill_dirs.hpp)
#include "engine/skill_dirs.hpp"
#include "core/files.hpp"

#include <algorithm>
#include <cstdlib>
#include <fstream>
#include <map>
#include <sstream>

namespace ed::engine {

fs::path skills_dir(const std::string& engine, const SkillTargetEnv& env, bool project) {
	if (engine == "claude") {
		if (project) return env.project.empty() ? fs::path() : env.project / ".claude" / "skills";
		return env.home.empty() ? fs::path() : env.home / ".claude" / "skills";
	}
	if (engine == "codex") {
		if (!env.codex_home.empty()) return fs::path(env.codex_home) / "skills";
		return env.home.empty() ? fs::path() : env.home / ".codex" / "skills";
	}
	if (engine == "agy") return env.home.empty() ? fs::path() : env.home / ".gemini" / "config" / "skills";
	return {};
}

std::vector<SkillTarget> skill_targets(const SkillTargetEnv& env) {
	std::vector<SkillTarget> out;
	for (const auto& [id, name] : env.engines) {
		if (id == "claude") {
			if (fs::path d = skills_dir("claude", env, true); !d.empty())
				out.push_back({ "claude-project", "claude", name + " \xC2\xB7 this project", ".claude/skills, shared through git", d });
			if (fs::path d = skills_dir("claude", env); !d.empty())
				out.push_back({ "claude-user", "claude", name + " \xC2\xB7 yours", "~/.claude/skills, every project", d });
			if (!env.editor_skills.empty())
				out.push_back({ "editor", "claude", "Odin's skills", "published to " + name + " with Odin's plugin, to the other engines with their integration", env.editor_skills });
			continue;
		}
		const fs::path d = skills_dir(id, env);
		if (d.empty()) continue;
		out.push_back({ id, id, name, id == "codex" ? std::string("$CODEX_HOME/skills") : std::string("~/.gemini/config/skills"), d });
	}
	return out;
}

std::vector<std::string> default_skill_targets(const std::vector<SkillTarget>& targets, const std::string& default_engine) {
	const auto has = [&](const std::string& id) {
		return std::any_of(targets.begin(), targets.end(), [&](const SkillTarget& t) { return t.id == id; });
	};
	if (default_engine == "claude" || default_engine.empty()) {
		if (has("claude-project")) return { "claude-project" };
		if (has("editor")) return { "editor" };
		if (has("claude-user")) return { "claude-user" };
	} else {
		for (const SkillTarget& t : targets)
			if (t.engine == default_engine) return { t.id };
	}
	if (!targets.empty()) return { targets.front().id };
	return {};
}

// ---------------------------------------------------------------- Odin's skills published

namespace {

constexpr uintmax_t kMaxSkillFile = 512u * 1024u;
constexpr size_t kMaxSkillFiles = 64;

bool read_text(const fs::path& file, std::string& out) {
	std::ifstream in(file, std::ios::binary);
	if (!in) return false;
	std::ostringstream ss;
	ss << in.rdbuf();
	out = ss.str();
	return true;
}

bool write_text(const fs::path& file, const std::string& text) {
	std::error_code ec;
	fs::create_directories(file.parent_path(), ec);
	std::ofstream out(file, std::ios::binary | std::ios::trunc);
	if (!out) return false;
	out << text;
	return static_cast<bool>(out);
}

// a skill folder's files: relative path (generic) -> text; regular files only (no links), bounded
std::map<std::string, std::string> folder_files(const fs::path& dir, bool skip_mark) {
	std::map<std::string, std::string> out;
	std::error_code ec;
	for (fs::recursive_directory_iterator it(dir, fs::directory_options::none, ec), end; !ec && it != end; it.increment(ec)) {
		std::error_code e;
		if (it->is_symlink(e)) {
			if (it->is_directory(e)) it.disable_recursion_pending();
			continue;
		}
		if (!it->is_regular_file(e)) continue;
		const std::string rel = fs::relative(it->path(), dir, e).generic_string();
		if (e || rel.empty() || (skip_mark && rel == kOdinSkillMark)) continue;
		if (it->file_size(e) > kMaxSkillFile || out.size() >= kMaxSkillFiles) continue;
		std::string text;
		if (read_text(it->path(), text)) out[rel] = std::move(text);
	}
	return out;
}

bool marked(const fs::path& dir) {
	std::error_code ec;
	return fs::is_regular_file(dir / kOdinSkillMark, ec);
}

// Odin's skills: the folders of `editor_skills` with a SKILL.md
std::vector<fs::path> odin_skills(const fs::path& editor_skills) {
	std::vector<fs::path> out;
	std::error_code ec;
	if (editor_skills.empty() || !fs::is_directory(editor_skills, ec)) return out;
	for (fs::directory_iterator it(editor_skills, ec), end; !ec && it != end; it.increment(ec)) {
		std::error_code e;
		if (it->is_directory(e) && fs::is_regular_file(it->path() / "SKILL.md", e)) out.push_back(it->path());
	}
	std::sort(out.begin(), out.end());
	return out;
}

} // namespace

PublishResult publish_odin_skills(const std::string& engine, const SkillTargetEnv& env) {
	PublishResult r;
	if (engine == "claude") {
		r.error = "Claude Code gets Odin's skills with Odin's plugin";
		return r;
	}
	r.dir = skills_dir(engine, env);
	if (r.dir.empty()) {
		r.error = "this engine keeps no skills folder";
		return r;
	}
	std::error_code ec;
	std::vector<std::string> names;
	for (const fs::path& src : odin_skills(env.editor_skills)) {
		const std::string name = src.filename().string();
		names.push_back(name);
		const fs::path dst = r.dir / name;
		if (fs::exists(dst, ec) && !marked(dst)) { // the user's own skill of that name
			r.skipped.push_back(name);
			continue;
		}
		const auto files = folder_files(src, false);
		if (fs::exists(dst, ec) && folder_files(dst, true) == files) {
			r.kept.push_back(name);
			continue;
		}
		fs::remove_all(dst, ec);
		bool ok = true;
		for (const auto& [rel, text] : files) ok = write_text(dst / fs::path(rel), text) && ok;
		ok = write_text(dst / kOdinSkillMark, "Published by Odin from its own skills (" + src.generic_string() + "): Odin rewrites or removes this folder.\n") && ok;
		if (!ok) {
			r.error = "cannot write " + dst.generic_string();
			return r;
		}
		r.written.push_back(name);
	}
	// what Odin no longer has: its marked copies go
	for (fs::directory_iterator it(r.dir, ec), end; !ec && it != end; it.increment(ec)) {
		const std::string name = it->path().filename().string();
		std::error_code e;
		if (!it->is_directory(e) || !marked(it->path()) || std::find(names.begin(), names.end(), name) != names.end()) continue;
		fs::remove_all(it->path(), e);
		r.removed.push_back(name);
	}
	r.ok = true;
	return r;
}

PublishResult unpublish_odin_skills(const std::string& engine, const SkillTargetEnv& env) {
	PublishResult r;
	r.dir = engine == "claude" ? fs::path() : skills_dir(engine, env);
	if (r.dir.empty()) {
		r.error = engine == "claude" ? "Claude Code gets Odin's skills with Odin's plugin" : "this engine keeps no skills folder";
		return r;
	}
	std::error_code ec;
	for (fs::directory_iterator it(r.dir, ec), end; !ec && it != end; it.increment(ec)) {
		std::error_code e;
		if (!it->is_directory(e) || !marked(it->path())) continue;
		fs::remove_all(it->path(), e);
		r.removed.push_back(it->path().filename().string());
	}
	std::sort(r.removed.begin(), r.removed.end());
	r.ok = true;
	return r;
}

namespace {

SkillTargetEnv running_env() {
	SkillTargetEnv env;
	env.home = files::home();
	env.editor_skills = files::config_dir() / "skills";
	if (const char* c = std::getenv("CODEX_HOME"); c && *c) env.codex_home = c;
	return env;
}

} // namespace

// skills_dir knows exactly the engines whose Setup reads a skills folder (caps().skills): the others get nothing
PublishResult publish_odin_skills(const std::string& engine) { return publish_odin_skills(engine, running_env()); }

PublishResult unpublish_odin_skills(const std::string& engine) { return unpublish_odin_skills(engine, running_env()); }

} // namespace ed::engine
