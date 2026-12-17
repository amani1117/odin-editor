#include "analytics/usage_model.hpp"

#include "core/json.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <ctime>
#include <format>
#include <fstream>
#include <map>
#include <set>
#include <unordered_map>

namespace ed::analytics {

namespace {

constexpr int64_t kDay = 86400;

int64_t num(const Json& j) {
	const double v = j.as_number(0.0);
	return std::isfinite(v) && v > 0 ? static_cast<int64_t>(v) : 0;
}

std::string str(const Json& j) {
	if (j.is_string()) return j.as_string();
	if (j.is_number()) return std::format("{}", j.as_number());
	return {};
}

// a file's modification time as unix seconds
int64_t mtime_of(const fs::path& path) {
	std::error_code error;
	const auto written = fs::last_write_time(path, error);
	if (error) return 0;
	const auto age = fs::file_time_type::clock::now() - written;
	const auto when = std::chrono::system_clock::now() - std::chrono::duration_cast<std::chrono::system_clock::duration>(age);
	return std::chrono::duration_cast<std::chrono::seconds>(when.time_since_epoch()).count();
}

// days since 1970-01-01 of a civil date (Howard Hinnant's algorithm)
int64_t days_from_civil(int64_t y, unsigned m, unsigned d) {
	y -= m <= 2;
	const int64_t era = (y >= 0 ? y : y - 399) / 400;
	const unsigned yoe = static_cast<unsigned>(y - era * 400);
	const unsigned doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
	const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
	return era * 146097 + static_cast<int64_t>(doe) - 719468;
}

std::string lookup(const std::vector<std::pair<std::string, std::string>>& names, const std::string& key) {
	for (const auto& [k, v] : names)
		if (k == key) return v;
	return key;
}

std::string origin_label(const std::string& origin) {
	if (origin == "chat") return "Chat";
	if (origin == "flow") return "Flows";
	if (origin == "routine") return "Routines";
	if (origin == "background") return "Background";
	if (origin == "assistant") return "Assistant";
	return origin.empty() ? std::string("Other") : origin;
}

std::string trim_title(std::string text, size_t max) {
	for (char& c : text)
		if (c == '\n' || c == '\r' || c == '\t') c = ' ';
	while (!text.empty() && text.front() == ' ') text.erase(text.begin());
	if (text.size() > max) {
		size_t cut = max;
		while (cut > 0 && (static_cast<unsigned char>(text[cut]) & 0xC0) == 0x80) --cut; // not inside a UTF-8 sequence
		text = text.substr(0, cut) + "\xE2\x80\xA6";
	}
	return text;
}

std::string session_label(const Turn& t) {
	if (!t.title.empty()) return trim_title(t.title, 60);
	return t.session.size() > 8 ? "Session " + t.session.substr(0, 8) : "Session " + t.session;
}

// tokens a turn re-sent above half its context window (what an earlier compaction or a fresh session
// would not have re-sent); counted for the turns past 60%
int64_t excess_context(const Turn& t) {
	if (t.ctx_size <= 0 || t.ctx_used <= 0) return 0;
	if (static_cast<double>(t.ctx_used) / static_cast<double>(t.ctx_size) <= 0.6) return 0;
	return std::max<int64_t>(0, t.ctx_used - t.ctx_size / 2);
}

double cost_of_tokens(const Totals& t, int64_t tokens, double factor) {
	if (!t.cost_known() || t.tokens() <= 0 || tokens <= 0) return -1.0;
	return t.cost / static_cast<double>(t.tokens()) * static_cast<double>(tokens) * factor;
}

std::string savings_text(int64_t tokens, double cost) {
	if (tokens <= 0) return {};
	std::string s = "could save ~" + tokens_label(tokens) + " tokens";
	if (cost > 0.005) s += " (~" + cost_label(cost) + ")";
	return s;
}

} // namespace

Injected& Injected::operator+=(const Injected& o) {
	handoff += o.handoff;
	instructions += o.instructions;
	persona += o.persona;
	skills += o.skills;
	other += o.other;
	return *this;
}

// ---- reading ----

int64_t parse_iso_time(std::string_view s) {
	// YYYY-MM-DDTHH:MM:SS[.fff][Z|±HH:MM]
	if (s.size() < 19 || s[4] != '-' || s[7] != '-' || (s[10] != 'T' && s[10] != ' ') || s[13] != ':' || s[16] != ':') return 0;
	auto field = [&](size_t at, size_t n) {
		int64_t v = 0;
		for (size_t i = at; i < at + n; ++i) {
			if (s[i] < '0' || s[i] > '9') return int64_t(-1);
			v = v * 10 + (s[i] - '0');
		}
		return v;
	};
	const int64_t y = field(0, 4), mo = field(5, 2), d = field(8, 2), h = field(11, 2), mi = field(14, 2), se = field(17, 2);
	if (y < 0 || mo < 1 || mo > 12 || d < 1 || d > 31 || h < 0 || mi < 0 || se < 0) return 0;
	int64_t t = days_from_civil(y, static_cast<unsigned>(mo), static_cast<unsigned>(d)) * kDay + h * 3600 + mi * 60 + se;
	size_t i = 19;
	if (i < s.size() && s[i] == '.')
		for (++i; i < s.size() && s[i] >= '0' && s[i] <= '9'; ++i) {
		}
	if (i + 6 <= s.size() && (s[i] == '+' || s[i] == '-')) {
		const int64_t oh = field(i + 1, 2), om = field(i + 4, 2);
		if (oh >= 0 && om >= 0) t -= (s[i] == '+' ? 1 : -1) * (oh * 3600 + om * 60);
	}
	return t;
}

std::optional<Turn> parse_line(std::string_view line) {
	while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) line.remove_suffix(1);
	if (line.empty() || line.front() != '{') return std::nullopt;
	const std::optional<Json> j = Json::parse(line);
	if (!j || !j->is_object()) return std::nullopt;
	const Json& o = *j;
	const std::string kind = o["kind"].as_string_or("turn");
	if (kind != "turn" && kind != "compaction") return std::nullopt;
	Turn t;
	t.compaction = kind == "compaction";
	t.t = o["t"].is_number() ? static_cast<int64_t>(o["t"].as_number()) : parse_iso_time(o["t"].as_string());
	if (t.t <= 0) return std::nullopt;
	t.session = str(o["session"]);
	t.title = str(o["title"]);
	t.engine = str(o["engine"]);
	if (t.engine.empty()) t.engine = "claude"; // a record's engine: "" is Claude Code (engine::record_engine)
	t.model = str(o["model"]);
	t.cwd = str(o["cwd"]);
	t.bot = str(o["bot"]);
	t.origin = str(o["origin"]);
	t.in = num(o["in"]);
	t.cache_read = num(o["cache_read"]);
	t.cache_write = num(o["cache_write"]);
	t.out = num(o["out"]);
	const double cost = o["cost"].as_number(0.0);
	t.cost = std::isfinite(cost) && cost > 0 ? cost : 0.0;
	const double seconds = o["seconds"].as_number(0.0);
	t.seconds = std::isfinite(seconds) && seconds > 0 ? seconds : 0.0;
	t.ctx_used = num(o["ctx_used"]);
	t.ctx_size = num(o["ctx_size"]);
	const Json& inj = o["injected"];
	t.injected.handoff = num(inj["handoff"]);
	t.injected.instructions = num(inj["instructions"]);
	t.injected.persona = num(inj["persona"]);
	t.injected.skills = num(inj["skills"]);
	t.injected.other = num(inj["other"]);
	t.error = o["error"].as_bool(false);
	if (const Json& tools = o["tools"]; tools.is_object()) {
		ToolUse& u = t.tools;
		u.present = true;
		u.calls = num(tools["calls"]);
		u.result_tokens = num(tools["result_tokens"]);
		u.dup_reads = num(tools["dup_reads"]);
		u.dup_read_tokens = num(tools["dup_read_tokens"]);
		u.reads_after_compact = num(tools["reads_after_compact"]);
		u.dup_searches = num(tools["dup_searches"]);
		u.errors = num(tools["errors"]);
		u.retries = num(tools["retries"]);
		u.edit_churn = num(tools["edit_churn"]);
		u.subagents = num(tools["subagents"]);
		for (const auto& [name, n] : tools["by_tool"].members())
			if (num(n) > 0) u.by_tool.emplace_back(name, num(n));
		for (const Json& b : tools["big"].items())
			if (b.is_object() && num(b["tokens"]) > 0) u.big.push_back({ str(b["tool"]), str(b["what"]), num(b["tokens"]) });
		for (const Json& f : tools["dup_files"].items())
			if (f.is_object() && !str(f["path"]).empty()) u.dup_files.push_back({ str(f["path"]), num(f["reads"]), num(f["tokens"]) });
	}
	t.trigger = str(o["trigger"]);
	t.pre_tokens = num(o["pre_tokens"]);
	t.estimated = o["estimated"].as_bool(false);
	return t;
}

