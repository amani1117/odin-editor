// Unit tests of the Odin Assistant's team and workflow tools (assistant/team_tools): finding a
// teammate / an engine / a model from what the user said, each tool against a fake team kept in an
// isolated config folder (files written and read back as the Team does), the workflow's ops, the
// diffs the approval card shows, Undo.
#include "assistant/team_tools.hpp"

#include "core/files.hpp"
#include "core/json.hpp"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <map>
#include <string>
#include <vector>

namespace {

int g_failures = 0;
int g_checks = 0;

#define CHECK(condition)                                                                       \
	do {                                                                                       \
		++g_checks;                                                                            \
		if (!(condition)) {                                                                    \
			++g_failures;                                                                      \
			std::fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #condition); \
		}                                                                                      \
	} while (0)

namespace fs = std::filesystem;
namespace as = ed::assistant;
namespace team = ed::team;
using ed::Json;

bool has_line(const std::vector<std::string>& lines, std::string_view part) {
	return std::any_of(lines.begin(), lines.end(), [&](const std::string& l) { return l.find(part) != std::string::npos; });
}

std::string read(const fs::path& p) {
	std::string text;
	ed::files::read(p, text);
	return text;
}

// The team as the editor keeps it, in `dir`: built-in ones (changes in <dir>/teammates/<id>.md), the
// user's agents (their own files, Odin's overrides in looks.json), a plugin's
class FakeStore final : public as::TeamStore {
public:
	explicit FakeStore(fs::path dir) : dir_(std::move(dir)) {
		fs::create_directories(dir_ / "teammates");
		fs::create_directories(dir_ / "claude" / "agents");
		team::Teammate maestro;
		maestro.id = "maestro";
		maestro.name = "Maestro";
		maestro.role = "orchestrator";
		maestro.scope = team::Scope::BuiltIn;
		maestro.orchestrator = true;
		maestro.description = "Plans the work and hands each step to the right teammate.";
		team::Teammate revi = maestro;
		revi.id = "revi";
		revi.name = "Revi";
		revi.role = "reviewer";
		revi.orchestrator = false;
		revi.enabled = false; // the starter pack is off
		revi.description = "Reviews a change: bugs, risks, missing tests.";
		team::Teammate fixo = revi;
		fixo.id = "fixo";
		fixo.name = "Fixo";
		fixo.role = "fixer";
		team::Teammate bugsy = revi;
		bugsy.id = "bugsy";
		bugsy.name = "Bugsy";
		bugsy.role = "debugger";
		builtins_ = { maestro, revi, fixo, bugsy };
		// the user's own agent: its file
		team::Teammate mine;
		mine.id = "code-reviewer";
		mine.name = "code-reviewer";
		mine.role = "your agent";
		mine.scope = team::Scope::User;
		mine.description = "Reviews code for style and correctness.";
		mine.model = "sonnet";
		mine.instructions = "Review the diff.";
		mine.file = dir_ / "claude" / "agents" / "code-reviewer.md";
		ed::files::write(mine.file, team::to_markdown(mine, false));
		team::Teammate plug = mine;
		plug.id = "tools:linter";
		plug.name = "linter";
		plug.scope = team::Scope::Plugin;
		plug.plugin = "tools";
		plug.file = dir_ / "plugin" / "linter.md";
		plug.role = "from tools";
		others_ = { mine, plug };
		reload();
		team::WorkflowProfile p;
		p.source = "review";
		p.hash = "h";
		p.stages = { { "implement", { "fixo" }, "", 0, "", "" }, { "review", { "revi" }, "fixo", 3, "", "" }, { "commit", { "gito" }, "", 0, "", "" } };
		p.vocab = team::default_vocab();
		profile_ = p;
	}

