#include "team/workflow.hpp"

#include "core/json.hpp"

#include <algorithm>
#include <cctype>
#include <cstdint>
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

std::vector<fs::path> entries(const fs::path& dir, bool want_dirs) {
	std::vector<fs::path> out;
	std::error_code error;
	if (!fs::is_directory(dir, error)) return out;
	for (fs::directory_iterator it(dir, error), end; !error && it != end; it.increment(error)) {
		std::error_code ec;
		if (want_dirs ? it->is_directory(ec) : it->is_regular_file(ec)) out.push_back(it->path());
	}
	std::sort(out.begin(), out.end());
	return out;
}

// a long file keeps its start and its end (rules often sit at both)
std::string bounded(std::string text, size_t max) {
	if (text.size() <= max) return text;
	const size_t head = max * 3 / 4, tail = max - head;
	auto clean = [](size_t at, const std::string& s) {
		while (at > 0 && at < s.size() && (static_cast<unsigned char>(s[at]) & 0xC0) == 0x80) --at;
		return at;
	};
	const size_t a = clean(head, text), b = clean(text.size() - tail, text);
	return text.substr(0, a) + std::format("\n[... {} characters left out ...]\n", b - a) + text.substr(b);
}

std::string hex64(std::uint64_t v) { return std::format("{:016x}", v); }

std::uint64_t fnv1a(std::string_view s) {
	std::uint64_t h = 1469598103934665603ull;
	for (unsigned char c : s) {
		h ^= c;
		h *= 1099511628211ull;
	}
	return h;
}

std::string lower(std::string_view s) {
	std::string out(s);
	std::transform(out.begin(), out.end(), out.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
	return out;
}

std::string trim(std::string_view s) {
	while (!s.empty() && std::isspace(static_cast<unsigned char>(s.front()))) s.remove_prefix(1);
	while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back()))) s.remove_suffix(1);
	return std::string(s);
}

// a CLAUDE.md with the files it imports (`@path` on a line of its own), one level
std::string with_imports(const fs::path& file, const fs::path& home, size_t max) {
	std::string text;
	if (!read_file(file, text)) return {};
	std::string out = bounded(text, max);
	std::istringstream in(text);
	int imports = 0;
	for (std::string line; std::getline(in, line) && imports < 8;) {
		const std::string l = trim(line);
		if (l.size() < 2 || l[0] != '@' || l.find(' ') != std::string::npos) continue;
		std::string target = l.substr(1);
		fs::path p = target.starts_with("~/") ? home / target.substr(2) : fs::path(target);
		if (p.is_relative()) p = file.parent_path() / p;
		std::string imported;
		if (!read_file(p, imported)) continue;
		out += std::format("\n\n### imported by it: {}\n{}", target, bounded(imported, max / 3));
		++imports;
	}
	return out;
}

// an agent file: its name, description and model (the frontmatter only)
std::string agent_line(const fs::path& file) {
	std::string text;
	if (!read_file(file, text)) return {};
	const auto t = parse_markdown(text);
	if (!t || t->id.empty()) return {};
	std::string desc = t->description;
	if (desc.size() > 300) desc = desc.substr(0, 300) + "...";
	for (char& c : desc) {
		if (c == '\n') c = ' ';
	}
	return std::format("- {}{}: {}\n", t->id, t->model.empty() ? "" : " (model " + t->model + ")", desc);
}

std::vector<std::string> strings(const Json& j) {
	std::vector<std::string> out;
	if (j.is_array()) {
		for (const Json& v : j.items()) {
			if (v.is_string() && !v.as_string().empty()) out.push_back(v.as_string());
		}
	} else if (j.is_string() && !j.as_string().empty()) {
		out.push_back(j.as_string());
	}
	return out;
}

Json string_array(const std::vector<std::string>& list) {
	Json a = Json::array();
	for (const auto& s : list) a.push(s);
	return a;
}

// the first balanced {...} of `text` (strings with braces inside respected)
std::optional<std::string_view> first_object(std::string_view text) {
	for (size_t start = text.find('{'); start != std::string_view::npos; start = text.find('{', start + 1)) {
		int depth = 0;
		bool in_string = false, escaped = false;
		for (size_t i = start; i < text.size(); ++i) {
			const char c = text[i];
			if (in_string) {
				if (escaped) escaped = false;
				else if (c == '\\') escaped = true;
				else if (c == '"') in_string = false;
				continue;
			}
			if (c == '"') in_string = true;
			else if (c == '{') ++depth;
			else if (c == '}' && --depth == 0) return text.substr(start, i - start + 1);
		}
	}
	return std::nullopt;
}

