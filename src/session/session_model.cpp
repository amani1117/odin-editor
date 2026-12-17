#include "session/session_model.hpp"
#include "core/brand.hpp"

#include "core/json.hpp"
#include "core/files.hpp"
#include "core/process.hpp"
#include "engine/engine.hpp"
#include "git/repo_files.hpp"

#include <algorithm>
#include <map>
#include <unordered_map>
#include <cctype>
#include <cstdlib>
#include <format>
#include <sstream>

namespace ed::session {

const char* status_label(Status status) {
	switch (status) {
	case Status::Working: return "working";
	case Status::Waiting: return "waiting for you";
	default: return "stopped";
	}
}

bool parse_hook_payload(std::string_view text, HookPayload& out) {
	const Json v = Json::parse(text).value_or(Json());
	if (!v.is_object() || v["hook_event_name"].as_string().empty()) return false;
	out.session_id = v["session_id"].as_string();
	out.cwd = v["cwd"].as_string();
	out.event = v["hook_event_name"].as_string();
	out.notification_type = v["notification_type"].as_string();
	out.message = v["message"].as_string();
	out.tool_name = v["tool_name"].as_string();
	out.transcript_path = v["transcript_path"].as_string();
	return true;
}

bool event_status(const HookPayload& p, Status& status) {
	const std::string& e = p.event;
	if (e == "UserPromptSubmit" || e == "PreToolUse" || e == "PostToolUse" || e == "SubagentStart") {
		status = Status::Working;
		return true;
	}
	if (e == "Notification") {
		static constexpr std::string_view waiting[] = { "", "permission_prompt", "idle_prompt", "elicitation_dialog",
			"elicitation_url_dialog", "agent_needs_input" };
		if (std::find(std::begin(waiting), std::end(waiting), p.notification_type) == std::end(waiting)) return false;
		status = Status::Waiting;
		return true;
	}
	if (e == "Stop" || e == "SessionEnd" || e == "SessionStart") {
		status = Status::Stopped;
		return true;
	}
	return false;
}

// ---------------------------------------------------------------------------
//  Persistence: one tab-separated line per field set; tabs / newlines escaped
// ---------------------------------------------------------------------------

namespace {

std::string escape(std::string_view s) {
	std::string out;
	for (char c : s) {
		if (c == '\t') out += "\\t";
		else if (c == '\n') out += "\\n";
		else if (c == '\r') continue;
		else if (c == '\\') out += "\\\\";
		else out += c;
	}
	return out;
}

std::string unescape(std::string_view s) {
	std::string out;
	for (size_t i = 0; i < s.size(); ++i) {
		if (s[i] != '\\' || i + 1 >= s.size()) {
			out += s[i];
			continue;
		}
		const char n = s[++i];
		out += n == 't' ? '\t' : n == 'n' ? '\n' : n;
	}
	return out;
}

std::vector<std::string> split_tabs(const std::string& line) {
	std::vector<std::string> fields;
	size_t start = 0;
	for (;;) {
		const size_t tab = line.find('\t', start);
		fields.push_back(unescape(std::string_view(line).substr(start, tab == std::string::npos ? std::string::npos : tab - start)));
		if (tab == std::string::npos) break;
		start = tab + 1;
	}
	return fields;
}

const char* status_key(Status s) { return s == Status::Working ? "working" : s == Status::Waiting ? "waiting" : "stopped"; }
Status status_from(const std::string& s) { return s == "working" ? Status::Working : s == "waiting" ? Status::Waiting : Status::Stopped; }

} // namespace

std::vector<SessionRecord> load_records(const fs::path& file) {
	std::vector<SessionRecord> records;
	std::string text;
	if (!files::read(file, text)) return records;
	std::istringstream in(text);
	std::string line;
	while (std::getline(in, line)) {
		const auto f = split_tabs(line);
		if (f.size() >= 11 && f[0] == "session") {
			SessionRecord r;
			r.key = f[1];
			r.repo = f[2];
			r.claude_id = f[3];
			r.base_rev = f[4];
			r.status = status_from(f[5]);
			r.started = std::atoll(f[6].c_str());
			r.updated = std::atoll(f[7].c_str());
			r.title = f[8];
			r.message = f[9];
			r.transcript = f[10];
			if (f.size() >= 14) {
				r.cwd = f[11];
				r.model = f[12];
				r.mode = f[13];
			}
			if (f.size() >= 15) r.agent = f[14];
			if (f.size() >= 16) r.engine = f[15];
			r.prompt = r.title; // files before "names" lines: the title was the first prompt
			// a session cannot still be working after the editor was closed
			if (r.status != Status::Stopped) r.status = Status::Stopped;
			records.push_back(std::move(r));
		} else if (f.size() >= 2 && f[0] == "past" && !records.empty()) {
			records.back().past_ids.insert(f[1]);
		} else if (f.size() >= 2 && f[0] == "ws" && !records.empty()) {
			records.back().workspace = f[1];
		} else if (f.size() >= 2 && f[0] == "dir" && !records.empty()) {
			if (!f[1].empty()) records.back().add_dirs.push_back(f[1]);
		} else if (f.size() >= 2 && f[0] == "reviewed" && !records.empty()) {
			records.back().reviewed.insert(f[1]);
		} else if (f.size() >= 4 && f[0] == "names" && !records.empty()) {
			// names <custom title> <the engine's title> <first prompt> [<title last read from the transcript>]
			SessionRecord& r = records.back();
			r.custom_title = f[1];
			r.auto_title = f[2];
			r.prompt = f[3];
			if (f.size() >= 5) r.claude_seen = f[4];
		}
	}
	for (SessionRecord& r : records) refresh_title(r);
	return records;
}

SessionRecord* record_of_engine_id(std::vector<SessionRecord>& records, const std::string& id) {
	if (id.empty()) return nullptr;
	for (SessionRecord& r : records)
		if (r.claude_id == id) return &r;
	for (SessionRecord& r : records)
		if (r.past_ids.count(id) || r.key == "h-" + id) return &r;
	return nullptr;
}

void retire_engine_id(SessionRecord& record) {
	if (!record.claude_id.empty()) record.past_ids.insert(record.claude_id);
	record.claude_id.clear();
}

void save_records(const fs::path& file, const std::vector<SessionRecord>& records) {
	std::string out = "# Odin - AI sessions, every engine (generated)\n";
	for (const auto& r : records) {
		if (r.history && r.reviewed.empty() && r.custom_title.empty() && r.workspace.empty()) continue; // found on disk: nothing of ours to keep
		out += std::format("session\t{}\t{}\t{}\t{}\t{}\t{}\t{}\t{}\t{}\t{}\t{}\t{}\t{}\t{}", escape(r.key), escape(r.repo), escape(r.claude_id),
			escape(r.base_rev), status_key(r.status), r.started, r.updated, escape(r.title), escape(r.message), escape(r.transcript),
			escape(r.cwd), escape(r.model), escape(r.mode), escape(r.agent));
		// the engine column only when not Claude Code's (a record's "" is Claude Code): files stay as they were
		if (const std::string e = engine::stored_engine(r.engine); !e.empty()) out += "\t" + escape(e);
		out += "\n";
		if (!r.custom_title.empty() || !r.auto_title.empty() || !r.prompt.empty())
			out += std::format("names\t{}\t{}\t{}\t{}\n", escape(r.custom_title), escape(r.auto_title), escape(r.prompt), escape(r.claude_seen));
		for (const auto& path : r.reviewed) out += "reviewed\t" + escape(path) + "\n";
		for (const auto& id : r.past_ids) out += "past\t" + escape(id) + "\n";
		for (const auto& dir : r.add_dirs) out += "dir\t" + escape(dir) + "\n";
		if (!r.workspace.empty()) out += "ws\t" + escape(r.workspace) + "\n";
	}
	// a first run: the folder does not exist yet
	std::error_code error;
	fs::create_directories(file.parent_path(), error);
	files::write(file, out);
}

// ---------------------------------------------------------------------------
//  Generated files
// ---------------------------------------------------------------------------

std::string sh_quote(std::string_view s) {
	std::string out = "'";
	for (char c : s) {
		if (c == '\'') out += "'\\''";
		else out += c;
	}
	return out + "'";
}

namespace {

constexpr const char* kHookEvents[] = { "SessionStart", "UserPromptSubmit", "PreToolUse", "PostToolUse", "Notification", "Stop", "SessionEnd" };

constexpr const char* kScriptSh = R"(#!/bin/sh
# Generated by Odin (Claude sessions, ADR 0015). Do not edit.
# Copies the Claude Code hook payload (stdin) into the session status file
# named by $ODIN_CLAUDE_STATUS (or $ODIN_CLAUDE_STATUS); a no-op outside editor-started sessions.
# Prints nothing (UserPromptSubmit output would reach Claude's context), exits 0.
f="${ODIN_CLAUDE_STATUS:-${CUSTOM_EDITOR_CLAUDE_STATUS:-}}"
if [ -z "$f" ]; then cat >/dev/null 2>&1; exit 0; fi
tmp="$f.$$.tmp"
if cat > "$tmp" 2>/dev/null; then mv -f "$tmp" "$f" 2>/dev/null || rm -f "$tmp"; fi
exit 0
)";

constexpr const char* kScriptPs = R"(# Generated by Odin (Claude sessions, ADR 0015). Do not edit.
$f = $env:ODIN_CLAUDE_STATUS
if (-not $f) { $f = $env:CUSTOM_EDITOR_CLAUDE_STATUS }
$in = [Console]::In.ReadToEnd()
if ($f) {
  $tmp = "$f.$PID.tmp"
  try { [IO.File]::WriteAllText($tmp, $in); Move-Item -Force $tmp $f } catch {}
}
exit 0
)";

