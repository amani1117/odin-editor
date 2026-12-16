#include "session/approval_rules.hpp"

#include "core/files.hpp"

#include <algorithm>
#include <chrono>
#include <format>
#include <regex>

namespace ed::session {

namespace {

std::string trim(std::string_view s) {
	size_t a = 0, b = s.size();
	while (a < b && (s[a] == ' ' || s[a] == '\t' || s[a] == '\r' || s[a] == '\n')) ++a;
	while (b > a && (s[b - 1] == ' ' || s[b - 1] == '\t' || s[b - 1] == '\r' || s[b - 1] == '\n')) --b;
	return std::string(s.substr(a, b - a));
}

std::string lower(std::string s) {
	for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
	return s;
}

// '*' any run of characters except '/', '**' any run, '?' one character
bool glob(std::string_view pattern, std::string_view text) {
	size_t p = 0, t = 0;
	size_t star_p = std::string_view::npos, star_t = 0;
	bool star_any = false;
	while (t < text.size()) {
		if (p < pattern.size() && pattern[p] == '*') {
			star_any = p + 1 < pattern.size() && pattern[p + 1] == '*';
			p += star_any ? 2 : 1;
			if (star_any && p < pattern.size() && pattern[p] == '/') ++p; // "**/" also matches no folder
			star_p = p;
			star_t = t;
			continue;
		}
		if (p < pattern.size() && (pattern[p] == '?' || pattern[p] == text[t])) {
			++p;
			++t;
			continue;
		}
		if (star_p != std::string_view::npos && (star_any || text[star_t] != '/')) {
			p = star_p;
			t = ++star_t;
			continue;
		}
		return false;
	}
	while (p < pattern.size() && pattern[p] == '*') ++p;
	return p == pattern.size();
}

std::string host_of(std::string_view url) {
	size_t at = url.find("://");
	at = at == std::string_view::npos ? 0 : at + 3;
	size_t end = url.find_first_of("/:?#", at);
	return lower(std::string(url.substr(at, end == std::string_view::npos ? std::string_view::npos : end - at)));
}

// "cd x" alone in a compound line: no harm of its own
bool harmless(std::string_view part) {
	const std::string p = trim(part);
	return p.empty() || p == "cd" || (p.starts_with("cd ") && p.find_first_of("<>`$") == std::string::npos) || p == "true" || p == "pwd";
}

bool bash_part_matches(const std::string& spec, std::string_view part) {
	const std::string cmd = trim(part);
	if (spec.size() >= 2 && spec.ends_with(":*")) {
		const std::string prefix = trim(std::string_view(spec).substr(0, spec.size() - 2));
		if (prefix.empty()) return true;
		return cmd == prefix || (cmd.starts_with(prefix) && (cmd[prefix.size()] == ' ' || cmd[prefix.size()] == '\t'));
	}
	if (spec.find('*') != std::string::npos) {
		// '*' anything (slashes too: a command's arguments are no paths to keep apart)
		std::string re;
		for (const char c : spec) {
			if (c == '*') re += ".*";
			else if (std::string_view(".^$|()[]{}+?\\").find(c) != std::string_view::npos) {
				re += '\\';
				re += c;
			} else re += c;
		}
		return std::regex_match(cmd, std::regex(re));
	}
	return cmd == trim(spec);
}

std::string file_of(const Json& input) {
	for (const char* key : { "file_path", "notebook_path", "path" }) {
		if (input[key].is_string() && !input[key].as_string().empty()) return input[key].as_string();
	}
	return {};
}

bool is_file_tool(const std::string& tool) {
	return tool == "Edit" || tool == "Write" || tool == "MultiEdit" || tool == "NotebookEdit" || tool == "Read" || tool == "Glob" || tool == "Grep";
}

bool under(const fs::path& path, const std::string& folder) {
	if (folder.empty()) return true;
	std::string p = files::generic(path.lexically_normal());
	std::string f = files::generic(fs::path(folder).lexically_normal());
	while (f.size() > 1 && f.back() == '/') f.pop_back();
#ifdef _WIN32
	p = lower(p);
	f = lower(f);
#endif
	return p == f || (p.size() > f.size() && p.compare(0, f.size(), f) == 0 && p[f.size()] == '/');
}

int64_t now_seconds() {
	return std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count();
}

void pretty_to(const Json& v, std::string& out, int depth) {
	const std::string pad(static_cast<size_t>(depth + 1) * 2, ' '), end_pad(static_cast<size_t>(depth) * 2, ' ');
	if (v.is_object()) {
		if (v.members().empty()) {
			out += "{}";
			return;
		}
		out += "{\n";
		bool first = true;
		for (const auto& [k, m] : v.members()) {
			if (!first) out += ",\n";
			first = false;
			out += pad;
			append_quoted(out, k);
			out += ": ";
			pretty_to(m, out, depth + 1);
		}
		out += "\n" + end_pad + "}";
	} else if (v.is_array()) {
		if (v.items().empty()) {
			out += "[]";
			return;
		}
		out += "[\n";
		bool first = true;
		for (const Json& m : v.items()) {
			if (!first) out += ",\n";
			first = false;
			out += pad;
			pretty_to(m, out, depth + 1);
		}
		out += "\n" + end_pad + "]";
	} else {
		v.dump_to(out);
	}
}

} // namespace

std::string ApprovalRule::text() const { return spec.empty() ? tool : tool + "(" + spec + ")"; }

bool parse_rule(std::string_view text, std::string& tool, std::string& spec) {
	const std::string t = trim(text);
	if (t.empty()) return false;
	const size_t open = t.find('(');
	if (open == std::string::npos) {
		if (t.find_first_of(" )") != std::string::npos) return false;
		tool = t;
		spec.clear();
		return true;
	}
	if (t.back() != ')' || open == 0) return false;
	tool = trim(std::string_view(t).substr(0, open));
	spec = trim(std::string_view(t).substr(open + 1, t.size() - open - 2));
	return !tool.empty() && tool.find(' ') == std::string::npos;
}

std::vector<std::string> command_parts(std::string_view command) {
	std::vector<std::string> parts;
	std::string cur;
	char quote = 0;
	for (size_t i = 0; i < command.size(); ++i) {
		const char c = command[i];
		if (quote) {
			cur += c;
			if (c == '\\' && quote == '"' && i + 1 < command.size()) cur += command[++i];
			else if (c == quote) quote = 0;
			continue;
		}
		if (c == '\'' || c == '"') {
			quote = c;
			cur += c;
			continue;
		}
		const bool two = i + 1 < command.size() && ((c == '&' && command[i + 1] == '&') || (c == '|' && command[i + 1] == '|'));
		if (two || c == ';' || c == '|' || c == '\n' || c == '&') {
			if (const std::string p = trim(cur); !p.empty()) parts.push_back(p);
			cur.clear();
			if (two) ++i;
			continue;
		}
		cur += c;
	}
	if (const std::string p = trim(cur); !p.empty()) parts.push_back(p);
	return parts;
}

bool dangerous_command(std::string_view command) {
	// the user's workflow forbids these (git powers: NEVER) and a few that destroy data
	static const std::vector<std::regex> danger = [] {
		std::vector<std::regex> r;
		for (const char* p : {
				 R"(\bgit\b.*\breset\b.*--hard\b)",
				 R"(\bgit\b.*\bpush\b.*(\s--force\b|\s--force-with-lease\b|\s-f\b|\s\+\S))",
				 R"(\bgit\b.*\bpush\b.*(\s--delete\b|\s-d\b|\s:\S))",
				 R"(\bgit\b.*\bclean\b.*\s-\w*f)",
				 R"(\bgit\b.*\bbranch\b.*\s-D\b)",
				 R"(\bgit\b.*\b(checkout|restore)\b\s+(--\s+)?\.(\s|$))",
				 R"(\bgit\b.*\bstash\b\s+(drop|clear)\b)",
				 R"(\bgit\b.*\b(filter-branch|filter-repo)\b)",
				 R"(\bgit\b.*\btag\b.*\s-d\b)",
				 R"(\bgit\b.*\bupdate-ref\b.*\s-d\b)",
				 R"(\brm\b\s+(-\w*r\w*f|-\w*f\w*r)\w*\s+(/|~|\$HOME|\*)(\s|$))",
				 R"(\bsudo\b)",
				 R"(\bmkfs\b|\bdd\b\s+if=)",
				 R"(\bdocker\b.*\b(system|volume)\b\s+prune\b)",
				 R"(\bkubectl\b.*\bdelete\b)",
				 R"(\b(drop|truncate)\s+(table|database|schema)\b)",
			 })
			r.emplace_back(p, std::regex::icase);
		return r;
	}();
	const std::string text(command);
	for (const std::regex& re : danger) {
		if (std::regex_search(text, re)) return true;
	}
	return false;
}

bool spec_matches(const std::string& tool, const std::string& spec, const Json& input, const fs::path& project_root) {
	if (spec.empty() || spec == "*") return true;
	if (tool == "Bash") {
		const std::string command = input["command"].as_string();
		const auto parts = command_parts(command);
		if (parts.empty()) return false;
		// every part this rule's or a harmless cd: "cd svc && go test ./..." is a go test
		bool any = false;
		for (const std::string& p : parts) {
			if (bash_part_matches(spec, p)) any = true;
			else if (!harmless(p)) return false;
		}
		return any;
	}
	if (tool == "WebFetch" && spec.starts_with("domain:")) {
		const std::string want = lower(trim(std::string_view(spec).substr(7)));
		const std::string host = host_of(input["url"].as_string());
		return host == want || (host.size() > want.size() && host.ends_with("." + want));
	}
	if (is_file_tool(tool)) {
		std::string file = file_of(input);
		if (file.empty()) file = input["pattern"].as_string();
		if (file.empty()) return false;
		fs::path p(file);
		std::string rel;
		if (p.is_absolute() && !project_root.empty() && under(p, files::generic(project_root))) rel = files::relative_to(p, project_root);
		std::string s = spec;
		if (s.starts_with("./")) s.erase(0, 2);
		if (s.starts_with("//")) s.erase(0, 1); // Claude's "//abs/path"
		return glob(s, files::generic(p)) || (!rel.empty() && glob(s, rel));
	}
	// anything else: the spec against the first text of its input
	for (const auto& [k, v] : input.members()) {
		if (v.is_string()) return glob(spec, v.as_string());
	}
	return false;
}

bool rule_matches(const ApprovalRule& rule, const ApprovalAsk& ask) {
	if (rule.tool != ask.tool && !(rule.tool.ends_with("*") && ask.tool.starts_with(std::string_view(rule.tool).substr(0, rule.tool.size() - 1)))) return false;
	if (!rule.teammate.empty() && lower(rule.teammate) != lower(ask.teammate)) return false;
	if (!rule.project.empty() && !under(ask.cwd, rule.project)) return false;
	if (rule.decision == ApprovalRule::Decision::Allow && ask.tool == "Bash" && dangerous_command(ask.input["command"].as_string())) return false;
	const fs::path root = rule.project.empty() ? ask.cwd : fs::path(rule.project);
	return spec_matches(ask.tool, rule.spec, ask.input, root);
}

bool bypass_allows(const ApprovalAsk& ask) {
	if (ask.tool == "AskUserQuestion" || ask.tool == "ExitPlanMode") return false;
	if (ask.tool == "Bash" && dangerous_command(ask.input["command"].as_string())) return false;
	return true;
}

std::optional<ApprovalRule::Decision> decide(const std::vector<ApprovalRule>& rules, const ApprovalAsk& ask, bool bypass) {
	if (ask.tool == "AskUserQuestion" || ask.tool == "ExitPlanMode") return std::nullopt; // the user's own answer
	std::optional<ApprovalRule::Decision> out;
	for (const ApprovalRule& r : rules) {
		if (!rule_matches(r, ask)) continue;
		if (r.decision == ApprovalRule::Decision::Deny) return r.decision;
		out = r.decision;
	}
	if (!out && bypass && bypass_allows(ask)) return ApprovalRule::Decision::Allow;
	return out;
}

std::string suggest_rule(const std::string& tool, const Json& input, const fs::path& project_root) {
	if (tool == "Bash") {
		const auto parts = command_parts(input["command"].as_string());
		std::string main;
		for (const std::string& p : parts) {
			if (!harmless(p)) {
				main = p;
				break;
			}
		}
		if (main.empty()) return tool;
		// the program and its subcommand: "go test", "./mvnw verify", "npm run build"
		std::vector<std::string> words;
		size_t i = 0;
		while (i < main.size() && words.size() < 3) {
			while (i < main.size() && main[i] == ' ') ++i;
			size_t j = main.find(' ', i);
			if (j == std::string::npos) j = main.size();
			if (j > i) words.push_back(main.substr(i, j - i));
			i = j;
		}
		size_t keep = 1;
		if (words.size() >= 2 && !words[1].starts_with("-") && words[1].find('/') == std::string::npos && words[1].find('.') == std::string::npos) keep = 2;
		if (keep == 2 && words.size() >= 3 && (words[0] == "npm" || words[0] == "pnpm" || words[0] == "yarn") && words[1] == "run") keep = 3;
		std::string prefix;
		for (size_t k = 0; k < keep && k < words.size(); ++k) prefix += (k ? " " : "") + words[k];
		return std::format("Bash({}:*)", prefix);
	}
	if (tool == "WebFetch") {
		const std::string host = host_of(input["url"].as_string());
		return host.empty() ? tool : std::format("WebFetch(domain:{})", host);
	}
	if (is_file_tool(tool)) {
		const std::string file = file_of(input);
		if (file.empty()) return tool;
		const fs::path p(file);
		std::string dir;
		if (!project_root.empty() && under(p, files::generic(project_root))) dir = files::generic(fs::path(files::relative_to(p, project_root)).parent_path());
		else dir = files::generic(p.parent_path());
		return dir.empty() ? std::format("{}(**)", tool) : std::format("{}({}/**)", tool, dir);
	}
	return tool;
}

std::vector<ApprovalRule> load_rules(const fs::path& file) {
	std::vector<ApprovalRule> out;
	std::string text;
	if (!files::read(file, text)) return out;
	const auto json = Json::parse(text);
	if (!json) return out;
	for (const Json& r : (*json)["rules"].items()) {
		ApprovalRule rule;
		rule.id = r["id"].as_string();
		if (!parse_rule(r["rule"].as_string(), rule.tool, rule.spec)) continue;
		rule.decision = r["decision"].as_string() == "deny" ? ApprovalRule::Decision::Deny : ApprovalRule::Decision::Allow;
		rule.project = r["project"].as_string();
		rule.teammate = r["teammate"].as_string();
		rule.created = static_cast<int64_t>(r["created"].as_number(0));
		if (rule.id.empty()) rule.id = std::format("r{}", out.size() + 1);
		out.push_back(std::move(rule));
	}
	return out;
}

bool save_rules(const fs::path& file, const std::vector<ApprovalRule>& rules) {
	Json list = Json::array();
	for (const ApprovalRule& r : rules) {
		Json item = Json::object({ { "id", r.id }, { "rule", r.text() }, { "decision", r.decision == ApprovalRule::Decision::Deny ? "deny" : "allow" } });
		if (!r.project.empty()) item.set("project", r.project);
		if (!r.teammate.empty()) item.set("teammate", r.teammate);
		item.set("created", r.created ? r.created : now_seconds());
		list.push(std::move(item));
	}
	std::error_code ec;
	fs::create_directories(file.parent_path(), ec);
	return files::write(file, pretty_json(Json::object({ { "rules", std::move(list) } })) + "\n");
}

std::string pretty_json(const Json& value) {
	std::string out;
	pretty_to(value, out, 0);
	return out;
}

bool add_local_allow(const fs::path& project, const std::string& rule, std::string& error) {
	const fs::path dir = project / ".claude";
	const fs::path file = dir / "settings.local.json";
	Json root = Json::object();
	std::string text;
	const bool existed = files::read(file, text);
	if (existed && trim(text).size() > 0) {
		const auto parsed = Json::parse(text);
		if (!parsed || !parsed->is_object()) {
			error = file.string() + " is not a JSON object: left as it is.";
			return false;
		}
		root = *parsed;
	}
	Json& permissions = root.member("permissions");
	if (!permissions.is_object()) permissions = Json::object();
	Json& allow = permissions.member("allow");
	if (!allow.is_array()) allow = Json::array();
	for (const Json& r : allow.items()) {
		if (r.as_string() == rule) return true; // there already
	}
	allow.push(Json(rule));
	std::error_code ec;
	fs::create_directories(dir, ec);
	if (existed) files::write(fs::path(file.string() + ".bak"), text);
	if (!files::write(file, pretty_json(root) + "\n")) {
		error = "cannot write " + file.string();
		return false;
	}
	return true;
}

} // namespace ed::session