	std::vector<team::Teammate> members() const override { return members_; }
	bool owns_file(const team::Teammate& t) const override { return team::editor_own(t); }
	bool overridden(const std::string& id) const override {
		const Json looks = Json::parse(read(looks_file())).value_or(Json::object());
		return looks["agents"].has(id) && (!looks["agents"][id]["engine"].as_string().empty() || !looks["agents"][id]["model"].as_string().empty());
	}
	bool starter_pack() const override { return false; }
	std::string default_engine() const override { return "claude"; }
	std::string config_engine_name() const override { return config_name_; }
	std::string config_name_; // "" not known: the agent's file says
	std::vector<as::EngineInfo> engines(bool refresh, const std::string& only) override {
		refreshed_ = refresh ? (only.empty() ? std::string("all") : only) : refreshed_;
		as::EngineInfo claude{ "claude", "Claude Code", "Claude", "claude", true, "ready", "", "", {}, true, false, "", true };
		claude.models = { { "default", "Default (recommended)", "claude-opus-5-5" }, { "opus", "Opus 5.5", "claude-opus-5-5" },
			{ "fable", "Fable 5.2", "claude-fable-5-2" }, { "sonnet", "Sonnet 5.5", "claude-sonnet-5-5" }, { "haiku", "Haiku 5.5", "claude-haiku-5-5" },
			{ "claude-opus-5", "Opus 5", "claude-opus-5" } };
		as::EngineInfo codex{ "codex", "Codex", "Codex", "codex-acp", true, "ready", "codex login", "", {}, true, false, "", false };
		codex.models = { { "astra", "Astra", "" }, { "nova", "Nova", "" } };
		as::EngineInfo agy{ "agy", "Antigravity", "Antigravity", "agy", true, "ready", "", "", {}, true, false, "", false };
		agy.models = { { "gemini-4-hydrogen-high", "Gemini 4 Hydrogen (High)", "" }, { "gemini-4-hydrogen-xhigh", "Gemini 4 Hydrogen (XHigh)", "" },
			{ "gemini-4-hydrogen-medium", "Gemini 4 Hydrogen (Medium)", "" }, { "gemini-4-hydrogen-low", "Gemini 4 Hydrogen (Low)", "" } };
		as::EngineInfo opencode{ "opencode", "OpenCode", "OpenCode", "opencode", false, "missing", "", "npm i -g opencode-ai", {}, false, false, "", false };
		return { claude, codex, agy, opencode };
	}
	bool set_engine_model(const std::string& id, const std::string& engine, const std::string& model, std::string& error) override {
		++calls_["set_engine_model"];
		const team::Teammate* t = find(id);
		if (!t) {
			error = "no teammate " + id;
			return false;
		}
		if (owns_file(*t)) {
			team::Teammate c = *t;
			c.engine = engine;
			c.model = model;
			return save(c, error, true);
		}
		Json looks = Json::parse(read(looks_file())).value_or(Json::object({ { "agents", Json::object() } }));
		Json entry = looks["agents"][id].is_object() ? looks["agents"][id] : Json::object({ { "enabled", t->enabled } });
		entry.set("engine", engine);
		entry.set("model", model);
		looks.member("agents").set(id, entry);
		ed::files::write(looks_file(), looks.dump());
		reload();
		return true;
	}
	bool set_enabled(const std::string& id, bool enabled, std::string& error) override {
		++calls_["set_enabled"];
		const team::Teammate* t = find(id);
		if (!t) return false;
		team::Teammate c = *t;
		c.enabled = enabled;
		return save(c, error, false);
	}
	bool save(const team::Teammate& t, std::string& error, bool write_definition) override {
		++calls_["save"];
		if (!owns_file(t)) {
			Json looks = Json::parse(read(looks_file())).value_or(Json::object({ { "agents", Json::object() } }));
			Json entry = looks["agents"][t.id].is_object() ? looks["agents"][t.id] : Json::object();
			entry.set("enabled", t.enabled);
			looks.member("agents").set(t.id, entry);
			ed::files::write(looks_file(), looks.dump());
			if (write_definition && t.scope != team::Scope::Plugin) ed::files::write(t.file, team::to_markdown(t, false));
			reload();
			return true;
		}
		if (!ed::files::write(personal_file(t.id), team::to_markdown(t))) {
			error = "cannot write";
			return false;
		}
		reload();
		return true;
	}
	fs::path personal_file(const std::string& id) const override { return dir_ / "teammates" / (id + ".md"); }
	fs::path looks_file() const { return dir_ / "teammates" / "looks.json"; }
	std::vector<fs::path> files_of(const std::string& id) const override {
		std::vector<fs::path> out = { personal_file(id), looks_file() };
		if (const team::Teammate* t = find(id); t && !t->file.empty() && t->file != out.front()) out.push_back(t->file);
		return out;
	}
	void reload() override {
		std::vector<team::Teammate> list = builtins_;
		for (auto& t : list) {
			if (auto f = team::parse_markdown(read(personal_file(t.id)))) {
				const bool orch = t.orchestrator;
				t = *f;
				t.scope = team::Scope::BuiltIn;
				t.orchestrator = orch;
				t.file = personal_file(t.id);
				if (!orch) t.enabled = false; // the starter pack is off
			}
		}
		for (const auto& e : fs::directory_iterator(dir_ / "teammates")) {
			if (e.path().extension() != ".md") continue;
			const std::string id = e.path().stem().string();
			if (std::any_of(list.begin(), list.end(), [&](const team::Teammate& t) { return t.id == id; })) continue;
			if (auto f = team::parse_markdown(read(e.path()))) {
				f->scope = team::Scope::Personal;
				f->file = e.path();
				list.push_back(*f);
			}
		}
		const Json looks = Json::parse(read(looks_file())).value_or(Json::object());
		for (team::Teammate t : others_) {
			if (auto f = team::parse_markdown(read(t.file))) {
				t.description = f->description;
				t.tools = f->tools;
				t.model = f->model;
			}
			const Json& l = looks["agents"][t.id];
			if (l.is_object()) {
				if (l["enabled"].is_bool()) t.enabled = l["enabled"].as_bool();
				if (!l["engine"].as_string().empty()) t.engine = l["engine"].as_string();
				if (!l["model"].as_string().empty()) t.model = l["model"].as_string();
			}
			list.push_back(t);
		}
		members_ = list;
	}
	std::vector<team::EngineSkills> engine_skills() const override {
		return { { "claude", "Claude Code", { { "deploy", "Deploys", "user" } } }, { "codex", "Codex", { { "lint", "Lints", "user" } } } };
	}
	const team::WorkflowProfile* workflow() override { return &profile_; }
	bool set_workflow(const team::WorkflowProfile& p, std::string&) override {
		++calls_["set_workflow"];
		profile_ = p;
		profile_.source = "edited";
		return true;
	}