std::string hook_command(const fs::path& dir) {
#ifdef _WIN32
	return std::format("powershell -NoProfile -ExecutionPolicy Bypass -File \"{}\"", files::generic(dir / "status-hook.ps1"));
#else
	return "sh " + sh_quote(files::generic(dir / "status-hook.sh"));
#endif
}

} // namespace

fs::path settings_path(const fs::path& dir) { return dir / "claude-hooks.json"; }

bool prepare_hook_files(const fs::path& dir) {
	std::error_code error;
	fs::create_directories(dir / "state", error);
#ifdef _WIN32
	if (!files::write(dir / "status-hook.ps1", kScriptPs)) return false;
#else
	if (!files::write(dir / "status-hook.sh", kScriptSh)) return false;
	(void)kScriptPs;
#endif
	const std::string command = Json::quote(hook_command(dir));
	std::string settings = "{\n  \"hooks\": {\n";
	for (size_t i = 0; i < std::size(kHookEvents); ++i) {
		const std::string_view event = kHookEvents[i];
		const bool tools = event == "PreToolUse" || event == "PostToolUse";
		settings += std::format("    \"{}\": [{{{}\"hooks\": [{{\"type\": \"command\", \"timeout\": 10,\n      \"command\": {}}}]}}]{}\n",
			event, tools ? "\"matcher\": \"*\", " : "", command, i + 1 < std::size(kHookEvents) ? "," : "");
	}
	settings += "  }\n}\n";
	return files::write(settings_path(dir), settings);
}

std::vector<std::string> command_words(const std::string& command) {
	std::vector<std::string> words;
	size_t i = 0;
	while (i < command.size()) {
		while (i < command.size() && command[i] == ' ') ++i;
		const size_t end = std::min(command.find(' ', i), command.size());
		if (end > i) words.push_back(command.substr(i, end - i));
		i = end;
	}
	if (words.empty()) words.push_back("claude");
	return words;
}

std::vector<std::string> launch_argv(const fs::path& settings, std::string_view resume_id) {
	const char* override_cmd = brand::env(kCommandEnv);
	const std::string cmd = override_cmd && *override_cmd ? override_cmd : "claude";
	// run directly: PATH comes from core/environment, PATHEXT lookup from Process (Windows)
	std::vector<std::string> argv = command_words(cmd);
	argv.insert(argv.end(), { "--settings", files::generic(settings) });
	if (!resume_id.empty()) {
		argv.emplace_back("--resume");
		argv.emplace_back(resume_id);
	}
	return argv;
}

std::vector<std::string> notify_argv(std::string_view title, std::string_view body, const fs::path& image) {
	auto clean = [](std::string_view s, char quote) {
		std::string out;
		for (char c : s) {
			if (c == '\n' || c == '\r') out += ' ';
			else if (quote == '"' && (c == '"' || c == '\\')) {
				out += '\\';
				out += c;
			} else if (quote == '\'' && c == '\'') out += "''";
			else out += c;
		}
		return out;
	};
#if defined(__APPLE__)
	(void)image; // osascript shows no picture: the teammate's emoji is in the title
	return { "osascript", "-e", std::format("display notification \"{}\" with title \"{}\"", clean(body, '"'), clean(title, '"')) };
#elif defined(_WIN32)
	// with a picture: the toast template that has one (the mascot), its src a file:/// URL
	const bool pic = !image.empty();
	const std::string src = pic ? "file:///" + clean(image.generic_string(), '\'') : std::string();
	const std::string ps = std::format(
		"[Windows.UI.Notifications.ToastNotificationManager, Windows.UI.Notifications, ContentType = WindowsRuntime] > $null; "
		"$t = [Windows.UI.Notifications.ToastNotificationManager]::GetTemplateContent([Windows.UI.Notifications.ToastTemplateType]::{}); "
		"$x = $t.GetElementsByTagName('text'); $x.Item(0).AppendChild($t.CreateTextNode('{}')) > $null; "
		"$x.Item(1).AppendChild($t.CreateTextNode('{}')) > $null; {}"
		"[Windows.UI.Notifications.ToastNotificationManager]::CreateToastNotifier('{{1AC14E77-02E7-4E5D-B744-2EB1AE5198B7}}\\WindowsPowerShell\\v1.0\\powershell.exe').Show([Windows.UI.Notifications.ToastNotification]::new($t))",
		pic ? "ToastImageAndText02" : "ToastText02", clean(title, '\''), clean(body, '\''),
		pic ? std::format("$t.GetElementsByTagName('image').Item(0).SetAttribute('src', '{}') > $null; ", src) : std::string());
	return { "powershell", "-NoProfile", "-WindowStyle", "Hidden", "-Command", ps };
#else
	if (!image.empty()) return { "notify-send", "-a", "Odin", "-i", image.string(), std::string(title), std::string(body) };
	return { "notify-send", "-a", "Odin", std::string(title), std::string(body) };
#endif
}

// ---------------------------------------------------------------------------
//  Claude Code's transcripts
// ---------------------------------------------------------------------------

fs::path claude_home() {
	if (const char* home = brand::env(kHomeEnv); home && *home) return fs::path(home);
	return files::home() / ".claude";
}

fs::path projects_dir(const fs::path& repo) {
	std::string slug = files::generic(repo);
	for (char& c : slug) {
		if (!std::isalnum(static_cast<unsigned char>(c))) c = '-';
	}
	return claude_home() / "projects" / slug;
}

std::string decode_project_folder(std::string_view name, const std::function<bool(const std::string& path)>& is_dir) {
	// the parts between the dashes (empty ones kept: "a--b" was "a/.b", "a/_b"...)
	std::vector<std::string> parts;
	size_t start = 0;
	while (true) {
		const size_t dash = name.find('-', start);
		parts.emplace_back(name.substr(start, dash == std::string_view::npos ? std::string_view::npos : dash - start));
		if (dash == std::string_view::npos) break;
		start = dash + 1;
	}
	std::string base;
	size_t i = 0;
	if (name.size() >= 3 && std::isalpha(static_cast<unsigned char>(name[0])) && name[1] == '-' && name[2] == '-') {
		base = std::string(1, name[0]) + ":"; // a Windows drive: "C:\" became "C--"
		parts.erase(parts.begin(), parts.begin() + 2); // "C", "" (the ':' and the '\')
	} else if (!parts.empty() && parts[0].empty()) {
		i = 1; // a leading '/'
	}
	constexpr const char* kJoins = "-._ ";
	while (i < parts.size()) {
		// the longest run of parts from i that is an existing folder
		bool found = false;
		for (size_t j = parts.size(); j > i && !found; --j) {
			for (const char* join = kJoins; *join && !found; ++join) {
				// an empty part before a word: the joiner was doubled ("a--b" = "a-.b"...): keep it as the joiner
				std::string component;
				for (size_t k = i; k < j; ++k) {
					if (k > i) component += *join;
					component += parts[k];
				}
				if (component.empty()) continue;
				const std::string candidate = base + "/" + component;
				if (is_dir(candidate)) {
					base = candidate;
					i = j;
					found = true;
				}
				if (j == i + 1) break; // one part: the joiner does not matter
			}
		}
		if (!found) {
			// nothing on disk matches (a deleted folder): the rest, one folder per part
			for (; i < parts.size(); ++i) {
				if (!parts[i].empty()) base += "/" + parts[i];
			}
		}
	}
	return base.empty() ? "/" : base;
}

std::string transcript_cwd(std::string_view head) {
	size_t start = 0;
	for (int n = 0; n < 50 && start < head.size(); ++n) {
		size_t end = head.find('\n', start);
		if (end == std::string_view::npos) end = head.size();
		const std::string_view line = head.substr(start, end - start);
		start = end + 1;
		if (line.find("\"cwd\"") == std::string_view::npos) continue;
		if (const auto v = Json::parse(line); v && v->is_object()) {
			const std::string& cwd = (*v)["cwd"].as_string();
			if (!cwd.empty()) return cwd;
		}
	}
	return {};
}

std::string relative_time(int64_t now, int64_t then) {
	if (then <= 0) return "";
	const int64_t d = std::max<int64_t>(0, now - then);
	if (d < 60) return "just now";
	if (d < 3600) return std::format("{} min ago", d / 60);
	if (d < 86400) return std::format("{} h ago", d / 3600);
	if (d < 86400 * 30) return std::format("{} d ago", d / 86400);
	if (d < 86400 * 365) return std::format("{} mo ago", d / (86400 * 30));
	return std::format("{} y ago", d / (86400 * 365));
}