std::string to_line(const Turn& t) {
	Json o = Json::object({ { "v", 1 }, { "kind", t.compaction ? "compaction" : "turn" }, { "t", static_cast<long long>(t.t) }, { "session", t.session },
		{ "engine", t.engine }, { "model", t.model } });
	if (t.compaction) {
		o.set("trigger", t.trigger);
		o.set("pre_tokens", static_cast<long long>(t.pre_tokens));
		o.set("cwd", t.cwd);
		return o.dump();
	}
	o.set("title", t.title);
	o.set("cwd", t.cwd);
	o.set("bot", t.bot);
	o.set("origin", t.origin);
	o.set("in", static_cast<long long>(t.in));
	o.set("cache_read", static_cast<long long>(t.cache_read));
	o.set("cache_write", static_cast<long long>(t.cache_write));
	o.set("out", static_cast<long long>(t.out));
	o.set("cost", t.cost);
	o.set("seconds", t.seconds);
	o.set("ctx_used", static_cast<long long>(t.ctx_used));
	o.set("ctx_size", static_cast<long long>(t.ctx_size));
	o.set("injected", Json::object({ { "handoff", static_cast<long long>(t.injected.handoff) }, { "instructions", static_cast<long long>(t.injected.instructions) },
		{ "persona", static_cast<long long>(t.injected.persona) }, { "skills", static_cast<long long>(t.injected.skills) },
		{ "other", static_cast<long long>(t.injected.other) } }));
	o.set("error", t.error);
	if (t.tools.present) {
		const ToolUse& u = t.tools;
		Json by = Json::object(), big = Json::array(), files = Json::array();
		for (const auto& [name, n] : u.by_tool) by.set(name, static_cast<long long>(n));
		for (const ToolUse::Big& b : u.big)
			big.push(Json::object({ { "tool", b.tool }, { "tokens", static_cast<long long>(b.tokens) }, { "what", b.what } }));
		for (const ToolUse::File& f : u.dup_files)
			files.push(Json::object({ { "path", f.path }, { "reads", static_cast<long long>(f.reads) }, { "tokens", static_cast<long long>(f.tokens) } }));
		o.set("tools", Json::object({ { "calls", static_cast<long long>(u.calls) }, { "by_tool", std::move(by) }, { "result_tokens", static_cast<long long>(u.result_tokens) },
							{ "dup_reads", static_cast<long long>(u.dup_reads) }, { "dup_read_tokens", static_cast<long long>(u.dup_read_tokens) },
							{ "reads_after_compact", static_cast<long long>(u.reads_after_compact) }, { "dup_searches", static_cast<long long>(u.dup_searches) },
							{ "errors", static_cast<long long>(u.errors) }, { "retries", static_cast<long long>(u.retries) },
							{ "edit_churn", static_cast<long long>(u.edit_churn) }, { "subagents", static_cast<long long>(u.subagents) }, { "big", std::move(big) },
							{ "dup_files", std::move(files) } }));
	}
	return o.dump();
}

size_t read_log(const fs::path& file, int64_t since, std::vector<Turn>& out) {
	std::ifstream in(file, std::ios::binary);
	if (!in) return 0;
	size_t n = 0;
	std::string line;
	while (std::getline(in, line)) {
		if (line.size() < 8) continue;
		std::optional<Turn> t = parse_line(line);
		if (!t || t->t < since) continue;
		out.push_back(std::move(*t));
		++n;
	}
	return n;
}

std::vector<Turn> read_log_dir(const fs::path& dir, int64_t since) {
	std::vector<Turn> out;
	std::error_code error;
	std::vector<fs::path> logs;
	for (fs::directory_iterator it(dir, error), end; !error && it != end; it.increment(error)) {
		const std::string name = it->path().filename().string();
		if (name != "turns.jsonl" && !(name.starts_with("turns-") && name.ends_with(".jsonl"))) continue;
		// a rotated log not written since the period began holds nothing of it
		if (name != "turns.jsonl" && mtime_of(it->path()) < since) continue;
		logs.push_back(it->path());
	}
	std::sort(logs.begin(), logs.end());
	for (const fs::path& p : logs) read_log(p, since, out);
	std::stable_sort(out.begin(), out.end(), [](const Turn& a, const Turn& b) { return a.t < b.t; });
	return out;
}

namespace {

// the tools a transcript's session used (state across its turns): what each call was, the files read
// so far, the searches made, the edits per file
struct ToolTrack {
	struct Pending {
		std::string tool, path, what, key;
		bool reread = false;
	};
	std::unordered_map<std::string, Pending> pending; // tool_use id -> the call
	std::unordered_map<std::string, int> reads, edits;
	std::set<std::string> searches, read_before_compact;
	std::string failed_key; // the last call that failed (a retry is the same call again)

	static void count(ToolUse& u, const std::string& tool) {
		for (auto& [name, n] : u.by_tool)
			if (name == tool) {
				++n;
				return;
			}
		u.by_tool.emplace_back(tool, 1);
	}
	static std::string relative(const std::string& path, const std::string& cwd) {
		if (!cwd.empty() && path.size() > cwd.size() + 1 && path.starts_with(cwd) && (path[cwd.size()] == '/' || path[cwd.size()] == '\\'))
			return path.substr(cwd.size() + 1);
		return path;
	}
	void use(Turn& cur, const Json& item) {
		ToolUse& u = cur.tools;
		u.present = true;
		const std::string tool = item["name"].as_string_or("tool");
		const Json& input = item["input"];
		++u.calls;
		count(u, tool);
		Pending p;
		p.tool = tool;
		p.key = tool + "\x1F" + input.dump();
		if (p.key == failed_key) ++u.retries;
		failed_key.clear();
		if (tool == "Read" || tool == "NotebookRead") {
			p.path = relative(input["file_path"].as_string_or(input["notebook_path"].as_string()), cur.cwd);
			p.what = p.path;
			if (++reads[p.path] > 1) {
				p.reread = true;
				++u.dup_reads;
			}
			if (read_before_compact.erase(p.path) > 0) ++u.reads_after_compact;
		} else if (tool == "Grep" || tool == "Glob") {
			if (!searches.insert(p.key).second) ++u.dup_searches;
			p.what = input["pattern"].as_string();
		} else if (tool == "Edit" || tool == "Write" || tool == "MultiEdit") {
			if (++edits[relative(input["file_path"].as_string(), cur.cwd)] > 2) ++u.edit_churn;
		} else if (tool == "Task" || tool == "Agent") {
			++u.subagents;
			p.what = input["description"].as_string();
		} else if (tool == "Bash") {
			p.what = input["command"].as_string();
		}
		if (p.what.size() > 80) p.what = trim_title(p.what, 80);
		const std::string id = item["id"].as_string();
		if (!id.empty()) pending[id] = std::move(p);
	}
	void result(Turn& cur, const Json& item, size_t line_size) {
		ToolUse& u = cur.tools;
		u.present = true;
		int64_t chars = 0;
		const Json& content = item["content"];
		if (content.is_string()) chars = static_cast<int64_t>(content.as_string().size());
		else
			for (const Json& c : content.items()) chars += static_cast<int64_t>(c["text"].as_string().size()) + (c["type"].as_string() == "image" ? 6000 : 0);
		if (chars == 0 && line_size > 0) chars = static_cast<int64_t>(line_size);
		const int64_t tokens = chars / 4;
		u.result_tokens += tokens;
		const auto it = pending.find(item["tool_use_id"].as_string());
		const bool failed = item["is_error"].as_bool();
		if (failed) ++u.errors;
		if (it == pending.end()) return;
		const Pending& p = it->second;
		if (failed) failed_key = p.key;
		if (p.reread) {
			u.dup_read_tokens += tokens;
			bool found = false;
			for (ToolUse::File& f : u.dup_files)
				if (f.path == p.path) {
					++f.reads;
					f.tokens += tokens;
					found = true;
				}
			if (!found) u.dup_files.push_back({ p.path, 1, tokens });
		}
		if (tokens >= 5000) u.big.push_back({ p.tool, p.what, tokens });
		pending.erase(it);
	}
	void compacted() {
		for (const auto& [path, n] : reads) read_before_compact.insert(path);
		reads.clear();
		searches.clear();
	}
};

// one transcript -> its turns (each prompt with the API calls that answered it, the tools they called)
void read_transcript(const fs::path& file, int64_t since, int64_t until, std::vector<Turn>& out) {
	std::ifstream in(file, std::ios::binary);
	if (!in) return;
	const std::string session = file.stem().string();
	std::string title;
	Turn cur;
	bool open = false;
	ToolTrack tools;
	std::unordered_map<std::string, std::array<int64_t, 4>> seen; // message id -> the usage counted
	std::set<std::string> uses_seen;                                // tool_use ids counted (a message is written once per block)
	auto flush = [&] {
		if (open && cur.tokens() > 0 && cur.t >= since && cur.t < until) {
			cur.title = title;
			if (cur.ctx_used > 0) cur.ctx_size = cur.ctx_used > 200000 || cur.model.find("[1m]") != std::string::npos ? 1000000 : 200000;
			out.push_back(cur);
		}
		open = false;
	};
	auto start = [&](const Json& j, int64_t when) {
		cur = Turn();
		cur.session = session;
		cur.engine = "claude";
		cur.estimated = true;
		cur.cwd = j["cwd"].as_string();
		cur.t = when;
		open = true;
	};
	std::string line;
	while (std::getline(in, line)) {
		const bool usage = line.find("\"usage\"") != std::string::npos && line.find("\"assistant\"") != std::string::npos;
		const bool compact = line.find("compact_boundary") != std::string::npos;
		const bool is_user = !usage && !compact && (line.find("\"type\":\"user\"") != std::string::npos || line.find("\"type\": \"user\"") != std::string::npos);
		const bool result = is_user && line.find("\"tool_result\"") != std::string::npos;
		const bool user = is_user && !result;
		if (!usage && !compact && !user && !result) continue;
		// a huge tool result (a log dump) is counted by its size, not parsed
		if (result && line.size() > (2u << 20)) {
			if (open) {
				cur.tools.present = true;
				cur.tools.result_tokens += static_cast<int64_t>(line.size() / 4);
			}
			continue;
		}
		const std::optional<Json> parsed = Json::parse(line);
		if (!parsed) continue;
		const Json& j = *parsed;
		if (j["isSidechain"].as_bool() || j["isMeta"].as_bool()) continue;
		const std::string& type = j["type"].as_string();
		const int64_t when = parse_iso_time(j["timestamp"].as_string());
		if (compact && type == "system") {
			flush();
			tools.compacted();
			const Json& meta = j["compactMetadata"];
			if (when >= since && when < until) {
				Turn c;
				c.compaction = true;
				c.estimated = true;
				c.t = when;
				c.session = session;
				c.engine = "claude";
				c.cwd = j["cwd"].as_string();
				c.trigger = meta["trigger"].as_string_or("auto");
				c.pre_tokens = num(meta["preTokens"]);
				out.push_back(std::move(c));
			}
			continue;
		}
		if (type == "user" && result) {
			if (!open) continue;
			for (const Json& item : j["message"]["content"].items())
				if (item["type"].as_string() == "tool_result") tools.result(cur, item, 0);
			continue;
		}
		if (type == "user" && user) {
			const Json& content = j["message"]["content"];
			std::string text = content.is_string() ? content.as_string() : std::string();
			if (content.is_array())
				for (const Json& item : content.items())
					if (item["type"].as_string() == "text") {
						text = item["text"].as_string();
						break;
					}
			if (text.empty() || text.starts_with("<command-") || text.starts_with("<local-command")) continue;
			flush();
			if (title.empty()) title = trim_title(text, 80);
			start(j, when);
			continue;
		}
		if (type != "assistant") continue;
		const Json& message = j["message"];
		const Json& u = message["usage"];
		if (!u.is_object()) continue;
		if (!open) start(j, when); // a transcript that starts mid-turn (resumed, cut)
		const std::string& model = message["model"].as_string();
		if (model == "<synthetic>") {
			cur.error = true;
			continue;
		}
		if (!model.empty()) cur.model = model;
		const std::array<int64_t, 4> now{ num(u["input_tokens"]), num(u["cache_read_input_tokens"]), num(u["cache_creation_input_tokens"]), num(u["output_tokens"]) };
		std::array<int64_t, 4>& before = seen[message["id"].as_string_or(std::to_string(seen.size()))];
		int64_t* fields[4] = { &cur.in, &cur.cache_read, &cur.cache_write, &cur.out };
		for (size_t k = 0; k < 4; ++k)
			if (now[k] > before[k]) {
				*fields[k] += now[k] - before[k];
				before[k] = now[k];
			}
		cur.ctx_used = now[0] + now[1] + now[2] + now[3];
		if (when > 0) cur.t = when; // a turn's time: its last answer
		for (const Json& item : message["content"].items())
			if (item["type"].as_string() == "tool_use" && uses_seen.insert(item["id"].as_string_or(std::to_string(uses_seen.size()) + "#")).second) tools.use(cur, item);
	}
	flush();
}

} // namespace

