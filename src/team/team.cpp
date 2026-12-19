#include "team/team.hpp"
#include "core/brand.hpp"
#include "engine/engine.hpp"
#include "engine/engine_quick.hpp"
#include "session/session_model.hpp"
#include "session/text_fit.hpp"
#include "session/activity.hpp"

#include "app/editor_app.hpp"
#include "session/agent_protocol.hpp"
#include "core/assets.hpp"
#include "core/files.hpp"
#include "core/json.hpp"
#include "core/process.hpp"
#include "core/raven.hpp"
#include "core/toast.hpp"
#include "engine/engine_setup.hpp"
#include "hub/hub.hpp"
#include "panels/claude_integration.hpp"
#include "team/mascot_png.hpp"
#include "team/team_window.hpp"
#include "workspace/workspace.hpp"

#include <algorithm>
#include <cmath>
#include <chrono>
#include <cstdlib>
#include <ctime>
#include <format>

namespace ed {

namespace {

// a teammate's engine / model badge (TEAM rows): "Codex · astra", "Claude · fable"; "" on the session's engine with its default model
std::string runs_on(const team::Teammate& t) {
	if (t.engine.empty() && t.model.empty()) return {};
	std::string out = t.engine.empty() ? std::string() : engine::Registry::get().short_name(t.engine);
	if (!t.model.empty()) out += (out.empty() ? "" : " \xC2\xB7 ") + t.model;
	return out;
}
// whose configuration the team reads: the engine in use's (its own agents, skills, MCP servers and
// instructions, as its engine::Setup knows them), whatever engine that is
std::string config_id() { return engine::Registry::get().engine().id(); }
std::shared_ptr<const engine::Setup> config_setup() { return engine::setup_of(config_id()); }
} // namespace

namespace {

std::string esc(std::string_view text) {
	std::string out;
	for (char c : text) {
		switch (c) {
		case '&': out += "&amp;"; break;
		case '<': out += "&lt;"; break;
		case '>': out += "&gt;"; break;
		case '"': out += "&quot;"; break;
		default: out += c;
		}
	}
	return out;
}

fs::path personal_dir() { return files::config_dir() / "teammates"; }

std::vector<fs::path> md_files(const fs::path& dir) {
	std::vector<fs::path> out;
	std::error_code error;
	if (!fs::is_directory(dir, error)) return out;
	for (fs::directory_iterator it(dir, error), end; !error && it != end; it.increment(error)) {
		if (it->path().extension() == ".md" && !it->path().filename().string().ends_with(".memory.md")) out.push_back(it->path());
	}
	std::sort(out.begin(), out.end());
	return out;
}

} // namespace

Team::Team(EditorApp& app) : app_(app) {
	reload();
	window_ = std::make_unique<TeamWindow>(app_, *this);
	// the chat's agent cards name the teammate ("Revi · Review PlanService")
	static Team* self = nullptr;
	self = this;
	session::set_agent_namer([](std::string_view type) -> std::string {
		const team::Teammate* t = self ? self->find(type) : nullptr;
		return t ? t->name : std::string();
	});
	// the editor's plugin publishes the editor's own teammates (the terminal's claude has them too)
	panels::set_plugin_agents([this] { return plugin_agents(); });
	// another workspace: its projects' teammates
	app_.workspace().on_changed([this](bool) { reload(); });
}

Team::~Team() {
	*alive_ = false;
	panels::set_plugin_agents(nullptr);
	session::set_agent_namer(nullptr);
	for (auto& [key, texture] : textures_) {
		if (texture != R_INVALID_ID && Ris_initialized() && Rtexture_is_valid(texture)) Rtexture_destroy(texture);
	}
}

void Team::reload() {
	std::vector<team::Teammate> list = team::builtin_team();
	// the user's own, and their changes to the built-in ones (same id)
	for (const fs::path& file : md_files(personal_dir())) {
		std::string text;
		if (!files::read(file, text)) continue;
		auto t = team::parse_markdown(text);
		if (!t) continue;
		t->file = file;
		const auto it = std::find_if(list.begin(), list.end(), [&](const team::Teammate& b) { return b.id == t->id; });
		if (it != list.end()) {
			t->scope = team::Scope::BuiltIn;
			t->orchestrator = it->orchestrator;
			if (t->orchestrator) t->enabled = true; // Maestro is always there
			*it = std::move(*t);
		} else {
			t->scope = team::Scope::Personal;
			list.push_back(std::move(*t));
		}
	}
	// what the engine in use has (the user's agents, the project's, Claude Code's plugins'): listed with a
	// face, their files untouched; the engine loads them itself
	const auto config = config_setup();
	const engine::SetupContext ctx = setup_context();
	team::EngineSetup setup = config->discover(ctx);
	// the bots made in Odin for a project on an engine that keeps none of its own (<root>/.odin/agents)
	for (const fs::path& root : ctx.roots) {
		const fs::path odin = root / ".odin" / "agents";
		if (files::same_path(config->project_bots_dir(root), odin)) continue;
		for (const fs::path& file : md_files(odin)) {
			std::string text;
			if (!files::read(file, text)) continue;
			auto t = team::parse_markdown(text);
			if (!t || t->id.empty()) continue;
			t->file = file;
			t->scope = team::Scope::Project;
			if (std::none_of(setup.agents.begin(), setup.agents.end(), [&](const team::Teammate& o) { return o.id == t->id; })) setup.agents.push_back(std::move(*t));
		}
	}
	skills_ = std::move(setup.skills);
	mcp_servers_ = std::move(setup.mcp_servers);
	discovery_stamp_ = discovery_stamp();
	// the editor's sidecar: faces, tones and on/off of the agents it did not make, the starter pack
	looks_.clear();
	if (std::string text; files::read(personal_dir() / "looks.json", text)) {
		if (const auto j = Json::parse(text)) {
			starter_pack_ = (*j)["starter_pack"].is_bool() && (*j)["starter_pack"].as_bool();
			for (const auto& [id, v] : (*j)["agents"].members()) {
				LookEntry e;
				e.mascot = v["mascot"].as_string();
				e.color = v["color"].as_string();
				e.emoji = v["emoji"].as_string();
				e.tone = v["tone"].as_string();
				e.enabled = !v["enabled"].is_bool() || v["enabled"].as_bool();
				e.engine = v["engine"].as_string();
				e.model = v["model"].as_string();
				e.persona = v["persona"].as_string();
				looks_[id] = e;
			}
		}
	}
	std::vector<team::Look> taken;
	for (const auto& t : list) taken.push_back({ t.mascot, t.color });
	bool new_looks = false;
	for (team::Teammate& t : setup.agents) {
		// an agent the editor made in a project keeps the face in its file
		const bool own_keys = t.scope == team::Scope::Project && !t.role.empty();
		if (const auto it = looks_.find(t.id); it != looks_.end()) {
			if (!it->second.mascot.empty() && team::mascot(it->second.mascot)) t.mascot = it->second.mascot;
			if (team::parse_hex(it->second.color)) t.color = it->second.color;
			if (!it->second.emoji.empty()) t.emoji = it->second.emoji;
			if (!it->second.tone.empty()) t.tone = team::tone_from(it->second.tone);
			t.enabled = it->second.enabled;
			if (!it->second.engine.empty()) t.engine = it->second.engine;
			if (!it->second.model.empty()) t.model = it->second.model;
			if (!it->second.persona.empty()) t.persona = it->second.persona;
		} else if (!own_keys) {
			const team::Look look = team::assign_look(t.id, taken);
			t.mascot = look.mascot;
			t.color = look.color;
			t.tone = team::Tone::Normal;
			looks_[t.id] = LookEntry{ t.mascot, t.color, t.emoji, std::string(team::tone_key(t.tone)), true };
			new_looks = true;
		}
		if (t.role.empty()) t.role = t.scope == team::Scope::User ? "your agent" : t.scope == team::Scope::Plugin ? "from " + t.plugin : "project agent";
		taken.push_back({ t.mascot, t.color });
		list.push_back(std::move(t));
	}
	if (new_looks) save_looks();
	// the starter pack off: its specialists out of the roster (Maestro stays)
	if (!starter_pack_) {
		for (team::Teammate& t : list) {
			if (t.scope == team::Scope::BuiltIn && !t.orchestrator) t.enabled = false;
		}
	}
	members_ = std::move(list);
	changed();
	refresh_engine_skills();
}

void Team::refresh_engine_skills() {
	std::vector<std::string> ids = { engine::Registry::get().default_id() };
	for (const team::Teammate& t : members_) {
		if (!t.engine.empty()) ids.push_back(engine::Registry::get().engine(t.engine).id());
	}
	std::sort(ids.begin(), ids.end());
	ids.erase(std::unique(ids.begin(), ids.end()), ids.end());
	std::vector<std::shared_ptr<const engine::Setup>> setups;
	for (const std::string& id : ids) setups.push_back(engine::setup_of(id));
	engine::SetupContext ctx = setup_context();
	const int generation = ++skills_generation_;
	run_async_slow([this, alive = std::weak_ptr<bool>(alive_), setups = std::move(setups), ctx = std::move(ctx), generation] {
		std::vector<team::EngineSkills> found;
		for (const auto& setup : setups) {
			if (auto skills = engine::engine_skills(*setup, ctx)) found.push_back(std::move(*skills));
		}
		post_ui([this, alive, found = std::move(found), generation]() mutable {
			const auto a = alive.lock();
			if (!a || !*a || generation != skills_generation_) return;
			engine_skills_ = std::move(found);
			changed();
		});
	});
}

void Team::set_engine_skills(team::EngineSkills skills) {
	auto it = std::find_if(engine_skills_.begin(), engine_skills_.end(), [&](const team::EngineSkills& e) { return e.engine == skills.engine; });
	if (it == engine_skills_.end()) engine_skills_.push_back(std::move(skills));
	else if (it->skills.size() == skills.skills.size() &&
		std::equal(it->skills.begin(), it->skills.end(), skills.skills.begin(), [](const team::Skill& a, const team::Skill& b) { return a.name == b.name; }))
		return; // the same: nothing to redraw
	else *it = std::move(skills);
	changed();
}

std::string Team::skills_engine(const team::Teammate& t, const std::string& engine) const {
	return engine::Registry::get().engine(!engine.empty() ? engine : !t.engine.empty() ? t.engine : engine::Registry::get().default_id()).id();
}

std::vector<std::string> Team::missing_skills(const team::Teammate& t) const {
	return team::missing_skills(t, team::skills_of(engine_skills_, skills_engine(t)));
}

std::string Team::skills_handoff(const team::Teammate& t, const std::string& engine) const {
	const std::string id = skills_engine(t, engine);
	const team::EngineSkills* on = team::skills_of(engine_skills_, id);
	// an engine that lists its skills to the bot itself (Claude Code, Codex, Antigravity): only the ones the bot relies on
	return on ? team::skills_handoff(t, *on, !engine::setup_of(id)->profile().lists_skills) : std::string();
}

void Team::changed() {
	agents_dirty_ = true;
	refresh_strip();
	for (const auto& fn : listeners_) fn();
}

const team::Teammate* Team::find(std::string_view id_or_agent_type) const { return team::match_agent(members_, id_or_agent_type); }

std::string Team::config_engine_id() const { return config_id(); }
std::string Team::config_engine_name() const { return engine::Registry::get().engine(config_id()).name(); }
std::string Team::config_folder() const {
	// where a project's bots go, as a folder at the project's top (".claude", ".kiro", ".odin")
	const fs::path dir = config_setup()->project_bots_dir(fs::path());
	return dir.parent_path().empty() ? std::string(".odin") : files::generic(dir.parent_path());
}
std::string Team::user_agents_label() const { return config_setup()->user_agents_label(); }
std::string Team::project_agents_label() const { return config_setup()->project_agents_label(); }

engine::SetupContext Team::setup_context() const {
	std::vector<fs::path> roots;
	for (const WorkspaceRoot& root : app_.workspace().roots().list()) {
		if (!files::is_remote(root.path)) roots.push_back(root.path);
	}
	return engine::default_context(std::move(roots), Hub::editor_skills_dir());
}

const team::Teammate& Team::maestro() const {
	for (const auto& t : members_) {
		if (t.orchestrator) return t;
	}
	return members_.front();
}

const team::Teammate& Team::who(std::string_view subagent_type) const {
	if (const team::Teammate* t = find(subagent_type)) return *t;
	return maestro();
}

bool Team::owns_file(const team::Teammate& t) const {
	return team::editor_own(t) || (t.scope == team::Scope::Project && !t.role.empty() && !t.file.empty() && t.plugin.empty() && looks_.find(t.id) == looks_.end());
}

// the model an agent's own file says (an override of Odin's aside)
static std::string file_model(const team::Teammate& t) {
	std::string text;
	if (t.file.empty() || !files::read(t.file, text)) return {};
	const auto parsed = team::parse_markdown(text);
	return parsed ? parsed->model : std::string();
}

bool Team::save(const team::Teammate& in, std::string& error, bool write_definition) {
	team::Teammate t = in;
	if (!owns_file(t)) {
		// an agent the editor did not make: its face in the sidecar; its own file only when asked (never a
		// plugin's). Its engine / model override stays as it is (set_engine_model changes it)
		const auto before = looks_.find(t.id);
		const std::string kept_engine = before != looks_.end() ? before->second.engine : std::string();
		const std::string kept_model = before != looks_.end() ? before->second.model : std::string();
		looks_[t.id] = LookEntry{ t.mascot, t.color, t.emoji, std::string(team::tone_key(t.tone)), t.enabled, kept_engine, kept_model, t.persona };
		save_looks();
		if (write_definition && t.scope != team::Scope::Plugin && !t.file.empty()) {
			t.model = file_model(t); // Odin's override never goes into the agent's own file
			if (!files::write(t.file, team::to_markdown(t, false))) {
				error = "cannot write " + files::generic(t.file);
				return false;
			}
		}
		reload();
		return true;
	}
	if (t.id.empty()) t.id = team::make_id(t.name);
	fs::path file;
	if (t.scope == team::Scope::Project) {
		const auto& roots = app_.workspace().roots().list();
		if (roots.empty()) {
			error = "no project is open: save it as personal";
			return false;
		}
		file = (t.file.empty() || t.file.parent_path().filename() != "agents") ? config_setup()->project_bots_dir(roots.front().path) / (t.id + ".md") : t.file;
	} else {
		file = personal_dir() / (t.id + ".md");
	}
	std::error_code ec;
	fs::create_directories(file.parent_path(), ec);
	if (!files::write(file, team::to_markdown(t))) {
		error = "cannot write " + files::generic(file);
		return false;
	}
	// renamed / moved: the old file goes
	if (!in.file.empty() && !files::same_path(in.file, file) && in.scope != team::Scope::BuiltIn) fs::remove(in.file, ec);
	reload();
	return true;
}

bool Team::set_engine_model(const std::string& id, const std::string& engine, const std::string& model, std::string& error) {
	const team::Teammate* found = find(id);
	if (!found) {
		error = "no bot " + id;
		return false;
	}
	team::Teammate t = *found;
	if (owns_file(t)) {
		t.engine = engine; // "" the session's engine; "claude" pins Claude Code
		t.model = model;
		return save(t, error);
	}
	// the user's / a project's / a plugin's agent: Odin's override, never its file
	auto it = looks_.find(t.id);
	if (it == looks_.end()) it = looks_.emplace(t.id, LookEntry{ t.mascot, t.color, t.emoji, std::string(team::tone_key(t.tone)), t.enabled }).first;
	it->second.engine = engine;
	// the model its own file says already is no override
	it->second.model = it->second.engine.empty() && model == file_model(t) ? std::string() : model;
	save_looks();
	reload();
	return true;
}

bool Team::set_persona(const std::string& id, const std::string& persona, std::string& error) {
	const team::Teammate* found = find(id);
	if (!found) {
		error = "no bot " + id;
		return false;
	}
	team::Teammate t = *found;
	if (owns_file(t)) {
		t.persona = persona;
		return save(t, error);
	}
	auto it = looks_.find(t.id);
	if (it == looks_.end()) it = looks_.emplace(t.id, LookEntry{ t.mascot, t.color, t.emoji, std::string(team::tone_key(t.tone)), t.enabled }).first;
	it->second.persona = persona;
	save_looks();
	reload();
	return true;
}

std::vector<team::NativeAgent> Team::native_agents(const std::string& engine) const {
	const auto setup = engine::setup_of(engine::choice_engine(engine));
	if (!engine::runs_native_agents(setup->profile())) return {};
	return setup->native_agents(setup_context());
}

team::PersonaPlan Team::persona_plan(const team::Teammate& t, const std::string& engine) const {
	const std::string id = engine::Registry::get().engine(engine).id();
	// an Odin bot's whole prompt (its tone, how it signs, its notes); an agent file's own body
	// Maestro: its prompt generated for that engine (its roster, the adaptive layer when the user's setup orchestrates)
	const std::string prompt = t.orchestrator && id != "claude" ? maestro_prompt(id)
		: team::editor_own(t)                                    ? team::full_prompt(t, notes_file(t), notes(t))
																 : t.instructions;
	// the agent Odin published for it into the engine (Kiro's, Antigravity's, OpenCode's odin-<id>)
	const auto setup = engine::setup_of(id);
	bool published = false;
	if (setup->caps().publish && team::editor_own(t)) {
		std::error_code ec;
		const fs::path file = setup->published_agent(setup_context(), t.id);
		published = !file.empty() && fs::exists(file, ec);
	}
	team::PersonaPlan plan = team::plan_persona(t, id, native_agents(id), prompt, published);
	// its skills there go with its definition (a delegation's handoff then leaves them out: flow_center's host)
	if (plan.kind == team::PersonaPlan::Kind::Carried && !t.orchestrator) {
		if (const std::string skills = skills_handoff(t, id); !skills.empty()) {
			plan.carried += "\n" + skills;
			plan.skills_chars = skills.size() + 1;
		}
	}
	return plan;
}

team::PersonaPlan Team::persona_plan(const std::string& id, const std::string& engine) const {
	if (const team::Teammate* t = find(id)) return persona_plan(*t, engine);
	return {};
}

void Team::edit(const std::string& id) {
	if (window_) window_->edit(id);
}

void Team::test(const std::string& command) {
	if (window_) window_->test(command);
}

bool Team::overridden(const std::string& id) const {
	const auto it = looks_.find(id);
	return it != looks_.end() && (!it->second.engine.empty() || !it->second.model.empty());
}

fs::path Team::personal_file(const std::string& id) { return personal_dir() / (id + ".md"); }
fs::path Team::looks_file() { return personal_dir() / "looks.json"; }

bool Team::remove(const std::string& id, std::string& error) {
	const team::Teammate* t = find(id);
	if (!t) return false;
	if (t->orchestrator && t->file.empty()) {
		error = "Maestro is always on the team (you can change it)";
		return false;
	}
	if (t->file.empty()) {
		error = "a built-in bot: disable it instead";
		return false;
	}
	std::error_code ec;
	fs::remove(t->file, ec);
	if (ec) {
		error = ec.message();
		return false;
	}
	reload();
	return true;
}

fs::path Team::notes_file(const team::Teammate& t) const {
	if (t.scope == team::Scope::Project && !t.file.empty())
		return t.file.parent_path().parent_path() / "teammates" / (t.id + ".memory.md");
	return personal_dir() / (t.id + ".memory.md");
}

std::string Team::notes(const team::Teammate& t) const {
	std::string text;
	files::read(notes_file(t), text);
	// the last 6 KB: a long memory does not crowd the prompt
	if (text.size() > 6144) text = text.substr(text.size() - 6144);
	return text;
}

bool Team::remember(const std::string& id, const std::string& text) {
	const team::Teammate* t = find(id);
	if (!t || text.empty()) return false;
	const fs::path file = notes_file(*t);
	std::string notes;
	files::read(file, notes);
	const std::time_t now = std::time(nullptr);
	char day[16] = {};
	std::strftime(day, sizeof(day), "%Y-%m-%d", std::localtime(&now));
	notes += std::format("- {} {}\n", day, text);
	std::error_code ec;
	fs::create_directories(file.parent_path(), ec);
	const bool ok = files::write(file, notes);
	agents_dirty_ = true;
	return ok;
}

std::string Team::agents_file() {
	const fs::path file = personal_dir() / "agents.json";
	// an agent added or changed in ~/.claude/agents, a project or a plugin since: read again
	if (discovery_stamp() != discovery_stamp_) reload();
	// the user's own workflow: Maestro adapts to it (a cached review of this setup, else the heuristic
	// one while a review runs in the background)
	review_workflow(false);
	if (agents_dirty_ || agents_path_.empty()) {
		std::vector<std::pair<fs::path, std::string>> notes;
		for (const auto& t : members_) notes.emplace_back(notes_file(t), this->notes(t));
		std::error_code ec;
		fs::create_directories(file.parent_path(), ec);
		std::string extra;
		// Claude Code's --agents file: the roster written for a Claude Code session
		const std::vector<team::Teammate> roster = roster_for_agents({}, extra, "claude");
		files::write(file, team::agents_json(roster, notes, extra));
		agents_dirty_ = false;
		agents_path_ = files::generic(file);
	}
	return agents_path_;
}

bool Team::set_enabled(const std::string& id, bool enabled, std::string& error) {
	const team::Teammate* t = find(id);
	if (!t) return false;
	if (t->orchestrator && !enabled) {
		error = "Maestro is always on the team";
		return false;
	}
	team::Teammate copy = *t;
	copy.enabled = enabled;
	return save(copy, error, false);
}

void Team::set_starter_pack(bool on) {
	starter_pack_ = on;
	save_looks();
	reload();
}

void Team::save_looks() const {
	Json agents = Json::object();
	for (const auto& [id, e] : looks_) {
		Json entry = Json::object({ { "mascot", e.mascot }, { "color", e.color }, { "emoji", e.emoji }, { "tone", e.tone }, { "enabled", e.enabled } });
		if (!e.engine.empty()) entry.set("engine", Json(e.engine));
		if (!e.model.empty()) entry.set("model", Json(e.model));
		if (!e.persona.empty()) entry.set("persona", Json(e.persona));
		agents.set(id, std::move(entry));
	}
	std::error_code ec;
	fs::create_directories(personal_dir(), ec);
	files::write(personal_dir() / "looks.json", Json::object({ { "starter_pack", starter_pack_ }, { "agents", std::move(agents) } }).dump());
}

// the times of the folders agents come from: cheap, read when a session starts
std::string Team::discovery_stamp() const {
	std::string stamp;
	auto add = [&](const fs::path& dir) {
		std::error_code ec;
		const auto t = fs::last_write_time(dir, ec);
		stamp += ec ? std::string("-;") : std::to_string(static_cast<long long>(t.time_since_epoch().count())) + ";";
	};
	const engine::SetupContext ctx = setup_context();
	for (const fs::path& p : config_setup()->watched(ctx)) add(p);
	for (const fs::path& root : ctx.roots) add(root / ".odin" / "agents");
	return stamp;
}

std::string Team::maestro_roster(std::string_view prefix, const std::string& session_engine) const {
	engine::Registry& registry = engine::Registry::get();
	team::RosterFor on;
	on.session_engine = registry.engine(session_engine).id();
	on.session_name = registry.engine(on.session_engine).name();
	on.config_engine = config_engine_id();
	on.config_name = config_engine_name();
	on.config_folder = config_folder();
	on.user_agents = user_agents_label();
	on.project_agents = project_agents_label();
	// how the session's engine delegates, the instructions it reads itself
	// (the Setup held while its profile is read: setup_of returns a fresh one, gone at the end of the line)
	const auto setup = engine::setup_of(on.session_engine);
	const engine::EngineProfile& session = setup->profile();
	on.native_subagents = session.native_subagents;
	on.instructions = team::setup_source(on.session_engine, on.session_name, session.instructions_files);
	return team::maestro_section(members_, skills_, mcp_servers_, prefix, engine_skills_, on);
}

std::string Team::maestro_prompt(const std::string& session_engine) const {
	std::string extra;
	const std::vector<team::Teammate> roster = roster_for_agents({}, extra, session_engine);
	const auto m = std::find_if(roster.begin(), roster.end(), [](const team::Teammate& t) { return t.orchestrator; });
	if (m == roster.end()) return {};
	std::string out = team::full_prompt(*m, notes_file(*m), notes(*m));
	if (!extra.empty()) out += "\n" + extra;
	return out;
}

std::string Team::setup_source() const {
	return team::setup_source(config_engine_id(), config_engine_name(), config_setup()->profile().instructions_files);
}

bool Team::publish_bots(const std::string& engine_id, bool publish, std::string& message) {
	const std::string id = engine::choice_engine(engine_id);
	const auto setup = engine::setup_of(id);
	std::vector<engine::PublishedBot> bots;
	if (publish) {
		for (const team::Teammate& t : members_) {
			if (!team::editor_own(t) || !t.enabled) continue;
			// an Odin bot's whole prompt; Maestro's written for that engine (its roster, the adaptive layer)
			std::string prompt = t.orchestrator ? maestro_prompt(id) : team::full_prompt(t, notes_file(t), notes(t));
			bots.push_back({ t, std::move(prompt) });
		}
	}
	const engine::OpResult r = publish ? setup->publish_agents(setup_context(), bots) : setup->unpublish_agents(setup_context());
	message = r.ok ? r.command : r.error;
	return r.ok;
}

std::vector<std::pair<std::string, std::string>> Team::plugin_agents() const {
	std::vector<std::pair<std::string, std::string>> out;
	constexpr std::string_view kPrefix = "odin:";
	std::string extra;
	// the editor's Claude Code plugin: the roster written for a Claude Code session
	const std::vector<team::Teammate> roster = roster_for_agents(kPrefix, extra, "claude");
	for (const auto& t : roster) {
		if (!team::editor_own(t) || !t.enabled) continue;
		team::Teammate copy = t;
		copy.instructions = team::full_prompt(t, notes_file(t), notes(t));
		if (t.orchestrator && !extra.empty()) copy.instructions += "\n" + extra;
		out.emplace_back(t.id + ".md", team::to_markdown(copy, false));
	}
	return out;
}

Rid Team::texture(std::string_view mascot, std::string_view color) {
	const std::string key = std::format("{}|{}", mascot, color);
	auto touch = [&] {
		std::erase(texture_order_, key);
		texture_order_.push_front(key);
	};
	if (const auto it = textures_.find(key); it != textures_.end() && Rtexture_is_valid(it->second)) {
		touch();
		return it->second;
	}
	std::string svg;
	if (!assets::read(app_.ui_dir() / "icons" / "mascots" / (std::string(mascot) + ".svg"), svg)) return R_INVALID_ID;
	svg = team::recolor_svg(svg, mascot, color);
	const Rid t = Rtexture_create_from_svg(svg.data(), svg.size(), 1.0f);
	textures_[key] = t;
	touch();
	// bounded: the least recently used faces nobody on the team wears go (colors tried in the form,
	// teammates removed); the team's own faces stay, the widgets showing them keep valid textures
	constexpr size_t kMaxTextures = 128;
	for (auto it = texture_order_.end(); textures_.size() > kMaxTextures && it != texture_order_.begin();) {
		--it;
		const std::string& old = *it;
		if (old == key) continue;
		const bool worn = std::any_of(members_.begin(), members_.end(), [&](const team::Teammate& m) { return std::format("{}|{}", m.mascot, m.color) == old; });
		if (worn) continue;
		if (const auto found = textures_.find(old); found != textures_.end()) {
			if (found->second != R_INVALID_ID && Ris_initialized() && Rtexture_is_valid(found->second)) Rtexture_destroy(found->second);
			textures_.erase(found);
		}
		it = texture_order_.erase(it);
	}
	return t;
}

fs::path Team::mascot_png(const team::Teammate& t) {
	const std::string color = t.color.starts_with("#") ? t.color.substr(1) : t.color;
	const fs::path file = files::config_dir() / "cache" / "mascots" / std::format("{}-{}.png", t.mascot, color);
	std::error_code ec;
	if (fs::exists(file, ec)) return file;
	std::string svg;
	if (!assets::read(app_.ui_dir() / "icons" / "mascots" / (t.mascot + ".svg"), svg)) return {};
	const std::string png = team::mascot_png(team::recolor_svg(svg, t.mascot, t.color), 128);
	if (png.empty()) return {};
	fs::create_directories(file.parent_path(), ec);
	return files::write(file, png) ? file : fs::path();
}

} // namespace ed

