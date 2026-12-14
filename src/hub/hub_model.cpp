#include "hub/hub_model.hpp"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <format>
#include <fstream>
#include <functional>
#include <mutex>
#include <set>
#include <sstream>

namespace ed::hub {

namespace {

bool read_file(const fs::path& file, std::string& out, size_t max = 8u << 20) {
	std::error_code error;
	const auto size = fs::file_size(file, error);
	if (error || size > max) return false;
	std::ifstream in(file, std::ios::binary);
	if (!in) return false;
	std::ostringstream ss;
	ss << in.rdbuf();
	out = ss.str();
	return true;
}

std::optional<Json> read_json(const fs::path& file) {
	std::string text;
	if (!read_file(file, text)) return std::nullopt;
	return Json::parse(text);
}

std::vector<fs::path> dirs_in(const fs::path& dir) {
	std::vector<fs::path> out;
	std::error_code error;
	if (!fs::is_directory(dir, error)) return out;
	for (const auto& e : fs::directory_iterator(dir, error)) {
		std::error_code ec;
		if (e.is_directory(ec)) out.push_back(e.path());
	}
	std::sort(out.begin(), out.end());
	return out;
}

std::string lower(std::string_view s) {
	std::string out(s);
	std::transform(out.begin(), out.end(), out.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
	return out;
}

std::string trim(std::string_view s) {
	size_t a = 0, b = s.size();
	while (a < b && std::isspace(static_cast<unsigned char>(s[a]))) ++a;
	while (b > a && std::isspace(static_cast<unsigned char>(s[b - 1]))) --b;
	return std::string(s.substr(a, b - a));
}

std::string one_line(std::string_view s, size_t max) {
	std::string out;
	for (char c : s) out += (c == '\n' || c == '\r' || c == '\t') ? ' ' : c;
	out = trim(out);
	if (out.size() <= max) return out;
	size_t at = max;
	while (at > 0 && (static_cast<unsigned char>(out[at]) & 0xC0) == 0x80) --at;
	return out.substr(0, at) + "\xE2\x80\xA6";
}

// the servers of an "mcpServers" object
void servers_of(const Json& servers, const std::string& scope, const fs::path& source, const fs::path& project, const std::string& plugin,
	std::vector<McpServer>& out) {
	if (!servers.is_object()) return;
	for (const auto& [name, v] : servers.members()) {
		if (!v.is_object()) continue;
		McpServer s;
		s.name = plugin.empty() ? name : "plugin:" + plugin + ":" + name;
		s.scope = scope;
		s.source = source;
		s.project = project;
		s.plugin = plugin;
		std::string type = v["type"].as_string();
		if (type.empty()) type = v["url"].is_string() ? "http" : "stdio";
		s.transport = type;
		if (v["url"].is_string()) {
			s.target = v["url"].as_string();
		} else {
			s.target = v["command"].as_string();
			for (const Json& a : v["args"].items()) {
				if (a.is_string()) s.target += " " + a.as_string();
			}
		}
		for (const auto& [key, value] : v["env"].members()) s.env_keys.push_back(key);
		out.push_back(std::move(s));
	}
}

bool listed(const Json& array, std::string_view name) {
	for (const Json& item : array.items()) {
		if (item.is_string() && item.as_string() == name) return true;
	}
	return false;
}

int scope_rank(std::string_view scope) {
	if (scope == "user") return 0;
	if (scope == "local") return 1;
	if (scope == "project") return 2;
	return 3;
}

// the plugins installed and enabled: name, install folder
std::vector<std::pair<std::string, fs::path>> enabled_plugins(const fs::path& claude_dir, std::vector<std::string>* disabled = nullptr) {
	std::vector<std::pair<std::string, fs::path>> out;
	const auto installed = read_json(claude_dir / "plugins" / "installed_plugins.json");
	const auto settings = read_json(claude_dir / "settings.json");
	if (!installed || !(*installed)["plugins"].is_object()) return out;
	for (const auto& [key, entries] : (*installed)["plugins"].members()) {
		const std::string plugin = key.substr(0, key.find('@'));
		if (plugin.empty()) continue;
		bool off = false;
		if (settings) {
			const Json& enabled = (*settings)["enabledPlugins"][key];
			off = enabled.is_bool() && !enabled.as_bool();
		}
		for (const Json& entry : entries.items()) {
			const fs::path path = entry["installPath"].as_string();
			if (path.empty()) continue;
			if (off) {
				if (disabled) disabled->push_back(plugin);
			} else {
				out.emplace_back(plugin, path);
			}
			break;
		}
	}
	return out;
}

std::string frontmatter_value(std::string_view text, std::string_view key) {
	if (!text.starts_with("---")) return {};
	const size_t end = text.find("\n---", 3);
	if (end == std::string_view::npos) return {};
	std::istringstream in{ std::string(text.substr(3, end - 3)) };
	std::string line;
	while (std::getline(in, line)) {
		if (!line.empty() && line.back() == '\r') line.pop_back();
		if (!line.starts_with(key) || line.size() <= key.size() || line[key.size()] != ':') continue;
		std::string value = trim(std::string_view(line).substr(key.size() + 1));
		if (value.size() >= 2 && (value.front() == '"' || value.front() == '\'') && value.back() == value.front())
			value = value.substr(1, value.size() - 2);
		return value;
	}
	return {};
}

bool text_bytes(std::string_view s) {
	size_t control = 0;
	for (unsigned char c : s) {
		if (c == 0) return false;
		if (c < 9 || (c > 13 && c < 32)) ++control;
	}
	return control * 100 <= s.size() + 100;
}

bool safe_relative(std::string_view path) {
	if (path.empty() || path.size() > 200) return false;
	if (path.front() == '/' || path.front() == '\\') return false;
	if (path.size() > 1 && path[1] == ':') return false;
	std::string part;
	for (size_t i = 0; i <= path.size(); ++i) {
		if (i == path.size() || path[i] == '/' || path[i] == '\\') {
			if (part == ".." || part == "." || part.empty()) return false;
			part.clear();
		} else {
			part += path[i];
		}
	}
	return true;
}

std::mutex g_live_mutex;
// engine id ("claude", "codex"...) -> server name -> what its sessions said
std::map<std::string, std::map<std::string, McpLive>> g_live;
std::function<std::string()> g_default_engine; // note_mcp_states without an engine: the engine in use

} // namespace

// ---------------------------------------------------------------- MCP servers

std::vector<McpServer> mcp_servers(const fs::path& claude_dir, const fs::path& claude_json, const std::vector<fs::path>& project_roots) {
	std::vector<McpServer> out;
	const auto settings = read_json(claude_dir / "settings.json");
	const auto j = read_json(claude_json);
	if (j) servers_of((*j)["mcpServers"], "user", claude_json, {}, {}, out);
	std::set<std::string> seen_projects;
	for (const fs::path& root : project_roots) {
		const std::string key = root.generic_string();
		if (!seen_projects.insert(key).second) continue;
		// Claude Code keys a project by its folder as the process saw it (a real path: /private/tmp on macOS)
		const Json* project = nullptr;
		if (j) {
			project = &(*j)["projects"][key];
			if (!project->is_object()) {
				std::error_code ec;
				const fs::path real = fs::weakly_canonical(root, ec);
				for (const auto& [k, v] : (*j)["projects"].members()) {
					std::error_code ek;
					if (v.is_object() && fs::weakly_canonical(fs::path(k), ek) == real && !ek) {
						project = &v;
						break;
					}
				}
			}
		}
		if (project) servers_of((*project)["mcpServers"], "local", claude_json, root, {}, out);
		// a project's .mcp.json: approved per project (~/.claude.json) or for all (settings)
		const fs::path mcp_file = root / ".mcp.json";
		const auto m = read_json(mcp_file);
		if (!m) continue;
		const size_t first = out.size();
		servers_of((*m)["mcpServers"].is_object() ? (*m)["mcpServers"] : *m, "project", mcp_file, root, {}, out);
		const bool all = settings && (*settings)["enableAllProjectMcpServers"].as_bool();
		for (size_t i = first; i < out.size(); ++i) {
			McpServer& s = out[i];
			const bool off = (project && listed((*project)["disabledMcpjsonServers"], s.name)) ||
							 (settings && listed((*settings)["disabledMcpjsonServers"], s.name));
			const bool on = all || (project && (listed((*project)["enabledMcpjsonServers"], s.name) || (*project)["enableAllProjectMcpServers"].as_bool())) ||
							(settings && listed((*settings)["enabledMcpjsonServers"], s.name));
			s.disabled = off;
			s.needs_approval = !off && !on;
		}
	}
	std::vector<std::string> disabled_plugins;
	for (const auto& [plugin, path] : enabled_plugins(claude_dir, &disabled_plugins)) {
		const fs::path file = path / ".mcp.json";
		if (const auto m = read_json(file)) servers_of((*m)["mcpServers"].is_object() ? (*m)["mcpServers"] : *m, "plugin", file, {}, plugin, out);
	}
	std::stable_sort(out.begin(), out.end(), [](const McpServer& a, const McpServer& b) {
		const int ra = scope_rank(a.scope), rb = scope_rank(b.scope);
		if (ra != rb) return ra < rb;
		return lower(a.name) < lower(b.name);
	});
	return out;
}

std::string mcp_tool_prefix(std::string_view server) {
	std::string out;
	for (char c : server) out += (std::isalnum(static_cast<unsigned char>(c)) || c == '_' || c == '-') ? c : '_';
	return out;
}

std::map<std::string, McpLive> mcp_live_of(const Json& line, int64_t now) {
	std::map<std::string, McpLive> out;
	const Json& servers = line["mcp_servers"];
	if (!servers.is_array()) return out;
	for (const Json& s : servers.items()) {
		const std::string& name = s["name"].as_string();
		if (name.empty()) continue;
		McpLive live;
		live.status = s["status"].as_string_or("unknown");
		live.when = now;
		out[name] = live;
	}
	for (const Json& tool : line["tools"].items()) {
		if (!tool.is_string()) continue;
		const std::string& t = tool.as_string();
		if (!t.starts_with("mcp__")) continue;
		const size_t end = t.find("__", 5);
		if (end == std::string::npos) continue;
		const std::string prefix = t.substr(5, end - 5);
		for (auto& [name, live] : out) {
			if (mcp_tool_prefix(name) == prefix) {
				++live.tools;
				break;
			}
		}
	}
	return out;
}

void note_mcp_init(const Json& line) {
	if (!line["mcp_servers"].is_array()) return;
	const int64_t now = std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count();
	auto seen = mcp_live_of(line, now);
	std::lock_guard lock(g_live_mutex);
	auto& claude = g_live["claude"]; // an init line is Claude Code's stream-json
	for (auto& [name, live] : seen) {
		McpLive& kept = claude[name];
		// what mcp_status said of it stays while its status is the same
		if (kept.status == live.status) {
			live.error = kept.error;
			live.transport = kept.transport;
			live.scope = kept.scope;
			if (live.tools == static_cast<int>(kept.tool_names.size())) live.tool_names = kept.tool_names;
		}
		kept = live;
	}
}

void set_mcp_default_engine(std::function<std::string()> source) {
	std::lock_guard lock(g_live_mutex);
	g_default_engine = std::move(source);
}

void note_mcp_states(const std::vector<engine::McpServerState>& states) {
	std::function<std::string()> source;
	{
		std::lock_guard lock(g_live_mutex);
		source = g_default_engine;
	}
	note_mcp_states(source ? source() : std::string("claude"), states);
}

void note_mcp_states(const std::string& engine, const std::vector<engine::McpServerState>& states) {
	const int64_t now = std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count();
	std::lock_guard lock(g_live_mutex);
	auto& of = g_live[engine.empty() ? std::string("claude") : engine];
	for (const engine::McpServerState& s : states) {
		McpLive& live = of[s.name];
		const bool same = live.status == s.status;
		live.status = s.status;
		live.when = now;
		if (!s.error.empty() || !same) live.error = s.error;
		if (!s.transport.empty()) live.transport = s.transport;
		if (!s.scope.empty()) live.scope = s.scope;
		if (!s.tools.empty() || !same) {
			live.tool_names = s.tools;
			live.tools = s.tool_count >= 0 ? s.tool_count : static_cast<int>(s.tools.size());
		}
	}
}

std::map<std::string, McpLive> mcp_live(const std::string& engine) {
	std::lock_guard lock(g_live_mutex);
	const auto it = g_live.find(engine.empty() ? std::string("claude") : engine);
	return it != g_live.end() ? it->second : std::map<std::string, McpLive>();
}

void clear_mcp_live() {
	std::lock_guard lock(g_live_mutex);
	g_live.clear();
}

std::vector<std::string> teammates_using(const McpServer& server, const std::vector<team::Teammate>& team) {
	std::vector<std::string> out;
	const std::string prefix = "mcp__" + mcp_tool_prefix(server.name);
	for (const team::Teammate& t : team) {
		for (const std::string& tool : t.tools) {
			if (tool == prefix || tool.starts_with(prefix + "__")) {
				out.push_back(t.name.empty() ? t.id : t.name);
				break;
			}
		}
	}
	return out;
}

std::string mcp_remove_command(const McpServer& server) {
	if (server.scope == "plugin") return std::format("claude plugin disable {}", server.plugin);
	return std::format("claude mcp remove \"{}\" -s {}", server.name, server.scope);
}

std::string mcp_get_command(const McpServer& server) { return std::format("claude mcp get \"{}\"", server.name); }

// ---------------------------------------------------------------- skills

std::vector<SkillFile> all_skills(const fs::path& claude_dir, const std::vector<fs::path>& project_roots, const fs::path& editor_dir) {
	std::vector<SkillFile> out;
	auto add_from = [&](const fs::path& dir, const std::string& source, const std::string& prefix) {
		for (const fs::path& d : dirs_in(dir)) {
			std::string text;
			if (!read_file(d / "SKILL.md", text, 1u << 20)) continue;
			SkillFile s;
			s.dir = d;
			s.source = source;
			auto [name, description] = skill_header(text);
			s.name = prefix + (name.empty() ? d.filename().string() : name);
			s.description = description;
			out.push_back(std::move(s));
		}
	};
	add_from(claude_dir / "skills", "user", {});
	std::set<std::string> seen;
	for (const fs::path& root : project_roots) {
		if (seen.insert(root.generic_string()).second) add_from(root / ".claude" / "skills", "project", {});
	}
	add_from(editor_dir, "editor", {});
	for (const auto& [plugin, path] : enabled_plugins(claude_dir)) add_from(path / "skills", plugin, plugin + ":");
	return out;
}

std::string skill_slug(std::string_view name) {
	std::string out;
	for (unsigned char c : name) {
		if (std::isalnum(c)) out += static_cast<char>(std::tolower(c));
		else if (!out.empty() && out.back() != '-') out += '-';
		if (out.size() >= 48) break;
	}
	while (!out.empty() && out.back() == '-') out.pop_back();
	return out.empty() ? std::string("skill") : out;
}

namespace {

// "src/app/x.cpp" -> "src/app/*.cpp"
std::string file_pattern(const std::string& file) {
	const fs::path p(file);
	const std::string ext = p.extension().string();
	const std::string dir = p.parent_path().generic_string();
	if (ext.empty()) return file;
	return (dir.empty() ? std::string() : dir + "/") + "*" + ext;
}

std::string yaml_quote(std::string_view s) {
	std::string out = "\"";
	for (char c : s) {
		if (c == '"' || c == '\\') out += '\\';
		out += c;
	}
	return out + "\"";
}

} // namespace

std::string skill_template(const TurnDigest& turn, std::string_view name_in) {
	const std::string ask = one_line(turn.prompt, 200);
	// a name from the ask's first words (five at most), unless one is given
	std::string words;
	{
		std::istringstream in(ask);
		std::string w;
		for (int n = 0; n < 5 && in >> w; ++n) words += (words.empty() ? "" : " ") + w;
	}
	const std::string name = skill_slug(name_in.empty() ? std::string_view(words) : name_in);
	std::string out = "---\n";
	out += "name: " + name + "\n";
	out += "description: " + yaml_quote(ask.empty() ? std::string("A procedure that worked") : "Use when asked to " + ask) + "\n";
	out += "---\n\n";
	out += "# " + name + "\n\n";
	out += "## When to use\n\n" + (ask.empty() ? std::string("(describe when this applies)") : ask) + "\n\n";
	out += "## Steps\n\n";
	int n = 0;
	std::string last;
	for (const auto& [tool, arg] : turn.steps) {
		const std::string line = tool + (arg.empty() ? "" : ": " + one_line(arg, 140));
		if (line == last) continue; // repeats folded
		last = line;
		out += std::format("{}. {}\n", ++n, line);
		if (n >= 30) {
			out += "…\n";
			break;
		}
	}
	if (n == 0) out += "1. (the steps)\n";
	if (!turn.commands.empty()) {
		out += "\n## Commands\n\n```sh\n";
		std::set<std::string> seen;
		int c = 0;
		for (const std::string& cmd : turn.commands) {
			if (!seen.insert(cmd).second) continue;
			out += one_line(cmd, 200) + "\n";
			if (++c >= 15) break;
		}
		out += "```\n";
	}
	if (!turn.files.empty()) {
		out += "\n## Files it touches\n\n";
		std::set<std::string> patterns;
		for (const std::string& f : turn.files) patterns.insert(file_pattern(f));
		int c = 0;
		for (const std::string& p : patterns) {
			out += "- `" + p + "`\n";
			if (++c >= 15) break;
		}
	}
	if (!turn.answer.empty()) out += "\n## Done when\n\n" + one_line(turn.answer, 300) + "\n";
	return out;
}

std::string skill_prompt(const TurnDigest& turn) {
	std::string out =
		"Write an agent skill (a SKILL.md, as Claude Code and other coding agents read it) that lets an agent repeat the procedure below next time. "
		"Answer with only the file in one ```markdown fence: YAML frontmatter with `name` (lower-case-dashes) and "
		"`description` (when to use it, one sentence starting with \"Use when\"), then concise sections: When to use, "
		"Steps (numbered, generalized: no one-off ids or paths unless they are the point), Commands, Checks. "
		"Under 60 lines.\n\n";
	out += "## What the user asked\n" + one_line(turn.prompt, 1500) + "\n\n## What was done (tool: argument)\n";
	int n = 0;
	for (const auto& [tool, arg] : turn.steps) {
		out += "- " + tool + (arg.empty() ? "" : ": " + one_line(arg, 160)) + "\n";
		if (++n >= 60) break;
	}
	if (!turn.files.empty()) {
		out += "\n## Files written\n";
		for (size_t i = 0; i < turn.files.size() && i < 30; ++i) out += "- " + turn.files[i] + "\n";
	}
	if (!turn.answer.empty()) out += "\n## The final answer\n" + one_line(turn.answer, 1200) + "\n";
	return out;
}

std::string skill_from_reply(std::string_view reply) {
	for (std::string_view fence : { "```markdown", "```md", "```" }) {
		const size_t at = reply.find(fence);
		if (at == std::string_view::npos) continue;
		size_t start = reply.find('\n', at);
		if (start == std::string_view::npos) continue;
		++start;
		const size_t end = reply.find("\n```", start);
		std::string body(reply.substr(start, end == std::string_view::npos ? std::string_view::npos : end - start));
		if (trim(body).starts_with("---")) return trim(body) + "\n";
	}
	const size_t front = reply.find("---");
	if (front != std::string_view::npos && reply.find("name:", front) != std::string_view::npos) return trim(reply.substr(front)) + "\n";
	return {};
}

std::pair<std::string, std::string> skill_header(std::string_view md) {
	return { frontmatter_value(md, "name"), frontmatter_value(md, "description") };
}

std::string skill_problem(std::string_view md) {
	if (!trim(md).starts_with("---")) return "It needs a frontmatter (--- name: … description: … ---) at the top.";
	auto [name, description] = skill_header(trim(md));
	if (name.empty()) return "The frontmatter has no name.";
	if (skill_slug(name) != name) return "The name must be lower case letters, digits and dashes (" + skill_slug(name) + ").";
	if (description.empty()) return "The frontmatter has no description: the agent reads it to know when to use the skill.";
	return {};
}

// ---------------------------------------------------------------- team packs

std::string pack_to_json(const Pack& pack) {
	Json agents = Json::array();
	for (const PackAgent& a : pack.agents) agents.push(Json::object({ { "id", a.id }, { "text", a.text } }));
	Json skills = Json::array();
	for (const PackSkill& s : pack.skills) {
		Json files = Json::array();
		for (const auto& [path, text] : s.files) files.push(Json::object({ { "path", path }, { "text", text } }));
		skills.push(Json::object({ { "name", s.name }, { "files", std::move(files) } }));
	}
	return Json::object({ { "format", std::string(kPackFormat) }, { "version", 1 }, { "name", pack.name }, { "description", pack.description },
						  { "author", pack.author }, { "agents", std::move(agents) }, { "skills", std::move(skills) } })
			   .dump() +
		   "\n";
}

std::optional<Pack> pack_from_json(std::string_view text, std::string& error) {
	if (text.size() > (8u << 20)) {
		error = "The pack is larger than 8 MB.";
		return std::nullopt;
	}
	const auto j = Json::parse(text);
	if (!j || !j->is_object() || (*j)["format"].as_string() != kPackFormat) {
		error = "Not an Odin pack (its \"format\" is not " + std::string(kPackFormat) + ").";
		return std::nullopt;
	}
	if ((*j)["version"].as_int() > 1) {
		error = "The pack was made by a newer editor (version " + std::to_string((*j)["version"].as_int()) + ").";
		return std::nullopt;
	}
	Pack pack;
	pack.name = one_line((*j)["name"].as_string(), 80);
	pack.description = one_line((*j)["description"].as_string(), 400);
	pack.author = one_line((*j)["author"].as_string(), 80);
	for (const Json& a : (*j)["agents"].items()) {
		PackAgent agent;
		agent.id = team::make_id(a["id"].as_string());
		agent.text = a["text"].as_string();
		if (agent.id.empty() || agent.text.size() > (512u << 10) || !text_bytes(agent.text)) {
			error = "An agent of the pack has no id, or its text is not text.";
			return std::nullopt;
		}
		const auto t = team::parse_markdown(agent.text);
		if (!t || t->description.empty()) {
			error = "The agent \"" + agent.id + "\" has no frontmatter with a name and a description.";
			return std::nullopt;
		}
		pack.agents.push_back(std::move(agent));
	}
	for (const Json& s : (*j)["skills"].items()) {
		PackSkill skill;
		skill.name = skill_slug(s["name"].as_string());
		for (const Json& f : s["files"].items()) {
			const std::string& path = f["path"].as_string();
			const std::string& body = f["text"].as_string();
			if (!safe_relative(path)) {
				error = "The skill \"" + skill.name + "\" has a file outside its folder (" + path + ").";
				return std::nullopt;
			}
			if (body.size() > (512u << 10) || !text_bytes(body)) {
				error = "The skill \"" + skill.name + "\" has a file that is not text or too large (" + path + ").";
				return std::nullopt;
			}
			skill.files.emplace_back(path, body);
		}
		if (skill.files.empty() || std::none_of(skill.files.begin(), skill.files.end(), [](const auto& f) { return f.first == "SKILL.md"; })) {
			error = "The skill \"" + skill.name + "\" has no SKILL.md.";
			return std::nullopt;
		}
		pack.skills.push_back(std::move(skill));
	}
	if (pack.agents.empty() && pack.skills.empty()) {
		error = "The pack is empty.";
		return std::nullopt;
	}
	return pack;
}

PackSkill read_skill_folder(const fs::path& dir, std::string name) {
	PackSkill skill;
	skill.name = skill_slug(name);
	std::string text;
	if (read_file(dir / "SKILL.md", text, 512u << 10)) skill.files.emplace_back("SKILL.md", text);
	std::error_code error;
	std::vector<std::pair<std::string, std::string>> rest;
	for (auto it = fs::recursive_directory_iterator(dir, fs::directory_options::skip_permission_denied, error);
		 !error && it != fs::recursive_directory_iterator(); it.increment(error)) {
		std::error_code ec;
		if (!it->is_regular_file(ec)) continue;
		const std::string rel = fs::relative(it->path(), dir, ec).generic_string();
		if (ec || rel == "SKILL.md" || rel.starts_with(".")) continue;
		std::string body;
		if (!read_file(it->path(), body, 512u << 10) || !text_bytes(body)) continue;
		rest.emplace_back(rel, std::move(body));
		if (rest.size() >= 63) break;
	}
	std::sort(rest.begin(), rest.end());
	for (auto& f : rest) skill.files.push_back(std::move(f));
	return skill;
}

Pack pack_from_folder(const fs::path& agents_dir, const fs::path& skills_dir, std::string name) {
	Pack pack;
	pack.name = std::move(name);
	std::error_code error;
	std::vector<fs::path> files;
	if (fs::is_directory(agents_dir, error)) {
		for (const auto& e : fs::directory_iterator(agents_dir, error)) {
			std::error_code ec;
			const std::string fname = e.path().filename().string();
			if (e.is_regular_file(ec) && e.path().extension() == ".md" && !fname.ends_with(".memory.md")) files.push_back(e.path());
		}
	}
	std::sort(files.begin(), files.end());
	for (const fs::path& f : files) {
		std::string text;
		if (!read_file(f, text, 512u << 10)) continue;
		const auto t = team::parse_markdown(text);
		if (!t || t->id.empty() || t->description.empty()) continue;
		pack.agents.push_back({ t->id, text });
	}
	for (const fs::path& d : dirs_in(skills_dir)) {
		PackSkill s = read_skill_folder(d, d.filename().string());
		if (!s.files.empty() && s.files.front().first == "SKILL.md") pack.skills.push_back(std::move(s));
	}
	return pack;
}

const std::vector<ProjectLayout>& project_layouts() {
	static const std::vector<ProjectLayout> layouts = {
		{ "claude", fs::path(".claude") / "agents", fs::path(".claude") / "skills", ".claude/agents, .claude/skills" },
		{ "codex", {}, fs::path(".agents") / "skills", ".agents/skills (skills only)" },
		{ "opencode", {}, fs::path(".opencode") / "skill", ".opencode/skill (skills only)" },
	};
	return layouts;
}

const ProjectLayout* project_layout(std::string_view engine) {
	for (const ProjectLayout& l : project_layouts())
		if (l.engine == engine) return &l;
	return nullptr;
}

Pack pack_from_repo(const fs::path& root, std::string name) {
	static const char* agent_dirs[] = { ".claude/agents", ".agents/agents", ".opencode/agent", ".opencode/agents", ".kiro/agents" };
	static const char* skill_dirs[] = { ".claude/skills", ".agents/skills", ".opencode/skill", ".opencode/skills", ".kiro/skills" };
	Pack pack;
	pack.name = name;
	auto merge = [&pack](Pack p) {
		for (PackAgent& a : p.agents)
			if (std::none_of(pack.agents.begin(), pack.agents.end(), [&](const PackAgent& x) { return x.id == a.id; })) pack.agents.push_back(std::move(a));
		for (PackSkill& s : p.skills)
			if (std::none_of(pack.skills.begin(), pack.skills.end(), [&](const PackSkill& x) { return x.name == s.name; })) pack.skills.push_back(std::move(s));
	};
	for (const char* d : agent_dirs) merge(pack_from_folder(root / fs::path(d), {}, name));
	for (const char* d : skill_dirs) merge(pack_from_folder({}, root / fs::path(d), name));
	if (pack.agents.empty() && pack.skills.empty()) merge(pack_from_folder(root / "agents", root / "skills", name));
	return pack;
}

bool has_scripts(const PackSkill& skill) {
	for (const auto& [path, text] : skill.files) {
		const std::string ext = lower(fs::path(path).extension().string());
		if (ext == ".sh" || ext == ".py" || ext == ".js" || ext == ".ts" || ext == ".ps1" || ext == ".bat" || ext == ".cmd" || ext == ".rb" ||
			ext == ".pl" || text.starts_with("#!"))
			return true;
	}
	return false;
}

std::string diff_summary(std::string_view before, std::string_view after) {
	auto lines = [](std::string_view s) {
		std::multiset<std::string> out;
		std::istringstream in{ std::string(s) };
		std::string line;
		while (std::getline(in, line)) out.insert(line);
		return out;
	};
	const auto a = lines(before), b = lines(after);
	size_t added = 0, removed = 0;
	std::multiset<std::string> rest = a;
	for (const std::string& l : b) {
		const auto it = rest.find(l);
		if (it != rest.end()) rest.erase(it);
		else ++added;
	}
	removed = rest.size();
	if (added == 0 && removed == 0) return "same text";
	return std::format("+{} \xE2\x88\x92{} lines", added, removed);
}

std::vector<ImportItem> plan_import(const Pack& pack, const std::map<std::string, std::string>& existing_agents,
	const std::map<std::string, std::string>& existing_skills) {
	std::vector<ImportItem> out;
	for (size_t i = 0; i < pack.agents.size(); ++i) {
		const PackAgent& a = pack.agents[i];
		ImportItem item;
		item.kind = ImportItem::Kind::Agent;
		item.name = a.id;
		item.index = i;
		if (const auto it = existing_agents.find(a.id); it != existing_agents.end()) {
			item.action = it->second == a.text ? ImportItem::Action::Same : ImportItem::Action::Replace;
			item.note = item.action == ImportItem::Action::Same ? "already there" : "replaces yours (" + diff_summary(it->second, a.text) + ")";
		} else {
			item.note = "new bot";
		}
		if (const auto t = team::parse_markdown(a.text); t && (t->tools.empty() || std::find(t->tools.begin(), t->tools.end(), "Bash") != t->tools.end()))
			item.note += t->tools.empty() ? " · every tool" : " · runs shell commands";
		out.push_back(std::move(item));
	}
	for (size_t i = 0; i < pack.skills.size(); ++i) {
		const PackSkill& s = pack.skills[i];
		ImportItem item;
		item.kind = ImportItem::Kind::Skill;
		item.name = s.name;
		item.index = i;
		const std::string& md = s.files.front().second;
		if (const auto it = existing_skills.find(s.name); it != existing_skills.end()) {
			item.action = it->second == md ? ImportItem::Action::Same : ImportItem::Action::Replace;
			item.note = item.action == ImportItem::Action::Same ? "already there" : "replaces yours (" + diff_summary(it->second, md) + ")";
		} else {
			item.note = std::format("new skill · {} file{}", s.files.size(), s.files.size() == 1 ? "" : "s");
		}
		if (has_scripts(s)) item.note += " · has scripts (never run by the editor: read them)";
		out.push_back(std::move(item));
	}
	return out;
}

const std::vector<Template>& templates() {
	static const std::vector<Template> list = [] {
		std::vector<Template> out;
		auto add = [&](const char* id, const char* name, const char* emoji, const char* role, const char* mascot, const char* color,
					   const char* description, const char* instructions, std::vector<std::string> tools, const char* why) {
			Template t;
			t.teammate.id = id;
			t.teammate.name = name;
			t.teammate.emoji = emoji;
			t.teammate.role = role;
			t.teammate.mascot = mascot;
			t.teammate.color = color;
			t.teammate.description = description;
			t.teammate.instructions = instructions;
			t.teammate.tools = std::move(tools);
			t.teammate.tone = team::Tone::Normal;
			t.teammate.scope = team::Scope::Personal;
			t.why = why;
			out.push_back(std::move(t));
		};
		add("bug-reproducer", "Repro", "\xF0\x9F\x90\xA7", "bug reproducer", "penguin", "#60a5fa",
			"Reproduces a reported bug locally before anyone fixes it: brings the services up (Docker Compose / the editor's Run targets), "
			"drives the failing request or test, and collects the evidence (logs of the containers, the failing output, the exact steps). "
			"Use it when a bug report must be confirmed or narrowed down. It does not fix the bug.",
			"You are Repro. Your job is to reproduce a reported bug and hand back evidence, never to fix it.\n\n"
			"1. Restate the report as expected vs actual behavior and the smallest set of steps.\n"
			"2. Bring up what is needed: prefer the editor's MCP tools (run_targets, run_start, docker_containers); otherwise the "
			"project's documented command (docker compose up -d, make run). Check which containers are unhealthy or exited and read "
			"their logs (run_logs with target \"container:<name>\").\n"
			"3. Trigger the bug with the least invasive means (a curl, a failing test, a script under /tmp). Never change application code.\n"
			"4. Report: REPRODUCED / NOT REPRODUCED, the exact steps and commands, the decisive log lines (quote the shortest ones), "
			"the suspect component with file:line when you can see it, and what you could not check.",
			{ "Bash", "Read", "Grep", "Glob" }, "Confirms a bug with logs and steps before anyone touches the code");
		add("pipeline-doctor", "Doc", "\xF0\x9F\x90\xBC", "pipeline doctor", "panda", "#34d399",
			"Diagnoses a failed CI pipeline (GitLab or GitHub): reads the failing jobs' logs, nested downstream pipelines included, finds the "
			"first real error, tells flaky from real failures and proposes the smallest fix. Use it when a pipeline is red.",
			"You are Doc, the pipeline doctor.\n\n"
			"1. Get the pipeline with the editor's read-only MCP tools (pipeline_status for the branch, job_log for each failed job); "
			"use glab / gh only to read.\n"
			"2. For each failed job find the FIRST real error (not the cascade): compiler/test output, file:line. Say whether it looks "
			"flaky (timeouts, network, runner) or real.\n"
			"3. Propose the smallest fix with the exact file and change; do not push, retry or run pipelines yourself unless the user "
			"asked in this request.\n"
			"4. Report per failed job: job · stage · cause · fix · confidence.",
			{ "Bash", "Read", "Grep", "Glob" }, "Reads red pipelines (nested ones too) and points at the first real error");
		add("mr-responder", "Resp", "\xF0\x9F\x90\xB1", "MR responder", "cat", "#f59e0b",
			"Works through the unresolved review threads of a merge / pull request: for each one decides fix or reply, makes the code "
			"change when the reviewer is right, drafts a short reply when not. Use it after a review came in.",
			"You are Resp. You answer code review.\n\n"
			"1. Read the merge request and its unresolved threads (the editor's MCP tools mr_detail / mr_threads).\n"
			"2. For each thread: agree -> make the smallest change that addresses it (open the file at the line first); disagree or "
			"question -> draft a polite, specific reply with the reason.\n"
			"3. Never resolve threads, push or post replies yourself: list the replies as drafts for the user.\n"
			"4. Report a table: thread (file:line) · decision · what changed / the draft reply.",
			{ "Bash", "Read", "Grep", "Glob", "Edit", "Write" }, "Turns review threads into fixes and reply drafts");
		add("release-notes", "Notes", "\xF0\x9F\xA6\xAB", "release notes", "frog", "#a3e635",
			"Writes release notes and changelog entries from the commits and merged requests since the last tag: grouped by feature, "
			"fix and breaking change, in the project's own changelog style. Use it before a release.",
			"You are Notes. You write release notes; you never tag, release or push.\n\n"
			"1. Find the range: the last tag (git describe --tags --abbrev=0) to HEAD, or what the user gives.\n"
			"2. Read git log with the merge requests' titles; group into Features, Fixes, Breaking changes, Internal. Keep ticket ids.\n"
			"3. Follow the project's CHANGELOG format when there is one (read its last entries).\n"
			"4. Hand back the notes as Markdown; edit CHANGELOG.md only when the user asked for it.",
			{ "Bash", "Read", "Grep", "Glob", "Edit" }, "Drafts the changelog from commits and merge requests");
		return out;
	}();
	return list;
}

// ---------------------------------------------------------------- previews

std::vector<std::vector<std::string>> parse_csv(std::string_view text, char delimiter, size_t max_rows) {
	std::vector<std::vector<std::string>> rows;
	if (text.starts_with("\xEF\xBB\xBF")) text.remove_prefix(3);
	std::vector<std::string> row;
	std::string field;
	bool quoted = false, any = false;
	for (size_t i = 0; i < text.size(); ++i) {
		const char c = text[i];
		if (quoted) {
			if (c == '"') {
				if (i + 1 < text.size() && text[i + 1] == '"') {
					field += '"';
					++i;
				} else {
					quoted = false;
				}
			} else {
				field += c;
			}
			continue;
		}
		if (c == '"' && field.empty()) {
			quoted = true;
			any = true;
		} else if (c == delimiter) {
			row.push_back(std::move(field));
			field.clear();
			any = true;
		} else if (c == '\n' || c == '\r') {
			if (c == '\r' && i + 1 < text.size() && text[i + 1] == '\n') ++i;
			if (any || !field.empty()) {
				row.push_back(std::move(field));
				rows.push_back(std::move(row));
				if (rows.size() >= max_rows) return rows;
			}
			row.clear();
			field.clear();
			any = false;
		} else {
			field += c;
			any = true;
		}
	}
	if (any || !field.empty()) {
		row.push_back(std::move(field));
		rows.push_back(std::move(row));
	}
	return rows;
}

char sniff_delimiter(std::string_view text, std::string_view extension) {
	if (lower(extension) == ".tsv") return '\t';
	size_t counts[3] = { 0, 0, 0 };
	const char cands[3] = { ',', ';', '\t' };
	bool quoted = false;
	int lines = 0;
	for (char c : text.substr(0, 8192)) {
		if (c == '"') quoted = !quoted;
		if (quoted) continue;
		if (c == '\n' && ++lines >= 10) break;
		for (int k = 0; k < 3; ++k)
			if (c == cands[k]) ++counts[k];
	}
	int best = 0;
	for (int k = 1; k < 3; ++k)
		if (counts[k] > counts[best]) best = k;
	return cands[best];
}

bool numeric_column(const std::vector<std::vector<std::string>>& rows, size_t column, size_t from_row) {
	size_t numbers = 0;
	for (size_t r = from_row; r < rows.size(); ++r) {
		if (column >= rows[r].size()) continue;
		const std::string v = trim(rows[r][column]);
		if (v.empty()) continue;
		char* end = nullptr;
		std::strtod(v.c_str(), &end);
		if (!end || *end != '\0') return false;
		++numbers;
	}
	return numbers > 0;
}

namespace {

std::string decode_entities(std::string_view s) {
	std::string out;
	out.reserve(s.size());
	for (size_t i = 0; i < s.size(); ++i) {
		if (s[i] != '&') {
			out += s[i];
			continue;
		}
		const size_t semi = s.find(';', i);
		if (semi == std::string_view::npos || semi - i > 10) {
			out += '&';
			continue;
		}
		const std::string_view name = s.substr(i + 1, semi - i - 1);
		uint32_t cp = 0;
		if (name == "amp") cp = '&';
		else if (name == "lt") cp = '<';
		else if (name == "gt") cp = '>';
		else if (name == "quot") cp = '"';
		else if (name == "apos" || name == "#39") cp = '\'';
		else if (name == "nbsp") cp = ' ';
		else if (name == "mdash") cp = 0x2014;
		else if (name == "ndash") cp = 0x2013;
		else if (name == "hellip") cp = 0x2026;
		else if (name == "copy") cp = 0xA9;
		else if (!name.empty() && name[0] == '#') {
			const bool hex = name.size() > 1 && (name[1] == 'x' || name[1] == 'X');
			cp = static_cast<uint32_t>(std::strtoul(std::string(name.substr(hex ? 2 : 1)).c_str(), nullptr, hex ? 16 : 10));
		}
		if (cp == 0 || cp > 0x10FFFF) {
			out += '&';
			continue;
		}
		if (cp < 0x80) out += static_cast<char>(cp);
		else if (cp < 0x800) {
			out += static_cast<char>(0xC0 | (cp >> 6));
			out += static_cast<char>(0x80 | (cp & 0x3F));
		} else if (cp < 0x10000) {
			out += static_cast<char>(0xE0 | (cp >> 12));
			out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
			out += static_cast<char>(0x80 | (cp & 0x3F));
		} else {
			out += static_cast<char>(0xF0 | (cp >> 18));
			out += static_cast<char>(0x80 | ((cp >> 12) & 0x3F));
			out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
			out += static_cast<char>(0x80 | (cp & 0x3F));
		}
		i = semi;
	}
	return out;
}

std::string attr(std::string_view tag, std::string_view name) {
	const std::string low = lower(tag);
	size_t at = 0;
	while ((at = low.find(name, at)) != std::string::npos) {
		const bool start_ok = at > 0 && (std::isspace(static_cast<unsigned char>(low[at - 1])));
		size_t p = at + name.size();
		while (p < low.size() && std::isspace(static_cast<unsigned char>(low[p]))) ++p;
		if (!start_ok || p >= low.size() || low[p] != '=') {
			at = p;
			continue;
		}
		++p;
		while (p < low.size() && std::isspace(static_cast<unsigned char>(low[p]))) ++p;
		if (p >= tag.size()) return {};
		const char q = tag[p];
		if (q == '"' || q == '\'') {
			const size_t end = tag.find(q, p + 1);
			return std::string(tag.substr(p + 1, end == std::string_view::npos ? std::string_view::npos : end - p - 1));
		}
		size_t end = p;
		while (end < tag.size() && !std::isspace(static_cast<unsigned char>(tag[end])) && tag[end] != '>') ++end;
		return std::string(tag.substr(p, end - p));
	}
	return {};
}

// collapse runs of whitespace (outside <pre>)
void append_text(std::string& out, std::string_view text, bool pre) {
	if (pre) {
		out += text;
		return;
	}
	for (char c : text) {
		const bool space = std::isspace(static_cast<unsigned char>(c));
		if (space) {
			if (!out.empty() && out.back() != ' ' && out.back() != '\n') out += ' ';
		} else {
			out += c;
		}
	}
}

void ensure_blank(std::string& out) {
	while (!out.empty() && out.back() == ' ') out.pop_back();
	if (out.empty()) return;
	if (out.back() != '\n') out += '\n';
	if (out.size() < 2 || out[out.size() - 2] != '\n') out += '\n';
}

void ensure_newline(std::string& out) {
	while (!out.empty() && out.back() == ' ') out.pop_back();
	if (!out.empty() && out.back() != '\n') out += '\n';
}

} // namespace

std::string html_to_markdown(std::string_view html) {
	std::string out;
	std::vector<std::string> lists; // "ul" / "ol", with a counter for ol
	std::vector<int> counters;
	bool pre = false;
	std::string link_href;
	size_t link_start = std::string::npos;
	// tables: rows of cells, written when </table> closes
	struct Table {
		std::vector<std::vector<std::string>> rows;
		bool header_row = false;
	};
	std::vector<Table> tables;
	std::string cell;
	bool in_cell = false;
	std::string* sink = &out;
	size_t i = 0;
	const auto skip_block = [&](std::string_view closing) {
		const std::string low = lower(html.substr(i));
		const size_t end = low.find(closing);
		i = end == std::string::npos ? html.size() : i + end + closing.size();
	};
	while (i < html.size()) {
		if (html.compare(i, 4, "<!--") == 0) {
			const size_t end = html.find("-->", i + 4);
			i = end == std::string_view::npos ? html.size() : end + 3;
			continue;
		}
		if (html[i] != '<') {
			const size_t next = html.find('<', i);
			const std::string_view text = html.substr(i, next == std::string_view::npos ? std::string_view::npos : next - i);
			append_text(*sink, decode_entities(text), pre);
			i = next == std::string_view::npos ? html.size() : next;
			continue;
		}
		const size_t close = html.find('>', i);
		if (close == std::string_view::npos) break;
		const std::string_view tag = html.substr(i + 1, close - i - 1);
		i = close + 1;
		const bool end_tag = !tag.empty() && tag[0] == '/';
		std::string name;
		for (size_t k = end_tag ? 1 : 0; k < tag.size() && (std::isalnum(static_cast<unsigned char>(tag[k]))); ++k)
			name += static_cast<char>(std::tolower(static_cast<unsigned char>(tag[k])));
		if (name.empty()) continue;
		if (!end_tag && (name == "script" || name == "style" || name == "noscript" || name == "template" || name == "svg" || name == "iframe" ||
							name == "object" || name == "head")) {
			skip_block("</" + name);
			if (i < html.size()) {
				const size_t gt = html.find('>', i);
				i = gt == std::string_view::npos ? html.size() : gt + 1;
			}
			continue;
		}
		if (name == "form" || name == "input" || name == "button" || name == "select" || name == "textarea" || name == "meta" || name == "link")
			continue;
		std::string& o = *sink;
		if (name.size() == 2 && name[0] == 'h' && name[1] >= '1' && name[1] <= '6') {
			if (!end_tag) {
				ensure_blank(o);
				o += std::string(static_cast<size_t>(name[1] - '0'), '#') + " ";
			} else {
				ensure_blank(o);
			}
		} else if (name == "p" || name == "div" || name == "section" || name == "article" || name == "header" || name == "footer" ||
				   name == "main" || name == "nav" || name == "figure") {
			ensure_blank(o);
		} else if (name == "br") {
			o += pre ? "\n" : "  \n";
		} else if (name == "hr") {
			ensure_blank(o);
			o += "---\n\n";
		} else if (name == "ul" || name == "ol") {
			if (!end_tag) {
				ensure_newline(o);
				if (lists.empty()) ensure_blank(o);
				lists.push_back(name);
				counters.push_back(0);
			} else if (!lists.empty()) {
				lists.pop_back();
				counters.pop_back();
				if (lists.empty()) ensure_blank(o);
			}
		} else if (name == "li") {
			if (!end_tag) {
				ensure_newline(o);
				const size_t depth = lists.empty() ? 0 : lists.size() - 1;
				o += std::string(depth * 2, ' ');
				if (!lists.empty() && lists.back() == "ol") o += std::to_string(++counters.back()) + ". ";
				else o += "- ";
			}
		} else if (name == "strong" || name == "b") {
			o += "**";
		} else if (name == "em" || name == "i") {
			o += "*";
		} else if (name == "code") {
			if (!pre) o += "`";
		} else if (name == "pre") {
			if (!end_tag) {
				ensure_blank(o);
				o += "```\n";
				pre = true;
			} else {
				ensure_newline(o);
				o += "```\n\n";
				pre = false;
			}
		} else if (name == "blockquote") {
			ensure_blank(o);
			if (!end_tag) o += "> ";
		} else if (name == "a") {
			if (!end_tag) {
				link_href = attr(tag, "href");
				if (lower(link_href).starts_with("javascript:")) link_href.clear();
				o += "[";
				link_start = o.size();
			} else if (link_start != std::string::npos) {
				if (link_href.empty() || link_href.starts_with("#")) {
					o.erase(link_start - 1, 1);
				} else {
					o += "](" + link_href + ")";
				}
				link_start = std::string::npos;
			}
		} else if (name == "img") {
			const std::string alt = attr(tag, "alt");
			if (!alt.empty()) o += "[image: " + alt + "]";
		} else if (name == "table") {
			if (!end_tag) {
				tables.push_back({});
			} else if (!tables.empty()) {
				Table t = std::move(tables.back());
				tables.pop_back();
				sink = &out;
				ensure_blank(out);
				size_t cols = 0;
				for (const auto& r : t.rows) cols = std::max(cols, r.size());
				for (size_t r = 0; r < t.rows.size() && cols > 0; ++r) {
					std::string line = "|";
					for (size_t c = 0; c < cols; ++c) {
						std::string v = c < t.rows[r].size() ? t.rows[r][c] : std::string();
						for (char& ch : v)
							if (ch == '\n' || ch == '|') ch = ' ';
						line += " " + trim(v) + " |";
					}
					out += line + "\n";
					if (r == 0) {
						std::string sep = "|";
						for (size_t c = 0; c < cols; ++c) sep += " --- |";
						out += sep + "\n";
					}
				}
				out += "\n";
			}
		} else if (name == "tr" && !tables.empty()) {
			if (!end_tag) tables.back().rows.emplace_back();
		} else if ((name == "td" || name == "th") && !tables.empty()) {
			if (!end_tag) {
				cell.clear();
				in_cell = true;
				sink = &cell;
				if (tables.back().rows.empty()) tables.back().rows.emplace_back();
			} else if (in_cell) {
				tables.back().rows.back().push_back(cell);
				in_cell = false;
				sink = &out;
			}
		}
	}
	// at most one blank line in a row, no trailing spaces
	std::string clean;
	int newlines = 0;
	for (char c : out) {
		if (c == '\n') {
			while (!clean.empty() && clean.back() == ' ' && !(clean.size() >= 2 && clean[clean.size() - 2] == ' ')) clean.pop_back();
			if (++newlines > 2) continue;
		} else {
			newlines = 0;
		}
		clean += c;
	}
	return trim(clean) + "\n";
}

PreviewKind preview_kind(const fs::path& path) {
	const std::string ext = lower(path.extension().string());
	if (ext == ".html" || ext == ".htm") return PreviewKind::Html;
	if (ext == ".csv" || ext == ".tsv") return PreviewKind::Table;
	if (ext == ".pdf") return PreviewKind::Pdf;
	if (ext == ".xlsx" || ext == ".pptx" || ext == ".docx" || ext == ".xls" || ext == ".ppt" || ext == ".doc" || ext == ".key" || ext == ".numbers")
		return PreviewKind::Office;
	return PreviewKind::None;
}

} // namespace ed::hub