std::vector<Turn> read_claude_transcripts(const fs::path& projects, int64_t since, int64_t until) {
	std::vector<Turn> out;
	if (until <= since) return out;
	std::error_code error;
	for (fs::directory_iterator dirs(projects, error), end; !error && dirs != end; dirs.increment(error)) {
		std::error_code e2;
		if (!dirs->is_directory(e2)) continue;
		for (fs::directory_iterator files(dirs->path(), e2), fend; !e2 && files != fend; files.increment(e2)) {
			if (files->path().extension() != ".jsonl") continue;
			if (mtime_of(files->path()) < since) continue;
			read_transcript(files->path(), since, until, out);
		}
	}
	std::stable_sort(out.begin(), out.end(), [](const Turn& a, const Turn& b) { return a.t < b.t; });
	return out;
}

// ---- the selection ----

const char* range_label(Range range) {
	switch (range) {
	case Range::Today: return "Today";
	case Range::Week: return "7 days";
	case Range::Month: return "30 days";
	}
	return "";
}

int64_t local_utc_offset(int64_t now) {
	const std::time_t t = static_cast<std::time_t>(now);
	std::tm local{}, utc{};
#if defined(_WIN32)
	localtime_s(&local, &t);
	gmtime_s(&utc, &t);
#else
	localtime_r(&t, &local);
	gmtime_r(&t, &utc);
#endif
	const int64_t l = days_from_civil(local.tm_year + 1900, static_cast<unsigned>(local.tm_mon + 1), static_cast<unsigned>(local.tm_mday)) * kDay +
		local.tm_hour * 3600 + local.tm_min * 60 + local.tm_sec;
	const int64_t u = days_from_civil(utc.tm_year + 1900, static_cast<unsigned>(utc.tm_mon + 1), static_cast<unsigned>(utc.tm_mday)) * kDay +
		utc.tm_hour * 3600 + utc.tm_min * 60 + utc.tm_sec;
	return l - u;
}

Query make_query(Range range, int64_t now, int64_t utc_offset) {
	Query q;
	q.end = now + 1;
	q.utc_offset = utc_offset;
	q.range_label = range_label(range);
	const int64_t midnight = (now + utc_offset) / kDay * kDay - utc_offset;
	switch (range) {
	case Range::Today:
		q.start = midnight;
		q.prev_start = midnight - kDay;
		break;
	case Range::Week:
		q.start = midnight - 6 * kDay; // today and the 6 days before
		q.prev_start = q.start - 7 * kDay;
		break;
	case Range::Month:
		q.start = midnight - 29 * kDay;
		q.prev_start = q.start - 30 * kDay;
		break;
	}
	return q;
}

// ---- the numbers ----

void Totals::add(const Turn& t) {
	if (t.compaction) {
		(t.trigger == "manual" ? compact_manual : compact_auto) += 1;
		return;
	}
	in += t.in;
	cache_read += t.cache_read;
	cache_write += t.cache_write;
	out += t.out;
	if (t.cost > 0) {
		cost += t.cost;
		++cost_turns;
	}
	++turns;
	if (t.error) ++errors;
	if (t.estimated) ++estimated_turns;
	seconds += t.seconds;
	if (t.ctx_size > 0 && t.ctx_used > 0) {
		occupancy_sum += std::min(1.0, static_cast<double>(t.ctx_used) / static_cast<double>(t.ctx_size));
		++occupancy_n;
	}
	injected += t.injected;
	if (t.tools.present) {
		const ToolUse& u = t.tools;
		++tool_turns;
		tool_input += t.input();
		calls += u.calls;
		result_tokens += u.result_tokens;
		dup_reads += u.dup_reads;
		dup_read_tokens += u.dup_read_tokens;
		reads_after_compact += u.reads_after_compact;
		dup_searches += u.dup_searches;
		tool_errors += u.errors;
		retries += u.retries;
		edit_churn += u.edit_churn;
		subagents += u.subagents;
	}
}

double Totals::cache_hit() const { return input() > 0 ? static_cast<double>(cache_read) / static_cast<double>(input()) : -1.0; }
double Totals::avg_occupancy() const { return occupancy_n > 0 ? occupancy_sum / occupancy_n : -1.0; }
double Totals::injected_share() const { return input() > 0 ? static_cast<double>(injected.total()) / static_cast<double>(input()) : -1.0; }
double Totals::cost_per_turn() const { return cost_turns > 0 ? cost / cost_turns : -1.0; }
double Totals::calls_per_turn() const { return tool_turns > 0 ? static_cast<double>(calls) / tool_turns : -1.0; }
double Totals::tokens_per_call() const { return calls > 0 ? static_cast<double>(result_tokens) / static_cast<double>(calls) : -1.0; }
double Totals::tool_share() const { return tool_turns > 0 && tool_input > 0 ? std::min(1.0, static_cast<double>(result_tokens) / static_cast<double>(tool_input)) : -1.0; }
double Totals::waste_share() const { return tool_turns > 0 && tool_input > 0 ? std::min(1.0, static_cast<double>(dup_read_tokens) / static_cast<double>(tool_input)) : -1.0; }
double Totals::fail_rate() const { return calls > 0 ? std::min(1.0, static_cast<double>(tool_errors + retries) / static_cast<double>(calls)) : -1.0; }

Score score_of(const Totals& t, double calls_median, bool caches) {
	Score s;
	auto clamp_points = [](double v, int max) { return static_cast<int>(std::lround(std::clamp(v, 0.0, static_cast<double>(max)))); };
	if (t.tool_turns > 0) {
		s.known = true;
		s.waste = t.waste_share();
		if (s.waste >= 0) s.p_waste = clamp_points(s.waste * 150.0, 30); // 20% of the input re-read: -30
		s.fail_rate = t.fail_rate();
		if (s.fail_rate >= 0) s.p_fail = clamp_points(s.fail_rate * 100.0, 25); // 25% failed or retried: -25
		if (calls_median > 0 && t.calls_per_turn() >= 0) {
			s.calls_ratio = t.calls_per_turn() / calls_median;
			s.p_calls = clamp_points((s.calls_ratio - 1.0) * 10.0, 20); // 3x the median: -20
		}
	}
	if (caches && t.input() > 0) {
		s.known = true;
		s.cache_hit = t.cache_hit();
		s.p_cache = clamp_points((0.8 - s.cache_hit) * 50.0, 25); // 30% hit: -25
	}
	s.value = s.known ? std::max(0, 100 - s.p_waste - s.p_fail - s.p_calls - s.p_cache) : 0;
	return s;
}

std::string Score::explain() const {
	if (!known) return "No tool or cache data to score.";
	std::string out = std::format("{} / 100", value);
	auto part = [&](const std::string& what, int points) { out += "\n" + what + (points > 0 ? std::format("  \xE2\x88\x92{}", points) : std::string("  \xC2\xB1" "0")); };
	if (waste >= 0) part("re-reads " + percent_label(waste) + " of input", p_waste);
	if (fail_rate >= 0) part("failed / retried calls " + percent_label(fail_rate), p_fail);
	if (calls_ratio >= 0) part(std::format("calls per turn {:.1f}\xC3\x97 the median", calls_ratio), p_calls);
	if (cache_hit >= 0) part("cache hit " + percent_label(cache_hit), p_cache);
	return out;
}

