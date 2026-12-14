#include "session/session_index.hpp"

#include "session/agent_protocol.hpp"
#include "session/session_model.hpp"
#include "core/files.hpp"
#include "core/json.hpp"

#include <cctype>
#include <chrono>
#include <cstdlib>
#include <format>
#include <fstream>

namespace ed::session {

int64_t unix_seconds(fs::file_time_type t) {
	// file_clock -> system_clock through "now" on both clocks (file_clock::to_sys is missing
	// from MSVC, clock_cast from older libc++); a second of precision is enough
	const auto sys = std::chrono::system_clock::now() +
		std::chrono::duration_cast<std::chrono::system_clock::duration>(t - fs::file_time_type::clock::now());
	return std::chrono::duration_cast<std::chrono::seconds>(sys.time_since_epoch()).count();
}

std::string read_range(const fs::path& path, uintmax_t offset, size_t limit) {
	// a transcript of a remote host (docs/remote.md): one ranged read through its Host
	if (files::is_remote(path)) {
		std::string out;
		files::remote_read_range(path, offset, limit, out);
		return out;
	}
	std::ifstream in(path, std::ios::binary);
	if (!in) return {};
	if (offset) in.seekg(static_cast<std::streamoff>(offset));
	std::string out(limit, '\0');
	in.read(out.data(), static_cast<std::streamsize>(limit));
	out.resize(static_cast<size_t>(in.gcount()));
	return out;
}

int64_t last_line_time(std::string_view tail) {
	// from the last line back: the first complete one with a timestamp
	size_t end = tail.size();
	while (end > 0) {
		const size_t nl = end > 0 ? tail.rfind('\n', end - 1) : std::string_view::npos;
		const size_t start = nl == std::string_view::npos ? 0 : nl + 1;
		const std::string_view line = tail.substr(start, end - start);
		// the tail's first line is cut (unless the tail is the whole file): only parsed when it is whole JSON
		if (const size_t at = line.find("\"timestamp\":\""); at != std::string_view::npos) {
			const size_t from = at + 13;
			const size_t to = line.find('"', from);
			if (to != std::string_view::npos) {
				if (const int64_t t = parse_iso_time(line.substr(from, to - from))) return t;
			}
		}
		if (nl == std::string_view::npos) break;
		end = nl;
	}
	return 0;
}

namespace {
TranscriptMeta read_meta(const fs::path& jsonl, uintmax_t size, int64_t mtime, int64_t stamp) {
	TranscriptMeta m;
	m.path = files::generic(jsonl);
	m.id = jsonl.stem().string();
	m.size = size;
	m.mtime = mtime;
	m.stamp = stamp;
	// the head: the first prompt and the folder (a session may open with long lines: a
	// snapshot, a summary; more is read when no prompt came in the first part)
	std::string head = read_range(jsonl, 0, kMetaHead);
	m.title = scan_transcript(head, 400).title;
	if (m.title.empty() && size > head.size() && head.size() == kMetaHead) {
		head = read_range(jsonl, 0, kMetaHeadMax);
		m.title = scan_transcript(head, 2000).title;
	}
	m.cwd = transcript_cwd(head);
	// Claude Code's titles: written again and again as it goes (the last one wins), so the tail
	// has the newest; the head the first ones (a short session's only ones)
	TranscriptTitles titles = transcript_titles(head);
	// the tail: when it was last said
	if (size > head.size()) {
		const uintmax_t from = size > kMetaTail ? size - kMetaTail : 0;
		const std::string tail = read_range(jsonl, from, kMetaTail);
		m.last = last_line_time(tail);
		const TranscriptTitles newer = transcript_titles(tail);
		if (!newer.custom.empty()) titles.custom = newer.custom;
		if (!newer.ai.empty()) titles.ai = newer.ai;
	} else {
		m.last = last_line_time(head);
	}
	m.custom_title = std::move(titles.custom);
	m.ai_title = std::move(titles.ai);
	return m;
}
} // namespace

TranscriptMeta read_transcript_meta(const fs::path& jsonl, uintmax_t size, fs::file_time_type mtime) {
	return read_meta(jsonl, size, unix_seconds(mtime), static_cast<int64_t>(mtime.time_since_epoch().count()));
}

size_t tail_turn_start(std::string_view tail) {
	const size_t first = tail.find('\n');
	if (first == std::string_view::npos) return std::string_view::npos;
	size_t start = first + 1;
	while (start < tail.size()) {
		size_t end = tail.find('\n', start);
		if (end == std::string_view::npos) break; // the last line may still be written
		const std::string_view line = tail.substr(start, end - start);
		if (line.find("\"type\":\"user\"") != std::string_view::npos && line.find("\"tool_result\"") == std::string_view::npos &&
			line.find("\"isSidechain\":true") == std::string_view::npos && line.find("\"isMeta\":true") == std::string_view::npos &&
			line.find("\"parent_tool_use_id\":\"") == std::string_view::npos)
			return start;
		start = end + 1;
	}
	return first + 1 < tail.size() ? first + 1 : std::string_view::npos;
}

// ---------------------------------------------------------------------------

TranscriptIndex& TranscriptIndex::shared() {
	static TranscriptIndex index(files::config_dir() / "session-index");
	return index;
}

fs::path TranscriptIndex::file_of(const fs::path& folder) const {
	std::string name = files::generic(folder.filename());
	if (name.empty()) name = files::generic(folder.parent_path().filename());
	// another engine's history (<config>/acp-sessions/<engine>/<folder>) names its folders as Claude
	// Code does (<claude home>/projects/<folder>): its own file ("codex--<folder>.json"), or the two
	// would overwrite each other's index and read every transcript again on each scan
	if (const std::string parent = files::generic(folder.parent_path().filename()); !parent.empty() && parent != "projects") {
		std::string engine = parent;
		for (char& c : engine) {
			if (!std::isalnum(static_cast<unsigned char>(c)) && c != '.' && c != '_' && c != '-') c = '-';
		}
		name = engine + "--" + name;
	}
	// a remote host's projects folder: its own file per host ("remote-acme-dev-<folder>.json")
	if (const std::string base = files::remote_base(files::generic(folder)); !base.empty()) {
		std::string host = base;
		for (char& c : host) {
			if (!std::isalnum(static_cast<unsigned char>(c)) && c != '.' && c != '_') c = '-';
		}
		name = "remote-" + host + "-" + name;
	}
	return dir_ / (name + ".json");
}

TranscriptIndex::Folder& TranscriptIndex::folder_of(const fs::path& folder) { return folder_at(files::generic(folder), file_of(folder)); }

fs::path TranscriptIndex::native_file(const std::string& format) const {
	std::string name = format;
	for (char& c : name) {
		if (!std::isalnum(static_cast<unsigned char>(c)) && c != '_' && c != '-') c = '-';
	}
	return dir_ / ("native--" + name + ".json");
}

TranscriptIndex::Folder& TranscriptIndex::folder_at(const std::string& key, const fs::path& file) {
	Folder& f = folders_[key];
	if (f.loaded) return f;
	f.loaded = true;
	std::string text;
	if (!files::read(file, text)) return f;
	const auto parsed = Json::parse(text);
	if (!parsed || !parsed->is_object() || (*parsed)["version"].as_int() != 2) return f; // 1: no titles of Claude Code's (read again)
	for (const Json& e : (*parsed)["sessions"].items()) {
		TranscriptMeta m;
		m.path = e["path"].as_string();
		if (m.path.empty()) continue;
		m.id = e["id"].as_string();
		m.title = e["title"].as_string();
		m.cwd = e["cwd"].as_string();
		m.custom_title = e["custom_title"].as_string();
		m.ai_title = e["ai_title"].as_string();
		m.size = static_cast<uintmax_t>(e["size"].as_number());
		m.mtime = static_cast<int64_t>(e["mtime"].as_number());
		m.stamp = std::strtoll(e["stamp"].as_string().c_str(), nullptr, 10);
		m.last = static_cast<int64_t>(e["last"].as_number());
		f.entries.emplace(m.path, std::move(m));
	}
	return f;
}

void TranscriptIndex::save(const fs::path& folder, const Folder& f) const { save_to(file_of(folder), files::generic(folder), f); }

void TranscriptIndex::save_to(const fs::path& file, const std::string& label, const Folder& f) const {
	Json sessions = Json::array();
	for (const auto& [path, m] : f.entries) {
		sessions.push(Json::object({ { "path", m.path }, { "id", m.id }, { "title", m.title }, { "cwd", m.cwd },
			{ "custom_title", m.custom_title }, { "ai_title", m.ai_title },
			{ "size", static_cast<double>(m.size) }, { "mtime", static_cast<double>(m.mtime) },
			// ticks of the file clock (nanoseconds: more than a double holds exactly)
			{ "stamp", std::to_string(m.stamp) }, { "last", static_cast<double>(m.last) } }));
	}
	Json doc = Json::object({ { "version", 2 }, { "folder", label }, { "sessions", std::move(sessions) } });
	std::error_code error;
	fs::create_directories(dir_, error);
	files::write(file, doc.dump());
}

std::vector<TranscriptMeta> TranscriptIndex::cached(const fs::path& folder) {
	std::lock_guard lock(mutex_);
	const Folder& f = folder_of(folder);
	std::vector<TranscriptMeta> out;
	out.reserve(f.entries.size());
	for (const auto& [path, m] : f.entries) out.push_back(m);
	return out;
}

std::vector<TranscriptMeta> TranscriptIndex::scan(const fs::path& folder, size_t* read) {
	// the folder listed without the lock (the disk is slow; the index is not)
	struct Seen {
		fs::path path;
		uintmax_t size = 0;
		int64_t mtime = 0, stamp = 0;
	};
	std::vector<Seen> seen;
	if (files::is_remote(folder)) {
		// a remote host's ~/.claude/projects (docs/remote.md): listed through its Host (worker
		// threads); not connected / unreadable: the index as it was (nothing dropped)
		std::vector<files::RemoteEntry> entries;
		if (!files::remote_entries(folder, entries)) {
			if (read) *read = 0;
			return cached(folder);
		}
		for (const files::RemoteEntry& e : entries) {
			if (e.is_dir || !e.name.ends_with(".jsonl")) continue;
			seen.push_back({ folder / e.name, e.size, e.mtime_ns / 1000000000, e.mtime_ns });
		}
	} else {
		std::error_code error;
		for (fs::directory_iterator it(folder, error), end; !error && it != end; it.increment(error)) {
			if (it->path().extension() != ".jsonl") continue;
			std::error_code e;
			const uintmax_t size = it->file_size(e);
			const fs::file_time_type time = it->last_write_time(e);
			if (!e) seen.push_back({ it->path(), size, unix_seconds(time), static_cast<int64_t>(time.time_since_epoch().count()) });
		}
	}
	std::map<std::string, TranscriptMeta> known;
	{
		std::lock_guard lock(mutex_);
		known = folder_of(folder).entries;
	}
	std::map<std::string, TranscriptMeta> next;
	size_t reads = 0;
	bool changed = false;
	for (const Seen& s : seen) {
		const std::string key = files::generic(s.path);
		if (const auto it = known.find(key); it != known.end() && it->second.size == s.size && it->second.stamp == s.stamp) {
			next.emplace(key, it->second);
			continue;
		}
		next.emplace(key, read_meta(s.path, s.size, s.mtime, s.stamp));
		++reads;
		changed = true;
	}
	if (next.size() != known.size()) changed = true; // some went away
	std::vector<TranscriptMeta> out;
	out.reserve(next.size());
	for (const auto& [path, m] : next) out.push_back(m);
	{
		std::lock_guard lock(mutex_);
		Folder& f = folder_of(folder);
		f.entries = std::move(next);
		if (changed) save(folder, f);
	}
	if (read) *read = reads;
	return out;
}

// ---------------------------------------------------------------------------
//  An engine's own history (read only)
// ---------------------------------------------------------------------------

namespace {

// each complete JSON line of `text` (a cut last line is left out)
template <typename F>
void each_line(std::string_view text, F&& f) {
	size_t start = 0;
	while (start < text.size()) {
		const size_t nl = text.find('\n', start);
		const std::string_view line = text.substr(start, nl == std::string_view::npos ? std::string_view::npos : nl - start);
		if (!line.empty() && line.front() == '{') {
			if (const auto j = Json::parse(line); j && j->is_object()) f(*j);
		}
		if (nl == std::string_view::npos) break;
		start = nl + 1;
	}
}

// the text of a rollout message's content ([{type: input_text | output_text | text, text}])
std::string content_text(const Json& content) {
	if (content.is_string()) return content.as_string();
	std::string out;
	for (const Json& c : content.items()) {
		const std::string& t = c["text"].as_string();
		if (t.empty()) continue;
		if (!out.empty()) out += "\n";
		out += t;
	}
	return out;
}

// what Codex adds to a conversation as a user message (its instructions, the environment): not a prompt
bool injected(std::string_view text) {
	size_t i = 0;
	while (i < text.size() && std::isspace(static_cast<unsigned char>(text[i]))) ++i;
	text.remove_prefix(i);
	return text.empty() || text.front() == '<' || text.starts_with("# AGENTS.md");
}

// "rollout-2025-05-07T17-24-21-5973b6c0-94b8-487b-a530-2aeb6098ae0e" -> the uuid at its end
std::string id_from_stem(std::string_view stem) {
	if (stem.size() < 36) return {};
	const std::string_view tail = stem.substr(stem.size() - 36);
	for (size_t i = 0; i < tail.size(); ++i) {
		const bool dash = i == 8 || i == 13 || i == 18 || i == 23;
		if (dash ? tail[i] != '-' : !std::isxdigit(static_cast<unsigned char>(tail[i]))) return {};
	}
	return std::string(tail);
}

std::string shorten(std::string text, size_t max) {
	if (text.size() <= max) return text;
	size_t cut = max;
	while (cut > 0 && (static_cast<unsigned char>(text[cut]) & 0xC0) == 0x80) --cut;
	text.resize(cut);
	return text;
}

} // namespace

bool native_transcript_file(std::string_view format, std::string_view name) {
	if (format == "codex-rollout") return name.starts_with("rollout-") && name.ends_with(".jsonl");
	return false;
}

bool codex_rollout_meta(std::string_view head, std::string_view stem, TranscriptMeta& m) {
	bool rollout = false;
	std::string prompt, fallback;
	each_line(head, [&](const Json& line) {
		const std::string& type = line["type"].as_string();
		const Json& payload = line["payload"];
		if (type == "session_meta") {
			rollout = true;
			if (m.id.empty()) m.id = payload["id"].as_string();
			if (m.cwd.empty()) m.cwd = payload["cwd"].as_string();
		} else if (type.empty() && line.has("id") && line.has("timestamp") && !line.has("record_type")) {
			// an older rollout's first line: {id, timestamp, instructions}
			rollout = true;
			if (m.id.empty()) m.id = line["id"].as_string();
		} else if (type == "event_msg" && payload["type"].as_string() == "user_message") {
			rollout = true;
			if (prompt.empty()) prompt = payload["message"].as_string();
		} else if (type == "response_item" && payload["type"].as_string() == "message" && payload["role"].as_string() == "user") {
			rollout = true;
			if (fallback.empty()) {
				if (std::string t = content_text(payload["content"]); !injected(t)) fallback = std::move(t);
			}
		} else if (type == "turn_context" && m.cwd.empty()) {
			m.cwd = payload["cwd"].as_string();
		}
	});
	if (!rollout) return false;
	if (m.id.empty()) m.id = id_from_stem(stem);
	if (m.id.empty()) return false;
	m.title = shorten(!prompt.empty() ? prompt : fallback, 400);
	return true;
}

std::vector<std::string> codex_rollout_transcript(std::string_view text, const std::string& session_id, const std::string& cwd) {
	std::vector<std::string> out;
	auto stamped = [&](Json line, const std::string& time) {
		if (!time.empty()) line.set("timestamp", Json(time));
		line.set("sessionId", Json(session_id));
		if (!cwd.empty()) line.set("cwd", Json(cwd));
		out.push_back(line.dump());
	};
	// the prompts and answers: Codex writes them twice (the model's items, the UI's events); the
	// events when there are any (they leave out what Codex itself adds), else the items
	bool events = false;
	each_line(text, [&](const Json& line) {
		if (line["type"].as_string() == "event_msg") {
			const std::string& t = line["payload"]["type"].as_string();
			if (t == "user_message" || t == "agent_message") events = true;
		}
	});
	std::string model;
	each_line(text, [&](const Json& line) {
		if (model.empty() && line["type"].as_string() == "turn_context") model = line["payload"]["model"].as_string();
	});
	stamped(Json::object({ { "type", "system" }, { "subtype", "init" }, { "session_id", Json(session_id) }, { "model", Json(model) } }), {});
	int n = 0;
	auto user = [&](const std::string& text, const std::string& time) {
		stamped(Json::object({ { "type", "user" },
					{ "message", Json::object({ { "role", "user" }, { "content", Json::array({ Json::object({ { "type", "text" }, { "text", Json(text) } }) }) } }) } }),
			time);
	};
	auto assistant = [&](Json block, const std::string& time) {
		stamped(Json::object({ { "type", "assistant" },
					{ "message", Json::object({ { "id", Json(std::format("codex_msg_{}", ++n)) }, { "role", "assistant" }, { "content", Json::array({ std::move(block) }) } }) },
					{ "parent_tool_use_id", Json() } }),
			time);
	};
	each_line(text, [&](const Json& line) {
		const std::string& type = line["type"].as_string();
		const std::string& time = line["timestamp"].as_string();
		const Json& p = line["payload"];
		const std::string& kind = p["type"].as_string();
		if (events && type == "event_msg") {
			if (kind == "user_message" && !p["message"].as_string().empty()) user(p["message"].as_string(), time);
			else if (kind == "agent_message" && !p["message"].as_string().empty())
				assistant(Json::object({ { "type", "text" }, { "text", p["message"] } }), time);
			return;
		}
		if (type != "response_item") return;
		if (!events && kind == "message") {
			const std::string t = content_text(p["content"]);
			if (p["role"].as_string() == "user" && !injected(t)) user(t, time);
			else if (p["role"].as_string() == "assistant" && !t.empty()) assistant(Json::object({ { "type", "text" }, { "text", Json(t) } }), time);
		} else if (kind == "function_call" || kind == "local_shell_call" || kind == "custom_tool_call") {
			// a command it ran: a Bash step ({"command": [...]} or {"cmd": "..."}), else the tool as named
			const std::string call = p["call_id"].as_string_or(p["id"].as_string());
			const std::string& name = p["name"].as_string();
			Json input = Json::object();
			if (const auto args = Json::parse(p["arguments"].as_string()); args && args->is_object()) input = *args;
			else if (p.has("input")) input = Json::object({ { "input", p["input"] } });
			if (kind == "local_shell_call") input = p["action"];
			std::string command = input["cmd"].as_string();
			if (command.empty()) {
				for (const Json& w : input["command"].items()) command += (command.empty() ? "" : " ") + w.as_string();
			}
			const bool shell = kind == "local_shell_call" || name == "shell" || name == "exec_command" || name == "local_shell" || name == "shell_command";
			if (shell) input = Json::object({ { "command", Json(command) } });
			assistant(Json::object({ { "type", "tool_use" }, { "id", Json(call) }, { "name", Json(shell ? std::string("Bash") : name.empty() ? std::string("tool") : name) },
						  { "input", std::move(input) } }),
				time);
		} else if (kind == "function_call_output" || kind == "custom_tool_call_output") {
			const Json& o = p["output"];
			std::string result = o.is_string() ? o.as_string() : o.dump();
			// {"output": "...", "metadata": {...}} as a string: its output
			if (const auto j = Json::parse(result); j && j->is_object() && j->has("output")) result = (*j)["output"].as_string();
			stamped(Json::object({ { "type", "user" },
						{ "message", Json::object({ { "role", "user" }, { "content", Json::array({ Json::object({ { "type", "tool_result" },
																			   { "tool_use_id", p["call_id"] }, { "content", Json(shorten(result, 64 * 1024)) } }) }) } }) } }),
				time);
		}
	});
	return out;
}

std::vector<TranscriptMeta> TranscriptIndex::scan_native(const fs::path& root, const std::string& format, size_t* read) {
	struct Seen {
		fs::path path;
		uintmax_t size = 0;
		int64_t mtime = 0, stamp = 0;
	};
	std::vector<Seen> seen;
	{
		std::error_code error;
		// a few folders deep (Codex: <y>/<m>/<d>); increment(error): a listing that fails half way ends it
		fs::recursive_directory_iterator it(root, fs::directory_options::skip_permission_denied, error), end;
		for (; !error && it != end; it.increment(error)) {
			try {
				std::error_code e;
				if (it->is_directory(e)) {
					if (it.depth() >= 4) it.disable_recursion_pending();
					continue;
				}
				if (!native_transcript_file(format, files::generic(it->path().filename()))) continue;
				const uintmax_t size = it->file_size(e);
				const fs::file_time_type time = it->last_write_time(e);
				if (!e) seen.push_back({ it->path(), size, unix_seconds(time), static_cast<int64_t>(time.time_since_epoch().count()) });
			} catch (...) {
				// a name the platform cannot convert: the next one
			}
		}
	}
	const std::string key = "native:" + format + ":" + files::generic(root);
	const fs::path file = native_file(format);
	std::map<std::string, TranscriptMeta> known;
	{
		std::lock_guard lock(mutex_);
		known = folder_at(key, file).entries;
	}
	std::map<std::string, TranscriptMeta> next;
	size_t reads = 0;
	bool changed = false;
	for (const Seen& s : seen) {
		const std::string path = files::generic(s.path);
		if (const auto it = known.find(path); it != known.end() && it->second.size == s.size && it->second.stamp == s.stamp) {
			next.emplace(path, it->second);
			continue;
		}
		TranscriptMeta m;
		m.path = path;
		m.size = s.size;
		m.mtime = s.mtime;
		m.stamp = s.stamp;
		std::string head = read_range(s.path, 0, kMetaHead);
		const std::string stem = files::generic(s.path.stem());
		bool ok = false;
		if (format == "codex-rollout") {
			ok = codex_rollout_meta(head, stem, m);
			// its instructions can fill the first part: more of it when no prompt came yet
			if (ok && m.title.empty() && s.size > head.size()) {
				head = read_range(s.path, 0, kMetaHeadMax);
				TranscriptMeta again = m;
				again.title.clear();
				if (codex_rollout_meta(head, stem, again)) m.title = again.title;
			}
		}
		++reads;
		changed = true;
		if (!ok) {
			// kept (no id) so it is not read again until it changes; left out of what is returned
			m.id.clear();
			next.emplace(path, std::move(m));
			continue;
		}
		const uintmax_t from = s.size > kMetaTail ? s.size - kMetaTail : 0;
		m.last = last_line_time(s.size > head.size() ? read_range(s.path, from, kMetaTail) : head);
		next.emplace(path, std::move(m));
	}
	if (next.size() != known.size()) changed = true;
	std::vector<TranscriptMeta> out;
	out.reserve(next.size());
	for (const auto& [path, m] : next) {
		if (!m.id.empty()) out.push_back(m);
	}
	{
		std::lock_guard lock(mutex_);
		Folder& f = folder_at(key, file);
		f.entries = std::move(next);
		if (changed) save_to(file, key, f);
	}
	if (read) *read = reads;
	return out;
}

} // namespace ed::session