namespace ed {

// TEAM in the sidebar: a header, the mascots in a row (a click: the Team window), and while a
// session works, one line per active teammate.
// TEAM & AGENTS hidden by the user (Settings › Sidebar: its pane out of the layout): no work for it
bool Team::strip_hidden() {
	const Rid pane = app_.widget("sec.team");
	return pane != R_INVALID_ID && Rwidget_get_visibility(pane) != R_VISIBLE;
}

void Team::refresh_strip() {
	if (strip_hidden()) return; // hidden (Settings › Sidebar): built when it shows again
	if (strip_ == R_INVALID_ID || !Rwidget_is_valid(strip_)) {
		strip_ = app_.widget("team.strip");
		if (strip_ == R_INVALID_ID) return;
		strip_signature_.clear();
	}
	std::string signature;
	for (const auto& t : members_) {
		if (t.enabled) signature += t.id + t.mascot + t.color + t.name + ";";
	}
	if (signature == strip_signature_) return;
	strip_signature_ = signature;
	Rwidget_clear_children(strip_);
	strip_avatars_.clear();
	strip_ids_.clear();
	size_t enabled = 0;
	for (const auto& t : members_) enabled += t.enabled ? 1 : 0;
	const std::string head = std::format(
		R"x(<HBox Spacing="4">
			<Button Style="Flat" OnClicked="team.show" Slot.Fill="1" Tooltip="Your team: who does what (Mod+Shift+T)"><Label Class="section">TEAM &amp; BOTS</Label></Button>
			<Border Class="chip" Padding="6,0" Slot.VAlign="Center"><Label Class="muted" FontSize="10">{}</Label></Border>
			<Button Style="Flat" OnClicked="board.show" Tooltip="Bots Board: what every bot does now, every task done (Mod+Alt+B)">▦</Button>
			<Button Style="Flat" OnClicked="team.new" Tooltip="New Bot...">+</Button>
		</HBox>)x",
		enabled);
	if (const Rid h = Rwidget_create_from_xml(head.c_str(), head.size()); h != R_INVALID_ID) Rwidget_add_child(strip_, h);
	// one row per teammate, in a list that scrolls: mascot, name and role, what it does now
	// it fills the section and scrolls inside it: a section shorter than its rows (a 1x screen at
	// [ui] scale 1.15, a long team) keeps them in it instead of drawing them over the next section
	const std::string list = R"(<ScrollBox Slot.Fill="1"><VBox Name="team.rows" Spacing="0"/></ScrollBox>)";
	const Rid scroll = Rwidget_create_from_xml(list.c_str(), list.size());
	const Rid rows = scroll != R_INVALID_ID ? Rwidget_find(scroll, "team.rows") : R_INVALID_ID;
	if (scroll != R_INVALID_ID) Rwidget_add_child(strip_, scroll);
	strip_states_.clear();
	strip_marks_.clear();
	strip_texts_.clear();
	strip_queues_.clear();
	for (const auto& t : members_) {
		if (!t.enabled || rows == R_INVALID_ID) continue;
		const std::string xml = std::format(
			R"(<Button Name="tm.{0}" Style="Flat" Tooltip="{1} · {2}"><HBox Spacing="8" Slot.Padding="4,2,4,2">
				<Image Name="img" Width="22" Height="22" Slot.VAlign="Center"/>
				<VBox Spacing="0" Slot.Fill="1" Slot.VAlign="Center">
					<Label FontSize="12" Wrap="false">{1}</Label>
					<Label Name="state" Class="dim" FontSize="10" Wrap="false">{3}</Label>
				</VBox>
				<Border Class="chip-cyan" Padding="5,0" Slot.VAlign="Center" Visibility="{5}"><Label Class="t-cyan" FontSize="9">{4}</Label></Border>
				<Border Name="qbox" Class="chip-amber" Padding="5,0" Slot.VAlign="Center" Visibility="Collapsed" Tooltip="Tasks in its queue: Bots Board › Queue"><Label Name="q" Class="t-amber" FontSize="9"></Label></Border>
				<Label Name="word" Class="dim" FontSize="10" Slot.VAlign="Center">idle</Label>
				<Label Name="dot" Class="t-emerald" FontSize="9" Slot.VAlign="Center" Visibility="Collapsed">●</Label>
			</HBox></Button>)",
			t.id, esc(t.name), esc(t.role), esc(t.role), esc(runs_on(t)), runs_on(t).empty() ? "Collapsed" : "Visible");
		const Rid r = Rwidget_create_from_xml(xml.c_str(), xml.size());
		if (r == R_INVALID_ID) continue;
		Rwidget_add_child(rows, r);
		const Rid img = Rwidget_find(r, "img");
		if (img != R_INVALID_ID) Rimage_set_texture(img, texture(t.mascot, t.color));
		strip_avatars_.emplace_back(t.id, img);
		strip_ids_.push_back(t.id);
		strip_states_.emplace_back(Rwidget_find(r, "state"), t.role);
		strip_marks_.emplace_back(Rwidget_find(r, "dot"), Rwidget_find(r, "word"));
		strip_queues_.emplace_back(Rwidget_find(r, "qbox"), Rwidget_find(r, "q"));
		Rbutton_set_clicked_callback(r, &Team::on_strip_click, this);
	}
	strip_lines_ = R_INVALID_ID; // what each one does shows in its own row
	set_queue_counts(queue_counts_);
}