namespace {

std::string normal(std::string p) {
	for (char& c : p)
		if (c == '\\') c = '/';
	while (p.size() > 1 && p.back() == '/') p.pop_back();
	return p;
}

std::string last_part(const std::string& p) {
	const size_t slash = p.rfind('/');
	return slash == std::string::npos ? p : p.substr(slash + 1);
}

// the root of `roots` holding cwd (the longest), "" none
std::string root_of(const std::string& cwd, const std::vector<std::string>& roots) {
	const std::string c = normal(cwd);
	std::string best;
	for (const std::string& r0 : roots) {
		const std::string r = normal(r0);
		if (r.empty()) continue;
		if ((c == r || (c.size() > r.size() && c.starts_with(r) && c[r.size()] == '/')) && r.size() > best.size()) best = r;
	}
	return best;
}

} // namespace

bool under_roots(const std::string& cwd, const std::vector<std::string>& roots) { return !root_of(cwd, roots).empty(); }

std::string project_name(const std::string& cwd, const std::vector<std::string>& roots) {
	const std::string root = root_of(cwd, roots);
	const std::string name = last_part(root.empty() ? normal(cwd) : root);
	return name.empty() ? std::string("(no folder)") : name;
}

namespace {

struct Group {
	Row row;
	std::set<std::string> sessions;
};

void into(std::map<std::string, Group>& groups, const std::string& key, const std::string& label, const Turn& t) {
	Group& g = groups[key];
	if (g.row.key.empty()) {
		g.row.key = key;
		g.row.label = label;
		g.row.estimated = true;
	}
	g.row.totals.add(t);
	if (!t.compaction) g.row.estimated = g.row.estimated && t.estimated;
	if (!t.session.empty()) g.sessions.insert(t.session);
	if (t.t >= g.row.last) {
		g.row.last = t.t;
		if (!t.engine.empty()) g.row.engine = t.engine;
		if (!t.cwd.empty()) g.row.cwd = t.cwd;
	}
	if (!t.title.empty() && g.row.title.empty()) g.row.title = t.title;
}

std::vector<Row> rows_of(std::map<std::string, Group>& groups, size_t max = 0) {
	std::vector<Row> rows;
	for (auto& [k, g] : groups) {
		g.row.totals.sessions = static_cast<int>(g.sessions.size());
		rows.push_back(std::move(g.row));
	}
	std::stable_sort(rows.begin(), rows.end(), [](const Row& a, const Row& b) {
		if (a.totals.tokens() != b.totals.tokens()) return a.totals.tokens() > b.totals.tokens();
		return a.key < b.key;
	});
	if (max > 0 && rows.size() > max) rows.resize(max);
	return rows;
}

} // namespace

Report aggregate(const std::vector<Turn>& turns, const Query& q, const std::vector<std::pair<std::string, std::string>>& names) {
	Report r;
	std::set<std::string> engines, caching, all_sessions, prev_sessions;
	std::map<std::string, Group> by_engine, by_model, by_origin, by_bot, by_project, by_session, by_actor;
	std::map<std::string, int64_t> tools;
	std::map<std::pair<std::string, std::string>, Reread> rereads; // (session, path)
	std::vector<Turn> shown;
	r.bucket_seconds = q.end - q.start <= kDay + 1 ? 3600 : kDay;
	// the bars: every bucket of the period, empty ones too
	for (int64_t b = q.start; b < q.end; b += r.bucket_seconds) {
		Day d;
		d.start = b;
		r.days.push_back(d);
	}
	for (const Turn& t : turns) {
		if (!t.compaction && (t.cache_read > 0 || t.cache_write > 0)) caching.insert(t.engine);
		if (t.t < q.prev_start || t.t >= q.end) continue;
		if (q.only_project && !under_roots(t.cwd, q.roots)) continue;
		if (t.t >= q.start) engines.insert(t.engine);
		if (!q.engine.empty() && t.engine != q.engine) continue;
		if (t.t < q.start) {
			r.previous.add(t);
			if (!t.session.empty()) prev_sessions.insert(t.session);
			continue;
		}
		shown.push_back(t);
		r.total.add(t);
		if (t.estimated) r.has_estimated = true;
		if (!t.session.empty()) all_sessions.insert(t.session);
		if (r.first == 0 || t.t < r.first) r.first = t.t;
		r.last = std::max(r.last, t.t);
		into(by_engine, t.engine, lookup(names, t.engine), t);
		if (!t.compaction || !t.model.empty()) into(by_model, t.model.empty() ? "(unknown)" : t.model, {}, t);
		if (!t.compaction) into(by_origin, t.origin, origin_label(t.origin), t);
		if (!t.compaction) into(by_bot, t.bot, t.bot.empty() ? std::string("No bot (you, Maestro)") : actor_of(t, names).second, t);
		into(by_project, project_name(t.cwd, q.roots), {}, t);
		if (!t.session.empty()) into(by_session, t.session, {}, t);
		if (!t.compaction)
			if (const auto [key, label] = actor_of(t, names); !key.empty()) into(by_actor, key, label, t);
		for (const auto& [tool, n] : t.tools.by_tool) tools[tool] += n;
		for (const ToolUse::File& f : t.tools.dup_files) {
			Reread& rr = rereads[{ t.session, f.path }];
			rr.path = f.path;
			rr.session = t.session;
			rr.engine = t.engine;
			rr.cwd = t.cwd;
			if (rr.session_label.empty() || !t.title.empty()) rr.session_label = session_label(t);
			rr.reads += f.reads;
			rr.tokens += f.tokens;
		}
		for (const ToolUse::Big& b : t.tools.big) r.heavy.push_back({ b.tool, b.what, t.session, session_label(t), t.engine, t.cwd, b.tokens });
		if (!t.compaction && !r.days.empty()) {
			const size_t i = static_cast<size_t>(std::clamp<int64_t>((t.t - q.start) / r.bucket_seconds, 0, static_cast<int64_t>(r.days.size()) - 1));
			Day& d = r.days[i];
			d.in += t.in;
			d.cache_read += t.cache_read;
			d.cache_write += t.cache_write;
			d.out += t.out;
			d.cost += t.cost;
			++d.turns;
		}
	}
	r.total.sessions = static_cast<int>(all_sessions.size());
	r.previous.sessions = static_cast<int>(prev_sessions.size());
	r.engines.assign(engines.begin(), engines.end());
	r.by_engine = rows_of(by_engine);
	for (const Row& row : r.by_engine)
		if (row.totals.turns > 0 && !row.totals.cost_known()) r.engines_no_cost.push_back(row.key);
	r.by_model = rows_of(by_model);
	r.by_origin = rows_of(by_origin);
	r.by_bot = rows_of(by_bot);
	r.by_project = rows_of(by_project);
	r.top_sessions = rows_of(by_session, 10);
	for (Row& row : r.top_sessions) {
		Turn probe;
		probe.title = row.title;
		probe.session = row.key;
		row.label = session_label(probe);
	}
	r.by_actor = rows_of(by_actor);
	// the scores: each table's rows against their peers' median calls per turn
	auto score = [&](std::vector<Row>& rows) {
		std::vector<double> rates;
		for (const Row& row : rows)
			if (row.totals.calls_per_turn() > 0) rates.push_back(row.totals.calls_per_turn());
		double median = -1;
		if (rates.size() >= 2) {
			std::sort(rates.begin(), rates.end());
			median = rates.size() % 2 ? rates[rates.size() / 2] : (rates[rates.size() / 2 - 1] + rates[rates.size() / 2]) / 2.0;
		}
		for (Row& row : rows) row.score = score_of(row.totals, median, caching.count(row.engine) > 0);
	};
	score(r.by_engine);
	score(r.by_bot);
	score(r.by_origin);
	score(r.by_actor);
	score(r.top_sessions);
	r.by_tool.assign(tools.begin(), tools.end());
	std::stable_sort(r.by_tool.begin(), r.by_tool.end(), [](const auto& a, const auto& b) { return a.second > b.second; });
	for (auto& [k, rr] : rereads) r.rereads.push_back(std::move(rr));
	std::stable_sort(r.rereads.begin(), r.rereads.end(), [](const Reread& a, const Reread& b) { return a.tokens > b.tokens; });
	if (r.rereads.size() > 10) r.rereads.resize(10);
	std::stable_sort(r.heavy.begin(), r.heavy.end(), [](const HeavyResult& a, const HeavyResult& b) { return a.tokens > b.tokens; });
	if (r.heavy.size() > 10) r.heavy.resize(10);
	r.insights = compute_insights(shown, r.total, r.previous, names, std::vector<std::string>(caching.begin(), caching.end()));
	return r;
}

// ---- the insights ----

std::pair<std::string, std::string> actor_of(const Turn& t, const std::vector<std::pair<std::string, std::string>>& names) {
	if (!t.bot.empty()) {
		const std::string key = "bot:" + t.bot;
		std::string label = lookup(names, key);
		return { key, label == key ? t.bot : label };
	}
	if (t.origin == "flow" || t.origin == "routine" || t.origin == "background")
		return { t.origin + ":" + t.title,
			(t.origin == "flow" ? "flow " : t.origin == "routine" ? "routine " : "background task ") + ("\xE2\x80\x9C" + trim_title(t.title, 40) + "\xE2\x80\x9D") };
	return {};
}

