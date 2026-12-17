#include "session/tool_patterns.hpp"

#include "core/json.hpp"
#include "session/agent_protocol.hpp"

#include <algorithm>
#include <cctype>

namespace ed::session {

namespace {

constexpr int64_t kBigTokens = 8000;
constexpr int kChurnEdits = 4;

int64_t tokens_of(size_t chars) { return static_cast<int64_t>((chars + 3) / 4); }

bool is_read(std::string_view name) { return name == "Read" || name == "NotebookRead"; }
bool is_write(std::string_view name) { return name == "Edit" || name == "MultiEdit" || name == "Write" || name == "NotebookEdit"; }

std::string path_of(const Json& input) {
	for (const char* key : { "file_path", "notebook_path", "path" }) {
		if (const std::string& p = input[key].as_string(); !p.empty()) return p;
	}
	return {};
}

std::string collapse(std::string_view text) {
	std::string out;
	bool space = false;
	for (char c : text) {
		if (c == ' ' || c == '\t' || c == '\n' || c == '\r') {
			space = !out.empty();
			continue;
		}
		if (space) out += ' ';
		space = false;
		out += c;
	}
	return out;
}

std::vector<std::string> words(std::string_view text) {
	std::vector<std::string> out;
	std::string w;
	for (char c : text) {
		if (c == ' ' || c == '\t' || c == '\n') {
			if (!w.empty()) out.push_back(std::exchange(w, {}));
		} else {
			w += c;
		}
	}
	if (!w.empty()) out.push_back(w);
	return out;
}

// NAME=value at the start of a command
bool env_assignment(std::string_view w) {
	const size_t eq = w.find('=');
	if (eq == std::string_view::npos || eq == 0) return false;
	for (size_t i = 0; i < eq; ++i) {
		const unsigned char c = static_cast<unsigned char>(w[i]);
		if (!(std::isalnum(c) || c == '_')) return false;
	}
	return true;
}

// a word that looks like a secret: a long run of key characters, a token= / Bearer / ghp_ / sk- / xox
bool secret_like(std::string_view w) {
	std::string lower(w);
	std::transform(lower.begin(), lower.end(), lower.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
	for (std::string_view mark : { "token", "secret", "password", "passwd", "apikey", "api_key", "bearer", "authorization" }) {
		if (lower.find(mark) != std::string::npos) return true;
	}
	for (std::string_view prefix : { "ghp_", "gho_", "glpat-", "sk-", "xox", "akia" }) {
		if (lower.starts_with(prefix)) return true;
	}
	size_t run = 0, best = 0;
	for (char c : w) {
		const unsigned char u = static_cast<unsigned char>(c);
		run = std::isalnum(u) || c == '_' || c == '-' ? run + 1 : 0;
		best = std::max(best, run);
	}
	return best >= 24;
}

std::string base_name(std::string_view path) {
	const size_t slash = path.find_last_of("/\\");
	return std::string(slash == std::string_view::npos ? path : path.substr(slash + 1));
}

std::string shorten(std::string s, size_t max) {
	if (s.size() <= max) return s;
	size_t cut = max;
	while (cut > 0 && (static_cast<unsigned char>(s[cut]) & 0xC0) == 0x80) --cut;
	return s.substr(0, cut) + "\xE2\x80\xA6";
}

// a Read's lines: [offset, offset + limit) (offset 1-based; Claude's offset / limit, an ACP read's line)
std::pair<int64_t, int64_t> read_range(const Json& input) {
	const double off = input["offset"].as_number(input["line"].as_number(0.0));
	const double lim = input["limit"].as_number(0.0);
	if (off <= 0.0 && lim <= 0.0) return { 0, INT64_MAX };
	const int64_t from = static_cast<int64_t>(off <= 0.0 ? 1.0 : off);
	return { from, lim > 0.0 ? from + static_cast<int64_t>(lim) : INT64_MAX };
}

} // namespace

std::string tool_bucket(std::string_view name) {
	if (name.starts_with("mcp__")) {
		const std::string_view rest = name.substr(5);
		const size_t end = rest.find("__");
		return "MCP:" + std::string(rest.substr(0, end));
	}
	if (name == "Task" || name == "Agent") return "Agent";
	if (name == "MultiEdit" || name == "NotebookEdit") return "Edit";
	if (name == "NotebookRead") return "Read";
	return std::string(name);
}

std::string search_key(std::string_view name, const Json& input) {
	if (name == "Grep" || name == "Glob") {
		// the input's members in key order: the same search whatever order they came in
		std::vector<std::pair<std::string, std::string>> members;
		for (const auto& [k, v] : input.members()) members.emplace_back(k, v.is_string() ? v.as_string() : v.dump());
		std::sort(members.begin(), members.end());
		std::string key(name);
		for (const auto& [k, v] : members) key += "|" + k + "=" + v;
		return key;
	}
	if (name != "Bash") return {};
	std::string command = collapse(input["command"].as_string());
	// a leading `cd dir &&` / `cd dir;` is where it ran, not what it searched
	if (command.starts_with("cd ")) {
		const size_t amp = command.find("&&"), semi = command.find(';');
		const size_t at = std::min(amp, semi);
		if (at != std::string::npos) command = collapse(command.substr(at + (at == amp ? 2 : 1)));
	}
	const std::vector<std::string> w = words(command);
	if (w.empty()) return {};
	const std::string& program = w[0];
	const bool search = program == "grep" || program == "rg" || program == "ag" || program == "ack" || program == "find" || program == "fd" ||
		program == "ls" || program == "tree" || (program == "git" && w.size() > 1 && (w[1] == "grep" || w[1] == "ls-files"));
	return search ? "Bash|" + command : std::string();
}

std::string safe_what(std::string_view name, const Json& input) {
	if (is_read(name) || is_write(name)) return base_name(path_of(input));
	if (name == "Grep" || name == "Glob") return shorten(std::string(name) + " " + input["pattern"].as_string(), 60);
	if (name.starts_with("mcp__")) {
		const std::string_view rest = name.substr(5);
		const size_t end = rest.find("__");
		return end == std::string_view::npos ? std::string(rest) : std::string(rest.substr(0, end)) + "/" + std::string(rest.substr(end + 2));
	}
	if (name == "Bash") {
		std::string out;
		int kept = 0;
		bool start = true;
		for (const std::string& w : words(input["command"].as_string())) {
			if (start && env_assignment(w)) continue; // FOO=bar cmd: the value may be a secret
			start = false;
			if (w == "&&" || w == "|" || w == ";" || w == "||") break; // the first command is enough
			if (++kept > 4) break;
			out += (out.empty() ? "" : " ") + (secret_like(w) ? std::string("***") : w.find('/') != std::string::npos && w[0] != '-' ? base_name(w) : w);
		}
		return shorten(out, 60);
	}
	if (name == "WebFetch") {
		// the host only (a URL's query can carry a key)
		std::string url = input["url"].as_string();
		if (const size_t scheme = url.find("://"); scheme != std::string::npos) url = url.substr(scheme + 3);
		return url.substr(0, url.find_first_of("/?#"));
	}
	return std::string(name);
}

std::string ToolPatterns::rel(const std::string& path) const {
	if (!cwd_.empty() && path.size() > cwd_.size() + 1 && path.starts_with(cwd_) && (path[cwd_.size()] == '/' || cwd_.back() == '/'))
		return path.substr(cwd_.size() + (cwd_.back() == '/' ? 0 : 1));
	return path;
}

void ToolPatterns::count(ToolStats& s, const ToolCall& call, const std::string& bucket, int64_t tokens) {
	++s.calls;
	++s.by_tool[bucket];
	s.result_tokens += tokens;
	if (call.failed) ++s.errors;
	if (bucket == "Agent") {
		++s.subagents;
		s.subagent_tokens += tokens;
	}
}

void ToolPatterns::add(const ToolCall& call) {
	const Json input = Json::parse(call.input_json).value_or(Json::object());
	const std::string bucket = tool_bucket(call.name);
	const int64_t tokens = tokens_of(call.result_chars);
	count(turn_, call, bucket, tokens);
	count(total_, call, bucket, tokens);
	// a retry: the same call again right after it failed
	const std::string signature = call.name + "|" + input.dump();
	if (!last_failed_.empty() && signature == last_failed_) {
		++turn_.retries;
		++total_.retries;
	}
	last_failed_ = call.failed ? signature : std::string();
	if (!call.failed && tokens > kBigTokens) turn_.big.push_back({ bucket, tokens, safe_what(call.name, input) });

	if (is_write(call.name)) {
		const std::string path = path_of(input);
		if (!call.failed && !path.empty()) {
			reads_.erase(path); // read again after a write: new content, not a duplicate
			++turn_edits_[path];
			searches_.clear();   // the code changed: a search may find something else now
		}
		return;
	}
	if (call.failed) return;
	if (is_read(call.name)) {
		const std::string path = path_of(input);
		if (path.empty()) return;
		const auto [from, to] = read_range(input);
		FileReads& f = reads_[path];
		auto overlaps = [&](const std::vector<Range>& ranges) {
			for (const Range& r : ranges) {
				if (from < r.to && r.from < to) return true;
			}
			return false;
		};
		if (overlaps(f.now)) {
			++turn_.dup_reads;
			++total_.dup_reads;
			turn_.dup_read_tokens += tokens;
			total_.dup_read_tokens += tokens;
			for (auto* dups : { &turn_dups_, &total_dups_ }) {
				DupFile& d = (*dups)[path];
				d.path = rel(path);
				++d.reads;
				d.tokens += tokens;
			}
			total_.files_reread = static_cast<int>(total_dups_.size());
		} else if (overlaps(f.before)) {
			++turn_.reads_after_compact;
			++total_.reads_after_compact;
		}
		f.now.push_back({ from, to });
		return;
	}
	if (const std::string key = search_key(call.name, input); !key.empty()) {
		if (!searches_.insert(key).second) {
			++turn_.dup_searches;
			++total_.dup_searches;
		}
	}
}

void ToolPatterns::observe(const std::vector<Block>& blocks) {
	for (const Block& b : blocks) {
		if (b.kind != Block::Kind::Tool || b.state == Block::State::Running || b.tool_id.empty()) continue;
		if (!seen_ids_.insert(b.tool_id).second) continue;
		ToolCall call;
		call.name = b.tool_name;
		call.input_json = b.input_json;
		call.result_chars = b.result_chars ? b.result_chars : b.result.size();
		call.failed = b.state == Block::State::Failed;
		add(call);
	}
}

void ToolPatterns::compaction() {
	for (auto& [path, f] : reads_) {
		f.before.insert(f.before.end(), f.now.begin(), f.now.end());
		f.now.clear();
	}
	searches_.clear();
	last_failed_.clear();
}

namespace {
std::vector<DupFile> top_dups(const std::map<std::string, DupFile>& dups) {
	std::vector<DupFile> out;
	for (const auto& [path, d] : dups) out.push_back(d);
	std::sort(out.begin(), out.end(), [](const DupFile& a, const DupFile& b) { return a.tokens != b.tokens ? a.tokens > b.tokens : a.reads > b.reads; });
	if (out.size() > 5) out.resize(5);
	return out;
}
} // namespace

ToolStats ToolPatterns::take_turn() {
	ToolStats s = std::exchange(turn_, {});
	for (const auto& [path, n] : turn_edits_) {
		if (n >= kChurnEdits) ++s.edit_churn;
	}
	total_.edit_churn += s.edit_churn;
	turn_edits_.clear();
	std::sort(s.big.begin(), s.big.end(), [](const BigResult& a, const BigResult& b) { return a.tokens > b.tokens; });
	if (s.big.size() > 3) s.big.resize(3);
	s.dup_files = top_dups(turn_dups_);
	turn_dups_.clear();
	total_.dup_files = top_dups(total_dups_);
	return s;
}

Json tool_stats_json(const ToolStats& s) {
	Json by = Json::object();
	for (const auto& [name, n] : s.by_tool) by.set(name, n);
	Json big = Json::array();
	for (const BigResult& b : s.big) big.push(Json::object({ { "tool", b.tool }, { "tokens", static_cast<double>(b.tokens) }, { "what", b.what } }));
	Json dups = Json::array();
	for (const DupFile& d : s.dup_files) dups.push(Json::object({ { "path", d.path }, { "reads", d.reads }, { "tokens", static_cast<double>(d.tokens) } }));
	return Json::object({ { "calls", s.calls }, { "by_tool", std::move(by) }, { "result_tokens", static_cast<double>(s.result_tokens) },
		{ "dup_reads", s.dup_reads }, { "dup_read_tokens", static_cast<double>(s.dup_read_tokens) }, { "reads_after_compact", s.reads_after_compact },
		{ "dup_searches", s.dup_searches }, { "errors", s.errors }, { "retries", s.retries }, { "edit_churn", s.edit_churn },
		{ "subagents", s.subagents }, { "big", std::move(big) }, { "dup_files", std::move(dups) } });
}

} // namespace ed::session
