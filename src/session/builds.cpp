#include "session/builds.hpp"

#include "ci/ci_model.hpp"

#include <ctime>

#include "session/activity.hpp"
#include "run/docker_model.hpp"

#include <algorithm>
#include <cctype>
#include <charconv>

namespace ed::session {

namespace {

std::vector<std::string>& pattern_store() {
	static std::vector<std::string> patterns = default_build_patterns();
	return patterns;
}

bool space(char c) { return c == ' ' || c == '\t' || c == '\r' || c == '\n'; }

std::string_view trim(std::string_view s) {
	while (!s.empty() && space(s.front())) s.remove_prefix(1);
	while (!s.empty() && space(s.back())) s.remove_suffix(1);
	return s;
}

std::string lower(std::string_view s) {
	std::string out(s);
	for (char& c : out) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
	return out;
}

// shell words, quotes taken off (enough to read a command's program and arguments)
std::vector<std::string> words(std::string_view s) {
	std::vector<std::string> out;
	std::string current;
	bool any = false;
	char quote = 0;
	for (char c : s) {
		if (quote) {
			if (c == quote) quote = 0;
			else current += c;
			continue;
		}
		if (c == '"' || c == '\'') {
			quote = c;
			any = true;
			continue;
		}
		if (space(c)) {
			if (any || !current.empty()) out.push_back(std::move(current));
			current.clear();
			any = false;
			continue;
		}
		current += c;
	}
	if (any || !current.empty()) out.push_back(std::move(current));
	return out;
}

// the command's segments: split on && || ; | and newlines outside quotes
std::vector<std::string_view> segments(std::string_view s) {
	std::vector<std::string_view> out;
	size_t start = 0;
	char quote = 0;
	for (size_t i = 0; i < s.size(); ++i) {
		const char c = s[i];
		if (quote) {
			if (c == quote) quote = 0;
			continue;
		}
		if (c == '"' || c == '\'') {
			quote = c;
			continue;
		}
		size_t cut = 0;
		if ((c == '&' || c == '|') && i + 1 < s.size() && s[i + 1] == c) cut = 2;
		else if (c == ';' || c == '|' || c == '\n') cut = 1;
		if (!cut) continue;
		out.push_back(s.substr(start, i - start));
		i += cut - 1;
		start = i + 1;
	}
	out.push_back(s.substr(start));
	return out;
}

// "./mvnw" "mvnw.cmd" "C:\tools\gradle.bat" -> "mvnw" "mvnw" "gradle"
std::string program_name(std::string_view word) {
	const size_t slash = word.find_last_of("/\\");
	if (slash != std::string_view::npos) word.remove_prefix(slash + 1);
	std::string name = lower(word);
	for (std::string_view ext : { ".exe", ".cmd", ".bat", ".sh" }) {
		if (name.size() > ext.size() && name.ends_with(ext)) {
			name.resize(name.size() - ext.size());
			break;
		}
	}
	return name;
}

bool alternative(std::string_view alternatives, std::string_view word) {
	if (alternatives == "*") return true;
	size_t start = 0;
	while (start <= alternatives.size()) {
		size_t bar = alternatives.find('|', start);
		if (bar == std::string_view::npos) bar = alternatives.size();
		if (alternatives.substr(start, bar - start) == word) return true;
		start = bar + 1;
	}
	return false;
}

bool matches(const std::vector<std::string>& pattern, const std::vector<std::string>& args) {
	if (pattern.empty() || args.size() < pattern.size()) return false;
	if (!alternative(pattern[0], program_name(args[0]))) return false;
	for (size_t i = 1; i < pattern.size(); ++i) {
		if (!alternative(pattern[i], args[i])) return false;
	}
	return true;
}

// leading VAR=value, time, env, nice, sudo, exec, timeout N
size_t skip_prefix(const std::vector<std::string>& args) {
	size_t i = 0;
	while (i < args.size()) {
		const std::string& a = args[i];
		if (a.find('=') != std::string::npos && a.front() != '-' && a.front() != '=') {
			++i;
			continue;
		}
		if (a == "time" || a == "env" || a == "nice" || a == "sudo" || a == "exec" || a == "command") {
			++i;
			continue;
		}
		if (a == "timeout" || a == "gtimeout") {
			i += 2; // timeout 600 go test
			continue;
		}
		break;
	}
	return i;
}

bool absolute_path(std::string_view p) {
	if (p.empty()) return false;
	if (p.front() == '/' || p.front() == '\\') return true;
	return p.size() >= 3 && std::isalpha(static_cast<unsigned char>(p[0])) && p[1] == ':' && (p[2] == '/' || p[2] == '\\');
}

std::string join_path(const std::string& base, std::string_view rel) {
	if (base.empty()) return std::string(rel);
	while (rel.starts_with("./")) rel.remove_prefix(2);
	std::string out = base;
	if (out.back() != '/' && out.back() != '\\') out += '/';
	out.append(rel);
	return out;
}

std::string text_of(const Json& content) {
	if (content.is_string()) return content.as_string();
	std::string out;
	for (const Json& item : content.items()) {
		if (item["type"].as_string() == "text") {
			if (!out.empty()) out += '\n';
			out += item["text"].as_string();
		}
	}
	return out;
}

void keep_end(std::string& text) {
	if (text.size() <= BuildLog::kMaxOutput) return;
	size_t cut = text.size() - BuildLog::kMaxOutput;
	while (cut < text.size() && text[cut] != '\n') ++cut;
	text.erase(0, std::min(text.size(), cut + 1));
	text.insert(0, "\xE2\x80\xA6 (the start of the output is left out)\n");
}

bool parse_int(std::string_view s, int& out) {
	s = trim(s);
	if (s.empty()) return false;
	const auto r = std::from_chars(s.data(), s.data() + s.size(), out);
	return r.ec == std::errc() && r.ptr == s.data() + s.size();
}

constexpr std::string_view kSourceExt[] = { ".go", ".java", ".kt", ".kts", ".groovy", ".scala", ".gradle", ".xml", ".proto",
	".c", ".cc", ".cpp", ".cxx", ".h", ".hpp", ".rs", ".ts", ".tsx", ".js", ".jsx", ".py", ".cs", ".swift", ".sql", ".yaml", ".yml",
	".json", ".properties", ".mod", ".sum", ".tmpl" };

// the end of a source path inside `line` (the ':' after ".go", ".java"...), npos when none
size_t source_path_end(std::string_view line) {
	size_t best = std::string_view::npos;
	for (std::string_view ext : kSourceExt) {
		size_t from = 0;
		while (true) {
			const size_t at = line.find(ext, from);
			if (at == std::string_view::npos) break;
			const size_t end = at + ext.size();
			// followed by ':' (go, javac, gradle) or ':[' (maven); not ".golang", ".javascript"
			if (end < line.size() && line[end] == ':' && end < best) {
				best = end;
				break;
			}
			from = at + 1;
		}
	}
	return best;
}

bool starts_with_word(std::string_view s, std::string_view w) { return s.size() >= w.size() && s.substr(0, w.size()) == w; }

} // namespace

std::vector<std::string> default_build_patterns() {
	return { "go build|test|vet|run|install|generate", "mvn", "mvnw", "gradle", "gradlew", "javac", "make", "npm|pnpm|yarn run build|test",
		"npm|pnpm|yarn build|test", "cargo build|test|check", "dotnet build|test", "cmake --build", "ctest" };
}

std::string match_build(std::string_view command, const std::vector<std::string>& patterns, std::string& cwd) {
	std::vector<std::vector<std::string>> parsed;
	parsed.reserve(patterns.size());
	for (const std::string& p : patterns) {
		auto w = words(p);
		if (!w.empty()) parsed.push_back(std::move(w));
	}
	for (std::string_view segment : segments(command)) {
		segment = trim(segment);
		if (segment.empty()) continue;
		std::vector<std::string> args = words(segment);
		const size_t skip = skip_prefix(args);
		if (skip >= args.size()) continue;
		args.erase(args.begin(), args.begin() + static_cast<std::ptrdiff_t>(skip));
		if ((args[0] == "cd" || args[0] == "pushd") && args.size() >= 2) {
			cwd = absolute_path(args[1]) ? args[1] : join_path(cwd, args[1]);
			continue;
		}
		for (const auto& p : parsed) {
			if (matches(p, args)) return std::string(segment);
		}
		// docker build, docker buildx build, docker compose build, docker compose up --build
		if (run::docker_command_kind(segment) == run::DockerCommand::Build) return std::string(segment);
	}
	return {};
}

std::string strip_ansi(std::string_view text) {
	std::string out;
	out.reserve(text.size());
	for (size_t i = 0; i < text.size(); ++i) {
		const char c = text[i];
		if (c == '\x1b') {
			if (i + 1 < text.size() && text[i + 1] == '[') {
				i += 2;
				while (i < text.size() && !(text[i] >= '@' && text[i] <= '~')) ++i;
				continue;
			}
			if (i + 1 < text.size() && text[i + 1] == ']') { // OSC ... BEL / ST
				i += 2;
				while (i < text.size() && text[i] != '\a' && !(text[i] == '\x1b' && i + 1 < text.size() && text[i + 1] == '\\')) ++i;
				if (i < text.size() && text[i] == '\x1b') ++i;
				continue;
			}
			++i;
			continue;
		}
		if (c == '\r') {
			if (i + 1 < text.size() && text[i + 1] == '\n') continue;
			out += '\n';
			continue;
		}
		out += c;
	}
	return out;
}

int exit_code_of(std::string_view result) {
	result = trim(result);
	constexpr std::string_view kExit = "Exit code ";
	if (!result.starts_with(kExit)) return -1;
	result.remove_prefix(kExit.size());
	size_t n = 0;
	while (n < result.size() && std::isdigit(static_cast<unsigned char>(result[n]))) ++n;
	int code = -1;
	if (n == 0 || !parse_int(result.substr(0, n), code)) return -1;
	return code;
}

Build::State judge(std::string_view output, bool is_error, int exit_code) {
	if (exit_code > 0 || is_error) return Build::State::Failed;
	// the tools' own verdicts (a command that ended with "|| true" or "; echo done")
	for (std::string_view failed : { "BUILD FAILURE", "BUILD FAILED", "\nFAIL\t", "\nFAIL ", "--- FAIL:", "[ERROR] Failed to execute goal",
			 "FAILURE: Build failed", "compilation failed", "error: could not compile", "failed to solve:" }) {
		if (output.find(failed) != std::string_view::npos) return Build::State::Failed;
	}
	if (output.starts_with("FAIL\t") || output.starts_with("FAIL ")) return Build::State::Failed;
	return Build::State::Passed;
}

std::vector<BuildError> parse_build_errors(std::string_view output, size_t max) {
	std::vector<BuildError> out;
	auto add = [&](BuildError e) {
		if (out.size() >= max) return;
		// the same place twice (maven repeats its errors in the summary): once
		for (const BuildError& o : out) {
			if (o.path == e.path && o.line == e.line && o.column == e.column && o.message == e.message) return;
		}
		out.push_back(std::move(e));
	};
	size_t start = 0;
	while (start < output.size() && out.size() < max) {
		size_t end = output.find('\n', start);
		if (end == std::string_view::npos) end = output.size();
		std::string_view line = output.substr(start, end - start);
		start = end + 1;
		while (!line.empty() && line.back() == '\r') line.remove_suffix(1);
		std::string_view body = trim(line);
		if (body.empty()) continue;

		// go test: "--- FAIL: TestParse (0.01s)"
		if (starts_with_word(body, "--- FAIL: ")) {
			std::string_view name = body.substr(10);
			if (const size_t sp = name.find(' '); sp != std::string_view::npos) name = name.substr(0, sp);
			add({ "", 0, 0, std::string(name) + " failed", false });
			continue;
		}
		// JUnit / surefire: "Tests run: 12, Failures: 1, Errors: 0, Skipped: 0"
		if (const size_t tr = body.find("Tests run: "); tr != std::string_view::npos && body.find("Failures: ") != std::string_view::npos) {
			int failures = 0, errors = 0;
			auto number_after = [&](std::string_view key, int& value) {
				const size_t at = body.find(key);
				if (at == std::string_view::npos) return;
				size_t n = at + key.size(), e = n;
				while (e < body.size() && std::isdigit(static_cast<unsigned char>(body[e]))) ++e;
				parse_int(body.substr(n, e - n), value);
			};
			number_after("Failures: ", failures);
			number_after("Errors: ", errors);
			// the per-class lines name the class: "Tests run: 3, Failures: 1, ... in com.x.FooTest"
			if ((failures > 0 || errors > 0) && body.find(" in ") != std::string_view::npos) {
				add({ "", 0, 0, std::string(trim(body.substr(tr))), false });
			}
			continue;
		}

		bool warning = false;
		std::string_view rest = body;
		// prefixes: maven "[ERROR] " / "[WARNING] ", gradle / kotlin "e: " / "w: "
		if (starts_with_word(rest, "[ERROR] ")) rest.remove_prefix(8);
		else if (starts_with_word(rest, "[WARNING] ")) {
			rest.remove_prefix(10);
			warning = true;
		} else if (starts_with_word(rest, "e: ")) rest.remove_prefix(3);
		else if (starts_with_word(rest, "w: ")) {
			rest.remove_prefix(3);
			warning = true;
		}
		if (starts_with_word(rest, "at ") || starts_with_word(rest, "# ")) continue; // stack frames, go package headers
		if (starts_with_word(rest, "file://")) {
			rest.remove_prefix(7);
			// file:///C:/x -> C:/x, file:///home/x -> /home/x
			if (rest.size() >= 3 && rest[0] == '/' && std::isalpha(static_cast<unsigned char>(rest[1])) && rest[2] == ':') rest.remove_prefix(1);
		}
		const size_t path_end = source_path_end(rest);
		if (path_end == std::string_view::npos) continue;
		std::string_view path = rest.substr(0, path_end);
		// a path has no spaces before a drive or a '/': "something failed at x.go:3:" is no path
		if (path.find(": ") != std::string_view::npos) continue;
		std::string_view tail = rest.substr(path_end + 1); // after the ':'
		BuildError e;
		e.path = std::string(path);
		e.warning = warning;
		if (starts_with_word(tail, "[")) {
			// maven: "[12,5] msg" or "[12] msg"
			const size_t close = tail.find(']');
			if (close == std::string_view::npos) continue;
			std::string_view nums = tail.substr(1, close - 1);
			const size_t comma = nums.find(',');
			if (!parse_int(nums.substr(0, comma), e.line)) continue;
			if (comma != std::string_view::npos) parse_int(nums.substr(comma + 1), e.column);
			e.message = std::string(trim(tail.substr(close + 1)));
		} else if (starts_with_word(trim(tail), "(")) {
			// old kotlin: ": (12, 5): msg"
			std::string_view t = trim(tail);
			const size_t close = t.find(')');
			if (close == std::string_view::npos) continue;
			std::string_view nums = t.substr(1, close - 1);
			const size_t comma = nums.find(',');
			if (!parse_int(nums.substr(0, comma), e.line)) continue;
			if (comma != std::string_view::npos) parse_int(nums.substr(comma + 1), e.column);
			std::string_view msg = t.substr(close + 1);
			if (!msg.empty() && msg.front() == ':') msg.remove_prefix(1);
			e.message = std::string(trim(msg));
		} else {
			// go / javac / gradle: "12:5: msg", "12: msg", "12:5 msg", "12: error: msg"
			size_t n = 0;
			while (n < tail.size() && std::isdigit(static_cast<unsigned char>(tail[n]))) ++n;
			if (n == 0 || !parse_int(tail.substr(0, n), e.line)) continue;
			tail.remove_prefix(n);
			if (!tail.empty() && tail.front() == ':') {
				tail.remove_prefix(1);
				size_t m = 0;
				while (m < tail.size() && std::isdigit(static_cast<unsigned char>(tail[m]))) ++m;
				if (m > 0) {
					parse_int(tail.substr(0, m), e.column);
					tail.remove_prefix(m);
					if (!tail.empty() && tail.front() == ':') tail.remove_prefix(1);
				}
			}
			std::string_view msg = trim(tail);
			if (starts_with_word(msg, "error: ")) msg.remove_prefix(7);
			else if (starts_with_word(msg, "warning: ")) {
				msg.remove_prefix(9);
				e.warning = true;
			}
			e.message = std::string(msg);
		}
		if (e.line <= 0) continue;
		add(std::move(e));
	}
	// errors first, then warnings (each in their order)
	std::stable_partition(out.begin(), out.end(), [](const BuildError& e) { return !e.warning; });
	return out;
}

std::string resolve_build_path(const std::string& path, const std::string& cwd) {
	std::string p = path;
	for (char& c : p) {
		if (c == '\\') c = '/';
	}
	if (absolute_path(p)) return p;
	std::string base = cwd;
	for (char& c : base) {
		if (c == '\\') c = '/';
	}
	return join_path(base, p);
}

std::string short_command(std::string_view command, size_t max) {
	std::string one;
	one.reserve(command.size());
	bool was_space = false;
	for (char c : command) {
		const bool s = space(c);
		if (s && was_space) continue;
		one += s ? ' ' : c;
		was_space = s;
	}
	std::string_view t = trim(one);
	if (t.size() <= max || max < 8) return std::string(t);
	const size_t head = (max - 1) * 2 / 3, tail = max - 1 - head;
	auto cut_utf8 = [&](size_t at) {
		while (at > 0 && at < t.size() && (static_cast<unsigned char>(t[at]) & 0xC0) == 0x80) --at;
		return at;
	};
	const size_t h = cut_utf8(head);
	size_t from = t.size() - tail;
	while (from < t.size() && (static_cast<unsigned char>(t[from]) & 0xC0) == 0x80) ++from;
	return std::string(t.substr(0, h)) + "\xE2\x80\xA6" + std::string(t.substr(from));
}

// ---------------------------------------------------------------------------
//  BuildLog
// ---------------------------------------------------------------------------

void BuildLog::set_patterns(std::vector<std::string> patterns) { pattern_store() = patterns.empty() ? default_build_patterns() : std::move(patterns); }

const std::vector<std::string>& BuildLog::patterns() { return pattern_store(); }

Build* BuildLog::find(std::string_view tool_use_id) {
	for (Build& b : builds_) {
		if (b.tool_use_id == tool_use_id) return &b;
	}
	return nullptr;
}

size_t BuildLog::running() const {
	return static_cast<size_t>(std::count_if(builds_.begin(), builds_.end(), [](const Build& b) { return b.state == Build::State::Running; }));
}

bool BuildLog::apply(const Json& line, const std::string& session_cwd) {
	const Json& parent = line["parent_tool_use_id"];
	return apply_line(line, parent.is_string() ? parent.as_string() : std::string(), session_cwd);
}

bool BuildLog::apply_sub(const Json& line, const std::string& parent, const std::string& session_cwd) {
	return apply_line(line, parent, session_cwd);
}

bool BuildLog::apply_line(const Json& line, const std::string& parent, const std::string& session_cwd) {
	const std::string& type = line["type"].as_string();
	if (type == "assistant") {
		bool changed = false;
		// a transcript's line from before now (a saved or resumed session's history): what it started
		// is not started again (no watch, no surfaced containers); a live line has no timestamp
		const double stamped = ci::iso_seconds(line["timestamp"].as_string());
		const bool history = stamped > 0.0 && static_cast<double>(std::time(nullptr)) - stamped > 120.0;
		const double started_at = history ? 0.0 : Activity::now();
		for (const Json& item : line["message"]["content"].items()) {
			if (item["type"].as_string() != "tool_use" || item["name"].as_string() != "Bash") continue;
			const std::string& id = item["id"].as_string();
			if (id.empty() || find(id)) continue;
			const Json& input = item["input"];
			const std::string& command = input["command"].as_string();
			// docker compose up / docker run / docker start: the containers it starts
			if (const run::DockerLaunch l = run::docker_launch(command, session_cwd); l.kind != run::DockerCommand::None &&
				std::none_of(launches_.begin(), launches_.end(), [&](const ContainerLaunch& x) { return x.tool_use_id == id; })) {
				launches_.push_back({ id, parent, command, l.cwd, started_at });
				if (launches_.size() > 50) launches_.erase(launches_.begin());
				changed = true;
			}
			// git push / glab ci run / gh workflow run: the pipeline it starts is watched; glab ci status,
			// gh run watch, a wait on "the pipeline": linked to it (its card in the chat)
			const bool starts = ci::trigger_of(command, session_cwd).kind != ci::Trigger::Kind::None;
			if ((starts || ci::link_of(command, input["description"].as_string(), session_cwd).found) &&
				std::none_of(triggers_.begin(), triggers_.end(), [&](const PipelineTrigger& x) { return x.tool_use_id == id; })) {
				triggers_.push_back({ id, parent, command, session_cwd, started_at, input["description"].as_string(), starts });
				if (triggers_.size() > 50) triggers_.erase(triggers_.begin());
				changed = true;
			}
			std::string cwd = session_cwd;
			std::string label = match_build(command, patterns(), cwd);
			if (label.empty()) continue;
			Build b;
			b.tool_use_id = id;
			b.parent = parent;
			b.command = command;
			b.label = std::move(label);
			b.cwd = std::move(cwd);
			b.description = input["description"].as_string();
			b.background = input["run_in_background"].as_bool();
			b.started = Activity::now();
			builds_.push_back(std::move(b));
			if (builds_.size() > kMaxBuilds) {
				// the oldest ended one goes (a running one stays)
				const auto old = std::find_if(builds_.begin(), builds_.end(), [](const Build& x) { return x.state != Build::State::Running; });
				builds_.erase(old != builds_.end() ? old : builds_.begin());
			}
			changed = true;
		}
		if (changed) ++revision_;
		return changed;
	}
	if (type == "user") {
		const Json& content = line["message"]["content"];
		if (!content.is_array()) return false;
		bool changed = false;
		for (const Json& item : content.items()) {
			if (item["type"].as_string() != "tool_result") continue;
			Build* b = find(item["tool_use_id"].as_string());
			if (!b || b->state != Build::State::Running) continue;
			const std::string text = strip_ansi(text_of(item["content"]));
			const bool is_error = item["is_error"].as_bool();
			if (b->background) {
				// "Command running in background with ID: x. Output is being written to: <file>"
				if (const size_t at = text.find("Output is being written to: "); at != std::string::npos) {
					std::string file(trim(std::string_view(text).substr(at + 28)));
					if (const size_t nl = file.find('\n'); nl != std::string::npos) file.resize(nl);
					while (!file.empty() && (file.back() == '.' || file.back() == ' ')) file.pop_back();
					b->output_file = std::move(file);
				}
				if (is_error) {
					b->state = Build::State::Failed;
					b->ended = Activity::now();
					b->output = text;
				}
				changed = true;
				continue;
			}
			b->exit_code = exit_code_of(text);
			b->output = text;
			keep_end(b->output);
			b->state = judge(b->output, is_error, b->exit_code);
			if (text.find("was interrupted") != std::string::npos || text.find("[Request interrupted") != std::string::npos) b->state = Build::State::Stopped;
			b->ended = Activity::now();
			changed = true;
		}
		if (changed) ++revision_;
		return changed;
	}
	return false;
}

bool BuildLog::sync(const Activity& activity) {
	bool changed = false;
	for (Build& b : builds_) {
		if (!b.background || b.state != Build::State::Running) continue;
		for (const SideTask& t : activity.tasks()) {
			if (t.tool_use_id != b.tool_use_id) continue;
			if (b.output_file.empty() && !t.output_file.empty()) {
				b.output_file = t.output_file;
				changed = true;
			}
			if (t.state == SideTask::State::Running) break;
			b.ended = t.ended > 0.0 ? t.ended : Activity::now();
			if (t.state == SideTask::State::Failed) b.state = Build::State::Failed;
			else if (t.state == SideTask::State::Stopped || t.state == SideTask::State::Unknown) b.state = Build::State::Stopped;
			else b.state = judge(b.output, false, -1);
			changed = true;
			break;
		}
	}
	if (changed) ++revision_;
	return changed;
}

void BuildLog::settle() {
	bool changed = false;
	for (Build& b : builds_) {
		if (b.state != Build::State::Running) continue;
		b.state = Build::State::Stopped;
		changed = true;
	}
	if (changed) ++revision_;
}

void BuildLog::turn_ended() {
	bool changed = false;
	for (Build& b : builds_) {
		if (b.state != Build::State::Running || b.background || !b.parent.empty()) continue;
		b.state = Build::State::Stopped;
		if (b.ended == 0.0) b.ended = b.started;
		changed = true;
	}
	if (changed) ++revision_;
}

bool BuildLog::set_output(const std::string& tool_use_id, std::string output, bool final) {
	Build* b = find(tool_use_id);
	if (!b) return false;
	output = strip_ansi(output);
	keep_end(output);
	if (output == b->output && !final) return false;
	b->output = std::move(output);
	// a background build that ended: its verdict from what it printed
	if (final && b->state == Build::State::Passed) b->state = judge(b->output, false, -1);
	++revision_;
	return true;
}

} // namespace ed::session
