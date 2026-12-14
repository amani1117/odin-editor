// The team of the editor: the built-in teammates (team/teammate.cpp), the user's own
// (<config>/teammates/<id>.md, also where a built-in one's changes are kept), the engine in
// use's own agents (engine::Setup::discover) and the project's (<root>/.claude/agents/<id>.md on
// Claude Code, <root>/.odin/agents on an engine that keeps none: shared through the repository).
// Hands them to Claude (an --agents file), draws their mascots in any color, keeps their notes.
#pragma once

#include "engine/engine_setup.hpp"
#include "team/claude_config.hpp"
#include "team/persona.hpp"
#include "team/teammate.hpp"
#include "team/workflow.hpp"

#include <Raven.h>

#include <filesystem>
#include <functional>
#include <list>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace ed {

namespace fs = std::filesystem;

// a presence row for the sidebar (team/presence, already worded)
struct PresenceLine {
	std::string id, mascot, color, text;
	int state = 0; // team::Presence::State
};

class EditorApp;
class TeamWindow;

class Team {
public:
	explicit Team(EditorApp& app);
	~Team();

	// read again (built-in + personal + the open workspace's projects)
	void reload();
	const std::vector<team::Teammate>& members() const { return members_; }
	const team::Teammate* find(std::string_view id_or_agent_type) const;
	// whoever did it: the teammate of a subagent type, else Maestro (the face of the main session)
	const team::Teammate& who(std::string_view subagent_type) const;
	const team::Teammate& maestro() const;
	// whose configuration the team reads: the engine in use's (engine::Setup: its own agents, skills, MCP
	// servers, instructions). Its id, its name ("Claude Code", "Codex"), the folder at a project's top a bot made
	// in Odin for the project goes in (".claude", ".kiro"; ".odin" for an engine that keeps no agents of its own)
	// and its agents folders as the UI names them ("~/.claude/agents", ".claude/agents"; "" none)
	std::string config_engine_id() const;
	std::string config_engine_name() const;
	std::string config_folder() const;
	std::string user_agents_label() const;
	std::string project_agents_label() const;
	// the open workspace's (local) projects, as an engine::Setup reads them
	engine::SetupContext setup_context() const;
	// the editor's own bots as `engine`'s own agents ("" the engine in use; engine::Setup::publish_agents:
	// Kiro, Antigravity, OpenCode), or removed from it; `message` says what was done or why not
	bool publish_bots(const std::string& engine, bool publish, std::string& message);

