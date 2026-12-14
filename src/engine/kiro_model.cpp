#include "engine/kiro_model.hpp"

#include "core/files.hpp"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <format>
#include <set>

namespace ed::engine::kiro {

namespace {

std::optional<Json> read_json(const fs::path& file) {
	std::string text;
	if (!files::read(file, text)) return std::nullopt;
	auto j = Json::parse(text);
	if (!j || !j->is_object()) return std::nullopt;
	return j;
}

std::vector<fs::path> files_in(const fs::path& dir, std::initializer_list<std::string_view> extensions) {
	std::vector<fs::path> out;
	std::error_code ec;
	if (!fs::is_directory(dir, ec)) return out;
	// increment(ec): an entry that cannot be read ends the listing, never throws
	for (fs::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
		std::error_code fe;
		if (!it->is_regular_file(fe)) continue;
		const std::string ext = it->path().extension().string();
		if (std::find(extensions.begin(), extensions.end(), ext) != extensions.end()) out.push_back(it->path());
	}
	std::sort(out.begin(), out.end());
	return out;
}

std::string trim(std::string_view s) {
	size_t a = 0, b = s.size();
	while (a < b && std::isspace(static_cast<unsigned char>(s[a]))) ++a;
	while (b > a && std::isspace(static_cast<unsigned char>(s[b - 1]))) --b;
	return std::string(s.substr(a, b - a));
}

// a frontmatter value ("inclusion: fileMatch")
std::string front_value(std::string_view text, std::string_view key) {
	if (!text.starts_with("---")) return {};
	const size_t end = text.find("\n---", 3);
	const std::string_view front = text.substr(3, end == std::string_view::npos ? std::string_view::npos : end - 3);
	size_t pos = 0;
	while (pos < front.size()) {
		const size_t nl = front.find('\n', pos);
		const std::string_view line = front.substr(pos, nl == std::string_view::npos ? std::string_view::npos : nl - pos);
		if (line.starts_with(key) && line.size() > key.size() && line[key.size()] == ':') {
			std::string v = trim(line.substr(key.size() + 1));
			if (v.size() >= 2 && (v.front() == '"' || v.front() == '\'') && v.back() == v.front()) v = v.substr(1, v.size() - 2);
			return v;
		}
		if (nl == std::string_view::npos) break;
		pos = nl + 1;
	}
	return {};
}

} // namespace

fs::path kiro_dir(const fs::path& home) {
	if (const char* env = std::getenv("KIRO_HOME"); env && *env) return fs::path(env);
	return home / ".kiro";
}

// ---------------------------------------------------------------------------
//  Agents
// ---------------------------------------------------------------------------

std::optional<team::Teammate> parse_agent(const fs::path& file, std::string_view text) {
	const std::string stem = file.stem().string();
	if (file.extension() == ".md") {
		auto t = team::parse_markdown(text);
		if (!t) return std::nullopt;
		if (t->id.empty()) t->id = stem;
		if (t->name.empty()) t->name = t->id;
		t->file = file;
		return t;
	}
	const auto j = Json::parse(text);
	if (!j || !j->is_object()) return std::nullopt;
	team::Teammate t;
	t.id = (*j)["name"].as_string_or(stem);
	if (t.id.empty()) t.id = stem;
	t.name = t.id;
	t.description = (*j)["description"].as_string();
	const Json& prompt = (*j)["prompt"];
	t.instructions = prompt.is_string() ? prompt.as_string() : std::string();
	t.model = (*j)["model"].as_string();
	for (const Json& tool : (*j)["tools"].items()) {
		if (tool.is_string()) t.tools.push_back(tool.as_string());
	}
	t.file = file;
	return t;
}

std::vector<team::Teammate> agents(const fs::path& dir, const std::vector<fs::path>& project_roots) {
	std::vector<team::Teammate> out;
	std::set<std::string> seen;
	auto scan = [&](const fs::path& folder, team::Scope scope) {
		for (const fs::path& f : files_in(folder, { ".json", ".md" })) {
			if (own_agent_file(f.filename().string())) continue; // the editor's own
			std::string text;
			if (!files::read(f, text)) continue;
			auto t = parse_agent(f, text);
			if (!t || !seen.insert(t->id).second) continue; // a project's agent wins over the user's of that name
			t->scope = scope;
			t->origin = "kiro";
			out.push_back(std::move(*t));
		}
	};
	for (const fs::path& root : project_roots) scan(root / ".kiro" / "agents", team::Scope::Project);
	scan(dir / "agents", team::Scope::User);
	return out;
}

// ---------------------------------------------------------------------------
//  MCP servers, steering
// ---------------------------------------------------------------------------

std::vector<McpEntry> mcp_servers(const fs::path& dir, const std::vector<fs::path>& project_roots) {
	std::vector<McpEntry> out;
	auto read = [&](const fs::path& file, const std::string& scope, const fs::path& project) {
		const auto j = read_json(file);
		if (!j) return;
		for (const auto& [name, s] : (*j)["mcpServers"].members()) {
			McpEntry e;
			e.name = name;
			e.scope = scope;
			e.source = file;
			e.project = project;
			e.disabled = s["disabled"].as_bool();
			if (s["url"].is_string()) {
				e.transport = "http";
				e.target = s["url"].as_string();
			} else {
				e.transport = "stdio";
				e.target = s["command"].as_string();
				for (const Json& a : s["args"].items()) e.target += " " + a.as_string();
			}
			for (const auto& [k, v] : s["env"].members()) e.env_keys.push_back(k);
			out.push_back(std::move(e));
		}
	};
	read(dir / "settings" / "mcp.json", "kiro", {});
	std::set<std::string> seen;
	for (const fs::path& root : project_roots) {
		if (!seen.insert(root.generic_string()).second) continue;
		read(root / ".kiro" / "settings" / "mcp.json", "kiro project", root);
	}
	return out;
}

std::vector<Steering> steering(const fs::path& dir, const std::vector<fs::path>& project_roots) {
	std::vector<Steering> out;
	auto scan = [&](const fs::path& folder, const std::string& scope) {
		for (const fs::path& f : files_in(folder, { ".md" })) {
			std::string text;
			files::read(f, text);
			out.push_back(Steering{ f.stem().string(), scope, f, front_value(text, "inclusion") });
		}
	};
	scan(dir / "steering", "global");
	std::set<std::string> seen;
	for (const fs::path& root : project_roots) {
		if (seen.insert(root.generic_string()).second) scan(root / ".kiro" / "steering", "project");
	}
	return out;
}

// ---------------------------------------------------------------------------
//  Specs
// ---------------------------------------------------------------------------

std::vector<SpecTask> parse_tasks(std::string_view md) {
	std::vector<SpecTask> out;
	size_t pos = 0;
	int line_no = 0;
	while (pos <= md.size()) {
		const size_t nl = md.find('\n', pos);
		std::string_view line = md.substr(pos, nl == std::string_view::npos ? std::string_view::npos : nl - pos);
		++line_no;
		if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
		size_t indent = 0;
		while (indent < line.size() && (line[indent] == ' ' || line[indent] == '\t')) indent += 1;
		const std::string_view rest = line.substr(indent);
		// "- [ ] 1. Do x", "- [x] 2.1 Do y", "* [-] ..." (in progress), "- [ ]* 3. optional"
		if ((rest.starts_with("- [") || rest.starts_with("* [")) && rest.size() >= 5 && rest[4] == ']') {
			SpecTask t;
			const char mark = rest[3];
			t.done = mark == 'x' || mark == 'X';
			t.in_progress = mark == '-';
			std::string_view text = rest.substr(5);
			if (!text.empty() && text.front() == '*') {
				t.optional = true;
				text.remove_prefix(1);
			}
			std::string s = trim(text);
			// a leading number: "1.", "2.1", "3.2."
			size_t n = 0;
			while (n < s.size() && (std::isdigit(static_cast<unsigned char>(s[n])) || s[n] == '.')) ++n;
			if (n > 0 && n < s.size() && s[n] == ' ') {
				t.id = s.substr(0, n);
				while (!t.id.empty() && t.id.back() == '.') t.id.pop_back();
				s = trim(std::string_view(s).substr(n));
			}
			if (t.id.empty()) t.id = std::to_string(out.size() + 1);
			t.text = s;
			t.depth = static_cast<int>(indent / 2);
			t.line = line_no;
			out.push_back(std::move(t));
		} else if (!out.empty() && indent > 0 && !trim(rest).empty()) {
			// the details under the last task
			SpecTask& last = out.back();
			if (!last.details.empty()) last.details += '\n';
			last.details += trim(rest);
		}
		if (nl == std::string_view::npos) break;
		pos = nl + 1;
	}
	return out;
}

std::vector<Spec> specs(const std::vector<fs::path>& project_roots) {
	std::vector<Spec> out;
	std::set<std::string> seen;
	for (const fs::path& root : project_roots) {
		if (!seen.insert(root.generic_string()).second) continue;
		const fs::path base = root / ".kiro" / "specs";
		std::error_code ec;
		if (!fs::is_directory(base, ec)) continue;
		std::vector<fs::path> dirs;
		for (fs::directory_iterator it(base, ec), end; !ec && it != end; it.increment(ec)) {
			std::error_code de;
			if (it->is_directory(de)) dirs.push_back(it->path());
		}
		ec.clear();
		std::sort(dirs.begin(), dirs.end());
		for (const fs::path& d : dirs) {
			Spec s;
			s.name = d.filename().string();
			s.dir = d;
			s.project = root;
			auto has = [&](const char* name) { return fs::is_regular_file(d / name, ec) ? d / name : fs::path(); };
			s.requirements = has("requirements.md");
			if (s.requirements.empty()) s.requirements = has("bugfix.md");
			s.design = has("design.md");
			s.tasks = has("tasks.md");
			if (!s.tasks.empty()) {
				std::string text;
				files::read(s.tasks, text);
				s.task_list = parse_tasks(text);
				for (const SpecTask& t : s.task_list) {
					if (t.optional && !t.done) continue;
					++s.total;
					if (t.done) ++s.done;
				}
			}
			out.push_back(std::move(s));
		}
	}
	return out;
}

std::string task_prompt(const Spec& spec, const SpecTask& task) {
	std::string out = std::format("Implement task {} of the spec \"{}\": {}\n", task.id, spec.name, task.text);
	if (!task.details.empty()) out += "\n" + task.details + "\n";
	out += "\nRead the spec first:";
	auto rel = [&](const fs::path& p) { return files::generic(p.lexically_relative(spec.project)); };
	if (!spec.requirements.empty()) out += "\n- " + rel(spec.requirements);
	if (!spec.design.empty()) out += "\n- " + rel(spec.design);
	if (!spec.tasks.empty()) out += "\n- " + rel(spec.tasks);
	out += "\n\nDo only this task. When it is done, mark it `- [x]` in tasks.md and say what you changed.";
	return out;
}

// ---------------------------------------------------------------------------
//  The editor's teammates as Kiro agents
// ---------------------------------------------------------------------------

std::string agent_file_name(std::string_view id) { return std::format("{}{}.json", kAgentPrefix, id); }
std::string legacy_agent_file_name(std::string_view id) { return std::format("{}{}.json", kLegacyAgentPrefix, id); }

bool own_agent_file(std::string_view name) {
	return name.ends_with(".json") && (name.starts_with(kAgentPrefix) || name.starts_with(kLegacyAgentPrefix));
}

Json agent_json(const team::Teammate& t, std::string_view prompt) {
	Json j = Json::object({ { "name", Json(std::string(kAgentPrefix) + t.id) },
		{ "description", Json(t.description.empty() ? t.name + " (Odin bot)" : t.description) }, { "prompt", Json(prompt) },
		// every tool the user's Kiro has, the workspace's MCP servers too; its permissions stay Kiro's
		{ "tools", Json::array({ "*" }) }, { "includeMcpJson", true } });
	if (!t.emoji.empty() || !t.name.empty()) j.set("welcomeMessage", Json(std::format("{} {} is here.", t.emoji, t.name.empty() ? t.id : t.name)));
	return j;
}

std::string maestro_kiro_section(const std::vector<team::Teammate>& editor_team, const std::vector<team::Teammate>& user_agents) {
	std::string out = "\n\n## Your team in Kiro\n\nHand each part of the work to the agent made for it with Kiro's subagent tool "
					  "(name the agent), then report what each one did. The agents:\n";
	int n = 0;
	auto line = [&](const std::string& name, const std::string& what) {
		if (++n > 40) return;
		std::string d = what.size() > 160 ? what.substr(0, 157) + "..." : what;
		out += std::format("- `{}`: {}\n", name, d);
	};
	for (const team::Teammate& t : editor_team) {
		if (t.orchestrator || !t.enabled) continue;
		line(std::string(kAgentPrefix) + t.id, t.description);
	}
	for (const team::Teammate& t : user_agents) line(t.id, t.description);
	if (n == 0) out += "- (none yet: do the work yourself)\n";
	if (n > 40) out += std::format("- and {} more\n", n - 40);
	return out;
}

} // namespace ed::engine::kiro