std::optional<WorkflowProfile> profile_from(const Json& j) {
	if (!j.is_object()) return std::nullopt;
	// a profile has at least one of its keys
	if (!j["has_orchestrator"].is_bool() && !j["orchestrator"].is_string() && !j["stages"].is_array() && !j["summary"].is_string())
		return std::nullopt;
	WorkflowProfile p;
	p.orchestrator = j["orchestrator"].as_string_or("none");
	if (p.orchestrator != "claude-md") p.orchestrator = "none";
	p.has_orchestrator = j["has_orchestrator"].is_bool() ? j["has_orchestrator"].as_bool() : p.orchestrator == "claude-md";
	if (p.has_orchestrator) p.orchestrator = "claude-md";
	p.summary = j["summary"].as_string_or("");
	const Json& git = j["git"];
	p.git.who_commits = git["who_commits"].as_string_or("");
	p.git.rules = strings(git["rules"]);
	for (const Json& s : j["stages"].items()) {
		if (!s.is_object()) continue;
		WorkflowProfile::Stage st;
		st.name = s["name"].as_string_or("");
		if (st.name.empty()) continue;
		st.agents = strings(s["agents"]);
		st.loop_with = s["loop_with"].as_string_or("");
		st.max_rounds = s["max_rounds"].as_int(0);
		st.engine = s["engine"].as_string_or("");
		st.model = s["model"].as_string_or("");
		p.stages.push_back(std::move(st));
	}
	const Json& v = j["status_vocab"];
	p.vocab.ok = strings(v["ok"]);
	p.vocab.warn = strings(v["warn"]);
	p.vocab.error = strings(v["error"]);
	p.human_contact = strings(j["human_contact"]);
	for (const Json& a : j["artifacts"].items()) {
		if (!a.is_object()) continue;
		p.artifacts.push_back({ a["what"].as_string_or(""), a["path_pattern"].as_string_or("") });
	}
	for (const Json& a : j["agents"].items()) {
		if (!a.is_object() || a["name"].as_string().empty()) continue;
		p.agents.push_back({ a["name"].as_string(), a["role"].as_string_or(""), a["model"].as_string_or("") });
	}
	p.source = j["source"].as_string_or("review");
	p.hash = j["hash"].as_string_or("");
	p.approved = j["approved"].as_bool();
	return p;
}

bool contains_word(const std::string& hay, std::string_view word) {
	for (size_t at = hay.find(word); at != std::string::npos; at = hay.find(word, at + 1)) {
		const bool left = at == 0 || !std::isalnum(static_cast<unsigned char>(hay[at - 1]));
		const size_t end = at + word.size();
		const bool right = end >= hay.size() || !(std::isalnum(static_cast<unsigned char>(hay[end])) || hay[end] == '_');
		if (left && right) return true;
	}
	return false;
}

} // namespace

StatusVocab default_vocab() {
	return { { "READY", "APPROVED", "APROVADO", "CONCORDA", "DONE", "PASS", "OK" },
		{ "BLOCKED", "CHANGES_REQUESTED", "DIVERGE", "WARN", "NEEDS_WORK" }, { "ERROR", "REPROVADO", "FAILED", "FAIL" } };
}