int fuzzy_rank(std::string_view query, std::string_view text) {
	if (query.empty()) return 0;
	auto lower = [](char c) { return static_cast<char>(std::tolower(static_cast<unsigned char>(c))); };
	auto word = [](char c) { return std::isalnum(static_cast<unsigned char>(c)) != 0; };
	int score = 0, run = 0;
	size_t t = 0;
	for (size_t q = 0; q < query.size(); ++q) {
		const char want = lower(query[q]);
		if (want == ' ') continue; // spaces separate words of the query
		size_t found = std::string_view::npos;
		for (size_t k = t; k < text.size(); ++k) {
			if (lower(text[k]) == want) {
				found = k;
				break;
			}
		}
		if (found == std::string_view::npos) return -1;
		run = found == t && q > 0 ? run + 1 : 0;
		score += 10 + run * 15;                                   // runs of characters
		if (found == 0 || !word(text[found - 1])) score += 25;    // starts of words
		score -= static_cast<int>(std::min<size_t>(found - t, 20)); // gaps cost a little
		t = found + 1;
	}
	return std::max(1, score - static_cast<int>(std::min<size_t>(text.size(), 200) / 20));
}

namespace {

std::string shorten(std::string_view text, size_t max) {
	std::string one;
	for (char c : text) one += (c == '\n' || c == '\r' || c == '\t') ? ' ' : c;
	if (one.size() > max) {
		size_t cut = max;
		while (cut > 0 && (static_cast<unsigned char>(one[cut]) & 0xC0) == 0x80) --cut; // not inside a character
		one = one.substr(0, cut) + "…";
	}
	return one;
}

std::string time_of(const Json& line) {
	const std::string& ts = line["timestamp"].as_string(); // 2026-11-13T01:29:05.123Z
	return ts.size() >= 16 ? ts.substr(11, 5) : "";
}

// the text of a message content: a string, or the text blocks of a list
std::string text_of(const Json& content) {
	if (content.is_string()) return content.as_string();
	std::string out;
	for (const auto& block : content.items()) {
		if (block["type"].as_string() == "text") {
			if (!out.empty()) out += "\n\n";
			out += block["text"].as_string();
		}
	}
	return out;
}

bool is_edit_tool(const std::string& name) {
	return name == "Edit" || name == "Write" || name == "MultiEdit" || name == "NotebookEdit";
}

std::string tool_summary(const Json& block, const fs::path& repo) {
	const std::string& name = block["name"].as_string();
	const Json& input = block["input"];
	std::string arg;
	if (const std::string& p = input["file_path"].as_string(); !p.empty()) arg = repo.empty() ? p : files::relative_to(p, repo);
	else if (const std::string& n = input["notebook_path"].as_string(); !n.empty()) arg = n;
	else if (const std::string& c = input["command"].as_string(); !c.empty()) arg = shorten(c, 160);
	else if (const std::string& q = input["pattern"].as_string(); !q.empty()) arg = q;
	else if (const std::string& u = input["url"].as_string(); !u.empty()) arg = u;
	else if (const std::string& d = input["description"].as_string(); !d.empty()) arg = shorten(d, 120);
	return arg.empty() ? std::format("**⚙ {}**", name) : std::format("**⚙ {}** `{}`", name, arg);
}

std::string result_text(const Json& block) {
	const Json& content = block["content"];
	if (content.is_string()) return content.as_string();
	return text_of(content);
}

void collect_edit(const Json& block, TranscriptInfo& info) {
	if (!is_edit_tool(block["name"].as_string())) return;
	std::string path = block["input"]["file_path"].as_string();
	if (path.empty()) path = block["input"]["notebook_path"].as_string();
	if (!path.empty()) info.edited_files.push_back(path);
}

template <class Fn>
void for_each_line(std::string_view jsonl, size_t max_lines, Fn&& fn) {
	size_t start = 0, count = 0;
	while (start < jsonl.size() && count < max_lines) {
		size_t end = jsonl.find('\n', start);
		if (end == std::string_view::npos) end = jsonl.size();
		const std::string_view line = jsonl.substr(start, end - start);
		start = end + 1;
		if (line.empty()) continue;
		++count;
		const Json v = Json::parse(line).value_or(Json());
		if (v.is_object()) fn(v);
	}
}

} // namespace

TranscriptInfo scan_transcript(std::string_view jsonl, size_t max_lines) {
	TranscriptInfo info;
	for_each_line(jsonl, max_lines, [&](const Json& v) {
		const std::string& type = v["type"].as_string();
		const Json& content = v["message"]["content"];
		if (type == "user" && info.title.empty() && !v["isMeta"].as_bool()) {
			const std::string text = text_of(content);
			if (!text.empty() && text.front() != '<') info.title = shorten(text, 300);
		} else if (type == "assistant") {
			for (const auto& block : content.items()) {
				if (block["type"].as_string() == "tool_use") collect_edit(block, info);
			}
		}
	});
	return info;
}

std::string render_transcript(std::string_view jsonl, TranscriptInfo* info, const fs::path& repo) {
	TranscriptInfo local;
	TranscriptInfo& meta = info ? *info : local;
	std::string out;
	for_each_line(jsonl, static_cast<size_t>(-1), [&](const Json& v) {
		const std::string& type = v["type"].as_string();
		const Json& content = v["message"]["content"];
		const std::string when = time_of(v);
		if (type == "summary") {
			out += std::format("> **Summary:** {}\n\n", v["summary"].as_string());
		} else if (type == "user") {
			if (v["isMeta"].as_bool()) return;
			// a user line holds either a prompt or the results of tools
			bool results = false;
			for (const auto& block : content.items()) {
				if (block["type"].as_string() != "tool_result") continue;
				results = true;
				const std::string text = result_text(block);
				std::string excerpt;
				size_t lines = 0, pos = 0;
				while (pos < text.size() && lines < 12) {
					size_t nl = text.find('\n', pos);
					if (nl == std::string::npos) nl = text.size();
					excerpt += shorten(std::string_view(text).substr(pos, nl - pos), 200) + "\n";
					pos = nl + 1;
					++lines;
				}
				if (pos < text.size()) excerpt += "…\n";
				out += std::format("{}\n```\n{}```\n\n", block["is_error"].as_bool() ? "↳ *error*" : "↳ *result*", excerpt);
			}
			if (results) return;
			const std::string text = text_of(content);
			if (text.empty() || text.front() == '<') return; // command output wrappers
			if (meta.title.empty()) meta.title = shorten(text, 300);
			out += std::format("## You{}\n\n{}\n\n", when.empty() ? "" : "  ·  " + when, text);
		} else if (type == "assistant") {
			std::string body;
			for (const auto& block : content.items()) {
				const std::string& kind = block["type"].as_string();
				if (kind == "text") body += block["text"].as_string() + "\n\n";
				else if (kind == "tool_use") {
					collect_edit(block, meta);
					body += tool_summary(block, repo) + "\n\n";
				}
			}
			if (body.empty()) return;
			out += std::format("## Agent{}\n\n{}", when.empty() ? "" : "  ·  " + when, body);
		}
	});
	if (out.empty()) out = "*This transcript is empty.*\n";
	return out;
}

// ---------------------------------------------------------------------------
//  Review
// ---------------------------------------------------------------------------

std::vector<ReviewFile> parse_changes(std::string_view name_status, std::string_view untracked) {
	std::vector<ReviewFile> out;
	auto split0 = [](std::string_view s) {
		std::vector<std::string_view> parts;
		size_t start = 0;
		while (start < s.size()) {
			size_t end = s.find('\0', start);
			if (end == std::string_view::npos) end = s.size();
			parts.push_back(s.substr(start, end - start));
			start = end + 1;
		}
		return parts;
	};
	const auto ns = split0(name_status);
	for (size_t i = 0; i + 1 < ns.size(); i += 2) {
		if (ns[i].empty()) break;
		out.push_back({ std::string(ns[i + 1]), ns[i][0] });
	}
	for (const auto path : split0(untracked)) {
		if (!path.empty()) out.push_back({ std::string(path), '?' });
	}
	std::sort(out.begin(), out.end(), [](const ReviewFile& a, const ReviewFile& b) { return a.path < b.path; });
	return out;
}

fs::path find_repo_root(const fs::path& dir) {
	std::error_code error;
	for (fs::path cur = dir; !cur.empty(); cur = cur.parent_path()) {
		if (fs::exists(cur / ".git", error)) return cur;
		if (cur == cur.parent_path()) break;
	}
	return dir;
}

void apply_numstat(std::vector<ReviewFile>& files, std::string_view numstat) {
	// "added\tremoved\tpath\0" ("-\t-\t" for binary files)
	size_t start = 0;
	while (start < numstat.size()) {
		size_t end = numstat.find('\0', start);
		if (end == std::string_view::npos) end = numstat.size();
		const std::string_view record = numstat.substr(start, end - start);
		start = end + 1;
		const size_t t1 = record.find('\t');
		const size_t t2 = t1 == std::string_view::npos ? t1 : record.find('\t', t1 + 1);
		if (t2 == std::string_view::npos) continue;
		const std::string_view a = record.substr(0, t1), r = record.substr(t1 + 1, t2 - t1 - 1), path = record.substr(t2 + 1);
		// files is sorted by path (parse_changes): a binary search, not a scan per record
		const auto it = std::lower_bound(files.begin(), files.end(), path, [](const ReviewFile& f, std::string_view p) { return f.path < p; });
		if (it == files.end() || it->path != path) continue;
		it->added = a == "-" ? -1 : std::atoi(std::string(a).c_str());
		it->removed = r == "-" ? -1 : std::atoi(std::string(r).c_str());
	}
}