void Team::set_queue_counts(std::map<std::string, size_t> counts) {
	queue_counts_ = std::move(counts);
	for (size_t i = 0; i < strip_ids_.size() && i < strip_queues_.size(); ++i) {
		const auto& [box, label] = strip_queues_[i];
		const size_t n = queue_count(strip_ids_[i]);
		set_visible(box, n > 0);
		if (n > 0) set_text(label, std::format("{} queued", n));
	}
}

void Team::on_strip_click(Rid, void* user_data) {
	auto* self = static_cast<Team*>(user_data);
	post_ui([self] { self->app_.commands().run("team.show"); });
}

// a row's second line fitted to the sidebar's width, with an ellipsis (Raven's labels just clip)
std::string Team::fit_strip_text(const std::string& text) {
	if (strip_ == R_INVALID_ID || !Rwidget_is_valid(strip_)) return text;
	float x = 0, y = 0, w = 0, h = 0;
	Rwidget_get_rect(strip_, &x, &y, &w, &h);
	strip_width_ = w;
	if (w <= 0.0f) return session::middle_ellipsis(text, 48);
	const float room = std::max(40.0f, w - 22.0f - 8.0f - 8.0f - 16.0f - 14.0f); // avatar, spacing, row padding, scroll bar
	const session::Measure measure = [](std::string_view piece) {
		float pw = 0, ph = 0;
		Rfont_measure_text(Rfont_get_default(), 10.0f, std::string(piece).c_str(), &pw, &ph);
		return pw;
	};
	return session::ellipsize_end(text, room, measure);
}