SetupText collect_setup(const fs::path& claude_dir, const std::vector<fs::path>& project_roots, const fs::path& home, size_t cap) {
	std::string text;
	const size_t md_cap = cap / 2;
	if (std::string md = with_imports(claude_dir / "CLAUDE.md", home, md_cap); !md.empty())
		text += "## The user's global CLAUDE.md (" + (claude_dir / "CLAUDE.md").generic_string() + ")\n" + md + "\n\n";
	for (const fs::path& root : project_roots) {
		for (const fs::path& f : { root / "CLAUDE.md", root / ".claude" / "CLAUDE.md" }) {
			if (std::string md = with_imports(f, home, md_cap / 2); !md.empty()) text += "## Project CLAUDE.md (" + f.generic_string() + ")\n" + md + "\n\n";
		}
	}
	std::string agents;
	for (const fs::path& f : entries(claude_dir / "agents", false)) {
		if (f.extension() == ".md") agents += agent_line(f);
	}
	for (const fs::path& root : project_roots) {
		for (const fs::path& f : entries(root / ".claude" / "agents", false)) {
			if (f.extension() == ".md") agents += agent_line(f);
		}
	}
	if (!agents.empty()) text += "## Agents\n" + bounded(agents, cap / 6) + "\n";
	std::string skills;
	for (const fs::path& d : entries(claude_dir / "skills", true)) skills += (skills.empty() ? "" : ", ") + d.filename().string();
	if (!skills.empty()) text += "## Skills (names)\n" + bounded(skills, 4000) + "\n\n";
	std::string hooks;
	auto read_hooks = [&](const fs::path& settings) {
		std::string s;
		if (!read_file(settings, s)) return;
		const auto j = Json::parse(s);
		if (!j || !(*j)["hooks"].is_object()) return;
		for (const auto& [event, list] : (*j)["hooks"].members()) {
			for (const Json& entry : list.items()) {
				const std::string matcher = entry["matcher"].as_string_or("*");
				for (const Json& h : entry["hooks"].items()) hooks += std::format("- {} [{}]: {}\n", event, matcher, h["command"].as_string_or(""));
			}
		}
	};
	read_hooks(claude_dir / "settings.json");
	for (const fs::path& root : project_roots) read_hooks(root / ".claude" / "settings.json");
	if (!hooks.empty()) text += "## Hooks (settings.json)\n" + bounded(hooks, 6000) + "\n";
	std::string scripts;
	for (const fs::path& f : entries(claude_dir / "scripts", false)) scripts += (scripts.empty() ? "" : ", ") + f.filename().string();
	if (!scripts.empty()) text += "## Scripts (~/.claude/scripts, names)\n" + bounded(scripts, 3000) + "\n";
	text = bounded(text, cap);
	return { text, hex64(fnv1a(text)) };
}

SetupText collect_parts(const SetupParts& parts, const fs::path& home, size_t cap) {
	std::string text;
	const size_t md_cap = cap / 2;
	for (const auto& [title, file] : parts.instructions) {
		if (text.size() > md_cap) break;
		if (std::string md = with_imports(file, home, md_cap / 2); !md.empty()) text += "## " + title + " (" + file.generic_string() + ")\n" + md + "\n\n";
	}
	std::string agents;
	for (const auto& [name, description] : parts.agents) {
		std::string desc = description;
		if (desc.size() > 300) desc = desc.substr(0, 300) + "...";
		for (char& c : desc) {
			if (c == '\n') c = ' ';
		}
		agents += std::format("- {}: {}\n", name, desc);
	}
	if (!agents.empty()) text += "## Agents\n" + bounded(agents, cap / 6) + "\n";
	auto names = [&](const std::vector<std::string>& list, const char* title) {
		std::string line;
		for (const std::string& n : list) line += (line.empty() ? "" : ", ") + n;
		if (!line.empty()) text += std::string("## ") + title + "\n" + bounded(line, 4000) + "\n\n";
	};
	names(parts.skills, "Skills (names)");
	names(parts.mcp_servers, "MCP servers (names)");
	text = bounded(text, cap);
	return { text, hex64(fnv1a(text)) };
}

std::string setup_source(std::string_view engine_id, std::string_view engine_name, const std::vector<std::string>& instructions) {
	if (engine_id == "claude" || engine_id.empty()) return "CLAUDE.md";
	if (engine_id == "kiro") return "Kiro steering";
	// the files it reads at a project's top ("AGENTS.md"; a folder's files are named by the engine)
	std::string files;
	for (const std::string& f : instructions) {
		if (f.find('/') != std::string::npos || f.find('*') != std::string::npos) continue;
		files += (files.empty() ? "" : " or ") + f;
	}
	if (!files.empty()) return files;
	return std::string(engine_name.empty() ? engine_id : engine_name) + " instructions";
}