std::vector<ReviewFile> parse_raw_numstat(std::string_view raw_numstat, std::string_view untracked) {
	// `git diff --raw --numstat -z`: ":<modes> <shas> <status>\0<path>\0" records, then
	// "<added>\t<removed>\t<path>\0" ones; one walk of the tree for both
	std::string name_status, numstat;
	size_t start = 0;
	while (start < raw_numstat.size()) {
		size_t end = raw_numstat.find('\0', start);
		if (end == std::string_view::npos) end = raw_numstat.size();
		const std::string_view token = raw_numstat.substr(start, end - start);
		start = end + 1;
		if (!token.empty() && token.front() == ':') {
			// the status is the last field of the header; the path is the next token
			const size_t space = token.rfind(' ');
			size_t path_end = raw_numstat.find('\0', start);
			if (path_end == std::string_view::npos) path_end = raw_numstat.size();
			const std::string_view path = raw_numstat.substr(start, path_end - start);
			start = path_end + 1;
			if (space == std::string_view::npos || space + 1 >= token.size()) continue;
			name_status += token[space + 1];
			name_status += '\0';
			name_status.append(path);
			name_status += '\0';
		} else if (!token.empty()) {
			numstat.append(token);
			numstat += '\0';
		}
	}
	std::vector<ReviewFile> files = parse_changes(name_status, untracked);
	apply_numstat(files, numstat);
	return files;
}

fs::path normalize_tool_path(std::string_view path, const fs::path& cwd, const fs::path& home) {
	std::string p(path);
	while (!p.empty() && (p.back() == ' ' || p.back() == '\r' || p.back() == '\n')) p.pop_back();
	if (p.empty()) return {};
#ifdef _WIN32
	// Git Bash's /c/..., WSL's /mnt/c/..., \\?\C:\..., backslashes: one form
	p = files::windows_path(p);
#else
	// a Windows path written by a session on another machine keeps its letters; '\' is no separator here
#endif
	// a session on a remote (docs/remote.md): its tools print that host's paths; the editor's are URIs
	if (files::is_remote(fs::path(p))) return fs::path(files::remote_canonical(p));
	if (const std::string base = files::remote_base(files::generic(cwd)); !base.empty()) {
		if (p.starts_with("/")) return fs::path(files::remote_canonical(base + p));
		if (!p.starts_with("~")) return fs::path(files::remote_canonical(files::generic(cwd) + "/" + p));
	}
	fs::path out;
	if (p == "~") out = home;
	else if (p.starts_with("~/") || p.starts_with("~\\")) out = home / fs::path(p.substr(2));
	else out = fs::path(p);
	if (out.is_relative()) out = cwd / out;
	return out.lexically_normal();
}

std::vector<std::string> printed_paths(std::string_view output) {
	std::vector<std::string> out;
	auto starts_path = [&](size_t i) {
		const std::string_view r = output.substr(i);
		if (r.size() >= 3 && std::isalpha(static_cast<unsigned char>(r[0])) && r[1] == ':' && (r[2] == '/' || r[2] == '\\')) return true;
		if (r.size() >= 3 && r[0] == '/' && std::isalpha(static_cast<unsigned char>(r[1])) && r[2] == '/') return true; // /c/x
		return r.starts_with("/Users/") || r.starts_with("/home/") || r.starts_with("/mnt/") || r.starts_with("~/");
	};
	auto stop = [](char c) { return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\'' || c == '"' || c == '`' || c == ',' || c == ';' || c == '(' || c == ')'; };
	for (size_t i = 0; i < output.size() && out.size() < 200; ++i) {
		// a path starts at the beginning or after a separator
		if (i > 0 && !stop(output[i - 1]) && output[i - 1] != '=' && output[i - 1] != ':') continue;
		if (!starts_path(i)) continue;
		size_t end = i;
		while (end < output.size() && !stop(output[end])) ++end;
		std::string p(output.substr(i, end - i));
		while (!p.empty() && (p.back() == '.' || p.back() == ':' || p.back() == '/' || p.back() == '\\')) p.pop_back();
		if (p.size() > 3 && std::find(out.begin(), out.end(), p) == out.end()) out.push_back(std::move(p));
		i = end;
	}
	return out;
}

std::vector<std::string> bash_dirs(std::string_view command) {
	// words, with simple quoting ('...' and "...") and the separators ; & | ( ) as words of their own
	std::vector<std::string> words;
	std::string word;
	bool any = false;
	auto flush = [&] {
		if (any) words.push_back(word);
		word.clear();
		any = false;
	};
	for (size_t i = 0; i < command.size(); ++i) {
		const char c = command[i];
		if (c == '\'' || c == '"') {
			const size_t close = command.find(c, i + 1);
			const size_t end = close == std::string_view::npos ? command.size() : close;
			word.append(command.substr(i + 1, end - i - 1));
			any = true;
			i = end;
		} else if (c == ' ' || c == '\t' || c == '\n') {
			flush();
		} else if (c == ';' || c == '&' || c == '|' || c == '(' || c == ')') {
			flush();
			words.emplace_back(1, c);
		} else {
			word += c;
			any = true;
		}
	}
	flush();
	std::vector<std::string> dirs;
	auto add = [&](const std::string& d) {
		if (d.empty() || d == "-" || d.starts_with("$")) return; // cd -, cd "$X": unknown
		if (std::find(dirs.begin(), dirs.end(), d) == dirs.end()) dirs.push_back(d);
	};
	auto separator = [](const std::string& w) { return w == ";" || w == "&" || w == "|" || w == "(" || w == ")"; };
	// git commands that change a checkout: work there (a look — status, log, diff, grep… — is not)
	static const char* const kChanges[] = { "commit", "add", "checkout", "switch", "merge", "rebase", "stash", "cherry-pick", "revert",
		"reset", "restore", "rm", "mv", "pull", "push", "am", "apply", "tag" };
	auto changes = [&](const std::string& w) { return std::any_of(std::begin(kChanges), std::end(kChanges), [&](const char* c) { return w == c; }); };
	// the git subcommand at words[i] == "git": its index (after -C x / -c k=v / --flags), and whether it names a folder (-C)
	auto subcommand = [&](size_t i, std::string* folder) {
		size_t k = i + 1;
		while (k < words.size() && words[k].starts_with("-")) {
			if ((words[k] == "-C" || words[k] == "-c") && k + 1 < words.size()) {
				if (words[k] == "-C" && folder) *folder = words[k + 1];
				k += 2;
			} else ++k;
		}
		return k;
	};
	for (size_t i = 0; i + 1 < words.size(); ++i) {
		if (words[i] == "cd" || words[i] == "pushd" || words[i] == "Set-Location" || words[i] == "Push-Location" || words[i] == "sl") {
			size_t k = i + 1;
			if (k + 1 < words.size() && (words[k] == "-Path" || words[k] == "-LiteralPath")) ++k; // PowerShell
			// going somewhere counts only when a git command that changes it follows there (not cd + reads)
			for (size_t j = k + 1; j < words.size(); ++j) {
				if (words[j] == "cd" || words[j] == "pushd" || words[j] == "Set-Location" || words[j] == "sl") break; // went elsewhere
				if (words[j] != "git") continue;
				std::string folder;
				const size_t sub = subcommand(j, &folder);
				if (folder.empty() && sub < words.size() && (changes(words[sub]) || (words[sub] == "worktree" && sub + 1 < words.size() && words[sub + 1] == "add"))) {
					add(words[k]);
					break;
				}
			}
		} else if (words[i] == "git") {
			std::string folder;
			const size_t k = subcommand(i, &folder);
			if (k >= words.size()) continue;
			// git [-C x] worktree add [options] <path>: a worktree the session makes
			if (words[k] == "worktree" && k + 1 < words.size() && words[k + 1] == "add") {
				for (size_t m = k + 2; m < words.size() && !separator(words[m]); ++m) {
					if (words[m] == "-b" || words[m] == "-B" || words[m] == "--reason") {
						++m;
						continue;
					}
					if (words[m].starts_with("-")) continue;
					add(words[m]);
					break;
				}
				continue;
			}
			// git -C x <a command that changes it>
			if (!folder.empty() && changes(words[k])) add(folder);
		}
	}
	return dirs;
}

std::vector<TouchedGroup> group_by_root(const std::vector<TouchedPath>& touched, const std::function<fs::path(const fs::path& dir)>& toplevel_of,
	const std::function<bool(const fs::path& root, const fs::path& dir)>& dir_counts) {
	std::vector<TouchedGroup> groups;
	TouchedGroup outside;
	std::map<std::string, fs::path> cache; // folder -> its repository ("" none)
	auto root_of = [&](const fs::path& dir) {
		const std::string key = files::generic(dir);
		if (const auto it = cache.find(key); it != cache.end()) return it->second;
		fs::path root = toplevel_of(dir);
		if (!root.empty()) root = root.lexically_normal();
		cache.emplace(key, root);
		return root;
	};
	for (const TouchedPath& t : touched) {
		const fs::path dir = t.is_dir ? t.path : t.path.parent_path();
		const fs::path root = root_of(dir);
		if (root.empty()) {
			if (!t.is_dir && std::find(outside.files.begin(), outside.files.end(), t.path) == outside.files.end()) outside.files.push_back(t.path);
			continue;
		}
		if (t.is_dir && dir_counts && !dir_counts(root, dir)) continue; // under the repository, not of it
		auto it = std::find_if(groups.begin(), groups.end(), [&](const TouchedGroup& g) { return files::same_path(g.root, root); });
		if (it == groups.end()) {
			groups.push_back({ root, {} });
			it = groups.end() - 1;
		}
		if (!t.is_dir && std::find(it->files.begin(), it->files.end(), t.path) == it->files.end()) it->files.push_back(t.path);
	}
	if (!outside.files.empty()) groups.push_back(std::move(outside));
	return groups;
}