// the sidebar was resized: the rows' lines fitted again (cheap when the width did not change)
void Team::refit_strip() {
	if (strip_hidden()) return;
	if (strip_ == R_INVALID_ID || !Rwidget_is_valid(strip_)) return;
	float x = 0, y = 0, w = 0, h = 0;
	Rwidget_get_rect(strip_, &x, &y, &w, &h);
	if (w <= 0.0f || std::fabs(w - strip_width_) < 4.0f) return;
	for (size_t i = 0; i < strip_states_.size(); ++i) {
		const auto& [label, role] = strip_states_[i];
		if (label == R_INVALID_ID) continue;
		set_text(label, fit_strip_text(i < strip_texts_.size() && !strip_texts_[i].empty() ? strip_texts_[i] : role));
	}
}

void Team::show_presence(const std::vector<PresenceLine>& lines, int spin) {
	if (strip_hidden()) return; // hidden: no rows to update
	refresh_strip();
	(void)spin;
	// each teammate's row says what it does now (its role when it does nothing)
	for (size_t i = 0; i < strip_ids_.size() && i < strip_states_.size(); ++i) {
		const auto& [label, role] = strip_states_[i];
		if (label == R_INVALID_ID) continue;
		const auto it = std::find_if(lines.begin(), lines.end(), [&](const PresenceLine& l) { return l.id == strip_ids_[i]; });
		// the name is on the row already: "Maestro is waiting..." -> "waiting..."
		std::string text = it != lines.end() ? it->text : role;
		if (it != lines.end()) {
			const auto m = std::find_if(members_.begin(), members_.end(), [&](const team::Teammate& t) { return t.id == strip_ids_[i]; });
			if (m != members_.end() && text.starts_with(m->name + " is ")) text = text.substr(m->name.size() + 4);
			else if (m != members_.end() && text.starts_with(m->name + " ")) text = text.substr(m->name.size() + 1);
		}
		if (i >= strip_texts_.size()) strip_texts_.resize(i + 1);
		strip_texts_[i] = session::compact_step(text);
		set_text(label, fit_strip_text(strip_texts_[i]));
		// state 4: waiting for you; 7: paused by a usage limit (until its reset)
		const bool amber = it != lines.end() && (it->state == 4 || it->state == 7);
		set_class(label, "t-amber", amber);
		set_class(label, "t-cyan", it != lines.end() && !amber);
		set_class(label, "dim", it == lines.end());
		// at the right: a dot of its state (green at work, amber waiting for you), else "idle"
		if (i < strip_marks_.size()) {
			const auto& [dot, word] = strip_marks_[i];
			const bool working = it != lines.end() && !amber;
			const bool waiting = amber;
			set_visible(dot, working || waiting);
			set_class(dot, "t-emerald", working);
			set_class(dot, "t-amber", waiting);
			set_visible(word, !working);
			set_text(word, it != lines.end() && it->state == 7 ? "paused" : waiting ? "waiting" : "idle");
			set_class(word, "t-amber", waiting);
			set_class(word, "dim", !waiting);
		}
	}
	// the ones at work bob in their rows
	for (const auto& [id, img] : strip_avatars_) {
		if (img == R_INVALID_ID) continue;
		const bool busy = std::any_of(lines.begin(), lines.end(), [&](const PresenceLine& l) { return l.id == id && l.state <= 2; });
		const float dy = busy && (spin % 4 == 1 || spin % 4 == 2) ? 2.0f : 0.0f;
		Rslot_set_padding(img, 0.0f, 0.0f, 0.0f, dy);
		Rwidget_set_opacity(img, lines.empty() || busy || std::any_of(lines.begin(), lines.end(), [&](const PresenceLine& l) { return l.id == id; }) ? 1.0f : 0.55f);
	}
}

} // namespace ed