	const team::Teammate* find(const std::string& id) const {
		for (const auto& t : members_) {
			if (t.id == id) return &t;
		}
		return nullptr;
	}

	fs::path dir_;
	std::vector<team::Teammate> builtins_, others_, members_;
	team::WorkflowProfile profile_;
	std::map<std::string, int> calls_;
	std::string refreshed_;
};

void test_resolution(FakeStore& store) {
	const auto engines = store.engines(false, "");
	auto engine = [&](const char* q) { return as::resolve_engine(q, engines); };
	CHECK(engine("agy").found && engine("agy").value == "agy");
	CHECK(engine("Antigravity").value == "agy" && engine("antigravity").found);
	CHECK(engine("codex").value == "codex" && engine("Codex").value == "codex");
	CHECK(engine("Claude Code").value == "claude" && engine("claude").value == "claude");
	CHECK(engine("default").found && engine("default").value.empty());
	CHECK(engine("session").found && engine("").value.empty());
	CHECK(!engine("cursor").found && engine("cursor").error.find("agy") != std::string::npos);
	CHECK(engine("open").value == "opencode");
	{
		const as::Pick p = engine("c"); // claude, codex, opencode... hold a "c"
		CHECK(!p.found && p.candidates.size() > 1);
	}

	auto model = [&](const char* engine_id, const char* q) {
		const as::EngineInfo* e = nullptr;
		for (const auto& i : engines) {
			if (i.id == engine_id) e = &i;
		}
		return as::resolve_model(q, e);
	};
	CHECK(model("agy", "gemini 4 hydrogen low").value == "gemini-4-hydrogen-low");
	CHECK(model("agy", "gemini-4-hydrogen-low").value == "gemini-4-hydrogen-low");
	CHECK(model("agy", "gemini low").value == "gemini-4-hydrogen-low");
	CHECK(model("agy", "Gemini 4 Hydrogen (High)").value == "gemini-4-hydrogen-high");
	CHECK(model("agy", "hydrogen high").value == "gemini-4-hydrogen-high"); // not xhigh
	{
		const as::Pick p = model("agy", "gemini hydrogen");
		CHECK(!p.found && p.candidates.size() == 4 && p.error.find("Several") != std::string::npos);
	}
	CHECK(model("claude", "Opus 5.5").value == "opus");
	CHECK(model("claude", "opus").value == "opus");
	CHECK(model("claude", "claude-opus-5").value == "claude-opus-5");
	CHECK(model("claude", "haiku").value == "haiku");
	CHECK(model("claude", "fable").value == "fable");
	CHECK(model("claude", "default").found && model("claude", "default").value.empty());
	CHECK(model("codex", "Astra").value == "astra");
	{
		const as::Pick p = model("codex", "gpt-9");
		CHECK(!p.found && p.error.find("astra") != std::string::npos && p.error.find("nova") != std::string::npos);
	}
	{
		// Claude Code listing only its "default" (it points at Opus today) and the aliases: "Opus 5.5" is the alias
		as::EngineInfo c{ "claude", "Claude Code", "Claude", "claude", true, "ready", "", "", {}, true, false, "", true };
		c.models = { { "default", "Default (Opus 5.5)", "claude-opus-5-5" }, { "opus", "Opus", "" }, { "haiku", "Haiku", "" } };
		CHECK(as::resolve_model("Opus 5.5", &c).value == "opus");
		CHECK(as::resolve_model("Default (Opus 5.5)", &c).value == "default");
	}
	// no list known: the words as an id
	CHECK(as::resolve_model("foo bar low", nullptr).value == "foo-bar-low");
	CHECK(as::resolve_model("some-model", nullptr).value == "some-model");

	const auto members = store.members();
	CHECK(as::resolve_teammate("Revi", members).value == "revi");
	CHECK(as::resolve_teammate("o Revi", members).value == "revi");
	CHECK(as::resolve_teammate("@revi", members).value == "revi");
	CHECK(as::resolve_teammate("odin:revi", members).value == "revi");
	CHECK(as::resolve_teammate("the agent Maestro", members).value == "maestro");
	CHECK(as::resolve_teammate("Mae", members).value == "maestro");
	CHECK(as::resolve_teammate("code reviewer", members).value == "code-reviewer");
	CHECK(as::resolve_teammate("linter", members).value == "tools:linter");
	{
		const as::Pick p = as::resolve_teammate("zelda", members);
		CHECK(!p.found && p.error.find("revi") != std::string::npos);
	}
	CHECK(as::source_of(members[0]) == "built-in" && as::source_of(*store.find("code-reviewer")) == "user" && as::source_of(*store.find("tools:linter")) == "plugin");
}

void test_reads(FakeStore& store) {
	const Json list = as::team_list(store);
	CHECK(list["teammates"].size() == store.members().size());
	CHECK(list["default_engine"].as_string() == "claude");
	const Json& revi = list["teammates"][1];
	CHECK(revi["id"].as_string() == "revi" && revi["source"].as_string() == "built-in" && !revi["enabled"].as_bool());
	CHECK(revi["effective_engine"].as_string() == "claude" && revi["effective_model"].as_string() == "default");
	CHECK(list["teammates"][0]["orchestrator"].as_bool());
	const Json mine = list["teammates"][4];
	CHECK(mine["id"].as_string() == "code-reviewer" && mine["source"].as_string() == "user" && mine["model"].as_string() == "sonnet");
	CHECK(mine["saved_as"].as_string().find("override") != std::string::npos);

	const Json engines = as::engines_list(store, Json::object());
	CHECK(engines["engines"].size() == 4 && !engines.has("note"));
	CHECK(engines["engines"][2]["id"].as_string() == "agy" && engines["engines"][2]["models"].size() == 4);
	CHECK(engines["engines"][3]["state"].as_string() == "missing" && engines["engines"][3]["install"].as_string().find("opencode") != std::string::npos);
	const Json agy = as::engines_list(store, Json::object({ { "engine", "antigravity" }, { "refresh", true } }));
	CHECK(agy["engines"].size() == 1 && agy["engines"][0]["models"][3]["value"].as_string() == "gemini-4-hydrogen-low");
	CHECK(agy.has("note") && store.refreshed_ == "agy");
	CHECK(as::engines_list(store, Json::object({ { "engine", "nope" } })).has("error"));

	const Json wf = as::workflow_get(store);
	CHECK(wf["stages"].size() == 3 && wf["stages"][1].as_string().find("2. review: revi") == 0);
	CHECK(wf["stages"][1].as_string().find("loops with fixo (max 3)") != std::string::npos);
	CHECK(wf["profile"]["stages"][1]["name"].as_string() == "review");
}

void test_teammate_set(FakeStore& store) {
	// "põe o Maestro no Opus 5.5": the editor's own teammate, saved in its file
	{
		as::Change c = as::teammate_set(store, Json::object({ { "id", "Maestro" }, { "model", "Opus 5.5" } }));
		CHECK(c.error.empty() && c.apply && c.title == "Change Maestro?");
		CHECK(has_line(c.diff, "model: default") && has_line(c.diff, "opus") && has_line(c.diff, "saved in its file"));
		CHECK(!fs::exists(store.personal_file("maestro")));
		std::string error;
		CHECK(c.apply(error));
		CHECK(store.find("maestro")->model == "opus" && read(store.personal_file("maestro")).find("model: opus") != std::string::npos);
		CHECK(c.card.find("Maestro") == 0 && c.done.find("Applied") == 0);
		c.undo();
		CHECK(!fs::exists(store.personal_file("maestro")) && store.find("maestro")->model.empty());
	}
	// the same again: nothing to apply
	{
		as::Change c = as::teammate_set(store, Json::object({ { "id", "maestro" }, { "model", "default" } }));
		CHECK(!c.apply && c.error.empty() && c.done.find("Nothing changes") == 0);
	}
	// another engine: the old engine's model goes
	{
		team::Teammate fixo = *store.find("fixo");
		fixo.model = "haiku";
		std::string error;
		CHECK(store.save(fixo, error, true));
		as::Change c = as::teammate_set(store, Json::object({ { "id", "fixo" }, { "engine", "codex" } }));
		CHECK(c.apply && has_line(c.diff, "engine:") && has_line(c.diff, "Codex") && has_line(c.diff, "model: haiku"));
		CHECK(has_line(c.notes, "haiku is no Codex model"));
		CHECK(c.apply(error) && store.find("fixo")->engine == "codex" && store.find("fixo")->model.empty());
		c.undo();
		CHECK(store.find("fixo")->model == "haiku" && store.find("fixo")->engine.empty());
		fs::remove(store.personal_file("fixo"));
		store.reload();
	}
	// the user's own agent: an Odin override, its file untouched
	{
		const std::string file_before = read(store.find("code-reviewer")->file);
		store.calls_.clear();
		as::Change c = as::teammate_set(store, Json::object({ { "id", "code reviewer" }, { "engine", "agy" }, { "model", "gemini low" } }));
		CHECK(c.apply && has_line(c.diff, "Antigravity") && has_line(c.diff, "gemini-4-hydrogen-low") && has_line(c.diff, "an Odin override"));
		std::string error;
		CHECK(c.apply(error));
		CHECK(store.calls_["set_engine_model"] == 1 && store.calls_["save"] == 0);
		CHECK(store.find("code-reviewer")->engine == "agy" && store.find("code-reviewer")->model == "gemini-4-hydrogen-low");
		CHECK(read(store.find("code-reviewer")->file) == file_before && store.overridden("code-reviewer"));
		c.undo();
		CHECK(store.find("code-reviewer")->engine.empty() && store.find("code-reviewer")->model == "sonnet" && !store.overridden("code-reviewer"));
	}
	// its description: only with write_file (the user said yes); a plugin's never
	{
		as::Change c = as::teammate_set(store, Json::object({ { "id", "code-reviewer" }, { "description", "Reviews code: style, correctness and tests, before a merge." } }));
		CHECK(!c.apply && c.error.find("write_file") != std::string::npos);
		CHECK(c.error.find("is your Claude Code agent") != std::string::npos); // its file is not Kiro's
		// the team reads Kiro's configuration: the owner is Kiro
		store.config_name_ = "Kiro";
		as::Change k = as::teammate_set(store, Json::object({ { "id", "code-reviewer" }, { "description", "Reviews code." } }));
		CHECK(k.error.find("is your Kiro agent") != std::string::npos && k.error.find("which Kiro uses everywhere") != std::string::npos);
		store.config_name_.clear();
		as::Change w = as::teammate_set(store, Json::object({ { "id", "code-reviewer" }, { "description", "Reviews code: style, correctness and tests, before a merge." },
												  { "write_file", true } }));
		CHECK(w.apply && has_line(w.diff, "rewrites your agent's file"));
		const std::string before = read(store.find("code-reviewer")->file);
		std::string error;
		CHECK(w.apply(error) && read(store.find("code-reviewer")->file).find("before a merge") != std::string::npos);
		w.undo();
		CHECK(read(store.find("code-reviewer")->file) == before);
		as::Change p = as::teammate_set(store, Json::object({ { "id", "linter" }, { "tools", Json::array({ "Read" }) } }));
		CHECK(!p.apply && p.error.find("plugin") != std::string::npos);
		as::Change r = as::teammate_set(store, Json::object({ { "id", "code-reviewer" }, { "role", "critic" } }));
		CHECK(!r.apply && !r.error.empty());
	}
	// on / off
	{
		as::Change c = as::teammate_set(store, Json::object({ { "id", "revi" }, { "enabled", true } }));
		CHECK(!c.apply && c.error.find("starter pack") != std::string::npos);
		as::Change m = as::teammate_set(store, Json::object({ { "id", "maestro" }, { "enabled", false } }));
		CHECK(!m.apply && m.error.find("always") != std::string::npos);
		store.calls_.clear();
		as::Change off = as::teammate_set(store, Json::object({ { "id", "code-reviewer" }, { "enabled", false } }));
		std::string error;
		CHECK(off.apply && off.apply(error) && store.calls_["set_enabled"] == 1 && !store.find("code-reviewer")->enabled);
		off.undo();
		CHECK(store.find("code-reviewer")->enabled);
	}
	// what cannot be found: the reason, the candidates
	{
		as::Change c = as::teammate_set(store, Json::object({ { "id", "revi" }, { "engine", "agy" }, { "model", "gemini hydrogen" } }));
		CHECK(!c.apply && c.error.find("Candidates") != std::string::npos && c.error.find("gemini-4-hydrogen-low") != std::string::npos);
		as::Change e = as::teammate_set(store, Json::object({ { "id", "revi" }, { "engine", "cursor" } }));
		CHECK(!e.apply && e.error.find("No engine") != std::string::npos);
		as::Change n = as::teammate_set(store, Json::object({ { "id", "nobody" }, { "model", "opus" } }));
		CHECK(!n.apply && n.error.find("No bot") != std::string::npos);
		as::Change i = as::teammate_set(store, Json::object({ { "id", "revi" }, { "engine", "opencode" } }));
		CHECK(i.apply && has_line(i.notes, "not installed"));
	}
}

// skills: the ones a bot relies on, checked against its engine's (a warning, never an error)
void test_skills(FakeStore& store) {
	as::Change c = as::teammate_set(store, Json::object({ { "id", "Maestro" }, { "skills", Json::array({ "deploy", "lint" }) } }));
	CHECK(c.error.empty() && c.apply && has_line(c.diff, "skills: none") && has_line(c.diff, "deploy, lint"));
	CHECK(has_line(c.notes, "lint is not on Claude Code"));
	std::string error;
	CHECK(c.apply(error) && read(store.personal_file("maestro")).find("skills: deploy, lint") != std::string::npos);
	const Json list = as::team_list(store);
	const Json& maestro = list["teammates"][0];
	CHECK(maestro["skills"].size() == 2 && maestro["skill_warnings"].size() == 1 && maestro["skill_warnings"][0].as_string().find("lint is not on Claude Code") == 0);
	CHECK(!list["teammates"][1].has("skills") && !list["teammates"][1].has("skill_warnings"));
	c.undo();
	CHECK(store.find("maestro")->skills.empty());
	// a new bot on Codex declaring both: lint is there, deploy is not
	as::Change n = as::teammate_create(store, Json::object({ { "name", "Linta" }, { "role", "linter" }, { "engine", "codex" },
												{ "description", "Lints a change and reports the problems; use it before a review." }, { "skills", "lint, deploy" } }));
	CHECK(n.apply && has_line(n.diff, "skills: lint, deploy") && has_line(n.notes, "deploy is not on Codex"));
	CHECK(n.apply(error) && store.find("linta") && (store.find("linta")->skills == std::vector<std::string>{ "lint", "deploy" }));
	n.undo();
	CHECK(!store.find("linta"));
}

void test_teammate_create(FakeStore& store) {
	{
		as::Change c = as::teammate_create(store, Json::object({ { "name", "Testa Codex" }, { "role", "testes" } }));
		CHECK(!c.apply && c.error.find("description") != std::string::npos);
	}
	{
		as::Change c = as::teammate_create(store, Json::object({ { "name", "Revi" }, { "role", "x" }, { "description", "y" } }));
		CHECK(!c.apply && c.error.find("teammate_set") != std::string::npos);
	}
	{
		as::Change c = as::teammate_create(store, Json::object({ { "name", "Testa Codex" }, { "role", "testes" }, { "mascot", "dragon" },
														{ "description", "Writes and runs the tests of a change; use it after code changes." } }));
		CHECK(!c.apply && c.error.find("mascot") != std::string::npos);
	}
	as::Change c = as::teammate_create(store, Json::object({ { "name", "Testa Codex" }, { "role", "testes" },
												{ "description", "Writes and runs the tests of a change; use it after code changes to cover them." },
												{ "engine", "codex" }, { "model", "astra" }, { "tools", Json::array({ "Read", "Grep", "Glob", "Bash" }) },
												{ "color", "#22c55e" } }));
	CHECK(c.error.empty() && c.apply && c.title == "Add Testa Codex to the team?");
	CHECK(has_line(c.diff, "+ bot Testa Codex (testa-codex): testes") && has_line(c.diff, "Codex \xC2\xB7 astra") && has_line(c.diff, "Read, Grep, Glob, Bash"));
	CHECK(has_line(c.diff, "#22c55e") && has_line(c.diff, "testa-codex.md"));
	std::string error;
	CHECK(c.apply(error));
	const team::Teammate* t = store.find("testa-codex");
	CHECK(t && t->engine == "codex" && t->model == "astra" && t->scope == team::Scope::Personal && t->tools.size() == 4 && t->enabled);
	CHECK(t && t->instructions.find("Testa Codex") != std::string::npos);
	c.undo();
	CHECK(!store.find("testa-codex") && !fs::exists(store.personal_file("testa-codex")));
}

void test_workflow(FakeStore& store) {
	const auto team = store.members();
	const auto engines = store.engines(false, "");
	// "substitui o Revi pelo agy com o modelo gemini 4 hydrogen low na etapa de review"
	{
		as::Change c = as::workflow_set(store, Json::parse(R"js({"ops":[{"op":"replace_agent","stage":"review","agent":"Revi","engine":"agy","model":"gemini 4 hydrogen low"}]})js").value());
		CHECK(c.error.empty() && c.apply && c.title == "Change your workflow?");
		CHECK(c.diff.size() == 1 && has_line(c.diff, "~ stage \"review\": runs on each bot's own engine") &&
			has_line(c.diff, "Antigravity \xC2\xB7 gemini-4-hydrogen-low"));
		std::string error;
		CHECK(c.apply(error));
		CHECK(store.profile_.stages[1].engine == "agy" && store.profile_.stages[1].model == "gemini-4-hydrogen-low" && store.profile_.source == "edited");
		CHECK((store.profile_.stages[1].agents == std::vector<std::string>{ "revi" }));
		CHECK(c.done.find("Antigravity") != std::string::npos);
		c.undo();
		CHECK(store.profile_.stages[1].engine.empty() && store.profile_.stages[1].model.empty());
	}
	// "pelo agy" as with: an engine, not a teammate
	{
		team::WorkflowProfile p = store.profile_;
		std::string error;
		std::vector<std::string> notes;
		CHECK(as::apply_workflow(p, Json::parse(R"js({"op":"replace_agent","stage":"review","agent":"revi","with":"agy","model":"gemini low"})js").value(), team,
			engines, "claude", error, notes));
		CHECK(p.stages[1].engine == "agy" && p.stages[1].model == "gemini-4-hydrogen-low" && p.stages[1].agents[0] == "revi");
	}
	// another teammate in its place (the loop that named it follows)
	{
		team::WorkflowProfile p = store.profile_;
		p.stages[1].loop_with = "revi";
		std::string error;
		std::vector<std::string> notes;
		CHECK(as::apply_workflow(p, Json::parse(R"js({"ops":[{"op":"replace_agent","agent":"revi","with":"Bugsy"}]})js").value(), team, engines, "claude", error, notes));
		CHECK((p.stages[1].agents == std::vector<std::string>{ "bugsy" }) && p.stages[1].loop_with == "bugsy");
		const auto diff = as::workflow_diff(store.profile_, p, engines);
		CHECK(has_line(diff, "bots revi \xE2\x86\x92 bugsy"));
	}
	// a double review: two stages on two engines, after "review"; then moved, renamed, removed
	{
		team::WorkflowProfile p = store.profile_;
		std::string error;
		std::vector<std::string> notes;
		const char* twice = R"js({"ops":[
			{"op":"add_stage","name":"review (Claude Fable)","agents":["revi"],"engine":"claude","model":"fable","after":"review"},
			{"op":"add_stage","name":"review (Codex astra)","agents":"Revi","engine":"codex","model":"astra","after":"review (Claude Fable)"}]})js";
		CHECK(as::apply_workflow(p, Json::parse(twice).value(), team, engines, "claude", error, notes));
		CHECK(p.stages.size() == 5 && p.stages[2].name == "review (Claude Fable)" && p.stages[3].engine == "codex" && p.stages[3].model == "astra");
		const auto diff = as::workflow_diff(store.profile_, p, engines);
		CHECK(diff.size() == 2 && has_line(diff, "+ stage \"review (Codex astra)\": revi \xC2\xB7 runs on Codex \xC2\xB7 astra"));
		team::WorkflowProfile q = p;
		const char* reshape = R"js({"ops":[{"op":"move_stage","stage":"commit","position":1},{"op":"rename_stage","stage":"implement","to":"build"},
			{"op":"remove_stage","stage":"review (Codex astra)"},{"op":"set_stage","stage":"review (claude fable)","engine":"default"}]})js";
		CHECK(as::apply_workflow(q, Json::parse(reshape).value(), team, engines, "claude", error, notes));
		CHECK(q.stages.size() == 4 && q.stages[0].name == "commit" && q.stages[1].name == "build" && q.stages[3].engine.empty());
		// fable kept: the stage's agents run on Claude Code (the default) anyway
		CHECK(q.stages[3].model == "fable");
		const auto d2 = as::workflow_diff(p, q, engines);
		CHECK(has_line(d2, "- stage \"review (Codex astra)\"") && has_line(d2, "+ stage \"build\"") && has_line(d2, "- stage \"implement\""));
	}
	// agents added / removed, the vocabulary, a full list of stages
	{
		team::WorkflowProfile p = store.profile_;
		std::string error;
		std::vector<std::string> notes;
		const char* edits = R"js({"ops":[{"op":"add_agent","stage":"review","agent":"code reviewer"},{"op":"remove_agent","stage":"implement","agent":"fixo"},
			{"op":"set_vocab","ok":["PRONTO","OK"]}]})js";
		CHECK(as::apply_workflow(p, Json::parse(edits).value(), team, engines, "claude", error, notes));
		CHECK(p.stages[1].agents.size() == 2 && p.stages[1].agents[1] == "code-reviewer" && p.stages[0].agents.empty());
		CHECK((p.vocab.ok == std::vector<std::string>{ "PRONTO", "OK" }));
		CHECK(has_line(as::workflow_diff(store.profile_, p, engines), "status words (ok)"));
		// the stage's engine for both: said back
		CHECK(as::apply_workflow(p, Json::parse(R"js({"op":"replace_agent","stage":"review","agent":"revi","engine":"codex"})js").value(), team, engines, "claude", error, notes));
		CHECK(has_line(notes, "other bots"));
		team::WorkflowProfile full = store.profile_;
		CHECK(as::apply_workflow(full, Json::parse(R"js({"stages":[{"name":"plan","agents":["maestro"]},{"name":"review","agents":["revi"],"engine":"agy","model":"gemini high"}]})js").value(),
			team, engines, "claude", error, notes));
		CHECK(full.stages.size() == 2 && full.stages[1].model == "gemini-4-hydrogen-high");
	}
	// what does not fit: an error that says why, nothing changed
	{
		auto fails = [&](const char* json, const char* part) {
			team::WorkflowProfile p = store.profile_;
			std::string error;
			std::vector<std::string> notes;
			const bool ok = as::apply_workflow(p, Json::parse(json).value(), team, engines, "claude", error, notes);
			if (ok || error.find(part) == std::string::npos) std::fprintf(stderr, "  %s -> %s\n", json, error.c_str());
			return !ok && error.find(part) != std::string::npos;
		};
		CHECK(fails(R"js({"op":"replace_agent","stage":"qa","agent":"revi","engine":"agy"})js", "No stage \"qa\""));
		CHECK(fails(R"js({"op":"replace_agent","stage":"review","agent":"fixo","engine":"agy"})js", "is not in the stage"));
		CHECK(fails(R"js({"op":"replace_agent","agent":"bugsy","engine":"agy"})js", "in no stage"));
		CHECK(fails(R"js({"op":"replace_agent","agent":"revi"})js", "needs agent and with"));
		CHECK(fails(R"js({"op":"add_stage","name":"Review"})js", "already"));
		CHECK(fails(R"js({"op":"add_agent","stage":"review","agent":"zelda"})js", "No bot"));
		CHECK(fails(R"js({"op":"explode"})js", "Unknown op"));
		CHECK(fails(R"js({})js", "needs ops"));
		CHECK(fails(R"js({"ops":[{"op":"add_stage","name":"x"},{"op":"set_stage","stage":"review","model":"gemini hydrogen","engine":"agy"}]})js", "op 2 (set_stage)"));
		team::WorkflowProfile two = store.profile_;
		two.stages.push_back({ "review 2", { "revi" }, "", 0, "", "" });
		std::string error;
		std::vector<std::string> notes;
		CHECK(!as::apply_workflow(two, Json::parse(R"js({"op":"set_stage","stage":"rev","engine":"agy"})js").value(), team, engines, "claude", error, notes) &&
			error.find("Several stages") != std::string::npos);
	}
	// nothing changes: no card
	{
		as::Change c = as::workflow_set(store, Json::parse(R"js({"op":"set_stage","stage":"review","engine":"default"})js").value());
		CHECK(!c.apply && c.error.empty() && c.done.find("Nothing changes") == 0);
	}
}

} // namespace

int main() {
	const fs::path tmp = fs::temp_directory_path() / ("odin_assistant_team_test_" + std::to_string(std::rand()));
	std::error_code error;
	fs::remove_all(tmp, error);
	{
		FakeStore store(tmp);
		test_resolution(store);
		test_reads(store);
		test_teammate_set(store);
		test_teammate_create(store);
		test_skills(store);
		test_workflow(store);
	}
	fs::remove_all(tmp, error);
	std::printf("%d checks, %d failures\n", g_checks, g_failures);
	return g_failures == 0 ? 0 : 1;
}