std::vector<Insight> compute_insights(const std::vector<Turn>& shown, const Totals& total, const Totals& previous,
	const std::vector<std::pair<std::string, std::string>>& names, const std::vector<std::string>& caching_engines) {
	std::vector<Insight> out;
	auto caches = [&](const std::string& engine) { return std::find(caching_engines.begin(), caching_engines.end(), engine) != caching_engines.end(); };

	struct Agg {
		Totals totals;
		std::string engine, cwd, title, session;
		int64_t excess = 0;
		int64_t pre_tokens = 0;
	};
	std::map<std::string, Agg> engines, sessions;
	for (const Turn& t : shown) {
		Agg& s = sessions[t.session];
		s.totals.add(t);
		s.session = t.session;
		if (!t.engine.empty()) s.engine = t.engine;
		if (!t.cwd.empty()) s.cwd = t.cwd;
		if (s.title.empty() && !t.title.empty()) s.title = t.title;
		s.excess += excess_context(t);
		if (t.compaction && t.trigger != "manual") s.pre_tokens += t.pre_tokens;
		engines[t.engine].totals.add(t);
	}

	// 1. a low cache hit rate where the engine caches at all
	constexpr double kGoodHit = 0.8;
	for (const auto& [id, e] : engines) {
		const Totals& x = e.totals;
		if (!caches(id) || x.turns < 10 || x.input() < 50000 || x.cache_hit() >= 0.5) continue;
		Insight i;
		i.kind = Insight::Kind::LowCache;
		i.subject = lookup(names, id);
		i.engine = id;
		i.title = std::format("Low cache hit rate on {}", i.subject);
		i.savable_tokens = static_cast<int64_t>((kGoodHit - x.cache_hit()) * static_cast<double>(x.input()));
		i.savable_cost = cost_of_tokens(x, i.savable_tokens, 0.9); // a cached token costs about a tenth
		i.detail = std::format("Only {} of the input came from the cache over {} turns ({} fresh, {} written, {} read). The prompt prefix changes every turn "
							   "(something that varies placed before the history: a time, reordered instructions, tools or files injected up front), so the engine "
							   "pays full price for it again. Keep the beginning of the prompt stable and append what changes.",
			percent_label(x.cache_hit()), x.turns, tokens_label(x.in), tokens_label(x.cache_write), tokens_label(x.cache_read));
		out.push_back(std::move(i));
	}
	std::vector<Insight> per_session;
	for (const auto& [key, s] : sessions) {
		const Totals& x = s.totals;
		const std::string name = s.title.empty() ? (key.size() > 8 ? "Session " + key.substr(0, 8) : "Session " + key) : "\xE2\x80\x9C" + trim_title(s.title, 48) + "\xE2\x80\x9D";
		auto base = [&](Insight::Kind kind) {
			Insight i;
			i.kind = kind;
			i.subject = name;
			i.session = key;
			i.engine = s.engine;
			i.cwd = s.cwd;
			return i;
		};
		if (caches(s.engine) && x.turns >= 8 && x.input() >= 50000 && x.cache_hit() < 0.5) {
			Insight i = base(Insight::Kind::LowCache);
			i.title = std::format("Low cache hit rate in {}", name);
			i.savable_tokens = static_cast<int64_t>((kGoodHit - x.cache_hit()) * static_cast<double>(x.input()));
			i.savable_cost = cost_of_tokens(x, i.savable_tokens, 0.9);
			i.detail = std::format("{} of its input was a cache hit over {} turns on {} ({} fresh, {} read). The prompt prefix changes every turn: keep what "
								   "varies at the end so the engine can reuse the rest.",
				percent_label(x.cache_hit()), x.turns, lookup(names, s.engine), tokens_label(x.in), tokens_label(x.cache_read));
			per_session.push_back(std::move(i));
		}
		const bool compacted = x.compact_auto >= 2;
		if (compacted) {
			Insight i = base(Insight::Kind::Compactions);
			i.title = std::format("{} compacted automatically {} times", name, x.compact_auto);
			i.savable_tokens = s.excess;
			i.savable_cost = cost_of_tokens(x, s.excess, 1.0);
			i.detail = std::format("{} automatic compactions{} over {} turns{}: each one comes when the window is full, and every turn before it re-sends "
								   "the whole context. Compact manually earlier (at a natural break, around half the window) or start a fresh session with a handoff.",
				x.compact_auto, s.pre_tokens > 0 ? std::format(" (~{} tokens before each)", tokens_label(s.pre_tokens / x.compact_auto)) : std::string(), x.turns,
				x.avg_occupancy() >= 0 ? std::format(", the context at {} on average", percent_label(x.avg_occupancy())) : std::string());
			per_session.push_back(std::move(i));
		}
		if (!compacted && x.occupancy_n >= 3 && x.avg_occupancy() > 0.8) {
			Insight i = base(Insight::Kind::HighContext);
			i.title = std::format("{} runs with a nearly full context", name);
			i.savable_tokens = s.excess;
			i.savable_cost = cost_of_tokens(x, s.excess, 1.0);
			i.detail = std::format("Its turns ended at {} of the context window on average ({} turns, ~{} tokens re-sent per turn): every turn is "
								   "expensive. Compact it, or continue in a fresh session with a short handoff.",
				percent_label(x.avg_occupancy()), x.turns, tokens_label(x.turns > 0 ? x.input() / x.turns : 0));
			per_session.push_back(std::move(i));
		}
	}
	// the sessions with the most to save first; at most 4 of them
	std::stable_sort(per_session.begin(), per_session.end(), [](const Insight& a, const Insight& b) { return a.savable_tokens > b.savable_tokens; });
	if (per_session.size() > 4) per_session.resize(4);
	for (Insight& i : per_session) out.push_back(std::move(i));

	// 4. what Odin adds to the prompts
	if (const double share = total.injected_share(); share > 0.15) {
		const Injected& inj = total.injected;
		std::vector<std::pair<int64_t, std::string>> sources = { { inj.handoff, "handoffs" }, { inj.instructions, "instructions" }, { inj.persona, "bot personas" },
			{ inj.skills, "skills" }, { inj.other, "other context" } };
		std::stable_sort(sources.begin(), sources.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
		std::string parts;
		for (const auto& [n, label] : sources)
			if (n > 0) parts += (parts.empty() ? "" : ", ") + label + " " + tokens_label(n);
		const std::string& top = sources.front().second;
		const char* advice = top == "handoffs" ? "Hand off a summary rather than the conversation."
			: top == "instructions"            ? "Trim the instructions Odin adds to every session (keep them short and stable, so they cache)."
			: top == "bot personas"            ? "Shorten the bots' personas: a few lines of role and rules."
			: top == "skills"                  ? "Load fewer skills per session: only the ones the task needs."
											   : "Check what else is added to every prompt.";
		Insight i;
		i.kind = Insight::Kind::Injected;
		i.subject = top;
		i.title = std::format("Odin's own context is {} of the input", percent_label(share));
		i.savable_tokens = std::max<int64_t>(0, inj.total() - total.input() / 10);
		i.savable_cost = cost_of_tokens(total, i.savable_tokens, 1.0);
		i.detail = std::format("Odin added {} tokens to the prompts ({}); {} is the largest. {}", tokens_label(inj.total()), parts, top, advice);
		out.push_back(std::move(i));
	}

	// 5. a bot / flow / routine far from its peers
	struct Actor {
		Totals totals;
		std::string label;
	};
	std::map<std::string, Actor> actors;
	for (const Turn& t : shown) {
		if (t.compaction) continue;
		const auto [key, label] = actor_of(t, names);
		if (key.empty()) continue;
		Actor& a = actors[key];
		a.totals.add(t);
		a.label = label;
	}
	std::vector<double> rates;
	for (const auto& [k, a] : actors)
		if (a.totals.turns >= 3) rates.push_back(static_cast<double>(a.totals.tokens_per_turn()));
	if (rates.size() >= 3) {
		std::vector<double> sorted = rates;
		std::sort(sorted.begin(), sorted.end());
		const size_t n = sorted.size();
		const double median = n % 2 ? sorted[n / 2] : (sorted[n / 2 - 1] + sorted[n / 2]) / 2.0;
		for (const auto& [k, a] : actors) {
			const Totals& x = a.totals;
			if (x.turns < 3 || median <= 0) continue;
			const double rate = static_cast<double>(x.tokens_per_turn());
			if (rate > 2.0 * median) {
				Insight i;
				i.kind = Insight::Kind::HeavySpender;
				i.subject = a.label;
				i.title = std::format("{} spends a lot", a.label);
				i.savable_tokens = static_cast<int64_t>((rate - median) * x.turns);
				i.savable_cost = cost_of_tokens(x, i.savable_tokens, 1.0);
				i.detail = std::format("{} tokens per turn over {} turns, {:.1f}x the median of its peers ({}){}. Narrow its task and the files it reads, "
									   "or give it a cheaper model for routine work.",
					tokens_label(x.tokens_per_turn()), x.turns, rate / median, tokens_label(static_cast<int64_t>(median)),
					x.cost_known() ? std::format(", {} per turn", cost_label(x.cost_per_turn())) : std::string());
				out.push_back(std::move(i));
			} else if (rate < 0.5 * median && x.errors > 0) {
				Insight i;
				i.kind = Insight::Kind::UnderSpecified;
				i.subject = a.label;
				i.title = std::format("{} may be under-specified", a.label);
				i.detail = std::format("{} tokens per turn (peers' median {}) and {} of its {} turns ended in an error: it stops early. Give it more "
									   "context, a clearer task or the tools it needs.",
					tokens_label(x.tokens_per_turn()), tokens_label(static_cast<int64_t>(median)), x.errors, x.turns);
				out.push_back(std::move(i));
			}
		}
	}

	// ---- workflow efficiency (the turns whose line says its tool calls) ----
	const bool tool_data = total.tool_turns > 0;
	const double per_call = total.tokens_per_call() > 0 ? total.tokens_per_call() : 0.0;

	// 7. a file read again and again in a session
	if (tool_data) {
		struct File {
			int64_t reads = 0, tokens = 0;
			std::string session, engine, cwd, label;
		};
		std::map<std::pair<std::string, std::string>, File> files;
		for (const Turn& t : shown)
			for (const ToolUse::File& f : t.tools.dup_files) {
				File& x = files[{ t.session, f.path }];
				x.reads += f.reads;
				x.tokens += f.tokens;
				x.session = t.session;
				x.engine = t.engine;
				x.cwd = t.cwd;
				if (x.label.empty() || !t.title.empty()) x.label = session_label(t);
			}
		std::vector<Insight> found;
		for (const auto& [key, f] : files) {
			if (f.reads < 4 && f.tokens < 20000) continue;
			Insight i;
			i.kind = Insight::Kind::Reread;
			i.subject = key.second;
			i.session = f.session;
			i.engine = f.engine;
			i.cwd = f.cwd;
			i.title = std::format("{} re-read {}\xC3\x97 in \xE2\x80\x9C{}\xE2\x80\x9D", key.second, f.reads, f.label);
			i.savable_tokens = f.tokens;
			i.detail = std::format("~{} tokens went to reading it again. Keep it in context (refer back to it), or ask for the lines needed "
								   "(a range, a grep) rather than the whole file.",
				tokens_label(f.tokens));
			found.push_back(std::move(i));
		}
		std::stable_sort(found.begin(), found.end(), [](const Insight& a, const Insight& b) { return a.savable_tokens > b.savable_tokens; });
		if (found.size() > 3) found.resize(3);
		for (Insight& i : found) out.push_back(std::move(i));
	}

	// 8. a tool whose results are heavy
	{
		std::map<std::string, std::pair<int64_t, int64_t>> heavy; // tool -> (count, tokens)
		for (const Turn& t : shown)
			for (const ToolUse::Big& b : t.tools.big) {
				heavy[b.tool].first += 1;
				heavy[b.tool].second += b.tokens;
			}
		for (const auto& [tool, ct] : heavy) {
			const int64_t avg = ct.second / std::max<int64_t>(1, ct.first);
			if (ct.first < 3 || avg < 8000) continue;
			Insight i;
			i.kind = Insight::Kind::HeavyOutput;
			i.subject = tool;
			i.title = std::format("{} outputs average {} tokens", tool, tokens_label(avg));
			i.savable_tokens = std::max<int64_t>(0, ct.second - ct.first * 2000); // trimmed to ~2k each
			i.savable_cost = cost_of_tokens(total, i.savable_tokens, 1.0);
			const char* advice = tool == "Bash" || tool == "shell" || tool == "run_shell_command" ? "Pipe long output through head, tail or grep; send logs to a file and read the part that matters."
				: tool == "Read" || tool == "read_file"                                       ? "Ask for line ranges of big files rather than the whole file."
				: tool == "Grep" || tool == "Glob" || tool == "search"                        ? "Narrow the pattern or the folder; limit the number of matches."
																							  : "Narrow what it returns.";
			i.detail = std::format("{} results of {} tokens or more, {} in all. {}", ct.first, tokens_label(5000), tokens_label(ct.second), advice);
			out.push_back(std::move(i));
		}
	}

	// 9. an actor that makes many more calls per turn than its peers
	if (tool_data) {
		std::vector<double> calls;
		for (const auto& [k, a] : actors)
			if (a.totals.tool_turns >= 3 && a.totals.calls_per_turn() > 0) calls.push_back(a.totals.calls_per_turn());
		if (calls.size() >= 3) {
			std::sort(calls.begin(), calls.end());
			const size_t n = calls.size();
			const double median = n % 2 ? calls[n / 2] : (calls[n / 2 - 1] + calls[n / 2]) / 2.0;
			for (const auto& [k, a] : actors) {
				const Totals& x = a.totals;
				if (x.tool_turns < 3 || median <= 0 || x.calls_per_turn() < 2.5 * median) continue;
				Insight i;
				i.kind = Insight::Kind::ManyCalls;
				i.subject = a.label;
				i.title = std::format("{} makes {:.1f}\xC3\x97 more calls per turn than the others", a.label, x.calls_per_turn() / median);
				const double extra = (x.calls_per_turn() - median) * x.tool_turns;
				i.savable_tokens = static_cast<int64_t>(extra * std::max(0.0, x.tokens_per_call()));
				i.savable_cost = cost_of_tokens(x, i.savable_tokens, 1.0);
				i.detail = std::format("{:.1f} tool calls per turn (median {:.1f}) over {} turns, {} tokens per call. Give it the files and commands up front, "
									   "or a narrower task, so it explores less.",
					x.calls_per_turn(), median, x.tool_turns, tokens_label(static_cast<int64_t>(std::max(0.0, x.tokens_per_call()))));
				out.push_back(std::move(i));
			}
		}
	}

	// 10. calls that fail and are retried
	if (tool_data && total.calls >= 20 && total.fail_rate() >= 0.15) {
		std::map<std::string, int64_t> tools;
		for (const Turn& t : shown)
			for (const auto& [tool, n] : t.tools.by_tool) tools[tool] += n;
		std::vector<std::pair<std::string, int64_t>> most(tools.begin(), tools.end());
		std::stable_sort(most.begin(), most.end(), [](const auto& a, const auto& b) { return a.second > b.second; });
		std::string list;
		for (size_t k = 0; k < most.size() && k < 3; ++k) list += (list.empty() ? "" : ", ") + std::format("{} {}", most[k].first, most[k].second);
		Insight i;
		i.kind = Insight::Kind::ToolFailures;
		i.subject = most.empty() ? std::string("tools") : most.front().first;
		i.title = std::format("{} of tool calls fail or are retried", percent_label(total.fail_rate()));
		i.savable_tokens = static_cast<int64_t>(static_cast<double>(total.tool_errors + total.retries) * per_call);
		i.savable_cost = cost_of_tokens(total, i.savable_tokens, 1.0);
		i.detail = std::format("{} failed and {} retried of {} calls{}. Check the commands and paths the sessions get wrong (a wrong build "
							   "folder, a missing tool, permissions) and put the right ones in the instructions.",
			total.tool_errors, total.retries, total.calls, list.empty() ? std::string() : " (most used: " + list + ")");
		out.push_back(std::move(i));
	}

	// 11. the same searches again
	if (tool_data && total.dup_searches >= 10 && total.calls > 0 && static_cast<double>(total.dup_searches) / static_cast<double>(total.calls) >= 0.08) {
		Insight i;
		i.kind = Insight::Kind::DupSearches;
		i.subject = "searches";
		i.title = std::format("{} searches repeated", total.dup_searches);
		i.savable_tokens = static_cast<int64_t>(static_cast<double>(total.dup_searches) * per_call);
		i.savable_cost = cost_of_tokens(total, i.savable_tokens, 1.0);
		i.detail = std::format("{} of {} tool calls searched for something already searched in the same session. Note what was found (a "
							   "short map of the code in the instructions) so it is not searched again.",
			total.dup_searches, total.calls);
		out.push_back(std::move(i));
	}

	// 12. files read again right after a compaction
	if (tool_data && total.reads_after_compact >= 10) {
		Insight i;
		i.kind = Insight::Kind::ReadsAfterCompact;
		i.warning = false;
		i.subject = "compactions";
		i.title = std::format("{} files read again after compactions", total.reads_after_compact);
		i.detail = "After a compaction the session re-reads what it had already read. Compact at a break between tasks, or ask the summary to "
				   "keep the key files' facts.";
		out.push_back(std::move(i));
	}

	std::stable_sort(out.begin(), out.end(), [](const Insight& a, const Insight& b) {
		if (a.savable_tokens != b.savable_tokens) return a.savable_tokens > b.savable_tokens;
		return a.warning && !b.warning;
	});

	// 6. the trend against the period before (last: an observation)
	if (previous.tokens() > 0 && total.turns > 0) {
		const double change = (static_cast<double>(total.tokens()) - static_cast<double>(previous.tokens())) / static_cast<double>(previous.tokens());
		if (std::abs(change) >= 0.25) {
			Insight i;
			i.kind = Insight::Kind::Trend;
			i.warning = change > 0;
			i.subject = "trend";
			i.title = std::format("Spending {} {:.0f}% against the period before", change > 0 ? "up" : "down", std::abs(change) * 100.0);
			std::string cost;
			if (total.cost_known() && previous.cost_known())
				cost = std::format("; cost {} against {}", cost_label(total.cost), cost_label(previous.cost));
			i.detail = std::format("{} tokens in {} turns against {} in {} turns before{}{}.", tokens_label(total.tokens()), total.turns,
				tokens_label(previous.tokens()), previous.turns, cost,
				previous.turns > 0 && total.turns > 0
					? std::format("; per turn {} against {}", tokens_label(total.tokens_per_turn()), tokens_label(previous.tokens_per_turn()))
					: std::string());
			out.push_back(std::move(i));
		}
	}
	return out;
}

// ---- Get Feedback ----

namespace {

std::string row_line(const Row& row, const std::vector<std::pair<std::string, std::string>>& names, bool engine_label) {
	const Totals& x = row.totals;
	std::string s = "- " + (engine_label ? lookup(names, row.key) : row.label.empty() ? row.key : row.label) + ": " + tokens_label(x.tokens()) + " tokens, " +
		std::to_string(x.turns) + " turns";
	if (x.cost_known()) s += ", " + cost_label(x.cost) + " (" + cost_label(x.cost_per_turn()) + "/turn)";
	else if (x.turns > 0) s += ", cost n/a";
	if (x.turns > 0) s += ", " + tokens_label(x.tokens_per_turn()) + "/turn";
	if (x.cache_hit() >= 0) s += ", cache hit " + percent_label(x.cache_hit());
	if (x.avg_occupancy() >= 0) s += ", avg context " + percent_label(x.avg_occupancy());
	if (x.compact_auto + x.compact_manual > 0) s += std::format(", compactions {} auto / {} manual", x.compact_auto, x.compact_manual);
	if (x.errors > 0) s += std::format(", {} errors", x.errors);
	if (x.tool_turns > 0) {
		s += std::format(", {:.1f} tool calls/turn, {} tokens/call", x.calls_per_turn(), tokens_label(static_cast<int64_t>(std::max(0.0, x.tokens_per_call()))));
		if (x.waste_share() > 0) s += ", re-reads " + percent_label(x.waste_share()) + " of input";
		if (x.fail_rate() > 0) s += ", failed/retried calls " + percent_label(x.fail_rate());
	}
	if (row.score.known) s += std::format(", efficiency score {}/100", row.score.value);
	return s + "\n";
}

const char* kind_name(Insight::Kind k) {
	switch (k) {
	case Insight::Kind::LowCache: return "low cache hit rate";
	case Insight::Kind::Compactions: return "repeated automatic compactions";
	case Insight::Kind::HighContext: return "high context occupancy";
	case Insight::Kind::Injected: return "editor-injected context";
	case Insight::Kind::HeavySpender: return "heavy spender";
	case Insight::Kind::UnderSpecified: return "possibly under-specified";
	case Insight::Kind::Trend: return "trend";
	case Insight::Kind::Reread: return "file re-read in a session";
	case Insight::Kind::HeavyOutput: return "heavy tool results";
	case Insight::Kind::ManyCalls: return "many tool calls per turn";
	case Insight::Kind::ToolFailures: return "failing / retried tool calls";
	case Insight::Kind::DupSearches: return "repeated searches";
	case Insight::Kind::ReadsAfterCompact: return "re-reads after compaction";
	}
	return "";
}

} // namespace

FeedbackPrompt feedback_prompt(const Report& r, const Query& q, const std::vector<std::pair<std::string, std::string>>& names) {
	FeedbackPrompt p;
	p.system =
		"You review how a developer's AI coding sessions spend tokens and money in the Odin editor, which runs sessions on several engines "
		"(Claude Code, Codex, Gemini, Kiro, OpenCode, Antigravity), bots (named sub-agents), flows and routines. You get aggregated numbers "
		"only. Answer in Markdown with 3 to 6 concrete recommendations, the most valuable first. For each: a bold one-line title, the numbers "
		"that justify it (only numbers given here, never invented), and what to change. Cover what applies: spending less, using the context "
		"better (when to compact or start fresh), cache-friendly prompts (a stable prefix), tuning bots / flows / routines, and choosing a "
		"cheaper or stronger model per kind of task. When the data is too thin for a point, say what to watch instead. No preamble, no closing.";
	const Totals& t = r.total;
	std::string s;
	s += std::format("Token usage in Odin. Period: {}{}. Engine filter: {}.\n\n", q.range_label, q.only_project ? ", this project only" : ", all projects",
		q.engine.empty() ? std::string("all engines") : lookup(names, q.engine));
	s += "## Totals\n";
	s += std::format("- {} tokens: fresh input {}, cache read {}, cache write {}, output {}\n", tokens_label(t.tokens()), tokens_label(t.in), tokens_label(t.cache_read),
		tokens_label(t.cache_write), tokens_label(t.out));
	s += std::format("- {} turns in {} sessions, {} errors\n", t.turns, t.sessions, t.errors);
	if (t.cost_known()) s += std::format("- cost {} over the {} turns that report one ({} per turn)\n", cost_label(t.cost), t.cost_turns, cost_label(t.cost_per_turn()));
	if (!r.engines_no_cost.empty()) {
		std::string list;
		for (const std::string& e : r.engines_no_cost) list += (list.empty() ? "" : ", ") + lookup(names, e);
		s += "- no cost reported by: " + list + "\n";
	}
	if (t.cache_hit() >= 0) s += "- cache hit rate " + percent_label(t.cache_hit()) + "\n";
	if (t.avg_occupancy() >= 0) s += "- average context occupancy at turn end " + percent_label(t.avg_occupancy()) + "\n";
	s += std::format("- compactions: {} automatic, {} manual\n", t.compact_auto, t.compact_manual);
	if (t.injected.total() > 0)
		s += std::format("- editor-injected context {} of input (handoffs {}, instructions {}, personas {}, skills {}, other {})\n", percent_label(t.injected_share()),
			tokens_label(t.injected.handoff), tokens_label(t.injected.instructions), tokens_label(t.injected.persona), tokens_label(t.injected.skills),
			tokens_label(t.injected.other));
	if (r.previous.turns > 0)
		s += std::format("- previous period: {} tokens in {} turns{}\n", tokens_label(r.previous.tokens()), r.previous.turns,
			r.previous.cost_known() ? ", " + cost_label(r.previous.cost) : std::string());
	if (r.has_estimated) s += std::format("- {} turns are estimated from transcripts (no cost)\n", t.estimated_turns);
	auto table = [&](const char* title, const std::vector<Row>& rows, bool engine_label) {
		if (rows.empty()) return;
		s += std::string("\n## ") + title + "\n";
		for (size_t i = 0; i < rows.size() && i < 8; ++i) s += row_line(rows[i], names, engine_label);
	};
	table("By engine", r.by_engine, true);
	table("By model", r.by_model, false);
	table("By origin", r.by_origin, false);
	table("By bot", r.by_bot, false);
	table("By project", r.by_project, false);
	{
		// flows / routines are named by their sessions' titles: numbered instead
		std::vector<Row> actors = r.by_actor;
		int n = 0;
		for (Row& row : actors)
			if (!row.key.starts_with("bot:")) row.label = std::format("{} {}", row.key.substr(0, row.key.find(':')), ++n);
		table("Bots, flows and routines", actors, false);
	}
	if (t.tool_turns > 0) {
		s += "\n## Tool calls\n";
		s += std::format("- {} calls in {} turns ({:.1f} per turn), {} tokens of results ({} per call, {} of the input)\n", t.calls, t.tool_turns,
			t.calls_per_turn(), tokens_label(t.result_tokens), tokens_label(static_cast<int64_t>(std::max(0.0, t.tokens_per_call()))), percent_label(t.tool_share()));
		s += std::format("- re-reads: {} reads, {} tokens ({} of the input), {} after a compaction\n", t.dup_reads, tokens_label(t.dup_read_tokens),
			percent_label(t.waste_share()), t.reads_after_compact);
		s += std::format("- {} repeated searches, {} failed and {} retried calls, {} edits redone (churn), {} subagents\n", t.dup_searches, t.tool_errors, t.retries,
			t.edit_churn, t.subagents);
		if (!r.by_tool.empty()) {
			std::string list;
			for (size_t i = 0; i < r.by_tool.size() && i < 8; ++i) list += (list.empty() ? "" : ", ") + std::format("{} {}", r.by_tool[i].first, r.by_tool[i].second);
			s += "- calls by tool: " + list + "\n";
		}
		if (!r.heavy.empty()) {
			std::string list;
			for (size_t i = 0; i < r.heavy.size() && i < 5; ++i) list += (list.empty() ? "" : ", ") + std::format("{} {}", r.heavy[i].tool, tokens_label(r.heavy[i].tokens));
			s += "- heaviest tool results: " + list + "\n";
		}
		if (!r.rereads.empty()) {
			std::string list;
			for (size_t i = 0; i < r.rereads.size() && i < 5; ++i) {
				const std::string& path = r.rereads[i].path;
				const size_t dot = path.rfind('.');
				const std::string ext = dot == std::string::npos || path.size() - dot > 6 ? std::string("a") : "a " + path.substr(dot);
				list += (list.empty() ? "" : ", ") + std::format("{} file {}\xC3\x97 ({} tokens)", ext, r.rereads[i].reads, tokens_label(r.rereads[i].tokens));
			}
			s += "- files re-read most (names withheld): " + list + "\n";
		}
	}
	if (!r.top_sessions.empty()) {
		s += "\n## Largest sessions (unnamed)\n";
		for (size_t i = 0; i < r.top_sessions.size() && i < 5; ++i) {
			Row row = r.top_sessions[i];
			row.label = std::format("session {} on {}", i + 1, lookup(names, row.engine));
			s += row_line(row, names, false);
		}
	}
	if (!r.insights.empty()) {
		s += "\n## Findings already computed\n";
		for (const Insight& i : r.insights) {
			s += std::string("- ") + kind_name(i.kind);
			// the subject when it names no session, title or file (those are quoted, or the insight points at a session)
			if (i.session.empty() && !i.subject.empty() && i.kind != Insight::Kind::Trend && i.subject.find("\xE2\x80\x9C") == std::string::npos)
				s += " (" + i.subject + ")";
			s += ": " + i.detail;
			if (const std::string save = savings_text(i.savable_tokens, i.savable_cost); !save.empty()) s += " Estimate: " + save + ".";
			s += "\n";
		}
	}
	s += "\nGive your recommendations.";
	p.prompt = std::move(s);
	return p;
}

std::string feedback_file_text(const Feedback& f) {
	return std::format("<!-- odin-usage-feedback by={} t={} range={} -->\n{}", f.by, f.t, f.range, f.markdown);
}

std::optional<Feedback> parse_feedback_file(std::string_view text) {
	constexpr std::string_view head = "<!-- odin-usage-feedback ";
	if (!text.starts_with(head)) return std::nullopt;
	const size_t close = text.find("-->");
	if (close == std::string_view::npos) return std::nullopt;
	const std::string_view meta = text.substr(head.size(), close - head.size());
	Feedback f;
	auto value = [&](std::string_view key) {
		const size_t at = meta.find(key);
		if (at == std::string_view::npos) return std::string();
		const size_t from = at + key.size();
		// a value runs to the next " key=" (the engine's name and the range may have spaces)
		const size_t next = std::min({ meta.find(" by=", from), meta.find(" t=", from), meta.find(" range=", from) });
		const size_t to = next == std::string_view::npos ? meta.size() : next;
		std::string v(meta.substr(from, to - from));
		while (!v.empty() && v.back() == ' ') v.pop_back();
		return v;
	};
	f.by = value("by=");
	f.t = std::atoll(value(" t=").c_str());
	f.range = value("range=");
	size_t body = close + 3;
	if (body < text.size() && text[body] == '\n') ++body;
	f.markdown = std::string(text.substr(body));
	return f;
}

// ---- labels ----

std::string tokens_label(int64_t n) {
	if (n < 0) n = 0;
	if (n < 1000) return std::to_string(n);
	if (n < 100000) return std::format("{:.1f}k", static_cast<double>(n) / 1000.0);
	if (n < 1000000) return std::format("{}k", (n + 500) / 1000);
	if (n < 100000000) return std::format("{:.1f}M", static_cast<double>(n) / 1e6);
	return std::format("{}M", (n + 500000) / 1000000);
}

std::string cost_label(double usd) {
	if (!(usd > 0)) return "$0";
	if (usd < 0.01) return "<$0.01";
	if (usd < 1000) return std::format("${:.2f}", usd);
	return std::format("${:.0f}", usd);
}

std::string percent_label(double f) {
	if (f < 0) return "n/a";
	return std::format("{:.0f}%", f * 100.0);
}

} // namespace ed::analytics