	// kept as a Markdown agent file (personal: <config>/teammates; project: <root>/.claude/agents).
	// An agent the editor did not make (user / project / plugin): its face, tone and on/off in the
	// editor's looks.json; its own file rewritten only with `write_definition` (the user confirmed;
	// never a plugin's)
	bool save(const team::Teammate& t, std::string& error, bool write_definition = true);
	// its engine and model (the Team window's quick switch): the editor's own teammates saved in their
	// file; an agent the editor did not make (the user's, a project's, a plugin's) gets an override in
	// the editor's looks.json, its own file untouched
	bool set_engine_model(const std::string& id, const std::string& engine, const std::string& model, std::string& error);
	// an agent the editor did not make whose engine / model the editor overrides
	bool overridden(const std::string& id) const;
	// its persona on other engines (team/persona.hpp: "" auto, "carry", "native:<name>"): the editor's own
	// bots in their file, an agent it did not make in its override (its file untouched)
	bool set_persona(const std::string& id, const std::string& persona, std::string& error);
	// an engine's own agents (its files, the open workspace's projects): the persona picker's list
	std::vector<team::NativeAgent> native_agents(const std::string& engine) const;
	// what a session of the bot on `engine` ("" the default one) gets: its native agent, or its definition carried
	team::PersonaPlan persona_plan(const team::Teammate& t, const std::string& engine) const;
	team::PersonaPlan persona_plan(const std::string& id, const std::string& engine) const;
	// its engine / model are saved in its own file (the editor's teammates, a project agent the editor
	// made); else they are an override of Odin's (looks.json), its file untouched
	bool owns_file(const team::Teammate& t) const;
	// in Maestro's roster or not (an agent the editor did not make: its file untouched)
	bool set_enabled(const std::string& id, bool enabled, std::string& error);
	// the editor's starter specialists (Revi, Fixo, Nó, Bugsy, Testa, Lancha) on or off
	bool starter_pack() const { return starter_pack_; }
	void set_starter_pack(bool on);
	// what the engine in use has besides the agents (for Maestro's roster)
	const std::vector<team::Skill>& skills() const { return skills_; }
	const std::vector<std::string>& mcp_servers() const { return mcp_servers_; }
	// each engine's skills (engine::Setup's discovery, read on a worker when the team is read again and
	// when the Engines window reads an engine): the roster's "Skills by engine", the bots' checks, handoffs
	const std::vector<team::EngineSkills>& engine_skills() const { return engine_skills_; }
	void set_engine_skills(team::EngineSkills skills);
	// the engine a bot runs on as its skills go: `engine`, else its own, else the default one
	std::string skills_engine(const team::Teammate& t, const std::string& engine = {}) const;
	// its declared skills its engine lacks (none when that engine's skills are not read yet)
	std::vector<std::string> missing_skills(const team::Teammate& t) const;
	// what the bot is told of its skills on `engine` (team::skills_handoff), "" nothing
	std::string skills_handoff(const team::Teammate& t, const std::string& engine) const;
	// Maestro's roster (claude_config's maestro_section); prefix: how the editor's own are named;
	// `session_engine`: the engine Maestro's session runs on ("" the default one)
	std::string maestro_roster(std::string_view prefix = {}, const std::string& session_engine = {}) const;
	// Maestro's whole prompt for a session on `session_engine` (its instructions or the adaptive thin layer,
	// tone, notes, the roster written for that engine): what it carries to an engine other than Claude Code
	std::string maestro_prompt(const std::string& session_engine) const;
	// the editor's own teammates as agent files for its Claude Code plugin (<id>.md, prompt included)
	std::vector<std::pair<std::string, std::string>> plugin_agents() const;
	// where the editor keeps a teammate of its own (<config>/teammates/<id>.md) and the overrides of the
	// agents it did not make (<config>/teammates/looks.json): the assistant's Undo keeps them before a change
	static fs::path personal_file(const std::string& id);
	static fs::path looks_file();
	// a built-in one goes back to how it comes; Maestro is never removed
	bool remove(const std::string& id, std::string& error);
	// the --agents file of the sessions the editor starts (written when the team changed)
	std::string agents_file();
	fs::path notes_file(const team::Teammate& t) const;
	std::string notes(const team::Teammate& t) const;
	// a line the teammate learned (the MCP tool `remember`)
	bool remember(const std::string& id, const std::string& text);

	// the mascot in a color, as a texture (cached per mascot and color)
	Rid texture(std::string_view mascot, std::string_view color);
	// a PNG of it for desktop notifications (<config>/cache/mascots/<mascot>-<color>.png)
	fs::path mascot_png(const team::Teammate& t);

	// the sidebar's TEAM: its mascots and, while a session works, who does what
	// (rows of team/presence from the session in front; spin: the animation step)
	void show_presence(const std::vector<struct PresenceLine>& lines, int spin);
	void refresh_strip();
	bool strip_hidden(); // the user hid TEAM & AGENTS (Settings › Sidebar)
	// the sidebar's TEAM rows fitted to its width again (called every frame; cheap when unchanged)
	void refit_strip();
	// each teammate's queued tasks (agentmsg): a count on its TEAM row (none: hidden)
	void set_queue_counts(std::map<std::string, size_t> counts);
	size_t queue_count(const std::string& id) const {
		auto it = queue_counts_.find(id);
		return it == queue_counts_.end() ? 0 : it->second;
	}

