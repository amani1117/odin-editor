// Every engine's MCP servers and skills merged by name (mcp_all.hpp)
#include "engine/mcp_all.hpp"

#include <algorithm>
#include <cctype>
#include <map>

namespace ed::engine {

namespace {

std::string lower(std::string_view s) {
	std::string out(s);
	std::transform(out.begin(), out.end(), out.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
	return out;
}

bool has(std::string_view hay, std::string_view lower_query) { return lower(hay).find(lower_query) != std::string::npos; }

template <class Row, class On>
std::vector<std::string> engines_of(const std::vector<On>& on) {
	std::vector<std::string> out;
	for (const On& o : on)
		if (std::find(out.begin(), out.end(), o.engine) == out.end()) out.push_back(o.engine);
	return out;
}

template <class Row>
void sort_rows(std::vector<Row>& rows) {
	std::stable_sort(rows.begin(), rows.end(), [](const Row& a, const Row& b) {
		const std::string la = lower(a.name), lb = lower(b.name);
		return la != lb ? la < lb : a.name < b.name;
	});
}

} // namespace

std::vector<std::string> McpRow::engines() const { return engines_of<McpRow>(on); }
std::vector<std::string> SkillRow::engines() const { return engines_of<SkillRow>(on); }

bool McpRow::odin() const {
	return std::any_of(on.begin(), on.end(), [](const McpOn& o) { return o.entry.odin; });
}

std::vector<McpRow> merge_mcp(const std::vector<EngineMcpList>& lists) {
	std::vector<McpRow> rows;
	std::map<std::string, size_t> at; // name -> row
	for (const EngineMcpList& l : lists) {
		for (const McpEntry& e : l.servers) {
			if (e.name.empty()) continue;
			auto it = at.find(e.name);
			if (it == at.end()) {
				it = at.emplace(e.name, rows.size()).first;
				rows.push_back({ e.name, {} });
			}
			rows[it->second].on.push_back({ l.engine, l.name, l.can_write, e });
		}
	}
	sort_rows(rows);
	return rows;
}

bool mcp_row_matches(const McpRow& row, std::string_view query) {
	if (query.empty() || has(row.name, query)) return true;
	return std::any_of(row.on.begin(), row.on.end(), [&](const McpOn& o) {
		return has(o.engine, query) || has(o.name, query) || has(o.entry.target, query) || has(o.entry.scope, query) || has(o.entry.transport, query);
	});
}

std::string mcp_scope_for(const std::vector<std::string>& scopes, bool project) {
	static const char* personal[] = { "user", "global" };
	static const char* in_project[] = { "project", "workspace", "local" };
	if (project) {
		for (const char* s : in_project)
			if (std::find(scopes.begin(), scopes.end(), s) != scopes.end()) return s;
		return {};
	}
	for (const char* s : personal)
		if (std::find(scopes.begin(), scopes.end(), s) != scopes.end()) return s;
	// an engine with one scope that is no project's: that one
	if (scopes.size() == 1 && std::find(std::begin(in_project), std::end(in_project), scopes.front()) == std::end(in_project)) return scopes.front();
	return {};
}

EngineMcpList read_engine_mcp(const Setup& setup, const std::string& short_name, const SetupContext& ctx) {
	EngineMcpList l;
	l.engine = setup.id();
	l.name = short_name.empty() ? setup.profile().name : short_name;
	const SetupCaps caps = setup.caps();
	l.can_write = caps.mcp_write;
	l.scopes = caps.mcp_scopes;
	if (caps.mcp) l.servers = setup.mcp_servers(ctx, l.error);
	return l;
}

std::vector<SkillRow> merge_skills(const std::vector<EngineSkillList>& lists) {
	std::vector<SkillRow> rows;
	std::map<std::string, size_t> at;
	for (const EngineSkillList& l : lists) {
		for (const SetupItem& s : l.skills) {
			if (s.name.empty()) continue;
			auto it = at.find(s.name);
			if (it == at.end()) {
				it = at.emplace(s.name, rows.size()).first;
				rows.push_back({ s.name, s.description, {} });
			}
			SkillRow& r = rows[it->second];
			if (r.description.empty()) r.description = s.description;
			r.on.push_back({ l.engine, l.name, s });
		}
	}
	sort_rows(rows);
	return rows;
}

bool skill_row_matches(const SkillRow& row, std::string_view query) {
	if (query.empty() || has(row.name, query) || has(row.description, query)) return true;
	return std::any_of(row.on.begin(), row.on.end(), [&](const SkillOn& o) { return has(o.engine, query) || has(o.name, query) || has(o.item.scope, query); });
}

EngineSkillList read_engine_skills(const Setup& setup, const std::string& short_name, const SetupContext& ctx) {
	EngineSkillList l;
	l.engine = setup.id();
	l.name = short_name.empty() ? setup.profile().name : short_name;
	if (setup.caps().skills) l.skills = setup.skills(ctx);
	return l;
}

} // namespace ed::engine