namespace {

bool ends_with_ci(std::string_view s, std::string_view suffix) {
	if (s.size() < suffix.size()) return false;
	for (size_t i = 0; i < suffix.size(); ++i) {
		if (std::tolower(static_cast<unsigned char>(s[s.size() - suffix.size() + i])) != std::tolower(static_cast<unsigned char>(suffix[i]))) return false;
	}
	return true;
}

} // namespace

std::string folder_title(const fs::path& cwd, const std::vector<fs::path>& workspace_roots) {
	if (cwd.empty()) return {};
	auto bare = [](fs::path p) {
		while (!p.empty() && p.filename().empty() && p.has_relative_path()) p = p.parent_path(); // a trailing '/'
		return p;
	};
	const fs::path p = bare(cwd);
	for (const fs::path& root : workspace_roots) {
		if (files::same_path(bare(root), p)) return {}; // the workspace itself: the prompt names it
	}
	const std::string name = p.filename().string();
	return name == "/" || name == "\\" ? std::string() : name;
}

bool is_test_path(std::string_view path) {
	std::string p(path);
	std::replace(p.begin(), p.end(), '\\', '/');
	const std::string wrapped = "/" + p;
	for (std::string_view dir : { "/test/", "/tests/", "/__tests__/", "/src/test/" }) {
		if (wrapped.find(dir) != std::string::npos) return true;
	}
	const std::string_view name = std::string_view(p).substr(p.rfind('/') == std::string::npos ? 0 : p.rfind('/') + 1);
	for (std::string_view suffix : { "Test.java", "Tests.java", "IT.java", ".spec.ts", ".test.ts", ".spec.tsx", ".test.tsx",
			 ".spec.js", ".test.js", ".spec.jsx", ".test.jsx", "_test.go", "_test.py", "Test.kt", "Tests.kt", "_test.dart" }) {
		if (name.size() > suffix.size() && name.ends_with(suffix)) return true;
	}
	if (name.starts_with("test_") && ends_with_ci(name, ".py")) return true;
	return false;
}

bool skip_untracked(std::string_view path) {
	if (path.empty() || path.back() == '/') return true; // a nested repository / worktree: its own group
	const std::string wrapped = "/" + std::string(path) + "/";
	for (std::string_view dir : { "/node_modules/", "/target/", "/dist/", "/build/" }) {
		if (wrapped.find(dir) != std::string::npos) return true;
	}
	return false;
}

bool version_less(std::string_view a, std::string_view b) {
	size_t i = 0, j = 0;
	while (i < a.size() && j < b.size()) {
		const bool da = std::isdigit(static_cast<unsigned char>(a[i])) != 0, db = std::isdigit(static_cast<unsigned char>(b[j])) != 0;
		if (da && db) {
			size_t ei = i, ej = j;
			while (ei < a.size() && std::isdigit(static_cast<unsigned char>(a[ei]))) ++ei;
			while (ej < b.size() && std::isdigit(static_cast<unsigned char>(b[ej]))) ++ej;
			std::string_view na = a.substr(i, ei - i), nb = b.substr(j, ej - j);
			while (na.size() > 1 && na.front() == '0') na.remove_prefix(1);
			while (nb.size() > 1 && nb.front() == '0') nb.remove_prefix(1);
			if (na.size() != nb.size()) return na.size() < nb.size();
			if (na != nb) return na < nb;
			i = ei;
			j = ej;
			continue;
		}
		if (a[i] != b[j]) return a[i] < b[j];
		++i;
		++j;
	}
	return a.size() - i < b.size() - j;
}

namespace {
std::string first_line(const std::string& s) {
	std::string out = s.substr(0, s.find('\n'));
	while (!out.empty() && (out.back() == '\r' || out.back() == ' ')) out.pop_back();
	return out;
}
} // namespace

ReviewBase choose_review_base(const fs::path& root, const std::vector<std::string>& candidates) {
	ReviewBase best;
	int best_distance = -1;
	for (const std::string& candidate : candidates) {
		std::string ref = candidate;
		if (const size_t star = ref.find('*'); star != std::string::npos) {
			// "origin/release/*": its highest version
			const std::string prefix = ref.substr(0, star);
			const ProcessResult list = Process::run({ "git", "for-each-ref", "--format=%(refname:short)", "refs/remotes/" + prefix, "refs/heads/" + prefix }, root);
			std::string top;
			std::istringstream in(list.out);
			for (std::string line; std::getline(in, line);) {
				line = first_line(line);
				if (!line.empty() && (top.empty() || version_less(top, line))) top = line;
			}
			if (top.empty()) continue;
			ref = top;
		}
		const ProcessResult mb = Process::run({ "git", "merge-base", "HEAD", ref }, root);
		const std::string base = first_line(mb.out);
		if (!mb.started || mb.exit_code != 0 || base.empty()) continue;
		// the closest base: the fewest commits from it to HEAD
		const ProcessResult count = Process::run({ "git", "rev-list", "--count", base + "..HEAD" }, root);
		const int distance = std::atoi(first_line(count.out).c_str());
		// HEAD is the base itself (on main, everything pushed): no base, the caller compares with
		// where HEAD was when the session started, so its commits still show
		if (distance == 0) return ReviewBase{};
		if (best_distance < 0 || distance < best_distance) {
			best_distance = distance;
			best.commit = base;
			best.label = ref + " @ " + base.substr(0, 7);
		}
	}
	return best;
}

// ---------------------------------------------------------------------------
//  Places
// ---------------------------------------------------------------------------

bool never_a_place(const fs::path& dir, const fs::path& home) {
	if (dir.empty()) return true;
	auto bare = [](fs::path p) {
		p = p.lexically_normal();
		while (!p.empty() && p.filename().empty() && p.has_relative_path()) p = p.parent_path(); // a trailing '/'
		return p;
	};
	const fs::path d = bare(dir);
	if (!home.empty() && files::same_path(d, bare(home))) return true;
	// "/" and "C:/": nothing above them (a drive written "C:/" also on other systems)
	if (!d.has_relative_path() || d == d.parent_path()) return true;
	std::string g = files::generic(d);
	while (g.size() > 1 && (g.back() == '/' || g.back() == '\\')) g.pop_back();
	return g.size() == 2 && std::isalpha(static_cast<unsigned char>(g[0])) && g[1] == ':';
}

namespace {
std::string folder_key(std::string_view path) {
	std::string s(path);
	std::replace(s.begin(), s.end(), '\\', '/');
	// "//" -> "/" (but keep a UNC "//server" start)
	for (size_t at = 1; (at = s.find("//", at)) != std::string::npos;) s.erase(at, 1);
	while (s.size() > 1 && s.back() == '/' && !(s.size() == 3 && s[1] == ':')) s.pop_back();
	return s;
}
bool windows_style(std::string_view s) { return s.size() >= 2 && std::isalpha(static_cast<unsigned char>(s[0])) && s[1] == ':'; }
} // namespace

bool same_folder(std::string_view a, std::string_view b) {
	const std::string x = folder_key(a), y = folder_key(b);
	if (x.size() != y.size()) return false;
	bool fold = windows_style(x) || windows_style(y);
#if defined(_WIN32) || defined(__APPLE__)
	fold = true;
#endif
	if (!fold) return x == y;
	return std::equal(x.begin(), x.end(), y.begin(), [](char c, char d) {
		return std::tolower(static_cast<unsigned char>(c)) == std::tolower(static_cast<unsigned char>(d));
	});
}

bool place_rule(const std::string& dir, const std::string& home, const PlaceFacts& facts) {
	if (dir.empty() || !facts.has_git_entry || !facts.work_tree || facts.toplevel.empty()) return false;
	if (!same_folder(facts.toplevel, dir)) return false; // git says the repository starts above
	if (!home.empty() && same_folder(dir, home)) return false;
	const std::string key = folder_key(dir);
	if (key == "/" || (key.size() <= 3 && windows_style(key))) return false; // "/", "C:", "C:/"
	if (!facts.has_commits && facts.has_nested) return false; // a container of other checkouts
	return true;
}

