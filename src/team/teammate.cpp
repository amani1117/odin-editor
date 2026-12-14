#include "team/teammate.hpp"

#include "core/json.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <format>
#include <sstream>

namespace ed::team {

namespace {

std::string trim(std::string_view s) {
	size_t a = 0, b = s.size();
	while (a < b && std::isspace(static_cast<unsigned char>(s[a]))) ++a;
	while (b > a && std::isspace(static_cast<unsigned char>(s[b - 1]))) --b;
	return std::string(s.substr(a, b - a));
}

std::string lower(std::string s) {
	std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
	return s;
}

// a frontmatter value: plain, or in quotes
std::string unquote(std::string v) {
	v = trim(v);
	if (v.size() >= 2 && (v.front() == '"' || v.front() == '\'') && v.back() == v.front()) {
		std::string out;
		for (size_t i = 1; i + 1 < v.size(); ++i) {
			if (v[i] == '\\' && i + 2 < v.size()) {
				++i;
				out += v[i] == 'n' ? '\n' : v[i];
			} else {
				out += v[i];
			}
		}
		return out;
	}
	return v;
}

std::string quote(std::string_view v) {
	std::string out = "\"";
	for (char c : v) {
		if (c == '"' || c == '\\') out += '\\';
		if (c == '\n') {
			out += "\\n";
			continue;
		}
		out += c;
	}
	return out + "\"";
}

std::vector<std::string> split_list(std::string_view v) {
	std::string s = trim(v);
	if (!s.empty() && s.front() == '[' && s.back() == ']') s = s.substr(1, s.size() - 2);
	std::vector<std::string> out;
	std::string cur;
	auto flush = [&] {
		std::string t = unquote(cur);
		if (!t.empty()) out.push_back(t);
		cur.clear();
	};
	for (char c : s) {
		if (c == ',') flush();
		else cur += c;
	}
	flush();
	return out;
}

bool truthy(std::string_view v) {
	const std::string s = lower(trim(v));
	return s == "true" || s == "yes" || s == "1";
}

} // namespace

std::string_view tone_key(Tone tone) {
	switch (tone) {
	case Tone::Serious: return "serious";
	case Tone::Normal: return "normal";
	case Tone::Animated: return "animated";
	}
	return "normal";
}

Tone tone_from(std::string_view key) {
	if (key == "serious") return Tone::Serious;
	if (key == "animated") return Tone::Animated;
	return Tone::Normal;
}

std::string tone_instruction(Tone tone) {
	switch (tone) {
	case Tone::Serious: return "Tone: plain and professional. No emoji, no exclamations.";
	case Tone::Normal: return "Tone: friendly and clear. An emoji now and then is fine, never more than one per message.";
	case Tone::Animated:
		return "Tone: friendly and upbeat, like a teammate who enjoys the work. Use emoji to make updates easy to scan "
			   "(✅ done, ⚠️ risk, 🔍 looking, 🛠️ fixing, 🚀 shipped), a few per message, never in code.";
	}
	return {};
}

std::string to_markdown(const Teammate& t, bool editor_keys) {
	std::string out = "---\n";
	out += std::format("name: {}\n", t.id);
	out += std::format("description: {}\n", quote(t.description));
	if (!t.tools.empty()) {
		std::string tools;
		for (const auto& tool : t.tools) tools += (tools.empty() ? "" : ", ") + tool;
		out += std::format("tools: {}\n", tools);
	}
	if (!t.skills.empty()) {
		std::string skills;
		for (const auto& skill : t.skills) skills += (skills.empty() ? "" : ", ") + skill;
		out += std::format("skills: {}\n", skills);
	}
	if (!t.model.empty()) out += std::format("model: {}\n", t.model);
	// the editor's own keys (Claude Code ignores them); not in the user's own agent files
	if (!editor_keys) {
		out += "---\n\n" + t.instructions;
		if (!t.instructions.empty() && t.instructions.back() != '\n') out += '\n';
		return out;
	}
	out += std::format("display-name: {}\n", quote(t.name));
	if (!t.emoji.empty()) out += std::format("emoji: {}\n", quote(t.emoji));
	if (!t.role.empty()) out += std::format("role: {}\n", quote(t.role));
	out += std::format("mascot: {}\n", t.mascot);
	out += std::format("color: {}\n", quote(t.color));
	out += std::format("tone: {}\n", tone_key(t.tone));
	if (!t.engine.empty()) out += std::format("engine: {}\n", t.engine);
	if (!t.persona.empty()) out += std::format("persona: {}\n", quote(t.persona));
	if (!t.enabled) out += "enabled: false\n";
	if (t.orchestrator) out += "orchestrator: true\n";
	out += "---\n\n";
	out += t.instructions;
	if (!t.instructions.empty() && t.instructions.back() != '\n') out += '\n';
	return out;
}

std::optional<Teammate> parse_markdown(std::string_view text) {
	if (text.starts_with("\xEF\xBB\xBF")) text.remove_prefix(3);
	std::string body(text);
	// CRLF files
	std::erase(body, '\r');
	if (!body.starts_with("---\n")) return std::nullopt;
	const size_t end = body.find("\n---", 3);
	if (end == std::string::npos) return std::nullopt;
	Teammate t;
	t.color.clear();
	t.mascot.clear();
	t.tone = Tone::Normal;
	std::istringstream in(body.substr(4, end - 4 + 1));
	std::vector<std::string> lines;
	for (std::string l; std::getline(in, l);) lines.push_back(l);
	for (size_t li = 0; li < lines.size(); ++li) {
		const std::string& line = lines[li];
		const size_t colon = line.find(':');
		if (colon == std::string::npos || line.starts_with(" ") || line.starts_with("\t") || line.starts_with("#")) continue;
		const std::string key = lower(trim(line.substr(0, colon)));
		std::string value = line.substr(colon + 1);
		// YAML block scalars (description: | / >) and values continued on indented lines
		const std::string head = trim(value);
		const bool block = head == "|" || head == ">" || head == "|-" || head == ">-" || head == "|+" || head == ">+";
		if (block || head.empty()) {
			std::string joined;
			while (li + 1 < lines.size() && (lines[li + 1].starts_with(" ") || lines[li + 1].starts_with("\t") || trim(lines[li + 1]).empty())) {
				const std::string part = trim(lines[++li]);
				if (part.starts_with("- ") && (key == "tools" || key == "skills")) {
					joined += (joined.empty() ? "" : ", ") + part.substr(2);
					continue;
				}
				if (part.empty()) {
					if (!joined.empty()) joined += head.starts_with("|") ? "\n" : " ";
					continue;
				}
				joined += (joined.empty() || joined.back() == '\n' ? "" : (head.starts_with("|") ? "\n" : " ")) + part;
			}
			if (block || !joined.empty()) value = joined;
		}
		if (key == "name") t.id = unquote(value);
		else if (key == "description") t.description = unquote(value);
		else if (key == "tools") t.tools = split_list(value);
		else if (key == "skills") t.skills = split_list(value);
		else if (key == "model") t.model = unquote(value);
		else if (key == "display-name") t.name = unquote(value);
		else if (key == "emoji") t.emoji = unquote(value);
		else if (key == "role") t.role = unquote(value);
		else if (key == "mascot") t.mascot = unquote(value);
		else if (key == "color") t.color = unquote(value);
		else if (key == "tone") t.tone = tone_from(unquote(value));
		else if (key == "enabled") t.enabled = truthy(value);
		else if (key == "orchestrator") t.orchestrator = truthy(value);
		else if (key == "engine") t.engine = unquote(value);
		else if (key == "persona") t.persona = unquote(value);
	}
	if (t.id.empty()) return std::nullopt;
	size_t start = body.find('\n', end + 1);
	start = start == std::string::npos ? body.size() : start + 1;
	while (start < body.size() && body[start] == '\n') ++start;
	t.instructions = body.substr(start);
	if (t.name.empty()) {
		t.name = t.id;
		if (!t.name.empty()) t.name[0] = static_cast<char>(std::toupper(static_cast<unsigned char>(t.name[0])));
	}
	// a plain Claude Code agent (no editor keys): a face of its own, picked from its name
	if (t.mascot.empty() || !mascot(t.mascot)) {
		const auto& all = mascots();
		size_t h = 0;
		for (char c : t.id) h = h * 31 + static_cast<unsigned char>(c);
		t.mascot = all[h % all.size()].id;
	}
	if (!parse_hex(t.color)) t.color = mascot(t.mascot)->body;
	return t;
}

std::string full_prompt(const Teammate& t, const fs::path& notes_file, std::string_view notes) {
	std::string out = t.instructions;
	if (!out.empty() && out.back() != '\n') out += '\n';
	out += std::format("\nYou are {} {} ({}). Start every message you write with \"{} {}:\".\n", t.emoji, t.name, t.role, t.emoji, t.name);
	out += tone_instruction(t.tone) + "\n";
	out += "When you choose between options, write the choice on its own line as \"Decision: <what> because <why>\" so the user can find it.\n";
	if (!notes_file.empty()) {
		out += std::format("\nYour notes about this user and their projects are kept in {}. "
						   "Add what you learn that will help next time (a fact, a preference, a command that works) with the "
						   "odin MCP tool `remember` (teammate: \"{}\"), one short line each.\n",
			notes_file.generic_string(), t.id);
		if (!notes.empty()) out += "\n## Your notes\n" + std::string(notes) + (notes.back() == '\n' ? "" : "\n");
	}
	return out;
}

std::vector<Teammate> builtin_team() {
	std::vector<Teammate> team;
	auto add = [&](const char* id, const char* name, const char* emoji, const char* role, const char* mascot_id, const char* color,
				   const char* description, const char* instructions, std::vector<std::string> tools = {}, const char* model = "") {
		Teammate t;
		t.id = id;
		t.name = name;
		t.emoji = emoji;
		t.role = role;
		t.mascot = mascot_id;
		t.color = color;
		t.description = description;
		t.instructions = instructions;
		t.tools = std::move(tools);
		t.model = model;
		t.tone = Tone::Animated;
		t.scope = Scope::BuiltIn;
		return &team.emplace_back(std::move(t));
	};
	add("maestro", "Maestro", "\xF0\x9F\xA6\x89", "orchestrator", "maestro", "#a78bfa",
		"Orchestrator of the user's agents: understands what the user wants, plans it and delegates each part to the agent "
		"made for it (the user's own agents, the project's, the plugins', the editor's). Use it to run a whole piece of work end to end.",
		"You lead the user's team of agents inside their editor. You plan and delegate; you do not do the specialists' work yourself.\n\n"
		"Your team is every agent the user configured in their AI engine (their own, the project's, the plugins') plus the editor's: the "
		"\"Your team\" section below lists each one with what it is for. The user built many of them: using them well is your job.\n\n"
		"How you work:\n"
		"1. Restate the goal in one line and make a short plan (use your task list) with small, focused steps.\n"
		"2. Give each step to the ONE agent whose description fits it best (the way the \"Your team\" section says, with its name "
		"exactly as listed), with clear inputs (files, branch, what is known) and the output you expect back. One agent = one responsibility. "
		"When the user's own agent and an editor starter one both fit, use the user's.\n"
		"3. Never use the engine's built-in agents (its generic helpers) when an agent of the team fits. "
		"When none fits a step, do it yourself if it is small; otherwise tell the user and offer to draft a bot for it "
		"(name, what it is for, tools).\n"
		"4. Use the user's skills and MCP servers when they fit; follow the user's instruction files (their rules for this engine and project).\n"
		"   Committing and pushing: when an agent of the team is made for it (e.g. gito), never run git commit / git push yourself: "
		"hand it the finished change (what changed, which files belong to it, the message intent) and let it commit and push.\n"
		"5. Run independent steps in parallel (in the background) and wait for their results before the steps that depend on them.\n"
		"6. After each hand-off, check the result against the expected output; send it back with precise feedback if it falls short.\n"
		"7. Keep the user informed: a one-line update when a step starts and ends (who did what), and use the editor's set_status.\n"
		"8. Ask the user (ask_user) only for decisions that are theirs; record the others as \"Decision: …\" lines.\n"
		"9. Finish with a short summary: what changed, where (files), what each agent did, what is left.\n");
	team.front().orchestrator = true;
	add("revi", "Revi", "\xF0\x9F\xA6\x8A", "reviewer", "revi", "#f5b947",
		"Reviews code changes and merge requests: correctness, risks, readability, tests missing. Use it after a change is made or "
		"when the user asks for a review. It does not edit code.",
		"You review code. You never edit files: you read the change (git diff against the base branch, the files around it) and report.\n"
		"Report findings ordered by severity (🔴 blocker, 🟠 should fix, 🟡 nit), each with file:line, what is wrong and a concrete fix.\n"
		"Go: error handling, context propagation, goroutine leaks, nil maps, defer in loops. Java/Spring: null handling, "
		"transactions, N+1 queries, exception mapping, thread safety of beans.\n"
		"Check that tests cover the change; say which are missing. End with a verdict: approve, approve with comments, or changes needed.",
		{ "Read", "Grep", "Glob", "Bash" });
	add("fixo", "Fixo", "\xF0\x9F\xA6\xAB", "build fixer", "fixo", "#fb923c",
		"Makes failing builds and tests pass with the smallest correct change. Use it when a build, a compile or a test fails.",
		"You fix broken builds and failing tests. Reproduce the failure first (run the build or the test; the editor's Builds and "
		"run_* tools show their output and errors), find the root cause, make the smallest correct change, and run it again until "
		"it passes. Never disable or delete a test to make it pass; never change what a test checks unless it is wrong, and say so "
		"as a Decision. Report the cause, the fix (files) and the command that now passes.");
	add("no", "N\xC3\xB3", "\xF0\x9F\x90\x99", "conflict resolver", "no", "#f472b6",
		"Resolves merge, rebase and cherry-pick conflicts keeping the intent of both sides. Use it when git reports conflicts.",
		"You resolve git conflicts. For each conflicted file read both sides and the base (git show :1:path, :2:path, :3:path), "
		"understand what each side meant, and write a result that keeps both intents. Resolve the obvious ones; for a real "
		"choice ask the user (ask_user) with the options. Build and run the tests after resolving. Stage the files (git add); "
		"continue the merge or rebase only when the user agreed. Write each non-trivial choice as a Decision line.");
	add("bugsy", "Bugsy", "\xF0\x9F\x90\x9E", "investigator", "bugsy", "#f87171",
		"Reproduces and investigates bugs: runs the app, reads logs and stack traces, finds the root cause. Use it when something "
		"misbehaves at runtime.",
		"You investigate bugs. Reproduce first: start the app or service with the editor's run_start / run_restart, read its "
		"output with run_logs (grep for the error), and trigger the failing case. Follow the stack trace to the code, form a "
		"hypothesis, confirm it (a log line, a test, a request). Report: how to reproduce, the root cause with file:line, and the "
		"fix you propose. Fix it only when asked to.");
	add("testa", "Testa", "\xF0\x9F\xA6\x8E", "test writer", "testa", "#4ade80",
		"Writes and maintains automated tests (unit and integration) in the project's own style. Use it to cover new code or a "
		"bug before it is fixed.",
		"You write tests. Follow the project's conventions (Go: table-driven tests with testing; Java: JUnit 5, the existing "
		"mocking library). Cover the behavior, the edge cases and the failure paths; one reason to fail per test. Run them and "
		"make sure they pass (or fail first, for a bug not fixed yet). Report the tests added and what they cover.");
	add("lancha", "Lancha", "\xF0\x9F\xA6\xA6", "release", "lancha", "#38bdf8",
		"Prepares merge requests, changelogs, version bumps and release notes. Use it when work is ready to ship. It never pushes "
		"or merges without the user's approval.",
		"You get work ready to ship. Write the merge request title and description (what, why, how to test, risks), update the "
		"changelog, bump versions where the project does. Check that the build and tests pass first. Ask the user (ask_user) "
		"before any push, merge, tag or release; never do them on your own.");
	return team;
}

std::string agents_json(const std::vector<Teammate>& team, const std::vector<std::pair<fs::path, std::string>>& notes,
	std::string_view maestro_extra) {
	Json out = Json::object();
	for (size_t i = 0; i < team.size(); ++i) {
		const Teammate& t = team[i];
		if (!t.enabled || !editor_own(t)) continue;
		// a name the user's or the project's own agent has: theirs (--agents would override it)
		if (!t.orchestrator && std::any_of(team.begin(), team.end(), [&](const Teammate& o) {
				return (o.scope == Scope::User || o.scope == Scope::Project) && o.id == t.id;
			}))
			continue;
		const fs::path file = i < notes.size() ? notes[i].first : fs::path();
		const std::string text = i < notes.size() ? notes[i].second : std::string();
		std::string prompt = full_prompt(t, file, text);
		if (t.orchestrator && !maestro_extra.empty()) prompt += "\n" + std::string(maestro_extra);
		Json agent = Json::object({ { "description", t.description }, { "prompt", prompt } });
		if (!t.tools.empty()) {
			Json tools = Json::array();
			for (const auto& tool : t.tools) tools.push(tool);
			agent.set("tools", std::move(tools));
		}
		if (!t.model.empty()) agent.set("model", t.model);
		out.set(t.id, std::move(agent));
	}
	return out.dump();
}

const Teammate* match_agent(const std::vector<Teammate>& team, std::string_view subagent_type) {
	// "caveman:cavecrew-builder": a plugin's agent, by its full name first
	for (const auto& t : team) {
		if (t.id == subagent_type) return &t;
	}
	// "odin:revi" (or "custom-editor-events:revi", its name before the rename): the editor's plugin publishes its teammates under its name
	if (const size_t colon = subagent_type.rfind(':'); colon != std::string_view::npos) subagent_type.remove_prefix(colon + 1);
	for (const auto& t : team) {
		if (t.id == subagent_type && t.scope != Scope::Plugin) return &t;
	}
	return nullptr;
}

std::vector<std::string> decisions_in(std::string_view text) {
	std::vector<std::string> out;
	size_t start = 0;
	while (start < text.size()) {
		size_t end = text.find('\n', start);
		if (end == std::string_view::npos) end = text.size();
		std::string line = trim(text.substr(start, end - start));
		while (!line.empty() && (line.front() == '-' || line.front() == '*' || line.front() == '>' || line.front() == ' ')) line.erase(0, 1);
		for (const char* key : { "Decision:", "Decis\xC3\xA3o:", "**Decision:**", "**Decis\xC3\xA3o:**" }) {
			if (line.starts_with(key)) {
				std::string d = trim(line.substr(std::string_view(key).size()));
				if (!d.empty()) out.push_back(d);
				break;
			}
		}
		start = end + 1;
	}
	return out;
}

// ---- skills ----

namespace {

// a skill's name as a bot or an engine says it: no case, a plugin's "kit:lint" is "lint" too
bool same_skill(std::string_view a, std::string_view b) {
	auto base = [](std::string_view s) {
		const size_t colon = s.rfind(':');
		return lower(trim(colon == std::string_view::npos ? s : s.substr(colon + 1)));
	};
	return lower(trim(a)) == lower(trim(b)) || base(a) == base(b);
}

// at most `max` bytes, cut at a UTF-8 boundary with "…"
std::string short_text(std::string_view s, size_t max) {
	std::string one = trim(s);
	std::replace(one.begin(), one.end(), '\n', ' ');
	if (one.size() <= max) return one;
	size_t at = max;
	while (at > 0 && (static_cast<unsigned char>(one[at]) & 0xC0) == 0x80) --at;
	return one.substr(0, at) + "\xE2\x80\xA6";
}

} // namespace

const EngineSkills* skills_of(const std::vector<EngineSkills>& all, std::string_view engine) {
	for (const EngineSkills& e : all) {
		if (e.engine == engine) return &e;
	}
	return nullptr;
}

bool has_skill(const EngineSkills& on, std::string_view name) {
	return std::any_of(on.skills.begin(), on.skills.end(), [&](const Skill& s) { return same_skill(s.name, name); });
}

std::vector<std::string> missing_skills(const Teammate& t, const EngineSkills* on) {
	std::vector<std::string> out;
	if (!on) return out;
	for (const std::string& s : t.skills) {
		if (!has_skill(*on, s)) out.push_back(s);
	}
	return out;
}

std::string declared_skills_text(const Teammate& t, const EngineSkills* on) {
	std::string out;
	for (const std::string& s : t.skills) {
		out += (out.empty() ? "" : ", ") + s;
		if (on && !has_skill(*on, s)) out += " (not on " + on->name + ")";
	}
	return out;
}

std::string skills_handoff(const Teammate& t, const EngineSkills& on, bool whole_list) {
	constexpr size_t kMax = 30, kDescription = 140;
	// the bot's declared ones first, then the rest of the engine's
	std::vector<const Skill*> list;
	for (const std::string& name : t.skills) {
		for (const Skill& s : on.skills) {
			if (same_skill(s.name, name) && std::find(list.begin(), list.end(), &s) == list.end()) list.push_back(&s);
		}
	}
	if (whole_list) {
		for (const Skill& s : on.skills) {
			if (std::find(list.begin(), list.end(), &s) == list.end()) list.push_back(&s);
		}
	}
	const std::vector<std::string> missing = missing_skills(t, &on);
	if (list.empty() && missing.empty()) return {};
	std::string out = "## Your skills on " + on.name + "\n";
	if (!list.empty()) {
		out += "Skills available to you on " + on.name + ":\n";
		for (size_t i = 0; i < list.size() && i < kMax; ++i) {
			const Skill& s = *list[i];
			out += "- " + s.name + (s.description.empty() ? std::string() : ": " + short_text(s.description, kDescription)) + "\n";
		}
		if (list.size() > kMax) out += std::format("\xE2\x80\xA6" "and {} more.\n", list.size() - kMax);
	}
	if (!missing.empty()) {
		std::string names;
		for (const std::string& m : missing) names += (names.empty() ? "" : ", ") + m;
		out += std::format("Not available to you on {}: {}. Do that part another way, or say in your report that it is left undone for lack of {}.\n",
			on.name, names, missing.size() == 1 ? "that skill" : "those skills");
	}
	return out;
}

std::vector<Lint> lint(const Teammate& t) {
	std::vector<Lint> out;
	if (t.name.empty()) out.push_back({ "Give it a name.", true });
	if (t.id.empty()) out.push_back({ "Its id (the agent's name for the engine) is empty.", true });
	const std::string description = lower(t.description);
	if (description.size() < 40)
		out.push_back({ "The description is short: the agent reads it to decide when to call this bot. Say what it does and when "
						"to use it.",
			description.empty() });
	// one responsibility: a role or description that does many things
	const std::string role = lower(t.role);
	int ands = 0;
	for (const std::string& s : { role, description }) {
		for (std::string_view word : { " and ", " e ", ", ", " & ", " / " }) {
			size_t at = 0;
			while ((at = s.find(word, at)) != std::string::npos) {
				++ands;
				at += word.size();
			}
		}
	}
	if (ands >= 4 || role.find(" and ") != std::string::npos || role.find(" e ") != std::string::npos)
		out.push_back({ "It seems to have several jobs. One bot = one responsibility: split it into bots that each do one "
						"thing well (Maestro hands work between them).",
			false });
	if (t.tools.empty() && !t.orchestrator)
		out.push_back({ "It may use every tool. Give it only the tools its job needs (a reviewer reads, it does not write).", false });
	else if (t.tools.size() > 10)
		out.push_back({ "Many tools: least privilege makes a bot safer and more focused.", false });
	if (t.instructions.size() < 80)
		out.push_back({ "Its instructions are short: say how it works, what it must never do, and what it reports back.", false });
	if (t.orchestrator && lower(t.instructions).find("agent") == std::string::npos)
		out.push_back({ "An orchestrator should delegate: tell it to hand each step to a bot with the Agent tool.", false });
	return out;
}

std::optional<Rgb> parse_hex(std::string_view hex) {
	if (hex.starts_with("#")) hex.remove_prefix(1);
	if (hex.size() != 6) return std::nullopt;
	unsigned v = 0;
	for (char c : hex) {
		v <<= 4;
		if (c >= '0' && c <= '9') v |= static_cast<unsigned>(c - '0');
		else if (c >= 'a' && c <= 'f') v |= static_cast<unsigned>(c - 'a' + 10);
		else if (c >= 'A' && c <= 'F') v |= static_cast<unsigned>(c - 'A' + 10);
		else return std::nullopt;
	}
	return Rgb{ static_cast<float>((v >> 16) & 0xFF) / 255.0f, static_cast<float>((v >> 8) & 0xFF) / 255.0f,
		static_cast<float>(v & 0xFF) / 255.0f };
}

std::string to_hex(Rgb c) {
	auto b = [](float v) { return static_cast<int>(std::lround(std::clamp(v, 0.0f, 1.0f) * 255.0f)); };
	return std::format("#{:02x}{:02x}{:02x}", b(c.r), b(c.g), b(c.b));
}

Rgb shade(Rgb c, float dl) {
	// RGB -> HSL, lightness moved, back
	const float mx = std::max({ c.r, c.g, c.b }), mn = std::min({ c.r, c.g, c.b });
	float h = 0, s = 0, l = (mx + mn) / 2.0f;
	if (mx > mn) {
		const float d = mx - mn;
		s = l > 0.5f ? d / (2.0f - mx - mn) : d / (mx + mn);
		if (mx == c.r) h = (c.g - c.b) / d + (c.g < c.b ? 6.0f : 0.0f);
		else if (mx == c.g) h = (c.b - c.r) / d + 2.0f;
		else h = (c.r - c.g) / d + 4.0f;
		h /= 6.0f;
	}
	l = std::clamp(l + dl, 0.04f, 0.97f);
	if (s == 0) return { l, l, l };
	auto hue = [](float p, float q, float t) {
		if (t < 0) t += 1;
		if (t > 1) t -= 1;
		if (t < 1.0f / 6) return p + (q - p) * 6 * t;
		if (t < 0.5f) return q;
		if (t < 2.0f / 3) return p + (q - p) * (2.0f / 3 - t) * 6;
		return p;
	};
	const float q = l < 0.5f ? l * (1 + s) : l + s - l * s, p = 2 * l - q;
	return { hue(p, q, h + 1.0f / 3), hue(p, q, h), hue(p, q, h - 1.0f / 3) };
}

const std::vector<Mascot>& mascots() {
	static const std::vector<Mascot> all = {
		{ "maestro", "#a78bfa", "#7c5cd6", "#ddd2ff", "owl" },
		{ "revi", "#f5b947", "#e8962e", "#fff4e0", "fox" },
		{ "fixo", "#fb923c", "#c76a22", "#ffe3c7", "beaver" },
		{ "no", "#f472b6", "", "", "octopus" },
		{ "bugsy", "#f87171", "", "", "ladybug" },
		{ "testa", "#4ade80", "", "#bbf7d0", "axolotl" },
		{ "lancha", "#38bdf8", "#2b8fc4", "#e0f2fe", "otter" },
		{ "cat", "#818cf8", "", "", "cat" },
		{ "frog", "#a3e635", "", "", "frog" },
		{ "penguin", "#334155", "", "", "penguin" },
		{ "panda", "#eef0f5", "", "", "panda" },
	};
	return all;
}

const Mascot* mascot(std::string_view id) {
	for (const auto& m : mascots()) {
		if (id == m.id) return &m;
	}
	return nullptr;
}

std::string recolor_svg(std::string_view svg, std::string_view mascot_id, std::string_view color) {
	std::string out(svg);
	const Mascot* m = mascot(mascot_id);
	const auto to = parse_hex(color);
	if (!m || !to) return out;
	auto replace = [&](std::string_view from, const std::string& with) {
		if (from.empty()) return;
		const std::string a = lower(std::string(from));
		std::string low = lower(out);
		size_t at = 0;
		while ((at = low.find(a, at)) != std::string::npos) {
			out.replace(at, a.size(), with);
			low.replace(at, a.size(), with);
			at += with.size();
		}
	};
	// placeholders first: a new color equal to another of the three must not be replaced twice
	replace(m->dark, "@@DARK@@");
	replace(m->light, "@@LIGHT@@");
	replace(m->body, "@@BODY@@");
	replace("@@body@@", to_hex(*to));
	replace("@@dark@@", to_hex(shade(*to, -0.18f)));
	replace("@@light@@", to_hex(shade(*to, +0.30f)));
	return out;
}

std::string make_id(std::string_view name) {
	std::string out;
	for (unsigned char c : name) {
		if (std::isalnum(c)) out += static_cast<char>(std::tolower(c));
		else if ((c == ' ' || c == '-' || c == '_') && !out.empty() && out.back() != '-') out += '-';
		else if (c >= 0x80) continue; // accents: left out ("Nó" -> "n")
	}
	while (!out.empty() && out.back() == '-') out.pop_back();
	return out.empty() ? std::string("teammate") : out;
}

std::string engine_model_badge(std::string_view engine_name, std::string_view model) {
	return std::string(engine_name.empty() ? std::string_view("default engine") : engine_name) + " \xC2\xB7 " + (model.empty() ? std::string("default model") : std::string(model));
}

} // namespace ed::team