std::string review_instructions(std::string_view engine_name, std::string_view source) {
	return std::format("You review a developer's {} setup (their {} files, agents, skills, hooks and scripts, given on stdin) "
		   "and describe the workflow it defines, so an editor can adapt to it. Answer with ONE JSON object and nothing else, no "
		   "prose, no code fence. Keys:\n", engine_name, source) +
		std::string(
		   "{\"has_orchestrator\": bool (true when the main session is told to plan/delegate to subagents and coordinate them),\n"
		   " \"orchestrator\": \"claude-md\" or \"none\",\n"
		   " \"summary\": \"2 to 4 short lines in the language the ") + std::string(source) + std::string(" is written in\",\n"
		   " \"git\": {\"who_commits\": \"who commits and pushes\", \"rules\": [\"short rules: worktrees, no force, exceptions...\"]},\n"
		   " \"stages\": [{\"name\": \"plan\", \"agents\": [\"planner\", \"plan-reviewer\"], \"loop_with\": \"plan-reviewer\", \"max_rounds\": 5}],\n"
		   " \"status_vocab\": {\"ok\": [\"READY\", \"APPROVED\"], \"warn\": [\"BLOCKED\", \"CHANGES_REQUESTED\"], \"error\": [\"ERROR\"]},\n"
		   " \"human_contact\": [\"when the user is called\"],\n"
		   " \"artifacts\": [{\"what\": \"agent reports\", \"path_pattern\": \"~/worktrees/<project>/_painel/<T>-<agent>.md\"}],\n"
		   " \"agents\": [{\"name\": \"planner\", \"role\": \"produces the plan\", \"model\": \"opus\"}]}\n"
		   "Use only what the setup says; leave a list empty when it says nothing about it. Status words exactly as written (upper case).");
}

std::optional<WorkflowProfile> parse_profile(std::string_view text) {
	// `claude -p --output-format json`: {"type":"result","result":"<the answer>",...}
	if (const auto j = Json::parse(text); j && j->is_object()) {
		if ((*j)["result"].is_string()) return parse_profile((*j)["result"].as_string());
		if (auto p = profile_from(*j)) return p;
	}
	// the answer with prose or a ```json fence around it
	std::string_view rest = text;
	while (const auto obj = first_object(rest)) {
		if (const auto j = Json::parse(*obj)) {
			if (auto p = profile_from(*j)) return p;
		}
		rest = rest.substr(static_cast<size_t>(obj->data() - rest.data()) + 1);
	}
	return std::nullopt;
}

std::string profile_json(const WorkflowProfile& p) {
	Json stages = Json::array();
	for (const auto& s : p.stages) {
		Json st = Json::object({ { "name", s.name }, { "agents", string_array(s.agents) } });
		if (!s.loop_with.empty()) st.set("loop_with", s.loop_with);
		if (s.max_rounds > 0) st.set("max_rounds", s.max_rounds);
		if (!s.engine.empty()) st.set("engine", s.engine);
		if (!s.model.empty()) st.set("model", s.model);
		stages.push(std::move(st));
	}
	Json artifacts = Json::array();
	for (const auto& a : p.artifacts) artifacts.push(Json::object({ { "what", a.what }, { "path_pattern", a.path_pattern } }));
	Json agents = Json::array();
	for (const auto& a : p.agents) {
		Json o = Json::object({ { "name", a.name }, { "role", a.role } });
		if (!a.model.empty()) o.set("model", a.model);
		agents.push(std::move(o));
	}
	return Json::object({ { "has_orchestrator", p.has_orchestrator }, { "orchestrator", p.orchestrator }, { "summary", p.summary },
						 { "git", Json::object({ { "who_commits", p.git.who_commits }, { "rules", string_array(p.git.rules) } }) },
						 { "stages", std::move(stages) },
						 { "status_vocab", Json::object({ { "ok", string_array(p.vocab.ok) }, { "warn", string_array(p.vocab.warn) },
											   { "error", string_array(p.vocab.error) } }) },
						 { "human_contact", string_array(p.human_contact) }, { "artifacts", std::move(artifacts) },
						 { "agents", std::move(agents) }, { "source", p.source }, { "hash", p.hash }, { "approved", p.approved } })
		.dump();
}

std::vector<std::string> split_list(std::string_view text, bool commas) {
	std::vector<std::string> out;
	std::string item;
	auto flush = [&] {
		const size_t a = item.find_first_not_of(" \t\r"), b = item.find_last_not_of(" \t\r");
		if (a != std::string::npos) out.push_back(item.substr(a, b - a + 1));
		item.clear();
	};
	for (char c : text) {
		if ((commas && c == ',') || c == '\n') flush();
		else item += c;
	}
	flush();
	return out;
}

std::string join_list(const std::vector<std::string>& items, std::string_view sep) {
	std::string out;
	for (const auto& i : items) out += (out.empty() ? "" : std::string(sep)) + i;
	return out;
}