fs::path place_of_dir(const fs::path& dir, const fs::path& home) {
	std::error_code error;
	fs::path d = dir;
	// a remote folder (docs/remote.md): no local look; git there (a file's folder when it is a file)
	if (files::is_remote(dir)) {
		ProcessResult top = Process::run({ "git", "rev-parse", "--show-toplevel" }, dir);
		if (!top.started) top = Process::run({ "git", "rev-parse", "--show-toplevel" }, dir.parent_path());
		if (!top.started || top.exit_code != 0) return {};
		std::string toplevel = top.out;
		while (!toplevel.empty() && (toplevel.back() == '\n' || toplevel.back() == '\r')) toplevel.pop_back();
		if (toplevel.empty()) return {};
		const fs::path root(toplevel);
		PlaceFacts facts;
		facts.toplevel = toplevel;
		for (const std::string& n : files::names(root)) facts.has_git_entry = facts.has_git_entry || n == ".git" || n == ".git/";
		facts.work_tree = true;
		const ProcessResult head = Process::run({ "git", "rev-parse", "--verify", "-q", "HEAD^{commit}" }, root);
		facts.has_commits = head.started && head.exit_code == 0;
		return place_rule(files::generic(root), files::generic(home), facts) ? root : fs::path();
	}
	while (!d.empty() && !fs::is_directory(d, error)) {
		if (d == d.parent_path()) return {};
		d = d.parent_path();
	}
	if (d.empty()) return {};
	PlaceFacts facts;
	fs::path root;
	// from the files git keeps (no process: a session over ~/dev touches many repositories);
	// git itself only when they cannot tell (core.worktree, reftable...)
	const auto repo = gitfiles::locate(d);
	const std::optional<bool> has_commits = repo ? gitfiles::head_resolves(*repo) : std::nullopt;
	if (repo && has_commits) {
		root = fs::weakly_canonical(repo->root, error); // as git answers: symlinks resolved
		if (error || root.empty()) root = repo->root;
		error.clear();
		facts.toplevel = files::generic(root);
		facts.has_git_entry = true;
		facts.work_tree = true;
		facts.has_commits = *has_commits;
	} else {
		if (!repo && !gitfiles::any_git_above(d)) return {}; // no repository at all
		const ProcessResult top = Process::run({ "git", "rev-parse", "--show-toplevel" }, d);
		if (!top.started || top.exit_code != 0) return {};
		std::string toplevel = top.out;
		while (!toplevel.empty() && (toplevel.back() == '\n' || toplevel.back() == '\r')) toplevel.pop_back();
		if (toplevel.empty()) return {};
		root = fs::path(toplevel);
		facts.toplevel = toplevel;
		facts.has_git_entry = fs::exists(root / ".git", error);
		const ProcessResult wt = Process::run({ "git", "rev-parse", "--is-inside-work-tree" }, root);
		facts.work_tree = wt.started && wt.exit_code == 0 && wt.out.starts_with("true");
		const ProcessResult head = Process::run({ "git", "rev-parse", "--verify", "-q", "HEAD^{commit}" }, root);
		facts.has_commits = head.started && head.exit_code == 0;
	}
	if (!facts.has_commits) {
		// a folder of checkouts: one of its children or grandchildren has a .git of its own
		int seen = 0;
		for (fs::directory_iterator it(root, error), end; !error && it != end && seen < 400 && !facts.has_nested; it.increment(error)) {
			if (!it->is_directory(error) || it->path().filename() == ".git") continue;
			++seen;
			if (fs::exists(it->path() / ".git", error)) facts.has_nested = true;
			for (fs::directory_iterator jt(it->path(), error), jend; !error && jt != jend && seen < 400 && !facts.has_nested; jt.increment(error)) {
				++seen;
				if (jt->is_directory(error) && fs::exists(jt->path() / ".git", error)) facts.has_nested = true;
			}
			error.clear();
		}
	}
	// symlinks and short names (macOS /var -> /private/var, Windows 8.3 "GUILHE~1"): both sides
	// resolved before they are compared, as git resolves its own answer
	const fs::path real_root = fs::weakly_canonical(root, error);
	error.clear();
	const fs::path real_home = home.empty() ? fs::path() : fs::weakly_canonical(home, error);
	facts.toplevel = files::generic(real_root.empty() ? root : real_root);
	return place_rule(facts.toplevel, files::generic(real_home.empty() ? home : real_home), facts) ? root : fs::path();
}

bool has_own_git(const fs::path& dir) {
	std::error_code error;
	if (files::is_remote(dir)) { // its host's listing (worker threads)
		for (const std::string& n : files::names(dir))
			if (n == ".git" || n == ".git/") return true;
		return false;
	}
	return !dir.empty() && fs::exists(dir / ".git", error);
}

void drop_nested_repos(const fs::path& root, std::vector<ReviewFile>& list) {
	std::unordered_map<std::string, bool> nested; // relative folder -> has a .git of its own
	auto is_nested = [&](const std::string& rel_dir) {
		if (const auto it = nested.find(rel_dir); it != nested.end()) return it->second;
		const bool yes = has_own_git(root / fs::path(rel_dir));
		nested.emplace(rel_dir, yes);
		return yes;
	};
	std::erase_if(list, [&](const ReviewFile& f) {
		std::string p = f.path;
		std::replace(p.begin(), p.end(), '\\', '/');
		// every folder between root and the file, nearest to root first
		for (size_t slash = p.find('/'); slash != std::string::npos; slash = p.find('/', slash + 1)) {
			if (is_nested(p.substr(0, slash))) return true;
		}
		return false;
	});
}

std::string middle_ellipsis(std::string_view text, size_t max_chars) {
	// counted in code points
	std::vector<size_t> starts;
	for (size_t i = 0; i < text.size(); ++i) {
		if ((static_cast<unsigned char>(text[i]) & 0xC0) != 0x80) starts.push_back(i);
	}
	if (starts.size() <= max_chars || max_chars < 3) return std::string(text);
	const size_t keep = max_chars - 1; // the "…"
	const size_t head = (keep + 1) / 2, tail = keep - head;
	const size_t head_end = starts[head];
	const size_t tail_start = starts[starts.size() - tail];
	return std::string(text.substr(0, head_end)) + "\xE2\x80\xA6" + std::string(text.substr(tail_start));
}

PlaceLabel place_label(const std::string& branch, const std::string& head, const std::string& repo, bool worktree, const std::string& base_label,
	size_t max_title) {
	PlaceLabel label;
	const bool detached = branch.empty() || branch == "HEAD";
	label.title = middle_ellipsis(detached ? (head.empty() ? std::string("detached") : head.substr(0, 7)) : branch, max_title);
	label.main_checkout = !worktree;
	std::string base = base_label;
	if (const size_t at = base.find(" @ "); at != std::string::npos) base.resize(at); // "origin/develop @ 1a2b3c4"
	label.detail = repo;
	label.detail += worktree ? " \xC2\xB7 worktree" : " \xC2\xB7 main checkout";
	if (!base.empty()) label.detail += " \xC2\xB7 vs " + base;
	return label;
}

std::string fit_place_detail(const std::string& repo, bool worktree, const std::string& base_label, float max_width,
	const std::function<float(std::string_view)>& measure) {
	std::string base = base_label;
	if (const size_t at = base.find(" @ "); at != std::string::npos) base.resize(at); // "origin/develop @ 1a2b3c4"
	const std::string dot = " \xC2\xB7 ";
	auto join = [&](const std::string& r, const std::string& kind) {
		std::string out = r;
		if (!kind.empty()) out += (out.empty() ? "" : dot) + kind;
		if (!base.empty()) out += (out.empty() ? "" : dot) + "vs " + base;
		return out;
	};
	auto fits = [&](const std::string& text) { return measure(text) <= max_width; };
	// the repository's name, shorter and shorter: as it is, "…-backend" (its last part), then
	// cut in the middle down to 4 characters, then nothing
	// the end of a name tells repositories apart ("…-backend" / "…-frontend"): it is what stays,
	// one character fewer each time from its start, down to three
	std::vector<std::string> names = { repo };
	std::vector<size_t> starts; // code point starts
	for (size_t i = 0; i < repo.size(); ++i) {
		if ((static_cast<unsigned char>(repo[i]) & 0xC0) != 0x80) starts.push_back(i);
	}
	const size_t first_tail = [&] {
		const size_t at = repo.find_last_of("-_");
		return at != std::string::npos && at > 0 ? at : 0; // "…-backend" first, when there is a "-"
	}();
	for (size_t k = 1; k + 3 <= starts.size(); ++k) {
		if (starts[k] < first_tail) continue;
		names.push_back("\xE2\x80\xA6" + repo.substr(starts[k]));
	}
	names.push_back("");
	const std::string kind_long = worktree ? "worktree" : "main checkout";
	const std::string kind_short = worktree ? "\xE2\x8E\x87" : "main";
	for (const std::string& kind : { kind_long, kind_short }) {
		for (const std::string& name : names) {
			const std::string text = join(name, kind);
			if (fits(text)) return text;
		}
	}
	// nothing fits: the base alone, whole (it is what this line is for)
	return base.empty() ? kind_short : "vs " + base;
}