namespace ed {

// ---------------------------------------------------------------------------
//  The user's own workflow: reviewed once per setup, Maestro adapts to it
// ---------------------------------------------------------------------------

fs::path Team::profile_file(const std::string& hash) const { return files::config_dir() / "team" / ("profile-" + hash + ".json"); }

void Team::save_profile() const {
	if (!profile_ || profile_->hash.empty()) return;
	std::error_code ec;
	fs::create_directories(profile_file(profile_->hash).parent_path(), ec);
	files::write(profile_file(profile_->hash), team::profile_json(*profile_));
}

bool Team::adaptive() const { return team::adaptive_mode(app_.config().team_orchestrator, workflow()); }

std::vector<team::Teammate> Team::roster_for_agents(std::string_view prefix, std::string& maestro_extra, const std::string& session_engine) const {
	std::vector<team::Teammate> roster = members_;
	maestro_extra = maestro_roster(prefix, session_engine);
	// the stages the user set to run on another engine / model (the Workflow form): delegate with stage=<name>
	if (profile_) {
		if (const std::string stages = team::stage_overrides_prompt(*profile_); !stages.empty()) maestro_extra += "\n" + stages;
	}
	if (!adaptive()) return roster;
	engine::Registry& registry = engine::Registry::get();
	team::WorkflowOn on;
	on.source = setup_source();
	on.config_engine = config_engine_id();
	on.session_engine = registry.engine(session_engine).id();
	on.session_name = registry.engine(on.session_engine).name();
	// the user's own setup runs the show: Maestro is a thin layer (the roster for reference inside it)
	for (team::Teammate& t : roster) {
		if (t.orchestrator) t.instructions = team::adaptive_maestro_prompt(t, maestro_extra, on);
	}
	maestro_extra.clear();
	return roster;
}

void Team::approve_workflow() {
	if (!profile_) return;
	profile_->approved = true;
	save_profile();
	changed();
}

bool Team::edit_workflow(const std::string& json, std::string& error) {
	auto p = team::parse_profile(json);
	if (!p) {
		error = "Not a workflow profile (JSON with has_orchestrator, summary, stages...)";
		return false;
	}
	p->source = "edited";
	p->hash = profile_ ? profile_->hash : std::string();
	p->approved = true;
	profile_ = std::move(*p);
	save_profile();
	agents_dirty_ = true;
	changed();
	return true;
}

const team::WorkflowProfile* Team::read_workflow() {
	if (!profile_) review_workflow(false);
	return workflow();
}

// The setup is read (small files) where this is called; the review itself runs on a worker and
// never blocks: until it answers, a cached profile of the same setup or the heuristic one serves.
void Team::review_workflow(bool force) {
	const team::SetupText setup = config_setup()->setup_text(setup_context());
	if (!force && profile_ && profile_->hash == setup.hash && (reviewing_ || profile_->source != "heuristic")) return;
	if (!force) {
		std::string text;
		if (files::read(profile_file(setup.hash), text)) {
			if (auto cached = team::parse_profile(text)) {
				cached->hash = setup.hash;
				profile_ = std::move(*cached);
				agents_dirty_ = true;
				if (profile_->source != "heuristic") return;
			}
		}
	}
	if (!profile_ || profile_->hash != setup.hash) {
		profile_ = team::heuristic_profile(setup.text, setup_source());
		profile_->hash = setup.hash;
		agents_dirty_ = true;
	}
	if (reviewing_ && reviewed_hash_ == setup.hash) return;
	reviewing_ = true;
	reviewed_hash_ = setup.hash;
	changed();
	const fs::path cwd = files::config_dir() / "team" / "review";
	// the default engine's one-shot mode (Claude Code when it has none): no tools, no MCP, no session kept
	engine::QuickRequest request;
	request.prompt = setup.text;
	request.system_prompt = team::review_instructions(config_engine_name(), setup_source());
	// the engine's cheapest answer; on Claude Code (the default one, or the fallback of an engine without a
	// one-shot mode) [team] review_model instead of the tier's haiku
	request.tier = engine::Tier::Cheap;
	request.claude_model = app_.config().team_review_model;
	request.json = true;
	engine::QuickCommand command = setup.text.empty() ? engine::QuickCommand {} : engine::quick_command_for({}, request);
	// a stand-in claude (tests, a wrapper) when the review would run on Claude Code: the heuristic profile stays
	const char* stand_in = brand::env("CLAUDE_CMD");
	if (command.engine_id == "claude" && stand_in && *stand_in) command = {};
	std::weak_ptr<bool> alive = alive_;
	run_async([this, alive, setup, command, cwd] {
		std::optional<team::WorkflowProfile> reviewed;
		if (!command.argv.empty() && command.error.empty()) {
			const engine::QuickResult r = engine::run_quick(command, cwd);
			if (r.ok) reviewed = team::parse_profile(r.text);
		}
		post_ui([this, alive, setup, reviewed] {
			const auto a = alive.lock();
			if (!a || !*a) return;
			if (reviewed_hash_ == setup.hash) reviewing_ = false;
			// the user's own edits (the form, the assistant) made meanwhile stay
			if (!reviewed || (profile_ && (profile_->hash != setup.hash || profile_->source == "edited"))) {
				changed();
				return;
			}
			const bool first = !profile_ || profile_->source == "heuristic";
			team::WorkflowProfile p = *reviewed;
			p.source = "review";
			p.hash = setup.hash;
			p.approved = true; // the review is trusted as is: "Edit..." corrects it, nobody has to approve it
			profile_ = std::move(p);
			save_profile();
			agents_dirty_ = true;
			changed();
			if (first) {
				std::string line = profile_->has_orchestrator ? std::format("your {} runs its own orchestrator; Maestro follows it", setup_source())
														  : std::string("no orchestrator of your own; Maestro orchestrates your bots");
				const team::Teammate& m = maestro();
				// informative only (a later review after the setup changed updates the card silently)
				app_.toast().show_as(texture(m.mascot, m.color), Toast::Kind::Info, std::format("{} Maestro learned your workflow: {}", m.emoji, line));
			}
		});
	});
}

} // namespace ed