WorkflowProfile heuristic_profile(std::string_view setup_text, std::string_view source) {
	WorkflowProfile p;
	p.source = "heuristic";
	const std::string low = lower(setup_text);
	const bool orchestrates = low.find("orquestrador") != std::string::npos || low.find("orchestrator") != std::string::npos ||
		low.find("orquestra") != std::string::npos || low.find("orchestrat") != std::string::npos;
	const bool delegates = low.find("subagent") != std::string::npos || low.find("delega") != std::string::npos ||
		low.find("delegate") != std::string::npos || low.find("## agents") != std::string::npos;
	p.has_orchestrator = orchestrates && delegates;
	p.orchestrator = p.has_orchestrator ? "claude-md" : "none";
	// the status words its agents end with: the upper-case words after "STATUS:" / of known verdicts
	const StatusVocab known = default_vocab();
	std::set<std::string> seen;
	const std::string text(setup_text);
	for (size_t at = text.find("STATUS:"); at != std::string::npos; at = text.find("STATUS:", at + 1)) {
		size_t i = at + 7;
		const size_t line_end = text.find('\n', i);
		const std::string_view line(text.data() + i, (line_end == std::string::npos ? text.size() : line_end) - i);
		std::string word;
		for (char c : line) {
			if (std::isupper(static_cast<unsigned char>(c)) || c == '_') word += c;
			else {
				if (word.size() >= 2) seen.insert(word);
				word.clear();
			}
		}
		if (word.size() >= 2) seen.insert(word);
	}
	auto bucket = [&](const std::vector<std::string>& list, std::vector<std::string>& out) {
		for (const auto& w : list) {
			if (seen.count(w) || contains_word(text, w)) out.push_back(w);
		}
	};
	bucket(known.ok, p.vocab.ok);
	bucket(known.warn, p.vocab.warn);
	bucket(known.error, p.vocab.error);
	// "OK" / "PASS" / "FAIL" are too common to be a vocabulary on their own
	std::erase_if(p.vocab.ok, [](const std::string& w) { return w == "OK" || w == "PASS"; });
	std::erase_if(p.vocab.error, [](const std::string& w) { return w == "FAIL"; });
	p.summary = p.has_orchestrator ? std::format("Your {} runs its own orchestrator: the main session plans and delegates to your bots.", source)
								   : std::string("No orchestrator of your own was found: Maestro orchestrates your bots.");
	return p;
}

std::optional<RunOn> stage_override(const WorkflowProfile& p, std::string_view stage, std::string_view agent) {
	auto overrides = [](const WorkflowProfile::Stage& s) { return !s.engine.empty() || !s.model.empty(); };
	if (!stage.empty()) {
		const std::string want = lower(trim(stage));
		for (const auto& s : p.stages) {
			if (lower(trim(s.name)) == want) return overrides(s) ? std::optional<RunOn>(RunOn{ s.engine, s.model }) : std::nullopt;
		}
		return std::nullopt;
	}
	const std::string who = lower(agent);
	const WorkflowProfile::Stage* found = nullptr;
	for (const auto& s : p.stages) {
		if (!overrides(s)) continue;
		const bool lists = std::any_of(s.agents.begin(), s.agents.end(), [&](const std::string& a) { return lower(a) == who; });
		if (!lists) continue;
		if (found) return std::nullopt; // several: the stage must be named
		found = &s;
	}
	if (!found) return std::nullopt;
	return RunOn{ found->engine, found->model };
}

RunOn delegate_run(const RunOn& given, const std::optional<RunOn>& stage, const RunOn& teammate, std::string_view caller_engine,
	std::string_view default_engine) {
	// a bot with no engine of its own runs on the caller's engine, else on the default one
	const std::string fallback(caller_engine.empty() ? default_engine : caller_engine);
	RunOn r;
	r.engine = given.engine;
	if (r.engine.empty() && stage) r.engine = stage->engine;
	if (r.engine.empty()) r.engine = teammate.engine;
	if (r.engine.empty()) r.engine = fallback;
	r.model = given.model;
	if (r.model.empty() && stage) r.model = stage->model;
	// the teammate's model on its own engine: the one it names, else the default one (its models are picked
	// from that engine's list), else the caller's
	const std::string own = !teammate.engine.empty() ? teammate.engine : !default_engine.empty() ? std::string(default_engine) : fallback;
	if (r.model.empty() && r.engine == own) r.model = teammate.model;
	return r;
}

