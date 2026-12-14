#include "account/team_workspace.hpp"

#include "account/crypto.hpp"
#include "session/approval_rules.hpp"
#include "core/files.hpp"
#include "hub/hub_model.hpp"
#include "routines/routine_model.hpp"

#include <algorithm>
#include <cctype>
#include <format>
#include <set>

namespace ed::account {

using session::ApprovalRule;
using session::load_rules;
using session::parse_rule;
using session::save_rules;

namespace {

bool safe_relpath(std::string_view p) {
	if (p.empty() || p.size() > 200 || p.front() == '/' || p.find('\\') != std::string_view::npos || p.find(':') != std::string_view::npos) return false;
	size_t start = 0;
	while (start <= p.size()) {
		const size_t slash = p.find('/', start);
		const std::string_view part = p.substr(start, slash == std::string_view::npos ? std::string_view::npos : slash - start);
		if (part.empty() || part == "." || part == "..") return false;
		if (slash == std::string_view::npos) break;
		start = slash + 1;
	}
	return true;
}

std::string read_text(const fs::path& file) {
	std::string text;
	files::read(file, text);
	return text;
}

void backup(const LocalPaths& paths, const fs::path& file, const std::string& label, int64_t now_ms, ApplyReport& report) {
	std::error_code ec;
	if (!fs::exists(file, ec)) return;
	const fs::path dir = paths.state_dir / "backup" / std::to_string(now_ms);
	fs::create_directories(dir, ec);
	if (fs::is_directory(file, ec)) fs::copy(file, dir / file.filename(), fs::copy_options::recursive | fs::copy_options::overwrite_existing, ec);
	else fs::copy_file(file, dir / file.filename(), fs::copy_options::overwrite_existing, ec);
	if (!ec) report.notes.push_back("kept a copy of your " + label + " in " + files::generic(dir));
}

std::string rule_key(const ApprovalRule& r) {
	return r.text() + "|" + (r.decision == ApprovalRule::Decision::Deny ? "deny" : "allow") + "|" + r.project + "|" + r.teammate;
}

std::vector<ApprovalRule> rules_of(std::string_view text) {
	std::vector<ApprovalRule> out;
	const auto json = Json::parse(text);
	if (!json) return out;
	for (const Json& r : (*json)["rules"].items()) {
		ApprovalRule rule;
		if (!parse_rule(r["rule"].as_string(), rule.tool, rule.spec)) continue;
		rule.id = r["id"].as_string();
		rule.decision = r["decision"].as_string() == "deny" ? ApprovalRule::Decision::Deny : ApprovalRule::Decision::Allow;
		rule.project = r["project"].as_string();
		rule.teammate = r["teammate"].as_string();
		rule.created = static_cast<int64_t>(r["created"].as_number(0));
		out.push_back(std::move(rule));
	}
	return out;
}

} // namespace

LocalPaths LocalPaths::in(const fs::path& config_dir) {
	return { config_dir / "teammates", config_dir / "skills", config_dir / "approval-rules.json", config_dir / "routines.toml",
		config_dir / "team-workspace" };
}

bool valid_asset_name(std::string_view name) {
	if (name.empty() || name.size() > 64 || !std::isalnum(static_cast<unsigned char>(name.front()))) return false;
	return std::all_of(name.begin(), name.end(), [](char c) { return std::isalnum(static_cast<unsigned char>(c)) || c == '.' || c == '_' || c == '-'; });
}

std::string asset_name_of(std::string_view local) {
	std::string out;
	for (char c : local) {
		if (std::isalnum(static_cast<unsigned char>(c)) || c == '.' || c == '_' || c == '-') out += c;
		else if (!out.empty() && out.back() != '-') out += '-';
	}
	while (!out.empty() && !std::isalnum(static_cast<unsigned char>(out.front()))) out.erase(0, 1);
	while (!out.empty() && out.back() == '-') out.pop_back();
	if (out.size() > 64) out.resize(64);
	return out;
}

std::string_view kind_label(std::string_view kind) {
	if (kind == "teammate") return "Bot";
	if (kind == "skill") return "Skill";
	if (kind == "approval_rules") return "Approval rules";
	if (kind == "routine") return "Routine template";
	return kind;
}

std::vector<TeamAsset> parse_assets(const Json& list) {
	std::vector<TeamAsset> out;
	for (const Json& a : list.items()) {
		TeamAsset t;
		t.kind = a["kind"].as_string();
		t.name = a["name"].as_string();
		t.content = a["content"].as_string();
		for (const auto& [path, text] : a["files"].members())
			if (text.is_string()) t.files.emplace_back(path, text.as_string());
		t.version = a["version"].as_int();
		t.deleted = a["deleted"].as_bool();
		t.updated_at = static_cast<int64_t>(a["updatedAt"].as_number());
		t.updated_by = a["updatedBy"].as_string();
		t.sha256 = a["sha256"].as_string();
		if (!t.kind.empty() && !t.name.empty()) out.push_back(std::move(t));
	}
	return out;
}

TeamInfo parse_team_info(const Json& r) {
	TeamInfo info;
	const Json& t = r["team"];
	if (!t.is_object()) return info;
	info.in_team = true;
	info.id = t["id"].as_string();
	info.name = t["name"].as_string();
	info.plan = t["plan"].as_string();
	info.billing_status = t["billingStatus"].as_string();
	info.role = t["role"].as_string();
	info.seats = t["seats"].as_int();
	info.seats_used = t["seatsUsed"].as_int();
	info.entitled = t["entitled"].as_bool();
	for (const Json& m : r["members"].items()) info.members.push_back({ m["uid"].as_string(), m["email"].as_string(), m["role"].as_string() });
	info.assets = parse_assets(r["assets"]);
	return info;
}

Json asset_to_json(const TeamAsset& a) {
	Json j = Json::object({ { "kind", a.kind }, { "name", a.name }, { "content", a.content } });
	if (!a.files.empty()) {
		Json f = Json::object();
		for (const auto& [path, text] : a.files) f.set(path, text);
		j.set("files", std::move(f));
	}
	if (a.version > 0) j.set("baseVersion", a.version);
	if (a.deleted) j.set("deleted", true);
	return j;
}

std::string local_hash(const TeamAsset& a) {
	std::string all = a.content;
	auto files = a.files;
	std::sort(files.begin(), files.end());
	for (const auto& [path, text] : files) all += "\n\x1f" + path + "\n\x1e" + text;
	return sha256_hex(all);
}

std::vector<TeamAsset> collect_local(const LocalPaths& paths) {
	std::vector<TeamAsset> out;
	std::error_code ec;
	// teammates: the editor's own agent files (frontmatter with the mascot, color, tone)
	if (fs::is_directory(paths.teammates_dir, ec)) {
		std::vector<fs::path> mds;
		for (const auto& e : fs::directory_iterator(paths.teammates_dir, ec)) {
			const std::string name = e.path().filename().string();
			if (e.is_regular_file() && name.ends_with(".md") && !name.ends_with(".memory.md")) mds.push_back(e.path());
		}
		std::sort(mds.begin(), mds.end());
		for (const fs::path& p : mds) {
			TeamAsset a;
			a.kind = "teammate";
			a.name = asset_name_of(p.stem().string());
			a.content = read_text(p);
			if (!a.name.empty() && !a.content.empty()) out.push_back(std::move(a));
		}
	}
	// skills: SKILL.md and the folder's other text files
	if (fs::is_directory(paths.skills_dir, ec)) {
		std::vector<fs::path> dirs;
		for (const auto& e : fs::directory_iterator(paths.skills_dir, ec))
			if (e.is_directory() && fs::exists(e.path() / "SKILL.md")) dirs.push_back(e.path());
		std::sort(dirs.begin(), dirs.end());
		for (const fs::path& d : dirs) {
			const hub::PackSkill skill = hub::read_skill_folder(d, d.filename().string());
			TeamAsset a;
			a.kind = "skill";
			a.name = asset_name_of(d.filename().string());
			for (const auto& [path, text] : skill.files) {
				if (path == "SKILL.md") a.content = text;
				else a.files.emplace_back(path, text);
			}
			if (!a.name.empty() && !a.content.empty()) out.push_back(std::move(a));
		}
	}
	// approval rules: the whole file, as one asset
	if (const std::vector<ApprovalRule> rules = load_rules(paths.approval_rules_file); !rules.empty()) {
		TeamAsset a;
		a.kind = "approval_rules";
		a.name = "rules";
		a.content = read_text(paths.approval_rules_file);
		out.push_back(std::move(a));
	}
	// routines: one asset per routine (published as a template: whoever pulls turns it on)
	if (const std::string toml = read_text(paths.routines_file); !toml.empty()) {
		for (routines::Routine r : routines::parse(toml, files::generic(paths.routines_file), false)) {
			TeamAsset a;
			a.kind = "routine";
			a.name = asset_name_of(r.name);
			r.enabled = false;
			a.content = routines::serialize({ r });
			if (!a.name.empty()) out.push_back(std::move(a));
		}
	}
	return out;
}

SyncState SyncState::load(const fs::path& file) {
	SyncState s;
	std::string text;
	if (!files::read(file, text)) return s;
	const auto j = Json::parse(text);
	if (!j) return s;
	s.team_id = (*j)["teamId"].as_string();
	s.last_pull = static_cast<int64_t>((*j)["lastPull"].as_number());
	for (const auto& [key, v] : (*j)["assets"].members()) s.assets[key] = { v["version"].as_int(), v["hash"].as_string() };
	return s;
}

bool SyncState::save(const fs::path& file) const {
	Json assets_json = Json::object();
	for (const auto& [key, v] : assets) assets_json.set(key, Json::object({ { "version", v.first }, { "hash", v.second } }));
	std::error_code ec;
	fs::create_directories(file.parent_path(), ec);
	return files::write(file, Json::object({ { "teamId", team_id }, { "lastPull", static_cast<long long>(last_pull) }, { "assets", std::move(assets_json) } }).dump());
}

std::string ApplyReport::summary() const {
	std::vector<std::string> parts;
	if (added) parts.push_back(std::format("{} added", added));
	if (updated) parts.push_back(std::format("{} updated", updated));
	if (removed) parts.push_back(std::format("{} removed", removed));
	if (parts.empty()) return unchanged ? "Already up to date." : "Nothing in the team workspace yet.";
	std::string out;
	for (size_t i = 0; i < parts.size(); ++i) out += (i ? ", " : "") + parts[i];
	return out + ".";
}

ApplyReport apply_pulled(const LocalPaths& paths, const std::vector<TeamAsset>& assets, SyncState& state, int64_t now_ms) {
	ApplyReport report;
	std::error_code ec;
	for (const TeamAsset& a : assets) {
		if (!valid_asset_name(a.name)) continue;
		const auto known = state.assets.find(a.key());
		if (known != state.assets.end() && known->second.first >= a.version && !a.deleted) {
			++report.unchanged;
			continue;
		}
		if (a.kind == "teammate") {
			const fs::path file = paths.teammates_dir / (a.name + ".md");
			const bool exists = fs::exists(file, ec);
			if (a.deleted) {
				// only what a pull put there and nobody changed since
				if (exists && known != state.assets.end() && local_hash({ "teammate", a.name, read_text(file) }) == known->second.second) {
					backup(paths, file, a.name + ".md", now_ms, report);
					fs::remove(file, ec);
					++report.removed;
				}
				state.assets.erase(a.key());
				continue;
			}
			const std::string before = exists ? read_text(file) : std::string();
			if (before == a.content) ++report.unchanged;
			else {
				if (exists) backup(paths, file, a.name + ".md", now_ms, report);
				fs::create_directories(paths.teammates_dir, ec);
				files::write(file, a.content);
				exists ? ++report.updated : ++report.added;
			}
			state.assets[a.key()] = { a.version, local_hash({ "teammate", a.name, a.content }) };
		} else if (a.kind == "skill") {
			const fs::path dir = paths.skills_dir / a.name;
			const bool exists = fs::exists(dir / "SKILL.md", ec);
			if (a.deleted) {
				if (exists && known != state.assets.end()) {
					backup(paths, dir, "skill " + a.name, now_ms, report);
					fs::remove_all(dir, ec);
					++report.removed;
				}
				state.assets.erase(a.key());
				continue;
			}
			if (exists) backup(paths, dir, "skill " + a.name, now_ms, report);
			fs::create_directories(dir, ec);
			files::write(dir / "SKILL.md", a.content);
			for (const auto& [path, text] : a.files) {
				if (!safe_relpath(path)) {
					report.notes.push_back("skipped the file " + path + " of skill " + a.name + " (not a plain relative path)");
					continue;
				}
				fs::create_directories((dir / path).parent_path(), ec);
				files::write(dir / path, text);
			}
			exists ? ++report.updated : ++report.added;
			state.assets[a.key()] = { a.version, local_hash(a) };
		} else if (a.kind == "approval_rules") {
			if (a.deleted) {
				state.assets.erase(a.key());
				continue;
			}
			std::vector<ApprovalRule> local = load_rules(paths.approval_rules_file);
			std::set<std::string> have;
			for (const ApprovalRule& r : local) have.insert(rule_key(r));
			int added = 0;
			for (ApprovalRule r : rules_of(a.content)) {
				if (have.count(rule_key(r))) continue;
				r.id = "team-" + sha256_hex(rule_key(r)).substr(0, 10);
				have.insert(rule_key(r));
				local.push_back(std::move(r));
				++added;
			}
			if (added > 0) {
				backup(paths, paths.approval_rules_file, "approval rules", now_ms, report);
				save_rules(paths.approval_rules_file, local);
				report.notes.push_back(std::format("{} approval rule{} of the team added (yours are kept)", added, added == 1 ? "" : "s"));
				++report.updated;
			} else ++report.unchanged;
			state.assets[a.key()] = { a.version, local_hash(a) };
		} else if (a.kind == "routine") {
			const std::vector<routines::Routine> incoming = routines::parse(a.content, "team", false);
			if (incoming.empty() && !a.deleted) continue;
			std::vector<routines::Routine> local = routines::parse(read_text(paths.routines_file), files::generic(paths.routines_file), false);
			const std::string rname = a.deleted ? a.name : incoming.front().name;
			auto it = std::find_if(local.begin(), local.end(), [&](const routines::Routine& r) { return asset_name_of(r.name) == asset_name_of(rname); });
			if (a.deleted) {
				state.assets.erase(a.key());
				continue; // a routine is the user's once pulled: never removed
			}
			routines::Routine r = incoming.front();
			if (it != local.end()) {
				r.enabled = it->enabled; // turned on or off by the user: stays so
				if (routines::serialize({ r }) == routines::serialize({ *it })) {
					++report.unchanged;
					state.assets[a.key()] = { a.version, local_hash(a) };
					continue;
				}
				backup(paths, paths.routines_file, "routines.toml", now_ms, report);
				*it = r;
				++report.updated;
			} else {
				r.enabled = false;
				local.push_back(r);
				report.notes.push_back("routine \"" + r.name + "\" arrives turned off (a template: turn it on in Routines)");
				++report.added;
			}
			fs::create_directories(paths.routines_file.parent_path(), ec);
			files::write(paths.routines_file, routines::serialize(local));
			state.assets[a.key()] = { a.version, local_hash(a) };
		}
	}
	for (const TeamAsset& a : assets) state.last_pull = std::max(state.last_pull, a.updated_at);
	return report;
}

} // namespace ed::account