	// ---- the user's own workflow (team/workflow) ----
	// the profile of their setup: reviewed once per setup (a cheap model, in the background), a
	// heuristic one meanwhile; nullopt before anything was read
	const team::WorkflowProfile* workflow() const { return profile_ ? &*profile_ : nullptr; }
	bool reviewing() const { return reviewing_; }
	// Maestro follows the user's CLAUDE.md instead of the editor's orchestration rules
	bool adaptive() const;
	// the profile as the user wants it: approved, edited (JSON), reviewed again
	void approve_workflow();
	bool edit_workflow(const std::string& json, std::string& error);
	// the profile now: read (a cached review, else the heuristic one) when it never was
	const team::WorkflowProfile* read_workflow();
	void review_workflow(bool force);

	// a bot's form (the Team window's Edit bot)
	void edit(const std::string& id);
	// tests and screenshots (EDITOR_RUN "team:..."): the Team window's (team_window.hpp)
	void test(const std::string& command);

	// told when the team changed (saved, removed, reloaded)
	void listen(std::function<void()> fn) { listeners_.push_back(std::move(fn)); }

private:
	void changed();
	EditorApp& app_;
	std::unique_ptr<TeamWindow> window_;
	std::vector<team::Teammate> members_;
	std::map<std::string, Rid> textures_; // "mascot|#color"
	std::list<std::string> texture_order_; // most recently used first (the cache is bounded)
	std::vector<std::function<void()>> listeners_;
	bool agents_dirty_ = true;
	Rid strip_ = R_INVALID_ID, strip_lines_ = R_INVALID_ID;
	std::vector<std::pair<std::string, Rid>> strip_avatars_; // id, image
	std::string strip_signature_;
	static void on_strip_click(Rid, void* user_data);
	std::vector<std::string> strip_ids_;
	std::vector<std::pair<Rid, std::string>> strip_states_; // a row's state label, the teammate's role
	std::vector<std::pair<Rid, Rid>> strip_marks_; // a row's state dot and its word ("idle", "waiting")
	std::vector<std::string> strip_texts_; // what each row's second line says, before fitting
	std::map<std::string, size_t> queue_counts_;            // a teammate -> its queued tasks (agentmsg)
	std::vector<std::pair<Rid, Rid>> strip_queues_;          // a row's queue chip and its label
	float strip_width_ = 0.0f;
	std::string fit_strip_text(const std::string& text);
	std::string agents_path_;
	bool starter_pack_ = false; // off until the user turns it on: the roster is their own agents and Maestro
	std::vector<team::Skill> skills_;
	std::vector<std::string> mcp_servers_;
	std::vector<team::EngineSkills> engine_skills_;
	int skills_generation_ = 0;
	// every engine a bot runs on (and Claude Code, the default one): their skills read again on a worker
	void refresh_engine_skills();
	std::string discovery_stamp_; // the agent folders' times when read: a session start reads them again when they moved
	std::string discovery_stamp() const;
	void save_looks() const;
	struct LookEntry {
		std::string mascot, color, emoji, tone;
		bool enabled = true;
		std::string engine; // the engine its sessions run on ("" the default)
		std::string model;  // the model the editor runs it with ("" its file's)
		std::string persona; // its persona on other engines (team/persona.hpp; "" auto)
	};
	std::map<std::string, LookEntry> looks_;
	std::optional<team::WorkflowProfile> profile_;
	bool reviewing_ = false;
	std::string reviewed_hash_; // the setup a review ran (or runs) for
	std::shared_ptr<bool> alive_ = std::make_shared<bool>(true);
	fs::path profile_file(const std::string& hash) const;
	void save_profile() const;
	// the orchestrator's prompt for this mode (adaptive: a thin layer over the user's own setup), for a
	// session on `session_engine`
	std::vector<team::Teammate> roster_for_agents(std::string_view prefix, std::string& maestro_extra, const std::string& session_engine = {}) const;
	// how the texts name where the user's workflow is written (team::setup_source of the config engine)
	std::string setup_source() const;
};

} // namespace ed
