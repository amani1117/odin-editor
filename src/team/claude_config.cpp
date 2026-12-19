#include "team/claude_config.hpp"

#include "core/json.hpp"

#include <algorithm>
#include <cstdlib>
#include <format>
#include <fstream>
#include <set>
#include <sstream>

namespace ed::team {

namespace {

bool read_file(const fs::path& file, std::string& out) {
	std::ifstream in(file, std::ios::binary);
	if (!in) return false;
	std::ostringstream ss;
	ss << in.rdbuf();
	out = ss.str();
	return true;
}

std::vector<fs::path> files_in(const fs::path& dir, std::string_view ext) {
	std::vector<fs::path> out;
	std::error_code error;
	if (!fs::is_directory(dir, error)) return out;
	for (fs::directory_iterator it(dir, error), end; !error && it != end; it.increment(error)) {
		std::error_code ec;
		if (!it->is_regular_file(ec)) continue;
		const std::string name = it->path().filename().string();
		if (it->path().extension() == ext && !name.ends_with(".memory.md")) out.push_back(it->path());
	}
	std::sort(out.begin(), out.end());
	return out;
}

std::vector<fs::path> dirs_in(const fs::path& dir) {
	std::vector<fs::path> out;
	std::error_code error;
	if (!fs::is_directory(dir, error)) return out;
	for (fs::directory_iterator it(dir, error), end; !error && it != end; it.increment(error)) {
		std::error_code ec;
		if (it->is_directory(ec)) out.push_back(it->path());
	}
	std::sort(out.begin(), out.end());
	return out;
}

std::string cut(std::string text, size_t max) {
	for (char& c : text) {
		if (c == '\n' || c == '\r' || c == '\t') c = ' ';
	}
	if (text.size() <= max) return text;
	size_t at = max;
	while (at > 0 && (static_cast<unsigned char>(text[at]) & 0xC0) == 0x80) --at;
	return text.substr(0, at) + "\xE2\x80\xA6";
}

std::optional<Json> read_json(const fs::path& file) {
	std::string text;
	if (!read_file(file, text)) return std::nullopt;
	return Json::parse(text);
}

// a SKILL.md: its frontmatter's name and description (the folder's name when it has none)
std::optional<Skill> read_skill(const fs::path& dir, const std::string& source) {
	std::string text;
	if (!read_file(dir / "SKILL.md", text)) return std::nullopt;
	Skill s;
	s.source = source;
	s.name = dir.filename().string();
	// the same frontmatter reader as agents: a skill's keys are a subset
	std::string md = text;
	if (const auto t = parse_markdown(md)) {
		if (!t->id.empty()) s.name = t->id;
		s.description = t->description;
	}
	return s;
}

void agents_from(const fs::path& dir, Scope scope, const std::string& plugin, std::vector<Teammate>& out) {
	for (const fs::path& file : files_in(dir, ".md")) {
		std::string text;
		if (!read_file(file, text)) continue;
		auto t = parse_markdown(text);
		if (!t || t->description.empty()) continue; // Claude Code needs both a name and a description
		t->file = file;
		t->scope = scope;
		t->plugin = plugin;
		t->origin = "claude";
		if (!plugin.empty()) t->id = plugin + ":" + t->id;
		if (t->emoji.empty()) t->emoji = "\xE2\x9C\xA8";
		out.push_back(std::move(*t));
	}
}

} // namespace

fs::path claude_dir(const fs::path& home) {
	if (const char* d = std::getenv("CLAUDE_CONFIG_DIR"); d && *d) return fs::path(d);
	return home / ".claude";
}

fs::path claude_json(const fs::path& home) {
	if (const char* d = std::getenv("CLAUDE_CONFIG_DIR"); d && *d) return fs::path(d) / ".claude.json";
	return home / ".claude.json";
}

EngineSetup discover(const fs::path& dir, const fs::path& json_file, const std::vector<fs::path>& project_roots, std::string_view own_plugin) {
	EngineSetup setup;
	std::vector<Teammate> plugin_agents, user_agents, project_agents;
	// the plugins installed and enabled (settings.json enabledPlugins; listed and not disabled)
	std::set<std::string> mcp;
	const auto installed = read_json(dir / "plugins" / "installed_plugins.json");
	const auto settings = read_json(dir / "settings.json");
	if (installed && (*installed)["plugins"].is_object()) {
		for (const auto& [key, entries] : (*installed)["plugins"].members()) {
			const std::string plugin = key.substr(0, key.find('@'));
			// the editor's own (by its full key: another "odin" plugin is not ours), and its name of before the rename
			if (plugin.empty() || key == own_plugin || plugin == "custom-editor-events") continue;
			if (settings) {
				const Json& enabled = (*settings)["enabledPlugins"][key];
				if (enabled.is_bool() && !enabled.as_bool()) continue;
			}
			for (const Json& entry : entries.items()) {
				const fs::path path = entry["installPath"].as_string();
				if (path.empty()) continue;
				agents_from(path / "agents", Scope::Plugin, plugin, plugin_agents);
				for (const fs::path& s : dirs_in(path / "skills")) {
					if (auto skill = read_skill(s, plugin)) {
						skill->name = plugin + ":" + skill->name;
						setup.skills.push_back(std::move(*skill));
					}
				}
				if (const auto m = read_json(path / ".mcp.json")) {
					const Json& servers = (*m)["mcpServers"].is_object() ? (*m)["mcpServers"] : *m;
					for (const auto& [name, v] : servers.members())
						if (v.is_object()) mcp.insert(name + " (" + plugin + ")");
				}
				break; // one install of a plugin
			}
		}
	}
	agents_from(dir / "agents", Scope::User, {}, user_agents);
	for (const fs::path& s : dirs_in(dir / "skills")) {
		if (auto skill = read_skill(s, "user")) setup.skills.push_back(std::move(*skill));
	}
	for (const fs::path& root : project_roots) {
		agents_from(root / ".claude" / "agents", Scope::Project, {}, project_agents);
		for (const fs::path& s : dirs_in(root / ".claude" / "skills")) {
			if (auto skill = read_skill(s, "project")) setup.skills.push_back(std::move(*skill));
		}
		if (const auto m = read_json(root / ".mcp.json"))
			for (const auto& [name, v] : (*m)["mcpServers"].members()) mcp.insert(name);
	}
	// MCP servers of the user and of each project in ~/.claude.json
	if (const auto j = read_json(json_file)) {
		for (const auto& [name, v] : (*j)["mcpServers"].members()) mcp.insert(name);
		const Json& projects = (*j)["projects"];
		for (const fs::path& root : project_roots) {
			const Json& p = projects[root.generic_string()];
			for (const auto& [name, v] : p["mcpServers"].members()) mcp.insert(name);
		}
	}
	// Claude Code's precedence: a project's agent over the user's over a plugin's (same name)
	auto add = [&](std::vector<Teammate>& from) {
		for (Teammate& t : from) {
			const auto same = std::find_if(setup.agents.begin(), setup.agents.end(), [&](const Teammate& o) { return o.id == t.id; });
			if (same != setup.agents.end()) *same = std::move(t);
			else setup.agents.push_back(std::move(t));
		}
	};
	add(plugin_agents);
	add(user_agents);
	add(project_agents);
	setup.mcp_servers.assign(mcp.begin(), mcp.end());
	return setup;
}

Look assign_look(std::string_view id, const std::vector<Look>& taken) {
	static const char* const kColors[] = { "#a78bfa", "#f5b947", "#fb923c", "#f472b6", "#f87171", "#4ade80", "#38bdf8", "#e879f9",
		"#2dd4bf", "#facc15", "#60a5fa", "#fb7185", "#a3e635", "#c084fc", "#fdba74", "#67e8f9" };
	const auto& all = mascots();
	uint64_t h = 1469598103934665603ull; // FNV-1a: the same name, the same face, everywhere
	for (char c : id) h = (h ^ static_cast<unsigned char>(c)) * 1099511628211ull;
	const size_t nm = all.size(), nc = std::size(kColors);
	for (size_t step = 0; step < nm * nc; ++step) {
		const size_t k = static_cast<size_t>(h % (nm * nc)) + step;
		Look look{ all[(k / nc) % nm].id, kColors[k % nc] };
		if (std::none_of(taken.begin(), taken.end(), [&](const Look& t) { return t.mascot == look.mascot && t.color == look.color; })) return look;
	}
	return { all[h % nm].id, kColors[h % nc] };
}

std::string maestro_section(const std::vector<Teammate>& roster, const std::vector<Skill>& skills, const std::vector<std::string>& mcp_servers,
	std::string_view prefix, const std::vector<EngineSkills>& engines, const RosterFor& on) {
	constexpr size_t kAgents = 60, kSkills = 50, kEngineSkills = 30, kDescription = 220;
	const bool claude = on.session_engine == "claude";
	// the session's engine delegates to its own agents natively (the roster's user / project agents are its own
	// when the team reads its configuration)
	const bool native = !claude && on.native_subagents;
	const bool own_agents = native && on.config_engine == on.session_engine;
	// each engine's skills; `skills` are those of the engine whose configuration the team reads
	std::vector<EngineSkills> by_engine = engines;
	if (const auto it = std::find_if(by_engine.begin(), by_engine.end(), [&](const EngineSkills& e) { return e.engine == on.config_engine; }); it != by_engine.end()) {
		if (!skills.empty()) it->skills = skills;
	} else if (!skills.empty()) {
		by_engine.push_back({ on.config_engine, on.config_name, skills });
	}
	// a bot with no engine of its own runs on the session's engine
	auto engine_of = [&](const Teammate& t) { return t.engine.empty() ? on.session_engine : t.engine; };
	std::string out = claude ? "## Your team\nDelegate with the Agent tool, subagent_type = the name in backticks, exactly.\n"
		: own_agents ? std::format("## Your team\nThe user's and the project's agents below are {}'s own: hand work to them with your own subagent tool, "
								   "by the name in backticks. Any other bot: the editor's `delegate` MCP tool, teammate = the name in backticks, exactly.\n",
						 on.session_name)
					 : "## Your team\nDelegate with the editor's `delegate` MCP tool, teammate = the name in backticks, exactly.\n";
	struct Group {
		std::string title;
		std::vector<const Teammate*> list;
	};
	const std::string user_dir = on.user_agents.empty() ? std::format("~/{}/agents", on.config_folder) : on.user_agents;
	const std::string project_dir = on.project_agents.empty() ? std::format("{}/agents", on.config_folder) : on.project_agents;
	Group groups[] = { { std::format("The user's own agents ({})", user_dir), {} }, { std::format("This project's agents ({})", project_dir), {} },
		{ "From the user's plugins", {} }, { "The editor's bots", {} } };
	size_t listed = 0, left = 0;
	for (const Teammate& t : roster) {
		if (t.orchestrator || !t.enabled) continue;
		if (listed >= kAgents) {
			++left;
			continue;
		}
		++listed;
		switch (t.scope) {
		case Scope::User: groups[0].list.push_back(&t); break;
		case Scope::Project: groups[1].list.push_back(&t); break;
		case Scope::Plugin: groups[2].list.push_back(&t); break;
		default: groups[3].list.push_back(&t); break;
		}
	}
	for (const Group& g : groups) {
		if (g.list.empty()) continue;
		out += std::format("\n### {}\n", g.title);
		for (const Teammate* t : g.list) {
			const std::string name = editor_own(*t) ? std::string(prefix) + t->id : t->id;
			std::vector<std::string> meta;
			if (!t->engine.empty()) meta.push_back("engine: " + t->engine);
			if (!t->model.empty()) meta.push_back("model: " + t->model);
			if (!t->skills.empty()) meta.push_back("skills: " + declared_skills_text(*t, skills_of(by_engine, engine_of(*t))));
			std::string runs;
			for (const std::string& m : meta) runs += (runs.empty() ? " [" : ", ") + m;
			if (!runs.empty()) runs += "]";
			out += std::format("- `{}` {}{}{}: {}\n", name, t->emoji.empty() ? "" : t->emoji + " ", t->name, runs, cut(t->description, kDescription));
		}
	}
	if (listed == 0) out += "\n(no bot yet besides you: do the work yourself and offer to draft bots for the recurring parts)\n";
	if (left > 0)
		out += claude ? std::format("\n…and {} more bots (Claude Code lists them all to you as agents).\n", left)
					  : std::format("\n…and {} more bots (team_list lists them all).\n", left);
	// skills by engine: the session's (yours and its bots'), then each other engine an enabled bot runs on
	std::vector<std::string> used;
	for (const Teammate& t : roster) {
		const std::string e = engine_of(t);
		if (t.enabled && !t.orchestrator && e != on.session_engine && std::find(used.begin(), used.end(), e) == used.end()) used.push_back(e);
	}
	auto list = [&](const std::vector<Skill>& of, size_t max) {
		for (size_t i = 0; i < of.size() && i < max; ++i) out += std::format("- {}: {}\n", of[i].name, cut(of[i].description, 160));
		if (of.size() > max) out += std::format("…and {} more.\n", of.size() - max);
	};
	const EngineSkills* mine = skills_of(by_engine, on.session_engine);
	const bool own = mine && !mine->skills.empty();
	const bool others = std::any_of(used.begin(), used.end(), [&](const std::string& e) { return skills_of(by_engine, e) != nullptr; });
	if (own || others) {
		out += "\n## Skills by engine\nSkills are per engine: a bot uses only its own engine's (a skill it declares that its engine lacks is marked \"not on\").\n";
		if (own) {
			const std::string& name = mine->name.empty() ? on.session_name : mine->name;
			out += std::format("\n### {}: you and bots on {}{}\n", name, name, claude ? " (Skill tool)" : "");
			list(mine->skills, kSkills);
		}
		for (const std::string& e : used) {
			const EngineSkills* there = skills_of(by_engine, e);
			if (!there) continue;
			out += std::format("\n### {}: bots on {} can use (not you)\n", there->name, there->name);
			if (there->skills.empty()) out += "(none installed)\n";
			list(there->skills, kEngineSkills);
		}
	}
	if (!mcp_servers.empty()) {
		out += "\n## MCP servers the user has\n";
		std::string names;
		for (const auto& m : mcp_servers) names += (names.empty() ? "" : ", ") + m;
		out += names + "\n";
	}
	out += delegation_section(roster, prefix, on);
	out += "\n## The workspace\nWhen the user narrowed the workspace with Odin's search scope, your instructions have a \"Workspace\" "
		   "section: its in-scope folders (one line each) and the ones out of scope. Use it to plan and delegate: give each bot the folder "
		   "its part lives in (`delegate` with worktree = that folder, or say it in the task) and never send work into an excluded "
		   "folder. To find code, use Odin's `search` (text / regex, file:line results) and `find_files` (file names) MCP tools: they "
		   "search only what is in scope.\n";
	if (claude)
		out += "\nThe user's CLAUDE.md files, permissions and output style are Claude Code's own settings, already in effect: follow them; "
			   "they are not repeated here.\n";
	else if (!on.instructions.empty() && on.instructions != "CLAUDE.md")
		out += std::format("\nThe user's {} files are {}'s own instructions, already in effect: follow them; they are not repeated here.\n",
			on.instructions, on.session_name);
	return out;
}

std::string delegation_section(const std::vector<Teammate>& roster, std::string_view prefix, const RosterFor& on) {
	const bool claude = on.session_engine == "claude";
	const bool native = !claude && on.native_subagents;
	std::vector<const Teammate*> other;
	for (const Teammate& t : roster) {
		if (t.enabled && !t.orchestrator && !t.engine.empty() && t.engine != on.session_engine) other.push_back(&t);
	}
	std::string out = "\n## Delegating across engines (the editor's MCP tools)\n";
	out += claude ? "- Same engine as you (Claude Code): prefer your native Agent tool; it is cheaper and shares your context.\n"
		: native  ? std::format("- One of {}'s own agents: prefer your own subagent tool; it is cheaper and shares your context. Any other bot "
								"with no engine of its own runs on yours ({}): `delegate` it without `engine`.\n",
						on.session_name, on.session_name)
				  : std::format("- A bot with no engine of its own runs on yours ({}): `delegate` it without `engine`.\n", on.session_name);
	out += "- Another engine or model (a bot marked [engine: ...], or the user asks for Codex, Gemini, a model like astra): call "
		   "`delegate` {teammate, task, context?, files?, wait?, engine?, model?}. The bot runs as its own headless session on its "
		   "engine in your folder, the user sees it as that bot's bubble and in the flow graph, and you get its report back "
		   "(files changed, cost, its STATUS line). Give it a self-contained task and a short context (decisions, constraints), "
		   "never your whole transcript; it reads the code itself. wait=false returns an id: delegation_status / delegation_result / "
		   "delegation_cancel.\n"
		   "- Several engines on the same task (two plans, a dual review): delegate to each (wait=false), then compare the reports; or "
		   "`run_flow` a flow the user has (.odin/flows/*.yml; run_flow without a name lists them: feature, compare-plans, dual-review, bugfix).\n"
		   "- Read the STATUS line of each report and act on it as the user's workflow says.\n"
		   "- Talking to a bot (a question, a file to look at) or lining work up for it: `message_agent` {to, text, "
		   "expect_reply?} (its running session gets it, else its queue starts one), `reply` {message_id, text}, `inbox_agent`; "
		   "`queue_task` {to, task, priority?, after?} and `queue_status`. Keep such conversations short: they are limited.\n";
	if (!other.empty()) {
		out += "Bots on other engines:";
		for (size_t i = 0; i < other.size() && i < 20; ++i) {
			const Teammate* t = other[i];
			const std::string name = editor_own(*t) ? std::string(prefix) + t->id : t->id;
			out += std::format(" `{}` ({}{}){}", name, t->engine, t->model.empty() ? "" : ", " + t->model, i + 1 < other.size() && i + 1 < 20 ? ";" : ".");
		}
		out += "\n";
	}
	return out;
}

} // namespace ed::team