std::string stage_overrides_prompt(const WorkflowProfile& p) {
	std::string lines;
	for (const auto& s : p.stages) {
		if (s.engine.empty() && s.model.empty()) continue;
		lines += std::format("- stage \"{}\"{}: on {}{}\n", s.name, s.agents.empty() ? std::string() : " (" + join_list(s.agents) + ")",
			s.engine.empty() ? std::string("the agent's engine") : s.engine, s.model.empty() ? std::string() : " with model " + s.model);
	}
	if (lines.empty()) return {};
	return "The user set where some stages of their workflow run (the editor's Workflow form). For the work of these stages "
		   "use the editor's `delegate` tool with `stage` set to the stage's name (it applies that engine and model), not your "
		   "native Agent tool:\n" +
		lines;
}

bool adaptive_mode(std::string_view mode, const WorkflowProfile* profile) {
	if (mode == "maestro") return false;
	if (mode == "claude-md") return true;
	return profile && profile->has_orchestrator;
}

std::string adaptive_maestro_prompt(const Teammate& maestro, std::string_view roster, const WorkflowOn& on) {
	const std::string& source = on.source;
	std::string out = std::format("You are {} {}, the face of this session in the user's editor.\n\n", maestro.emoji, maestro.name);
	out += std::format(
		"The user's {0} defines your workflow and is the source of truth: follow it exactly — who commits and pushes, "
		"the stages, the loops and their limits, which agents to use (including the engine's built-in ones when it says so), "
		"what each agent must return, and when to call the user. Do not apply any other orchestration rule from the editor. "
		"Where the {0} is silent, act as the main {1} session normally would.\n",
		source, on.session_name);
	// another engine than the one whose setup it is: the session does not load that setup itself
	if (on.session_engine != on.config_engine)
		out += std::format("{} does not load the user's {} on its own: read it before you start (the user's and the project's files).\n",
			on.session_name, source);
	out += std::format(
		"\nThe editor shows the user what you and the agents do. Its MCP tools (server \"odin\") are there when they "
		"help and the {} does not say otherwise: search / find_files (the workspace's code, in the user's search scope), editor_state, open_file, show_diff, mark_for_review, set_status, "
		"add_place, run_targets / run_logs / run_start / run_stop / run_restart, docker_containers, pipeline_status / job_log, mr_list / mr_detail / mr_threads (read-only), remember; delegate / run_flow to hand work to a bot on another engine or model "
		"(the roster below says which run where).\n"
		"When you create or start working in a git worktree or another repository outside the session folder, call the "
		"editor's add_place with its path (the editor shows it to the user).\n",
		source);
	if (!roster.empty()) out += std::format("\nFor reference, the agents and skills the user has (their {} says how to use them):\n", source) + std::string(roster);
	return out;
}

StatusMark status_of(std::string_view report, const StatusVocab& vocab) {
	const std::string text(report);
	auto kind_of = [&](const std::string& word) {
		auto in = [&](const std::vector<std::string>& list) { return std::find(list.begin(), list.end(), word) != list.end(); };
		const StatusVocab def = default_vocab();
		if (in(vocab.error) || in(def.error)) return StatusKind::Error;
		if (in(vocab.warn) || in(def.warn)) return StatusKind::Warn;
		if (in(vocab.ok) || in(def.ok)) return StatusKind::Ok;
		return StatusKind::None;
	};
	// "STATUS: X" (## STATUS: READY) wins; the last one when there are several
	StatusMark mark;
	for (size_t at = text.find("STATUS:"); at != std::string::npos; at = text.find("STATUS:", at + 1)) {
		size_t i = at + 7;
		while (i < text.size() && (text[i] == ' ' || text[i] == '*' || text[i] == '`')) ++i;
		std::string word;
		while (i < text.size() && (std::isupper(static_cast<unsigned char>(text[i])) || text[i] == '_')) word += text[i++];
		if (const StatusKind k = kind_of(word); k != StatusKind::None) mark = { k, word };
	}
	if (mark.kind != StatusKind::None) return mark;
	// "# BLOCKED" heading
	if (text.find("# BLOCKED") != std::string::npos) return { StatusKind::Warn, "BLOCKED" };
	// a verdict word on a line of its own ("APPROVED", "**CONCORDA**")
	std::istringstream in(text);
	for (std::string line; std::getline(in, line);) {
		std::string w;
		for (char c : line) {
			if (std::isupper(static_cast<unsigned char>(c)) || c == '_') w += c;
			else if (c != ' ' && c != '*' && c != '#' && c != '`' && c != '\r') {
				w.clear();
				break;
			}
		}
		if (w.size() < 4) continue;
		if (const StatusKind k = kind_of(w); k != StatusKind::None) mark = { k, w };
	}
	return mark;
}

} // namespace ed::team
