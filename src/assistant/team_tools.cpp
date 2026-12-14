#include "assistant/team_tools.hpp"

#include "core/files.hpp"
#include "team/claude_config.hpp"
#include "workspace/search_scope.hpp"

#include <algorithm>
#include <cctype>
#include <climits>
#include <format>
#include <memory>
#include <optional>
#include <set>

namespace ed::assistant {

namespace {

constexpr const char* kArrow = " \xE2\x86\x92 "; // →

std::string trim(std::string_view s) {
	size_t a = 0, b = s.size();
	while (a < b && std::isspace(static_cast<unsigned char>(s[a]))) ++a;
	while (b > a && std::isspace(static_cast<unsigned char>(s[b - 1]))) --b;
	return std::string(s.substr(a, b - a));
}

// folded (case, accents) words: "Gemini 4 Hydrogen (Low)" -> gemini 4 hydrogen low
std::vector<std::string> words(std::string_view s) {
	const std::string f = scope::fold(s);
	std::vector<std::string> out;
	std::string w;
	for (char c : f) {
		if (std::isalnum(static_cast<unsigned char>(c))) w += c;
		else if (!w.empty()) {
			out.push_back(w);
			w.clear();
		}
	}
	if (!w.empty()) out.push_back(w);
	return out;
}

// letters and digits only: "Claude Code" -> claudecode, "gemini-4-hydrogen-low" -> gemini4hydrogenlow
std::string compact(std::string_view s) {
	std::string out;
	for (const std::string& w : words(s)) out += w;
	return out;
}

std::string join(const std::vector<std::string>& list, std::string_view sep = ", ") {
	std::string out;
	for (const auto& s : list) out += (out.empty() ? "" : std::string(sep)) + s;
	return out;
}

std::string cut(std::string_view s, size_t n) {
	std::string t = trim(s);
	for (char& c : t) {
		if (c == '\n' || c == '\r' || c == '\t') c = ' ';
	}
	if (t.size() <= n) return t;
	size_t at = n;
	while (at > 0 && (static_cast<unsigned char>(t[at]) & 0xC0) == 0x80) --at;
	return t.substr(0, at) + "\xE2\x80\xA6";
}

std::string with_candidates(const Pick& p) {
	if (p.candidates.empty()) return p.error;
	return p.error + " Candidates: " + join(p.candidates) + ". Ask the user which one.";
}

const EngineInfo* engine_of(const std::vector<EngineInfo>& engines, std::string_view id) {
	for (const auto& e : engines) {
		if (e.id == id) return &e;
	}
	return nullptr;
}

std::string engine_name(const std::vector<EngineInfo>& engines, std::string_view id) {
	const EngineInfo* e = engine_of(engines, id);
	return e ? e->name : std::string(id);
}

std::vector<std::string> strings_of(const Json& v) {
	std::vector<std::string> out;
	if (v.is_string()) {
		for (std::string& s : team::split_list(v.as_string())) out.push_back(std::move(s));
	}
	for (const Json& s : v.items()) {
		if (s.is_string() && !trim(s.as_string()).empty()) out.push_back(trim(s.as_string()));
	}
	return out;
}

// what a teammate is called in a query: "o Revi", "@revi", "agent revi" -> "revi"
std::string strip_words(std::string_view query) {
	std::string q = trim(query);
	while (!q.empty() && (q[0] == '@')) q.erase(0, 1);
	for (bool again = true; again;) {
		again = false;
		const std::string f = scope::fold(q);
		for (std::string_view w : { "o ", "a ", "the ", "agent ", "agente ", "teammate ", "o agente ", "a agente " }) {
			if (f.starts_with(w) && q.size() > w.size()) {
				q = trim(q.substr(w.size()));
				again = true;
				break;
			}
		}
	}
	return q;
}

using Snapshot = std::vector<std::pair<fs::path, std::optional<std::string>>>;

Snapshot take(const std::vector<fs::path>& paths) {
	Snapshot snap;
	for (const fs::path& p : paths) {
		std::string text;
		std::error_code ec;
		if (fs::exists(p, ec) && files::read(p, text)) snap.emplace_back(p, std::move(text));
		else snap.emplace_back(p, std::nullopt);
	}
	return snap;
}

void put_back(const Snapshot& snap) {
	for (const auto& [path, text] : snap) {
		std::error_code ec;
		if (text) {
			fs::create_directories(path.parent_path(), ec);
			files::write(path, *text);
		} else {
			fs::remove(path, ec);
		}
	}
}

std::string tools_text(const std::vector<std::string>& tools) { return tools.empty() ? std::string("every tool") : join(tools); }
std::string skills_text(const std::vector<std::string>& skills) { return skills.empty() ? std::string("none") : join(skills); }
// "deploy is not on Antigravity": a declared skill its engine lacks (a warning, never an error)
std::vector<std::string> skill_warnings(const team::Teammate& t, const std::string& default_engine, const std::vector<team::EngineSkills>& by_engine) {
	const team::EngineSkills* on = team::skills_of(by_engine, t.engine.empty() ? default_engine : t.engine);
	std::vector<std::string> out;
	for (const std::string& m : team::missing_skills(t, on))
		out.push_back(std::format("{} is not on {}: {} is told to do that part another way", m, on->name, t.name.empty() ? t.id : t.name));
	return out;
}

std::string on_off(bool b) { return b ? "on" : "off"; }

} // namespace

// ---------------------------------------------------------------------------
//  Finding what the user named
// ---------------------------------------------------------------------------

Pick resolve_engine(std::string_view query, const std::vector<EngineInfo>& engines) {
	Pick p;
	std::string q = compact(query);
	if (q.empty() || q == "default" || q == "session" || q == "inherit" || q == "sessao" || q == "padrao" || q == "sessionsengine") {
		p.found = true;
		return p;
	}
	// what people call them besides their names
	static const std::pair<const char*, const char*> kAliases[] = { { "antigravity", "agy" }, { "google", "agy" }, { "openai", "codex" },
		{ "anthropic", "claude" }, { "cc", "claude" }, { "claudecode", "claude" } };
	for (const auto& [alias, id] : kAliases) {
		if (q == alias && engine_of(engines, id)) {
			p.found = true;
			p.value = id;
			return p;
		}
	}
	std::vector<const EngineInfo*> exact, partial;
	for (const auto& e : engines) {
		bool is_exact = false, is_partial = false;
		for (const std::string& key : { e.id, e.command, e.name, e.short_name }) {
			const std::string k = compact(key);
			if (k.empty()) continue;
			if (k == q) is_exact = true;
			else if (k.find(q) != std::string::npos || (q.size() > k.size() && q.starts_with(k))) is_partial = true;
		}
		if (is_exact) exact.push_back(&e);
		else if (is_partial) partial.push_back(&e);
	}
	const auto& fits = !exact.empty() ? exact : partial;
	if (fits.size() == 1) {
		p.found = true;
		p.value = fits.front()->id;
		return p;
	}
	std::vector<std::string> ids;
	for (const auto& e : engines) ids.push_back(e.id + " (" + e.name + ")");
	if (fits.empty()) {
		p.error = std::format("No engine \"{}\". Engines: {}.", trim(query), join(ids));
		return p;
	}
	for (const auto* e : fits) p.candidates.push_back(e->id);
	p.error = std::format("Several engines fit \"{}\".", trim(query));
	return p;
}

Pick resolve_model(std::string_view query, const EngineInfo* engine) {
	Pick p;
	const std::string q = trim(query);
	const std::string fq = scope::fold(q);
	if (q.empty() || fq == "default" || fq == "default model" || fq == "padrao" || fq == "inherit") {
		p.found = true;
		return p;
	}
	if (!engine || engine->models.empty()) {
		// nothing to check it against: the words as an id ("gemini 4 hydrogen low" -> gemini-4-hydrogen-low)
		p.found = true;
		p.value = q.find(' ') == std::string::npos ? q : join(words(q), "-");
		return p;
	}
	const auto& models = engine->models;
	for (const auto& m : models) {
		if (scope::fold(m.value) == fq || scope::fold(m.label) == fq || (!m.resolved.empty() && scope::fold(m.resolved) == fq)) {
			p.found = true;
			p.value = m.value;
			return p;
		}
	}
	// the same letters and digits ("gemini 4 hydrogen low" = gemini-4-hydrogen-low)
	const std::string cq = compact(q);
	std::vector<const EngineModelInfo*> hits;
	for (const auto& m : models) {
		if (compact(m.value) == cq || compact(m.label) == cq || (!m.resolved.empty() && compact(m.resolved) == cq)) hits.push_back(&m);
	}
	if (hits.size() == 1) {
		p.found = true;
		p.value = hits.front()->value;
		return p;
	}
	// every word said is a word of it ("gemini low", "opus 5.5"): the one with the fewest other words. The
	// engine's "default" (whatever it points at today) only when asked for; then the words without their
	// numbers ("Opus 5.5" -> the alias opus)
	const bool says_default = fq.find("default") != std::string::npos;
	std::vector<std::string> qw = words(q);
	int best = INT_MAX;
	std::vector<const EngineModelInfo*> best_models;
	for (int pass = 0; pass < 2 && best_models.empty(); ++pass) {
		if (pass == 1) {
			std::erase_if(qw, [](const std::string& w) { return std::all_of(w.begin(), w.end(), [](unsigned char ch) { return std::isdigit(ch) != 0; }); });
			if (qw.empty() || qw.size() == words(q).size()) break;
		}
		for (const auto& m : models) {
			if (!says_default && scope::fold(m.value) == "default") continue;
			int extra = INT_MAX;
			for (const std::string* field : { &m.value, &m.label, &m.resolved }) {
				const std::vector<std::string> fw = words(*field);
				if (fw.empty()) continue;
				const bool all = std::all_of(qw.begin(), qw.end(), [&](const std::string& w) { return std::find(fw.begin(), fw.end(), w) != fw.end(); });
				if (all) extra = std::min(extra, static_cast<int>(fw.size()) - static_cast<int>(qw.size()));
			}
			if (extra == INT_MAX) continue;
			if (extra < best) {
				best = extra;
				best_models.clear();
			}
			if (extra == best) best_models.push_back(&m);
		}
	}
	if (best_models.size() == 1) {
		p.found = true;
		p.value = best_models.front()->value;
		return p;
	}
	if (best_models.size() > 1) {
		for (const auto* m : best_models) p.candidates.push_back(m->value);
		p.error = std::format("Several {} models fit \"{}\".", engine->name, q);
		return p;
	}
	std::vector<std::string> names;
	for (const auto& m : models) names.push_back(m.label.empty() || scope::fold(m.label) == scope::fold(m.value) ? m.value : m.value + " (" + m.label + ")");
	p.error = std::format("{} has no model \"{}\". Its models: {}.", engine->name, q, join(names));
	return p;
}

Pick resolve_teammate(std::string_view query, const std::vector<team::Teammate>& team) {
	Pick p;
	const std::string q = strip_words(query);
	if (q.empty()) {
		p.error = "Name a bot (team_list lists them).";
		return p;
	}
	if (const team::Teammate* t = team::match_agent(team, q)) {
		p.found = true;
		p.value = t->id;
		return p;
	}
	const std::string f = scope::fold(q), c = compact(q);
	std::vector<const team::Teammate*> exact, prefix, part;
	for (const auto& t : team) {
		const std::string id = scope::fold(t.id), name = scope::fold(t.name);
		if (id == f || name == f || compact(t.id) == c || compact(t.name) == c) exact.push_back(&t);
		else if (id.starts_with(f) || name.starts_with(f)) prefix.push_back(&t);
		else if (id.find(f) != std::string::npos || name.find(f) != std::string::npos) part.push_back(&t);
	}
	const auto& fits = !exact.empty() ? exact : !prefix.empty() ? prefix : part;
	if (fits.size() == 1) {
		p.found = true;
		p.value = fits.front()->id;
		return p;
	}
	if (fits.empty()) {
		std::vector<std::string> ids;
		for (const auto& t : team) ids.push_back(t.id);
		p.error = std::format("No bot \"{}\". The team: {}.", q, join(ids));
		return p;
	}
	for (const auto* t : fits) p.candidates.push_back(t->id + " (" + t->name + ")");
	p.error = std::format("Several bots fit \"{}\".", q);
	return p;
}

std::string source_of(const team::Teammate& t) {
	switch (t.scope) {
	case team::Scope::BuiltIn: return "built-in";
	case team::Scope::Personal: return "odin";
	case team::Scope::Project: return "project";
	case team::Scope::User: return "user";
	case team::Scope::Plugin: return "plugin";
	}
	return "odin";
}

std::string runs_on_text(const std::string& engine, const std::string& model, const std::vector<EngineInfo>& engines, std::string_view none) {
	if (engine.empty() && model.empty()) return std::string(none);
	const std::string e = engine.empty() ? std::string("its own engine") : engine_name(engines, engine);
	return e + " \xC2\xB7 " + (model.empty() ? std::string("default model") : model);
}

// ---------------------------------------------------------------------------
//  Reading
// ---------------------------------------------------------------------------

Json team_list(TeamStore& store) {
	const std::vector<team::Teammate> team = store.members();
	const std::string def = store.default_engine();
	const std::vector<team::EngineSkills> by_engine = store.engine_skills();
	Json list = Json::array();
	for (const auto& t : team) {
		Json tools = Json::array();
		for (const auto& tool : t.tools) tools.push(tool);
		Json skills = Json::array(), warnings = Json::array();
		for (const auto& skill : t.skills) skills.push(skill);
		for (const auto& w : skill_warnings(t, def, by_engine)) warnings.push(w);
		Json one = Json::object({ { "id", t.id }, { "name", t.name }, { "role", t.role }, { "source", source_of(t) }, { "enabled", t.enabled },
			{ "engine", t.engine }, { "model", t.model }, { "effective_engine", t.engine.empty() ? def : t.engine },
			{ "effective_model", t.model.empty() ? std::string("default") : t.model }, { "tools", t.tools.empty() ? Json("all") : std::move(tools) },
			{ "description", cut(t.description, 160) } });
		if (!t.skills.empty()) one.set("skills", std::move(skills));
		if (warnings.size() > 0) one.set("skill_warnings", std::move(warnings));
		if (t.orchestrator) one.set("orchestrator", true);
		if (!t.plugin.empty()) one.set("plugin", t.plugin);
		if (!store.owns_file(t)) {
			one.set("saved_as", "Odin override (its own file untouched)");
			if (store.overridden(t.id)) one.set("override", true);
		} else {
			one.set("saved_as", "its file in Odin");
		}
		list.push(std::move(one));
	}
	return Json::object({ { "teammates", std::move(list) }, { "default_engine", def }, { "starter_pack", store.starter_pack() },
		{ "note", "engine \"\" = the session's engine (the default one); model \"\" = the engine's default. Starter specialists (built-in, "
				  "not Maestro) stay off while starter_pack is off." } });
}

Json engines_list(TeamStore& store, const Json& args) {
	const bool refresh = args["refresh"].as_bool(false);
	std::string only;
	if (const std::string q = args["engine"].as_string(); !q.empty()) {
		const Pick p = resolve_engine(q, store.engines(false, ""));
		if (!p.found || p.value.empty()) return Json::object({ { "error", with_candidates(p) } });
		only = p.value;
	}
	const std::vector<EngineInfo> engines = store.engines(refresh, only);
	Json list = Json::array();
	for (const auto& e : engines) {
		if (!only.empty() && e.id != only) continue;
		Json models = Json::array();
		for (const auto& m : e.models) {
			Json one = Json::object({ { "value", m.value } });
			if (!m.label.empty() && m.label != m.value) one.set("label", m.label);
			models.push(std::move(one));
		}
		Json one = Json::object({ { "id", e.id }, { "name", e.name }, { "installed", e.installed }, { "state", e.state }, { "default", e.is_default },
			{ "models", std::move(models) }, { "models_source", e.models_listed ? "listed by the engine" : e.models.empty() ? "not known yet" : "known without asking" } });
		if (e.state == "needs-login" && !e.login.empty()) one.set("login", e.login);
		if (e.state == "missing" && !e.install.empty()) one.set("install", e.install);
		if (e.models_loading) one.set("models_state", "asking the engine now");
		else if (!e.models_error.empty()) one.set("models_state", e.models_error);
		list.push(std::move(one));
	}
	Json out = Json::object({ { "engines", std::move(list) } });
	if (refresh) out.set("note", "The engines are asked for their models in the background: call engines_list again in a few seconds for the new list.");
	return out;
}

namespace {

std::string stage_text(const team::WorkflowProfile::Stage& s, const std::vector<EngineInfo>& engines) {
	std::string out = s.agents.empty() ? std::string("no bots") : join(s.agents);
	out += " \xC2\xB7 runs on " + runs_on_text(s.engine, s.model, engines, "each bot's own engine");
	if (!s.loop_with.empty()) out += std::format(" \xC2\xB7 loops with {}{}", s.loop_with, s.max_rounds > 0 ? std::format(" (max {})", s.max_rounds) : std::string());
	else if (s.max_rounds > 0) out += std::format(" \xC2\xB7 max {} rounds", s.max_rounds);
	return out;
}

} // namespace

Json workflow_get(TeamStore& store) {
	const team::WorkflowProfile* p = store.workflow();
	if (!p) return Json::object({ { "error", "Your workflow was not read yet (Maestro reads it when a session starts)." } });
	const std::vector<EngineInfo> engines = store.engines(false, "");
	Json readable = Json::array();
	for (size_t i = 0; i < p->stages.size(); ++i) readable.push(std::format("{}. {}: {}", i + 1, p->stages[i].name, stage_text(p->stages[i], engines)));
	Json profile = Json::parse(team::profile_json(*p)).value_or(Json::object());
	return Json::object({ { "stages", std::move(readable) }, { "profile", std::move(profile) },
		{ "how_to_change", "workflow_set {ops: [...]}: replace_agent, add_agent, remove_agent, add_stage, remove_stage, rename_stage, move_stage, "
						   "set_stage (engine, model, agents, loop_with, max_rounds), set_vocab, set; the user approves the diff." } });
}

// ---------------------------------------------------------------------------
//  teammate_set / teammate_create
// ---------------------------------------------------------------------------

namespace {

// the model kept when the engine changes: one of the new engine's (its list known), else the default
std::string model_for_engine(const std::string& model, const EngineInfo* engine, std::vector<std::string>& notes) {
	if (model.empty() || !engine || engine->models.empty()) return model;
	for (const auto& m : engine->models) {
		if (scope::fold(m.value) == scope::fold(model)) return m.value;
	}
	notes.push_back(std::format("{} is no {} model: the model goes back to the engine's default.", model, engine->name));
	return {};
}

// the engine / model a change asks: `engine`, `model` resolved; false with `error`
bool resolve_run(const Json& args, const std::string& base_engine, const std::string& base_model, const std::string& default_engine,
	const std::vector<EngineInfo>& engines, std::string& engine, std::string& model, std::string& error, std::vector<std::string>& notes) {
	engine = base_engine;
	model = base_model;
	if (args["engine"].is_string()) {
		const Pick e = resolve_engine(args["engine"].as_string(), engines);
		if (!e.found) {
			error = with_candidates(e);
			return false;
		}
		engine = e.value;
		if (const EngineInfo* info = engine_of(engines, engine); info && !info->installed)
			notes.push_back(std::format("{} is not installed here{}.", info->name, info->install.empty() ? std::string() : " (" + info->install + ")"));
		else if (info && info->state == "needs-login")
			notes.push_back(std::format("{} is not logged in{}.", info->name, info->login.empty() ? std::string() : " (" + info->login + ")"));
	}
	const EngineInfo* info = engine_of(engines, engine.empty() ? default_engine : engine);
	if (args["model"].is_string()) {
		const Pick m = resolve_model(args["model"].as_string(), info);
		if (!m.found) {
			error = with_candidates(m);
			return false;
		}
		model = m.value;
		if (!model.empty() && (!info || info->models.empty()))
			notes.push_back(std::format("{}'s models are not known yet: \"{}\" saved as said (engines_list with refresh asks it).", info ? info->name : engine, model));
	} else if (engine != base_engine) {
		model = model_for_engine(model, info, notes);
	}
	return true;
}

Change wrap(Change c, TeamStore& store, const std::string& id, std::function<bool(std::string&)> inner) {
	auto snap = std::make_shared<Snapshot>();
	TeamStore* s = &store;
	c.apply = [s, id, snap, inner](std::string& error) {
		*snap = take(s->files_of(id));
		return inner(error);
	};
	c.undo = [s, snap] {
		put_back(*snap);
		s->reload();
	};
	return c;
}

} // namespace

Change teammate_set(TeamStore& store, const Json& args) {
	Change c;
	const std::vector<team::Teammate> team = store.members();
	const std::string query = args["id"].is_string() ? args["id"].as_string() : args["name"].as_string();
	const Pick who = resolve_teammate(query, team);
	if (!who.found) {
		c.error = with_candidates(who);
		return c;
	}
	const auto it = std::find_if(team.begin(), team.end(), [&](const team::Teammate& t) { return t.id == who.value; });
	const team::Teammate before = *it;
	team::Teammate after = before;
	const std::vector<EngineInfo> engines = store.engines(false, "");
	const std::string def = store.default_engine();
	if (!resolve_run(args, before.engine, before.model, def, engines, after.engine, after.model, c.error, c.notes)) return c;
	if (args["enabled"].is_bool()) after.enabled = args["enabled"].as_bool();
	if (args["role"].is_string()) after.role = trim(args["role"].as_string());
	if (args["description"].is_string()) after.description = trim(args["description"].as_string());
	if (args.has("tools") && !args["tools"].is_null()) {
		const std::vector<std::string> tools = strings_of(args["tools"]);
		const bool all = tools.empty() || (tools.size() == 1 && (tools[0] == "all" || tools[0] == "*"));
		after.tools = all ? std::vector<std::string>{} : tools;
	}
	if (args.has("skills") && !args["skills"].is_null()) {
		std::vector<std::string> skills = strings_of(args["skills"]);
		if (skills.size() == 1 && skills[0] == "none") skills.clear();
		after.skills = skills;
	}
	const bool run_changed = after.engine != before.engine || after.model != before.model;
	const bool enabled_changed = after.enabled != before.enabled;
	const bool role_changed = after.role != before.role;
	const bool definition_changed = after.description != before.description || after.tools != before.tools || after.skills != before.skills;
	if (!run_changed && !enabled_changed && !role_changed && !definition_changed) {
		c.done = std::format("Nothing changes: {} already runs on {}{}.", before.name, runs_on_text(before.engine, before.model, engines, "the session's engine, default model"),
			before.enabled ? "" : " (disabled)");
		return c;
	}
	if (before.orchestrator && !after.enabled) {
		c.error = "Maestro is always on the team (it can be changed, not turned off).";
		return c;
	}
	if (enabled_changed && after.enabled && before.scope == team::Scope::BuiltIn && !before.orchestrator && !store.starter_pack()) {
		c.error = std::format("{} is one of Odin's starter specialists: they are off while the starter pack is off (the Team window turns it on).", before.name);
		return c;
	}
	const bool owned = store.owns_file(before);
	const bool write_file = args["write_file"].as_bool(false);
	const std::string file = before.file.empty() ? files::generic(store.personal_file(before.id)) : files::generic(before.file);
	if (!owned && role_changed) {
		c.error = std::format("{} is not one of Odin's bots ({} agent): Odin keeps no role for it. Change its description instead, or "
							  "duplicate it with teammate_create.", before.name, source_of(before));
		return c;
	}
	if (!owned && definition_changed) {
		if (before.scope == team::Scope::Plugin) {
			c.error = std::format("{} comes with the {} plugin: what it does cannot be changed (teammate_create makes an editable copy).", before.name, before.plugin);
			return c;
		}
		if (!write_file) {
			// the engine whose agent file it is: the one whose folders it was found in (its discovery's), else the
			// engine whose configuration the team reads, else as its file says
			std::string owner = before.origin.empty() ? std::string() : engine_name(engines, before.origin);
			if (owner.empty()) owner = store.config_engine_name();
			if (owner.empty()) owner = file.find("/.kiro/") != std::string::npos || before.file.extension() == ".json" ? "Kiro" : "Claude Code";
			c.error = std::format("{} is your {} agent ({}): its description, tools and skills live in that file, which {} uses everywhere, "
								  "not only in Odin. Ask the user first; with their yes call teammate_set again with write_file: true.", before.name, owner, file, owner);
			return c;
		}
	}
	const std::string session_engine = "the session's engine (" + engine_name(engines, def) + ")";
	auto engine_text = [&](const std::string& e) { return e.empty() ? session_engine : engine_name(engines, e); };
	auto model_text = [](const std::string& m) { return m.empty() ? std::string("default") : m; };
	std::vector<std::string> short_changes;
	if (after.engine != before.engine) {
		c.diff.push_back("engine: " + engine_text(before.engine) + kArrow + engine_text(after.engine));
		short_changes.push_back(engine_text(after.engine));
	}
	if (after.model != before.model) {
		c.diff.push_back("model: " + model_text(before.model) + kArrow + model_text(after.model));
		short_changes.push_back(model_text(after.model));
	}
	if (enabled_changed) {
		c.diff.push_back("in Maestro's roster: " + on_off(before.enabled) + kArrow + on_off(after.enabled));
		short_changes.push_back(after.enabled ? "enabled" : "disabled");
	}
	if (role_changed) {
		c.diff.push_back("role: " + (before.role.empty() ? std::string("(none)") : before.role) + kArrow + after.role);
		short_changes.push_back("role " + after.role);
	}
	if (after.description != before.description) {
		c.diff.push_back("description: \"" + cut(before.description, 60) + "\"" + kArrow + "\"" + cut(after.description, 60) + "\"");
		short_changes.push_back("new description");
	}
	if (after.tools != before.tools) {
		c.diff.push_back("tools: " + tools_text(before.tools) + kArrow + tools_text(after.tools));
		short_changes.push_back("tools " + tools_text(after.tools));
	}
	if (after.skills != before.skills) {
		c.diff.push_back("skills: " + skills_text(before.skills) + kArrow + skills_text(after.skills));
		short_changes.push_back("skills " + skills_text(after.skills));
	}
	for (const std::string& w : skill_warnings(after, def, store.engine_skills())) c.notes.push_back(w);
	if (owned) c.diff.push_back("saved in its file: " + file);
	else if (definition_changed) c.diff.push_back("rewrites your agent's file: " + file);
	else c.diff.push_back(std::format("an Odin override ({} agent): {} stays as it is", source_of(before), before.file.empty() ? std::string("its definition") : files::generic(before.file)));
	c.title = std::format("Change {}?", before.name);
	c.card = std::format("{}: {}", before.name, join(short_changes, " \xC2\xB7 "));
	c.done = std::format("Applied: {} now {}runs on {}{}. The user can undo it from the assistant's card.", before.name, after.enabled ? "" : "is off the roster and ",
		runs_on_text(after.engine, after.model, engines, "the session's engine with its default model"), owned ? " (saved in " + file + ")" : " (Odin override)");
	TeamStore* s = &store;
	return wrap(std::move(c), store, before.id, [s, before, after, owned, run_changed, enabled_changed, definition_changed, role_changed](std::string& error) {
		if (owned) return s->save(after, error, true); // the Team window's form saves it so
		if (definition_changed || role_changed) {
			if (!s->save(after, error, definition_changed)) return false;
		} else if (enabled_changed && !s->set_enabled(after.id, after.enabled, error)) {
			return false;
		}
		if (run_changed && !s->set_engine_model(after.id, after.engine, after.model, error)) return false;
		return true;
	});
}

Change teammate_create(TeamStore& store, const Json& args) {
	Change c;
	const std::vector<team::Teammate> team = store.members();
	team::Teammate t;
	t.name = trim(args["name"].as_string());
	t.id = team::make_id(t.name);
	if (t.name.empty() || t.id.empty()) {
		c.error = "teammate_create needs a name (\"Testa Codex\").";
		return c;
	}
	if (const auto it = std::find_if(team.begin(), team.end(), [&](const team::Teammate& m) { return m.id == t.id; }); it != team.end()) {
		c.error = std::format("There is a bot {} already ({}): teammate_set changes it, or pick another name.", it->name, it->id);
		return c;
	}
	t.role = trim(args["role"].as_string());
	t.description = trim(args["description"].as_string());
	t.scope = team::Scope::Personal;
	t.tone = team::Tone::Normal;
	t.emoji = args["emoji"].is_string() && !args["emoji"].as_string().empty() ? args["emoji"].as_string() : std::string("\xE2\x9C\xA8");
	t.tools = { "Read", "Grep", "Glob" }; // the form's default: a teammate reads until it is given more
	if (args.has("tools") && !args["tools"].is_null()) {
		const std::vector<std::string> tools = strings_of(args["tools"]);
		const bool all = tools.size() == 1 && (tools[0] == "all" || tools[0] == "*");
		t.tools = all ? std::vector<std::string>{} : tools;
	}
	if (args.has("skills") && !args["skills"].is_null()) t.skills = strings_of(args["skills"]);
	t.instructions = trim(args["instructions"].as_string());
	if (t.instructions.empty()) {
		t.instructions = std::format("You are {}, the team's {}. {}\n\nDo only that job. When you finish, report back in a few lines: what you did, "
									 "what you found and anything the user must decide. Work outside your role goes back to Maestro.",
			t.name, t.role.empty() ? std::string("specialist") : t.role, t.description);
	}
	const std::vector<EngineInfo> engines = store.engines(false, "");
	const std::string def = store.default_engine();
	if (!resolve_run(args, "", "", def, engines, t.engine, t.model, c.error, c.notes)) return c;
	// its face: the one asked, else one no teammate has
	std::vector<team::Look> taken;
	for (const auto& m : team) taken.push_back({ m.mascot, m.color });
	const team::Look look = team::assign_look(t.id, taken);
	t.mascot = look.mascot;
	t.color = look.color;
	if (const std::string m = scope::fold(trim(args["mascot"].as_string())); !m.empty()) {
		const team::Mascot* found = team::mascot(m);
		if (!found) {
			for (const auto& one : team::mascots()) {
				if (scope::fold(one.animal) == m) found = &one;
			}
		}
		if (!found) {
			std::vector<std::string> names;
			for (const auto& one : team::mascots()) names.push_back(std::format("{} ({})", one.id, one.animal));
			c.error = std::format("No mascot \"{}\". Mascots: {}.", m, join(names));
			return c;
		}
		t.mascot = found->id;
	}
	if (const std::string color = trim(args["color"].as_string()); !color.empty()) {
		if (!team::parse_hex(color)) {
			c.error = std::format("The color \"{}\" is not a #rrggbb color.", color);
			return c;
		}
		t.color = color[0] == '#' ? color : "#" + color;
	}
	// the form's checks: the red ones stop it, the others go back as advice
	std::vector<std::string> serious;
	for (const team::Lint& l : team::lint(t)) (l.serious ? serious : c.notes).push_back(l.message);
	if (!serious.empty()) {
		c.error = "The bot cannot be saved yet: " + join(serious, " ") + " (give name, role and a description of what it does and when to use it).";
		return c;
	}
	const std::string file = files::generic(store.personal_file(t.id));
	c.diff.push_back(std::format("+ bot {} ({}): {}", t.name, t.id, t.role.empty() ? std::string("no role") : t.role));
	c.diff.push_back("description: \"" + cut(t.description, 90) + "\"");
	c.diff.push_back("runs on: " + runs_on_text(t.engine, t.model, engines, "the session's engine, default model"));
	c.diff.push_back("tools: " + tools_text(t.tools));
	if (!t.skills.empty()) c.diff.push_back("skills: " + skills_text(t.skills));
	for (const std::string& w : skill_warnings(t, def, store.engine_skills())) c.notes.push_back(w);
	c.diff.push_back(std::format("look: {} {} {}", t.emoji, t.mascot, t.color));
	c.diff.push_back("saved in: " + file);
	c.title = std::format("Add {} to the team?", t.name);
	c.card = std::format("New bot {} \xC2\xB7 {}", t.name, runs_on_text(t.engine, t.model, engines, "the session's engine"));
	c.done = std::format("Created {} (id {}), saved in {}. It is in Maestro's roster now; the user can undo it from the assistant's card.", t.name, t.id, file);
	TeamStore* s = &store;
	return wrap(std::move(c), store, t.id, [s, t](std::string& error) { return s->save(t, error, true); });
}

// ---------------------------------------------------------------------------
//  The workflow
// ---------------------------------------------------------------------------

namespace {

using Stage = team::WorkflowProfile::Stage;

struct WfCtx {
	const std::vector<team::Teammate>& team;
	const std::vector<EngineInfo>& engines;
	const std::string& default_engine;
	std::string& error;
	std::vector<std::string>& notes;
};

std::vector<std::string> stage_names(const team::WorkflowProfile& p) {
	std::vector<std::string> out;
	for (const auto& s : p.stages) out.push_back("\"" + s.name + "\"");
	return out;
}

int find_stage(const team::WorkflowProfile& p, const Json& q, std::string& error) {
	if (q.is_number()) {
		const int i = q.as_int() - 1;
		if (i >= 0 && static_cast<size_t>(i) < p.stages.size()) return i;
		error = std::format("No stage #{}: there are {}.", q.as_int(), p.stages.size());
		return -1;
	}
	const std::string f = scope::fold(trim(q.as_string()));
	if (f.empty()) {
		error = "Name the stage (workflow_get lists them).";
		return -1;
	}
	std::vector<int> exact, part;
	for (size_t i = 0; i < p.stages.size(); ++i) {
		const std::string n = scope::fold(trim(p.stages[i].name));
		if (n == f || compact(n) == compact(f)) exact.push_back(static_cast<int>(i));
		else if (!n.empty() && (n.find(f) != std::string::npos || f.find(n) != std::string::npos)) part.push_back(static_cast<int>(i));
	}
	const auto& fits = !exact.empty() ? exact : part;
	if (fits.size() == 1) return fits.front();
	if (fits.empty()) error = std::format("No stage \"{}\". The stages: {}.", trim(q.as_string()), p.stages.empty() ? std::string("none") : join(stage_names(p)));
	else {
		std::vector<std::string> names;
		for (int i : fits) names.push_back("\"" + p.stages[static_cast<size_t>(i)].name + "\"");
		error = std::format("Several stages fit \"{}\": {}. Ask the user which one.", trim(q.as_string()), join(names));
	}
	return -1;
}

// a stage's entry for `query` (its name as written, or the teammate it names), -1 none
int agent_in(const Stage& s, std::string_view query, const std::vector<team::Teammate>& team) {
	const std::string q = scope::fold(strip_words(query));
	for (size_t i = 0; i < s.agents.size(); ++i) {
		if (scope::fold(s.agents[i]) == q) return static_cast<int>(i);
	}
	const Pick who = resolve_teammate(query, team);
	if (!who.found) return -1;
	for (size_t i = 0; i < s.agents.size(); ++i) {
		const Pick entry = resolve_teammate(s.agents[i], team);
		if (entry.found && entry.value == who.value) return static_cast<int>(i);
	}
	return -1;
}

bool member_id(const Json& v, WfCtx& x, std::string& id) {
	const Pick p = resolve_teammate(v.as_string(), x.team);
	if (!p.found) {
		x.error = with_candidates(p);
		return false;
	}
	id = p.value;
	return true;
}

bool members_of(const Json& v, WfCtx& x, std::vector<std::string>& ids) {
	ids.clear();
	for (const std::string& name : strings_of(v)) {
		std::string id;
		if (!member_id(Json(name), x, id)) return false;
		if (std::find(ids.begin(), ids.end(), id) == ids.end()) ids.push_back(id);
	}
	return true;
}

// the engine of the stage's work for a model's lookup: the stage's, else its first agent's, else the default
std::string stage_engine(const Stage& s, WfCtx& x) {
	if (!s.engine.empty()) return s.engine;
	for (const auto& a : s.agents) {
		const Pick p = resolve_teammate(a, x.team);
		if (!p.found) continue;
		for (const auto& t : x.team) {
			if (t.id == p.value && !t.engine.empty()) return t.engine;
		}
	}
	return x.default_engine;
}

// engine / model of an op on a stage
bool set_run(Stage& s, const Json& o, WfCtx& x) {
	if (o["engine"].is_string()) {
		const Pick e = resolve_engine(o["engine"].as_string(), x.engines);
		if (!e.found) {
			x.error = with_candidates(e);
			return false;
		}
		const bool changed = e.value != s.engine;
		s.engine = e.value;
		if (const EngineInfo* info = engine_of(x.engines, s.engine); info && !info->installed)
			x.notes.push_back(std::format("{} is not installed here{}.", info->name, info->install.empty() ? std::string() : " (" + info->install + ")"));
		if (changed && !o["model"].is_string()) s.model = model_for_engine(s.model, engine_of(x.engines, stage_engine(s, x)), x.notes);
	}
	if (o["model"].is_string()) {
		const EngineInfo* info = engine_of(x.engines, stage_engine(s, x));
		const Pick m = resolve_model(o["model"].as_string(), info);
		if (!m.found) {
			x.error = with_candidates(m);
			return false;
		}
		s.model = m.value;
		if (!s.model.empty() && (!info || info->models.empty()))
			x.notes.push_back(std::format("The models of {} are not known yet: \"{}\" kept as said.", info ? info->name : stage_engine(s, x), s.model));
	}
	return true;
}

bool fill_stage(Stage& s, const Json& o, WfCtx& x) {
	if (o.has("agents") && !members_of(o["agents"], x, s.agents)) return false;
	if (o["loop_with"].is_string()) {
		const std::string l = trim(o["loop_with"].as_string());
		const Pick p = resolve_teammate(l, x.team);
		s.loop_with = l.empty() ? std::string() : p.found ? p.value : l;
	}
	if (o["max_rounds"].is_number()) s.max_rounds = std::max(0, o["max_rounds"].as_int());
	return set_run(s, o, x);
}

// where a new / moved stage goes: position (1-based), after / before a stage; -1 the end
int place_of(const team::WorkflowProfile& p, const Json& o, WfCtx& x, bool& ok) {
	ok = true;
	if (o["position"].is_number()) return std::clamp(o["position"].as_int() - 1, 0, static_cast<int>(p.stages.size()));
	for (const char* key : { "after", "before" }) {
		if (!o.has(key)) continue;
		const int i = find_stage(p, o[key], x.error);
		if (i < 0) {
			ok = false;
			return -1;
		}
		return std::string_view(key) == "after" ? i + 1 : i;
	}
	return -1;
}

bool apply_op(team::WorkflowProfile& p, const Json& o, WfCtx& x) {
	const std::string op = scope::fold(trim(o["op"].as_string()));
	const Json& stage_q = o.has("stage") ? o["stage"] : o["name"];
	if (op == "add_stage") {
		const std::string name = trim(o["name"].as_string());
		if (name.empty()) {
			x.error = "add_stage needs a name.";
			return false;
		}
		for (const auto& s : p.stages) {
			if (scope::fold(trim(s.name)) == scope::fold(name)) {
				x.error = std::format("There is a stage \"{}\" already: set_stage changes it.", s.name);
				return false;
			}
		}
		Stage s;
		s.name = name;
		if (!fill_stage(s, o, x)) return false;
		bool ok = true;
		const int at = place_of(p, o, x, ok);
		if (!ok) return false;
		p.stages.insert(at < 0 ? p.stages.end() : p.stages.begin() + at, std::move(s));
		return true;
	}
	if (op == "remove_stage" || op == "rename_stage" || op == "move_stage" || op == "set_stage" || op == "set_stage_engine" || op == "add_agent" || op == "remove_agent") {
		const int i = find_stage(p, stage_q, x.error);
		if (i < 0) return false;
		Stage& s = p.stages[static_cast<size_t>(i)];
		if (op == "remove_stage") {
			p.stages.erase(p.stages.begin() + i);
			return true;
		}
		if (op == "rename_stage") {
			const std::string to = trim(o.has("to") ? o["to"].as_string() : o["new_name"].as_string());
			if (to.empty()) {
				x.error = "rename_stage needs to (the new name).";
				return false;
			}
			s.name = to;
			return true;
		}
		if (op == "move_stage") {
			Stage moved = s;
			p.stages.erase(p.stages.begin() + i);
			bool ok = true;
			const int at = place_of(p, o, x, ok);
			if (!ok) return false;
			p.stages.insert(at < 0 ? p.stages.end() : p.stages.begin() + at, std::move(moved));
			return true;
		}
		if (op == "set_stage" || op == "set_stage_engine") return fill_stage(s, o, x);
		const std::string agent = o.has("agent") ? o["agent"].as_string() : o["agents"].as_string();
		if (op == "add_agent") {
			std::vector<std::string> ids;
			if (!members_of(o.has("agent") ? o["agent"] : o["agents"], x, ids)) return false;
			if (ids.empty()) {
				x.error = "add_agent needs agent.";
				return false;
			}
			for (const auto& id : ids) {
				if (agent_in(s, id, x.team) < 0) s.agents.push_back(id);
			}
			return true;
		}
		// remove_agent
		const int a = agent_in(s, agent, x.team);
		if (a < 0) {
			x.error = std::format("\"{}\" is not in the stage \"{}\" ({}).", agent, s.name, s.agents.empty() ? std::string("it has no bots") : join(s.agents));
			return false;
		}
		s.agents.erase(s.agents.begin() + a);
		return true;
	}
	if (op == "replace_agent") {
		const std::string agent = trim(o.has("agent") ? o["agent"].as_string() : o["from"].as_string());
		const Json& with = o.has("with") ? o["with"] : o["to"];
		const bool run = o["engine"].is_string() || o["model"].is_string();
		if (agent.empty() || (!with.is_string() && !run)) {
			x.error = "replace_agent needs agent and with (another bot) and / or engine / model (where that work runs now).";
			return false;
		}
		std::vector<int> targets;
		if (o.has("stage")) {
			const int i = find_stage(p, o["stage"], x.error);
			if (i < 0) return false;
			targets.push_back(i);
		} else {
			for (size_t i = 0; i < p.stages.size(); ++i) {
				if (agent_in(p.stages[i], agent, x.team) >= 0) targets.push_back(static_cast<int>(i));
			}
		}
		if (targets.empty()) {
			x.error = std::format("\"{}\" is in no stage of the workflow ({}).", agent, join(stage_names(p)));
			return false;
		}
		std::string with_id;
		if (with.is_string() && !trim(with.as_string()).empty()) {
			const Pick w = resolve_teammate(with.as_string(), x.team);
			if (!w.found) {
				// "pelo agy": an engine, not a teammate
				const Pick e = resolve_engine(with.as_string(), x.engines);
				if (e.found && !e.value.empty() && !o["engine"].is_string()) {
					Json o2 = o;
					o2.set("engine", e.value);
					o2.set("with", Json());
					return apply_op(p, o2, x);
				}
				x.error = with_candidates(w);
				return false;
			}
			with_id = w.value;
		}
		for (int i : targets) {
			Stage& s = p.stages[static_cast<size_t>(i)];
			const int a = agent_in(s, agent, x.team);
			if (a < 0) {
				x.error = std::format("\"{}\" is not in the stage \"{}\" ({}).", agent, s.name, s.agents.empty() ? std::string("no bots") : join(s.agents));
				return false;
			}
			if (!with_id.empty()) {
				if (agent_in(s, with_id, x.team) >= 0) s.agents.erase(s.agents.begin() + a);
				else s.agents[static_cast<size_t>(a)] = with_id;
				if (!s.loop_with.empty()) {
					const Pick l = resolve_teammate(s.loop_with, x.team), from = resolve_teammate(agent, x.team);
					if (l.found && from.found && l.value == from.value) s.loop_with = with_id;
				}
			}
			if (run) {
				if (!set_run(s, o, x)) return false;
				if (s.agents.size() > 1)
					x.notes.push_back(std::format("The stage \"{}\" has other bots ({}): its engine / model is for all of them.", s.name, join(s.agents)));
			}
		}
		return true;
	}
	if (op == "set_vocab") {
		std::vector<std::string>* lists[] = { &p.vocab.ok, &p.vocab.warn, &p.vocab.error };
		const char* keys[] = { "ok", "warn", "error" };
		for (int i = 0; i < 3; ++i) {
			if (o.has(keys[i])) *lists[i] = strings_of(o[keys[i]]);
		}
		return true;
	}
	if (op == "set") {
		if (o["summary"].is_string()) p.summary = trim(o["summary"].as_string());
		if (o["who_commits"].is_string()) p.git.who_commits = trim(o["who_commits"].as_string());
		if (o.has("human_contact")) p.human_contact = strings_of(o["human_contact"]);
		if (o["has_orchestrator"].is_bool()) {
			p.has_orchestrator = o["has_orchestrator"].as_bool();
			if (!p.has_orchestrator) p.orchestrator = "none";
			else if (p.orchestrator == "none" || p.orchestrator.empty()) p.orchestrator = "claude-md";
		}
		return true;
	}
	x.error = std::format("Unknown op \"{}\". Ops: replace_agent, add_agent, remove_agent, add_stage, remove_stage, rename_stage, move_stage, "
						  "set_stage, set_vocab, set.", o["op"].as_string());
	return false;
}

} // namespace

bool apply_workflow(team::WorkflowProfile& p, const Json& args, const std::vector<team::Teammate>& team, const std::vector<EngineInfo>& engines,
	const std::string& default_engine, std::string& error, std::vector<std::string>& notes) {
	WfCtx x{ team, engines, default_engine, error, notes };
	bool any = false;
	// the whole list of stages
	if (args["stages"].is_array()) {
		std::vector<Stage> stages;
		for (const Json& o : args["stages"].items()) {
			Stage s;
			s.name = trim(o["name"].as_string());
			if (s.name.empty()) {
				error = "Every stage needs a name.";
				return false;
			}
			if (!fill_stage(s, o, x)) return false;
			stages.push_back(std::move(s));
		}
		p.stages = std::move(stages);
		any = true;
	}
	if (args["status_vocab"].is_object()) {
		Json o = args["status_vocab"];
		o.set("op", "set_vocab");
		if (!apply_op(p, o, x)) return false;
		any = true;
	}
	if (args["summary"].is_string() || args["who_commits"].is_string() || args.has("human_contact") || args["has_orchestrator"].is_bool()) {
		Json o = Json::object({ { "op", "set" } });
		for (const char* key : { "summary", "who_commits", "human_contact", "has_orchestrator" }) {
			if (args.has(key)) o.set(key, args[key]);
		}
		if (!apply_op(p, o, x)) return false;
		any = true;
	}
	std::vector<Json> ops;
	if (args["ops"].is_array()) ops = args["ops"].items();
	else if (args["ops"].is_object()) ops.push_back(args["ops"]);
	else if (args["op"].is_string()) ops.push_back(args);
	for (size_t i = 0; i < ops.size(); ++i) {
		if (!apply_op(p, ops[i], x)) {
			if (ops.size() > 1) error = std::format("op {} ({}): {}", i + 1, ops[i]["op"].as_string(), error);
			return false;
		}
		any = true;
	}
	if (!any) {
		error = "workflow_set needs ops ([{op: \"replace_agent\", stage, agent, with | engine, model}, ...]) or stages (the whole list).";
		return false;
	}
	return true;
}

std::vector<std::string> workflow_diff(const team::WorkflowProfile& before, const team::WorkflowProfile& after, const std::vector<EngineInfo>& engines) {
	std::vector<std::string> out;
	auto key = [](const Stage& s) { return scope::fold(trim(s.name)); };
	auto find = [&](const std::vector<Stage>& list, const std::string& k) -> const Stage* {
		for (const auto& s : list) {
			if (key(s) == k) return &s;
		}
		return nullptr;
	};
	auto agents = [](const Stage& s) { return s.agents.empty() ? std::string("(none)") : join(s.agents); };
	auto runs = [&](const Stage& s) { return runs_on_text(s.engine, s.model, engines, "each bot's own engine"); };
	auto loop = [](const Stage& s) {
		if (s.loop_with.empty() && s.max_rounds == 0) return std::string("(none)");
		return (s.loop_with.empty() ? std::string("-") : s.loop_with) + (s.max_rounds > 0 ? std::format(" (max {})", s.max_rounds) : std::string());
	};
	for (const auto& s : after.stages) {
		const Stage* b = find(before.stages, key(s));
		if (!b) {
			out.push_back(std::format("+ stage \"{}\": {}", s.name, stage_text(s, engines)));
			continue;
		}
		std::vector<std::string> changes;
		if (b->agents != s.agents) changes.push_back("bots " + agents(*b) + kArrow + agents(s));
		if (b->engine != s.engine || b->model != s.model) changes.push_back("runs on " + runs(*b) + kArrow + runs(s));
		if (b->loop_with != s.loop_with || b->max_rounds != s.max_rounds) changes.push_back("loop " + loop(*b) + kArrow + loop(s));
		if (b->name != s.name) changes.push_back("name \"" + b->name + "\"" + kArrow + "\"" + s.name + "\"");
		if (!changes.empty()) out.push_back(std::format("~ stage \"{}\": {}", s.name, join(changes, "; ")));
	}
	for (const auto& b : before.stages) {
		if (!find(after.stages, key(b))) out.push_back(std::format("- stage \"{}\" ({})", b.name, agents(b)));
	}
	// the same stages in another order
	std::vector<std::string> order_before, order_after;
	for (const auto& b : before.stages) {
		if (find(after.stages, key(b))) order_before.push_back(b.name);
	}
	for (const auto& s : after.stages) {
		if (find(before.stages, key(s))) order_after.push_back(s.name);
	}
	if (order_before.size() == order_after.size() && order_before != order_after) {
		std::vector<std::string> keys_b, keys_a;
		for (const auto& n : order_before) keys_b.push_back(scope::fold(trim(n)));
		for (const auto& n : order_after) keys_a.push_back(scope::fold(trim(n)));
		if (keys_b != keys_a) out.push_back("order: " + join(order_before, kArrow) + "  \xE2\x9F\xB6  " + join(order_after, kArrow));
	}
	const std::vector<std::string>* vb[] = { &before.vocab.ok, &before.vocab.warn, &before.vocab.error };
	const std::vector<std::string>* va[] = { &after.vocab.ok, &after.vocab.warn, &after.vocab.error };
	const char* kinds[] = { "ok", "warn", "error" };
	for (int i = 0; i < 3; ++i) {
		if (*vb[i] != *va[i]) out.push_back(std::format("status words ({}): {}{}{}", kinds[i], join(*vb[i]), kArrow, join(*va[i])));
	}
	if (before.summary != after.summary) out.push_back("summary: \"" + cut(before.summary, 50) + "\"" + kArrow + "\"" + cut(after.summary, 50) + "\"");
	if (before.git.who_commits != after.git.who_commits) out.push_back("who commits: " + before.git.who_commits + kArrow + after.git.who_commits);
	if (before.human_contact != after.human_contact) out.push_back("asks the user: " + join(before.human_contact) + kArrow + join(after.human_contact));
	if (before.has_orchestrator != after.has_orchestrator)
		out.push_back(std::string("your own orchestrator: ") + (before.has_orchestrator ? "yes" : "no") + kArrow + (after.has_orchestrator ? "yes" : "no"));
	return out;
}

Change workflow_set(TeamStore& store, const Json& args) {
	Change c;
	const team::WorkflowProfile* current = store.workflow();
	if (!current) {
		c.error = "Your workflow was not read yet: start a session once (Maestro reads it then), then try again.";
		return c;
	}
	const team::WorkflowProfile before = *current;
	team::WorkflowProfile after = before;
	const std::vector<EngineInfo> engines = store.engines(false, "");
	if (!apply_workflow(after, args, store.members(), engines, store.default_engine(), c.error, c.notes)) return c;
	c.diff = workflow_diff(before, after, engines);
	if (c.diff.empty()) {
		c.done = "Nothing changes: the workflow is already so.";
		return c;
	}
	c.title = "Change your workflow?";
	c.card = c.diff.size() == 1 ? std::string("Workflow changed") : std::format("Workflow changed ({} changes)", c.diff.size());
	std::string now;
	for (size_t i = 0; i < after.stages.size(); ++i) now += std::format("\n{}. {}: {}", i + 1, after.stages[i].name, stage_text(after.stages[i], engines));
	c.done = "Applied to the workflow (Maestro follows it from the next session). The stages now:" + (now.empty() ? std::string(" none") : now) +
		"\nThe user can undo it from the assistant's card.";
	TeamStore* s = &store;
	c.apply = [s, after](std::string& error) { return s->set_workflow(after, error); };
	c.undo = [s, before] {
		std::string error;
		s->set_workflow(before, error);
	};
	return c;
}

} // namespace ed::assistant