namespace ed::analytics {

std::vector<Turn> demo_turns(int64_t now, const std::string& cwd) {
	std::vector<Turn> out;
	uint64_t seed = 0x9E3779B97F4A7C15ull;
	auto rnd = [&](int64_t lo, int64_t hi) {
		seed = seed * 6364136223846793005ull + 1442695040888963407ull;
		return lo + static_cast<int64_t>((seed >> 33) % static_cast<uint64_t>(hi - lo + 1));
	};
	struct Kind {
		const char *engine, *model;
		double usd_per_mtok; // 0: the engine reports no cost
		bool caches;
		int64_t ctx;
	};
	const Kind kinds[] = {
		{ "claude", "claude-sonnet-4-5", 3.0, true, 200000 },
		{ "claude", "claude-opus-4-1", 15.0, true, 200000 },
		{ "codex", "gpt-5-codex", 1.25, true, 272000 },
		{ "gemini", "gemini-2.5-pro", 0.0, true, 1000000 },
		{ "kiro", "claude-sonnet-4", 0.0, false, 200000 },
		{ "agy", "gemini-3-pro", 0.0, false, 1000000 },
		{ "opencode", "qwen3-coder", 0.0, true, 256000 },
	};
	struct Session {
		const char *title, *bot, *origin;
		int kind, turns;
		double hit;       // the cache hit rate it gets
		double fill_from; // its context starts at this share and grows
		int errors;
		const char* sub; // a sub-folder of cwd ("" the root, "!" another project)
	};
	const Session sessions[] = {
		{ "Refactor the session store", "", "chat", 0, 26, 0.86, 0.15, 0, "" },
		{ "Migrate the build to CMake presets", "", "chat", 1, 18, 0.82, 0.55, 0, "" },
		{ "Investigate the flaky remote tests", "", "chat", 0, 34, 0.9, 0.45, 1, "src/remote" },
		{ "Port the parser to Codex", "", "chat", 2, 22, 0.28, 0.2, 0, "" },
		{ "Review the merge request", "revi", "chat", 0, 9, 0.84, 0.2, 0, "" },
		{ "Fix the failing pipeline", "fixo", "flow", 0, 12, 0.8, 0.25, 0, "" },
		{ "Explore the dependency graph", "scout", "flow", 3, 8, 0.7, 0.1, 0, "" },
		{ "Write the release notes", "scribe", "flow", 4, 6, 0.0, 0.05, 3, "" },
		{ "Nightly dependency audit", "", "routine", 2, 10, 0.75, 0.1, 0, "" },
		{ "Summarize the inbox", "", "routine", 6, 7, 0.65, 0.05, 0, "" },
		{ "Ask about keybindings", "", "assistant", 5, 4, 0.0, 0.05, 0, "" },
		{ "Index the docs folder", "", "background", 3, 5, 0.6, 0.1, 0, "" },
		{ "Prototype the landing page", "", "chat", 6, 14, 0.7, 0.3, 0, "!" },
		{ "Untangle the theme loader", "", "chat", 0, 15, 0.88, 0.3, 0, "src/core" },
		{ "Plan the analytics modal", "", "chat", 1, 11, 0.85, 0.4, 0, "" },
	};
	const int64_t day = 86400;
	int n = 0;
	for (int round = 0; round < 3; ++round) // each session again in earlier weeks (the trend has a "before")
		for (const Session& s : sessions) {
			const Kind& k = kinds[s.kind];
			++n;
			const int turns = round == 0 ? s.turns : std::max(2, s.turns / (round + 1));
			int64_t t = now - rnd(0, 6) * day - rnd(600, 30000) - round * 9 * day;
			if (round == 0 && n % 5 == 0) t = now - rnd(300, 4 * 3600); // some today
			const std::string key = std::format("demo-{:04}", n);
			const std::string folder = s.sub[0] == '!' ? "/work/landing-page" : s.sub[0] ? cwd + "/" + s.sub : cwd;
			double fill = s.fill_from;
			int compactions = 0;
			for (int i = 0; i < turns; ++i) {
				Turn x;
				x.t = t + i * rnd(40, 400);
				x.session = key;
				x.title = s.title;
				x.engine = k.engine;
				x.model = k.model;
				x.cwd = folder;
				x.bot = s.bot;
				x.origin = s.origin;
				x.ctx_size = k.ctx;
				const int64_t ctx = static_cast<int64_t>(fill * static_cast<double>(k.ctx));
				const int64_t fresh = rnd(1500, 9000);
				if (k.caches) {
					x.cache_read = static_cast<int64_t>(static_cast<double>(ctx) * s.hit);
					x.cache_write = std::max<int64_t>(0, ctx - x.cache_read - fresh) / 3;
					x.in = fresh + (ctx - x.cache_read - x.cache_write) / 2;
				} else {
					x.in = ctx + fresh;
				}
				x.out = rnd(300, 4000) * (s.bot[0] == 's' && s.bot[1] == 'c' && s.bot[2] == 'o' ? 4 : 1);
				x.ctx_used = std::min<int64_t>(k.ctx, x.input() + x.out);
				x.seconds = static_cast<double>(rnd(8, 240));
				if (k.usd_per_mtok > 0)
					x.cost = (static_cast<double>(x.in) + 0.1 * static_cast<double>(x.cache_read) + 1.25 * static_cast<double>(x.cache_write) +
								 5.0 * static_cast<double>(x.out)) *
						k.usd_per_mtok / 1e6;
				if (std::string_view(s.origin) == "flow" || std::string_view(s.origin) == "routine") {
					x.injected.handoff = rnd(1500, 6000);
					x.injected.instructions = rnd(800, 2000);
				}
				if (s.bot[0]) {
					x.injected.persona = rnd(600, 1600);
					x.injected.skills = rnd(0, 3000);
				}
				x.error = i < s.errors;
				{ // the tools it called
					ToolUse& u = x.tools;
					const std::string_view bot = s.bot, title = s.title;
					u.present = true;
					u.calls = rnd(2, 9) * (bot == "scout" ? 4 : 1);
					const int64_t reads = u.calls / 2, bashes = u.calls / 4, greps = u.calls - reads - bashes;
					u.by_tool = { { "Read", reads }, { "Bash", bashes }, { "Grep", greps } };
					if (i % 3 == 2) u.by_tool.emplace_back("Edit", 1);
					u.result_tokens = u.calls * rnd(400, 2200);
					u.dup_searches = rnd(0, 3) == 0 ? 1 : 0;
					u.errors = bot == "scribe" ? rnd(1, 3) : rnd(0, 8) == 0 ? 1 : 0;
					u.retries = u.errors > 0 && rnd(0, 1) ? 1 : 0;
					u.edit_churn = i % 7 == 6 ? 1 : 0;
					u.subagents = std::string_view(s.origin) == "flow" && i == 0 ? 2 : 0;
					if (title.starts_with("Investigate") && i > 0) { // the same file read again every turn
						const int64_t tok = rnd(4000, 7000);
						u.dup_reads = 1;
						u.dup_read_tokens = tok;
						u.result_tokens += tok;
						u.dup_files.push_back({ "src/remote/channel.cpp", 1, tok });
					}
					if (title.starts_with("Refactor") && i % 4 == 1) {
						u.dup_reads = 1;
						u.dup_read_tokens = 3500;
						u.dup_files.push_back({ "src/session/sessions.cpp", 1, 3500 });
					}
					if (bot == "fixo" || (title.starts_with("Nightly") && i % 2 == 0)) { // logs dumped whole
						const int64_t tok = rnd(9000, 30000);
						u.big.push_back({ "Bash", bot == "fixo" ? "ctest --output-on-failure" : "npm audit --json", tok });
						u.result_tokens += tok;
					}
					if (compactions > 0 && i % 3 == 0) u.reads_after_compact = 2;
				}
				out.push_back(x);
				fill += 0.035 + static_cast<double>(rnd(0, 20)) / 1000.0;
				if (fill > 0.93) { // the engine compacts on its own
					Turn c;
					c.compaction = true;
					c.t = x.t + 5;
					c.session = key;
					c.engine = k.engine;
					c.model = k.model;
					c.cwd = folder;
					c.trigger = compactions == 0 && i % 2 ? "manual" : "auto";
					c.pre_tokens = x.ctx_used;
					out.push_back(c);
					++compactions;
					fill = 0.3;
				}
			}
		}
	std::stable_sort(out.begin(), out.end(), [](const Turn& a, const Turn& b) { return a.t < b.t; });
	return out;
}

} // namespace ed::analytics
