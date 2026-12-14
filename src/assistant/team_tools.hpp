// The Odin Assistant's team and workflow tools (docs/features.md "Odin Assistant"): team_list,
// engines_list, workflow_get read; teammate_set, teammate_create, workflow_set change. Here: how a
// teammate / an engine / a model is found from what the user said ("agy", "o Revi", "gemini low"),
// the change each tool would make as a diff (the approval card in the assistant's drawer), and how
// it is applied and undone. The team is behind TeamStore: the app's Team in editor_bridge (the same
// calls the Team window makes), a fake in tests/unit_assistant_team.cpp. No UI.
#pragma once

#include "core/json.hpp"
#include "team/teammate.hpp"
#include "team/workflow.hpp"

#include <filesystem>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

namespace ed::assistant {

namespace fs = std::filesystem;

struct EngineModelInfo {
	std::string value, label, resolved; // "gemini-4-hydrogen-low", "Gemini 4 Hydrogen (Low)", ""
};

struct EngineInfo {
	std::string id, name, short_name; // "agy", "Antigravity", "Antigravity"
	std::string command;               // "agy": a word the user may call it by
	bool installed = false;
	std::string state; // "ready", "needs-login", "missing", "checking", "unknown"
	std::string login, install; // how to (hints)
	std::vector<EngineModelInfo> models;
	bool models_listed = false; // the engine listed them (cached); else the profile's few, or none known
	bool models_loading = false;
	std::string models_error;
	bool is_default = false;
};

// What the tools act on: the team (members, their files), the engines, the workflow profile.
class TeamStore {
public:
	virtual ~TeamStore() = default;
	virtual std::vector<team::Teammate> members() const = 0;
	// its engine / model saved in its own file (else an override of Odin's, its file untouched)
	virtual bool owns_file(const team::Teammate& t) const = 0;
	virtual bool overridden(const std::string& id) const = 0;
	virtual bool starter_pack() const = 0;
	virtual std::string default_engine() const = 0;
	// `refresh`: the engines asked for their models again (in the background; `only` one of them)
	virtual std::vector<EngineInfo> engines(bool refresh, const std::string& only) = 0;
	// the Team window's own paths
	virtual bool set_engine_model(const std::string& id, const std::string& engine, const std::string& model, std::string& error) = 0;
	virtual bool set_enabled(const std::string& id, bool enabled, std::string& error) = 0;
	virtual bool save(const team::Teammate& t, std::string& error, bool write_definition) = 0;
	// where a new / an editor-owned teammate is kept (<config>/teammates/<id>.md)
	virtual fs::path personal_file(const std::string& id) const = 0;
	// every file a change of `id` may write (its file, Odin's overrides): kept before, put back by Undo
	virtual std::vector<fs::path> files_of(const std::string& id) const = 0;
	virtual void reload() = 0;
	// the profile the workflow form edits (read now when it never was); nullptr: none
	virtual const team::WorkflowProfile* workflow() = 0;
	virtual bool set_workflow(const team::WorkflowProfile& p, std::string& error) = 0;
	// each engine's skills as the team keeps them (Team::engine_skills); an engine not in it: not known
	virtual std::vector<team::EngineSkills> engine_skills() const { return {}; }
	// whose configuration the team reads ("Claude Code", "Kiro": Team::config_engine_name); "" not known
	virtual std::string config_engine_name() const { return {}; }
};

// ---- finding what the user named ----
struct Pick {
	bool found = false;
	std::string value;                   // the id ("" for "the default" when found)
	std::string error;                   // why not (none / several)
	std::vector<std::string> candidates; // several fit: these (ask the user)
};
// "agy", "antigravity", "Codex", "claude code"; "", "default", "session" -> "" (the session's engine)
Pick resolve_engine(std::string_view query, const std::vector<EngineInfo>& engines);
// "gemini 4 hydrogen low", "gemini low", "Opus 5.5", "haiku" -> the engine's model id; "" / "default" -> "";
// no list known: the words joined as an id ("not verified" in `error` is not set; the caller notes it)
Pick resolve_model(std::string_view query, const EngineInfo* engine);
// "Revi", "revi", "o revi", "odin:revi", "Maestro"
Pick resolve_teammate(std::string_view query, const std::vector<team::Teammate>& team);
// "odin" (a teammate of the user's made in Odin), "built-in", "user", "project", "plugin"
std::string source_of(const team::Teammate& t);
// "Antigravity · gemini-4-hydrogen-low"; `none` when both are empty
std::string runs_on_text(const std::string& engine, const std::string& model, const std::vector<EngineInfo>& engines, std::string_view none);

// ---- the tools ----
struct Change {
	std::string error;              // nothing to apply: the tool's answer
	std::string title;              // the approval card's question ("Change Revi?")
	std::vector<std::string> diff;  // one line per change ("engine: Claude Code → Antigravity")
	std::vector<std::string> notes; // said back with the result (checks, a model not verified)
	std::function<bool(std::string& error)> apply;
	std::function<void()> undo;     // set by apply: back to how it was
	std::string card;               // the result card's line
	std::string done;               // the tool's answer once applied
};

Json team_list(TeamStore& store);
Json engines_list(TeamStore& store, const Json& args);
Json workflow_get(TeamStore& store);
// {id, engine?, model?, enabled?, role?, description?, tools?, skills?, write_file?}
Change teammate_set(TeamStore& store, const Json& args);
// {name, role, description, instructions?, engine?, model?, tools?, skills?, mascot?, color?, emoji?}
Change teammate_create(TeamStore& store, const Json& args);
// {ops: [{op, ...}]} (or one op inline), or a full {stages: [...]} plus status_vocab, summary...
Change workflow_set(TeamStore& store, const Json& args);

// the workflow's edits (workflow_set's ops) on a copy of the profile; false with `error`
bool apply_workflow(team::WorkflowProfile& p, const Json& args, const std::vector<team::Teammate>& team, const std::vector<EngineInfo>& engines,
	const std::string& default_engine, std::string& error, std::vector<std::string>& notes);
std::vector<std::string> workflow_diff(const team::WorkflowProfile& before, const team::WorkflowProfile& after, const std::vector<EngineInfo>& engines);

} // namespace ed::assistant