std::string diagnosis_report(const ChangesDiagnosis& d) {
	std::string out = "Odin - GIT CHANGES diagnosis\n\n";
	out += std::format("session   {}\ncwd       {}\nhome      {}\nstarted   {}\nbase_rev  {}\n", d.session, d.cwd, d.home, d.started,
		d.base_rev.empty() ? std::string("(none)") : d.base_rev);
	out += std::format("transcript {}\n", d.transcript.empty() ? std::string("(not found)") : d.transcript);
	out += std::format("subagent transcripts: {}\n", d.subagent_transcripts.size());
	for (const auto& s : d.subagent_transcripts) out += "  " + s + "\n";
	out += std::format("\nTOUCHED ({})\n", d.touched.size());
	if (d.touched.empty()) out += "  nothing: no file edited and no command folder recorded (the session's changes come from these)\n";
	for (const auto& t : d.touched) {
		out += std::format("- {} [{}]\n    raw        {}\n    normalized {}\n", t.is_dir ? "dir " : "file", t.why, t.raw, t.normalized);
		out += std::format("    git toplevel: exit {} {}{}\n", t.toplevel_exit, t.toplevel.empty() ? std::string("(none)") : t.toplevel,
			t.toplevel_err.empty() ? std::string() : "  stderr: " + t.toplevel_err);
		out += std::format("    place: {}\n",
			t.place.empty() ? std::string("(none: not a repository top, or home / a drive root, or a folder of checkouts)") : t.place);
	}
	out += std::format("\nGROUPS ({})\n", d.groups.size());
	if (d.groups.empty()) out += "  none: GIT CHANGES has nothing to show\n";
	for (const auto& g : d.groups) {
		out += std::format("- {}{}\n", g.root.empty() ? std::string("(outside git)") : g.root, g.own ? "  [the session's own]" : "");
		out += std::format("    branch {}  base {}{}\n", g.branch.empty() ? std::string("?") : g.branch,
			g.base.empty() ? std::string("(none)") : g.base.substr(0, 12), g.base_label.empty() ? std::string() : "  (" + g.base_label + ")");
		out += std::format("    files in the list {}  git status lines {} (exit {}){}{}\n", g.files, g.status_lines, g.status_exit,
			g.status_err.empty() ? std::string() : "  stderr: " + g.status_err, g.error.empty() ? std::string() : "\n    error: " + g.error);
	}
	const bool own = std::any_of(d.groups.begin(), d.groups.end(), [](const ChangesDiagnosis::Group& g) { return g.own; });
	out += "\nVIEW\n";
	out += std::format("  All toggle {}  PLACES 'all' {}  selected place {}{}  panel scope {}  hide tests {}  filter '{}'\n",
		d.show_all ? "on" : "off", d.places_all ? "on" : "off", d.selected_place.empty() ? std::string("(none)") : d.selected_place,
		d.selected_outside ? " (outside git)" : "", d.scope_filter, d.hide_tests ? "on" : "off", d.filter_text);
	const bool all = d.show_all || d.places_all || d.scope_filter > 0 || (d.selected_place.empty() && !d.selected_outside && !own);
	out += all ? "  every group is shown\n"
			   : "  ONE group is shown (the selected place, else the session's own, else the first): turn All on to see the others\n";
	return out;
}

// ---------------------------------------------------------------------------
//  Session names
// ---------------------------------------------------------------------------

