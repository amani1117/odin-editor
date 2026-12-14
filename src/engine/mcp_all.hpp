// Every engine's MCP servers and skills as one list (the hub's MCP Servers and Skills views): each
// engine's own (engine::Setup, engine_setup.hpp) merged by name, one row per server / skill with the
// engines that have it. The Engines window keeps the per-engine view; this is the across-engines one.
//
// Reading runs on a worker (read_engine_mcp / read_engine_skills: the engine's files, its CLI);
// merging and filtering are pure (unit tested in tests/unit_engine_setup.cpp).
#pragma once

#include "engine/engine_setup.hpp"

#include <string>
#include <string_view>
#include <vector>

namespace ed::engine {

// one engine's MCP servers as read
struct EngineMcpList {
	std::string engine, name;        // "codex", "Codex"
	bool can_write = false;          // added / removed through its CLI
	std::vector<std::string> scopes; // where an added server can go (caps().mcp_scopes)
	std::vector<McpEntry> servers;
	std::string error;               // why it could not be read
};

// a server as one engine has it
struct McpOn {
	std::string engine, name; // the engine's id and short name
	bool can_write = false;   // its engine changes it through its CLI
	McpEntry entry;
};

// one server across engines: the same name on several engines (or in several scopes of one) is one row
struct McpRow {
	std::string name;
	std::vector<McpOn> on; // in the engines' order, then the scopes' as read
	// the engines that have it, once each, in order
	std::vector<std::string> engines() const;
	bool odin() const;     // the editor's own MCP server
	// the transport / command of the first engine's entry
	const McpEntry& first() const { return on.front().entry; }
};

// the rows of `lists` (in the lists' order), sorted by name (case-insensitive)
std::vector<McpRow> merge_mcp(const std::vector<EngineMcpList>& lists);
// `query` (lower case, "" all) in its name, an engine's id or name, its command / URL, a scope
bool mcp_row_matches(const McpRow& row, std::string_view query);
// where a server added "for every project" (`project` false) or "in this project" goes on an
// engine with `scopes`: "user" / "global", "project" / "workspace"; "" the engine has no such scope
std::string mcp_scope_for(const std::vector<std::string>& scopes, bool project);

// one engine's servers (a worker thread)
EngineMcpList read_engine_mcp(const Setup& setup, const std::string& short_name, const SetupContext& ctx);

// ---- skills ----
struct EngineSkillList {
	std::string engine, name;
	std::vector<SetupItem> skills;
};
struct SkillOn {
	std::string engine, name;
	SetupItem item;
};
struct SkillRow {
	std::string name, description; // the first engine's description
	std::vector<SkillOn> on;
	std::vector<std::string> engines() const;
};
std::vector<SkillRow> merge_skills(const std::vector<EngineSkillList>& lists);
bool skill_row_matches(const SkillRow& row, std::string_view query);
// one engine's skills (a worker thread); empty when the engine has none of its own
EngineSkillList read_engine_skills(const Setup& setup, const std::string& short_name, const SetupContext& ctx);

} // namespace ed::engine