namespace {

bool is_space(char c) { return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f' || c == '\v'; }

// the first letter upper case: ASCII, Latin-1 (à..þ but ÷) and Latin Extended-A pairs (ā -> Ā)
void upper_first(std::string& s) {
	if (s.empty()) return;
	const auto c0 = static_cast<unsigned char>(s[0]);
	if (c0 < 0x80) {
		s[0] = static_cast<char>(std::toupper(c0));
		return;
	}
	if (s.size() < 2 || (c0 & 0xE0) != 0xC0) return;
	const auto c1 = static_cast<unsigned char>(s[1]);
	unsigned cp = ((c0 & 0x1Fu) << 6) | (c1 & 0x3Fu);
	if (cp >= 0xE0 && cp <= 0xFE && cp != 0xF7) cp -= 0x20;
	else if (cp >= 0x100 && cp <= 0x17F && (cp & 1) && cp != 0x131 && cp != 0x138 && cp != 0x149 && cp != 0x17F) cp -= 1;
	else return;
	s[0] = static_cast<char>(0xC0 | (cp >> 6));
	s[1] = static_cast<char>(0x80 | (cp & 0x3F));
}

size_t codepoints(std::string_view s) {
	size_t n = 0;
	for (char c : s) n += (static_cast<unsigned char>(c) & 0xC0) != 0x80;
	return n;
}

std::string lower_ascii(std::string_view s) {
	std::string out(s);
	for (char& c : out) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
	return out;
}

// `text` without the blocks between `open` and `close` (an unclosed one: to the end)
std::string drop_between(std::string_view text, std::string_view open, std::string_view close, bool keep_space = true) {
	std::string out;
	size_t pos = 0;
	for (;;) {
		const size_t a = text.find(open, pos);
		if (a == std::string_view::npos) {
			out.append(text.substr(pos));
			break;
		}
		out.append(text.substr(pos, a - pos));
		if (keep_space) out += '\n';
		const size_t b = text.find(close, a + open.size());
		if (b == std::string_view::npos) break;
		pos = b + close.size();
	}
	return out;
}

} // namespace

std::string derive_title(std::string_view prompt, size_t max_words) {
	// what is no prose: code blocks, the editor's / Claude Code's wrappers, pictures
	std::string text = drop_between(prompt, "```", "```");
	text = drop_between(text, "~~~", "~~~");
	for (const char* tag : { "system-reminder", "local-command-stdout", "local-command-stderr", "task-notification", "command-message" })
		text = drop_between(text, std::format("<{}>", tag), std::format("</{}>", tag));
	// Markdown images, then links: [text](url) -> text
	{
		std::string out;
		for (size_t i = 0; i < text.size(); ++i) {
			const bool image = text[i] == '!' && i + 1 < text.size() && text[i + 1] == '[';
			if (text[i] == '[' || image) {
				const size_t open = image ? i + 1 : i;
				const size_t close = text.find(']', open);
				if (close != std::string::npos && close + 1 < text.size() && text[close + 1] == '(') {
					const size_t end = text.find(')', close);
					if (end != std::string::npos) {
						if (!image) out += text.substr(open + 1, close - open - 1);
						i = end;
						continue;
					}
				}
				// the composer's attachments: "[image: shot.png]", "[Image #1]", "[Pasted text #2 +40 lines]"
				if (close != std::string::npos) {
					const std::string inner = lower_ascii(std::string_view(text).substr(open + 1, close - open - 1));
					if (inner.starts_with("image") || inner.starts_with("pasted") || inner.starts_with("file:") || inner.starts_with("attachment")) {
						i = close;
						continue;
					}
				}
			}
			out += text[i];
		}
		text = std::move(out);
	}
	// tags out (their words stay: "<command-name>/review</command-name>" -> "/review")
	{
		std::string out;
		for (size_t i = 0; i < text.size(); ++i) {
			if (text[i] == '<' && i + 1 < text.size() && (std::isalpha(static_cast<unsigned char>(text[i + 1])) || text[i + 1] == '/' || text[i + 1] == '!')) {
				const size_t end = text.find('>', i);
				if (end != std::string::npos && end - i < 200) {
					out += ' ';
					i = end;
					continue;
				}
			}
			out += text[i];
		}
		text = std::move(out);
	}
	// words, line by line: a line's Markdown opening ("# ", "> ", "- ", "1. ") goes; a line break
	// ends a sentence
	struct Word {
		std::string text;
		bool ends = false; // a sentence ends after it
	};
	std::vector<Word> words;
	size_t line_start = 0;
	while (line_start <= text.size()) {
		size_t line_end = text.find('\n', line_start);
		if (line_end == std::string::npos) line_end = text.size();
		std::string_view line = std::string_view(text).substr(line_start, line_end - line_start);
		line_start = line_end + 1;
		bool first = true;
		size_t i = 0;
		const size_t before = words.size();
		while (i < line.size()) {
			while (i < line.size() && is_space(line[i])) ++i;
			size_t j = i;
			while (j < line.size() && !is_space(line[j])) ++j;
			if (j == i) break;
			std::string w(line.substr(i, j - i));
			i = j;
			if (first) {
				first = false;
				const bool marker = w == "#" || w == "##" || w == "###" || w == "####" || w == ">" || w == "-" || w == "*" || w == "+" ||
					(w.size() >= 2 && w.size() <= 4 && w.back() == '.' && std::all_of(w.begin(), w.end() - 1, [](char c) { return std::isdigit(static_cast<unsigned char>(c)); }));
				if (marker) continue;
			}
			if (w.front() == '@' || w.starts_with("http://") || w.starts_with("https://") || w.starts_with("file://")) continue; // mentions, links
			// emphasis and code marks at its ends ("**fix**", "`name`"): the word stays
			auto mark = [](char c) { return c == '*' || c == '`' || c == '_' || c == '~' || c == '"' || c == '\'' || c == '(' || c == ')'; };
			size_t a = 0, b = w.size();
			while (a < b && mark(w[a])) ++a;
			while (b > a && mark(w[b - 1])) --b;
			// keep the punctuation that ends a sentence after a closing mark ("`x`." -> "x.")
			std::string core = w.substr(a, b - a);
			if (core.empty()) continue;
			const char last = core.back();
			const bool ends = last == '.' || last == '?' || last == '!';
			// "e.g." / "i.e." / "v1.2." are no sentence ends: only a dot after two letters or more
			bool sentence = ends;
			if (last == '.' && core.size() >= 2) {
				const std::string_view stem = std::string_view(core).substr(0, core.size() - 1);
				if (stem.find('.') != std::string_view::npos) sentence = false;
			}
			words.push_back({ std::move(core), sentence });
		}
		if (words.size() > before) words.back().ends = true;
		if (line_end == text.size()) break;
	}
	// a polite opening is no title: "please", "can you", "por favor", "você pode"
	static constexpr std::string_view openings[][3] = {
		{ "please", "", "" }, { "pls", "", "" }, { "can", "you", "" }, { "could", "you", "" }, { "would", "you", "" },
		{ "hey", "", "" }, { "hi", "", "" }, { "hello", "", "" }, { "claude", "", "" },
		{ "por", "favor", "" }, { "você", "pode", "" }, { "voce", "pode", "" }, { "vc", "pode", "" },
		{ "pode", "", "" }, { "poderia", "", "" }, { "oi", "", "" }, { "olá", "", "" }, { "ola", "", "" },
	};
	auto skip_openings = [&](size_t at) {
		for (bool again = true; again;) {
			again = false;
			for (const auto& o : openings) {
				size_t n = 0;
				while (n < 3 && !o[n].empty()) ++n;
				if (at + n >= words.size()) continue; // something must follow
				bool hit = true;
				for (size_t k = 0; k < n && hit; ++k) {
					std::string w = lower_ascii(words[at + k].text);
					while (!w.empty() && (w.back() == ',' || w.back() == '!')) w.pop_back();
					hit = w == o[k] && !(k + 1 < n && words[at + k].ends);
				}
				if (hit) {
					at += n;
					again = true;
					break;
				}
			}
		}
		return at;
	};
	// the first sentence that says something: one of fewer than three words ("Hi.", "# Plan",
	// "Ótimo.") gives way to the next
	size_t start = 0, end = 0;
	for (;;) {
		start = skip_openings(start);
		end = start;
		while (end < words.size()) {
			++end;
			if (words[end - 1].ends) break;
		}
		if (end - start < 3 && end < words.size()) {
			start = end;
			continue;
		}
		break;
	}
	if (end <= start) return {};
	const bool cut = end - start > max_words;
	if (cut) end = start + max_words;
	std::string out;
	for (size_t k = start; k < end; ++k) {
		if (!out.empty()) out += ' ';
		out += words[k].text;
	}
	// at most ~64 characters, cut between words
	constexpr size_t kMaxChars = 64;
	bool shortened = cut;
	if (codepoints(out) > kMaxChars) {
		size_t bytes = 0, chars = 0;
		while (bytes < out.size() && chars < kMaxChars) {
			++bytes;
			while (bytes < out.size() && (static_cast<unsigned char>(out[bytes]) & 0xC0) == 0x80) ++bytes;
			++chars;
		}
		const size_t space = out.rfind(' ', bytes);
		out.resize(space != std::string::npos && space > bytes / 2 ? space : bytes);
		shortened = true;
	}
	while (!out.empty() && (out.back() == '.' || out.back() == ',' || out.back() == ';' || out.back() == ':' || out.back() == '-' || out.back() == ' '))
		out.pop_back();
	if (out.empty()) return {};
	upper_first(out);
	if (shortened) out += "\xE2\x80\xA6";
	return out;
}

std::string clean_title(std::string_view text) {
	std::string out;
	bool space = false;
	for (size_t i = 0; i < text.size(); ++i) {
		const auto c = static_cast<unsigned char>(text[i]);
		// controls, and the bidirectional / zero-width marks (U+200B..U+200F, U+202A..U+202E, U+2066..U+2069, U+FEFF)
		bool blank = c < 0x20 || c == 0x7F;
		size_t skip = 0;
		if (c == 0xE2 && i + 2 < text.size()) {
			const auto b1 = static_cast<unsigned char>(text[i + 1]), b2 = static_cast<unsigned char>(text[i + 2]);
			if ((b1 == 0x80 && ((b2 >= 0x8B && b2 <= 0x8F) || (b2 >= 0xAA && b2 <= 0xAE))) || (b1 == 0x81 && b2 >= 0xA6 && b2 <= 0xA9)) blank = true, skip = 2;
		} else if (c == 0xEF && i + 2 < text.size() && static_cast<unsigned char>(text[i + 1]) == 0xBB && static_cast<unsigned char>(text[i + 2]) == 0xBF) {
			blank = true, skip = 2;
		}
		if (blank || c == ' ') {
			space = true;
			i += skip;
			continue;
		}
		if (space && !out.empty()) out += ' ';
		space = false;
		out += static_cast<char>(c);
	}
	if (codepoints(out) > 200) {
		size_t bytes = 0, chars = 0;
		while (bytes < out.size() && chars < 200) {
			++bytes;
			while (bytes < out.size() && (static_cast<unsigned char>(out[bytes]) & 0xC0) == 0x80) ++bytes;
			++chars;
		}
		out.resize(bytes);
		while (!out.empty() && out.back() == ' ') out.pop_back();
	}
	return out;
}

std::string resolve_title(const SessionRecord& r) {
	if (std::string t = clean_title(r.custom_title); !t.empty()) return t;
	if (std::string t = clean_title(r.auto_title); !t.empty()) return t;
	return derive_title(r.prompt);
}

void refresh_title(SessionRecord& r) { r.title = resolve_title(r); }

std::string shown_title(const SessionRecord& r) { return r.title.empty() ? std::string("New session") : r.title; }

std::string session_subtitle(std::string_view project, std::string_view branch, std::string_view time) {
	std::string out;
	for (const std::string_view part : { project, branch, time }) {
		if (part.empty()) continue;
		if (!out.empty()) out += " \xC2\xB7 ";
		out += part;
	}
	return out;
}

TranscriptTitles transcript_titles(std::string_view jsonl) {
	TranscriptTitles t;
	std::string summary;
	size_t start = 0;
	while (start < jsonl.size()) {
		size_t end = jsonl.find('\n', start);
		if (end == std::string_view::npos) end = jsonl.size();
		const std::string_view line = jsonl.substr(start, end - start);
		start = end + 1;
		// only the lines that can be one (a transcript holds thousands of others)
		const bool custom = line.find("custom-title") != std::string_view::npos, ai = line.find("ai-title") != std::string_view::npos,
				   sum = line.find("\"summary\"") != std::string_view::npos;
		if (!custom && !ai && !sum) continue;
		const auto v = Json::parse(line);
		if (!v || !v->is_object()) continue; // a part's first line, cut
		const std::string& type = (*v)["type"].as_string();
		if (type == "custom-title") t.custom = (*v)["customTitle"].as_string(); // the last one wins ("" clears it)
		else if (type == "ai-title") t.ai = (*v)["aiTitle"].as_string();
		else if (type == "summary" && !(*v)["summary"].as_string().empty()) summary = (*v)["summary"].as_string();
	}
	if (t.ai.empty()) t.ai = summary;
	return t;
}

std::string head_branch(const fs::path& dir) {
	if (dir.empty() || files::is_remote(dir)) return {};
	const fs::path root = find_repo_root(dir);
	const fs::path dot = root / ".git";
	std::error_code error;
	fs::path git = dot;
	if (fs::is_regular_file(dot, error)) {
		// a worktree / submodule: "gitdir: <path>"
		std::string text;
		if (!files::read(dot, text) || !text.starts_with("gitdir:")) return {};
		std::string where = text.substr(7);
		while (!where.empty() && is_space(where.front())) where.erase(0, 1);
		while (!where.empty() && is_space(where.back())) where.pop_back();
		git = fs::path(where);
		if (git.is_relative()) git = root / git;
	} else if (!fs::is_directory(dot, error)) {
		return {};
	}
	std::string head;
	if (!files::read(git / "HEAD", head)) return {};
	while (!head.empty() && is_space(head.back())) head.pop_back();
	constexpr std::string_view ref = "ref: refs/heads/";
	return head.starts_with(ref) ? head.substr(ref.size()) : std::string();
}

std::optional<ResumeRef> parse_resume_ref(std::string_view text, const std::vector<engine::EngineProfile>& profiles) {
	// the words, quotes and a leading "$ " off; "--flag=value" split
	std::vector<std::string> words;
	std::string word;
	auto flush = [&] {
		if (!word.empty()) words.push_back(std::move(word));
		word.clear();
	};
	for (char c : text) {
		if (c == ' ' || c == '\t' || c == '\n' || c == '\r') flush();
		else if (c == '"' || c == '\'' || c == '`') continue;
		else if (c == '=' && word.starts_with("--")) flush();
		else word += c;
	}
	flush();
	if (!words.empty() && (words.front() == "$" || words.front() == ">")) words.erase(words.begin());
	if (words.empty()) return std::nullopt;
	// the program: its file name without .exe / .cmd ("C:\...\codex.cmd" -> codex)
	auto program = [](std::string w) {
		if (const size_t slash = w.find_last_of("/\\"); slash != std::string::npos) w = w.substr(slash + 1);
		for (const char* ext : { ".exe", ".cmd", ".bat" })
			if (w.size() > 4 && w.ends_with(ext)) w.resize(w.size() - 4);
		return w;
	};
	ResumeRef ref;
	size_t from = 0;
	if (words.size() > 1) {
		const std::string first = program(words.front());
		for (const engine::EngineProfile& p : profiles) {
			const bool named = (!p.resume_args.empty() && program(p.resume_args.front()) == first) || (!p.command.empty() && program(p.command) == first) ||
				first == p.id;
			if (!named) continue;
			ref.engine = p.id;
			from = 1;
			// the id where the profile's {id} is, when the words follow its resume line
			for (size_t i = 1; i < p.resume_args.size() && i < words.size(); ++i) {
				if (p.resume_args[i] == "{id}") {
					ref.id = words[i];
					break;
				}
				if (p.resume_args[i] != words[i]) break;
			}
			break;
		}
	}
	if (ref.id.empty()) {
		// else the last word that is not a flag nor a subcommand ("resume", "chat")
		for (size_t i = words.size(); i-- > from;) {
			const std::string& w = words[i];
			if (w.starts_with("-") || w == "resume" || w == "chat" || w == "acp") continue;
			ref.id = w;
			break;
		}
	}
	if (ref.id.empty() || ref.id.size() < 4) return std::nullopt;
	return ref;
}

} // namespace ed::session
