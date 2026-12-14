#include "board/board_model.hpp"

#include "ci/ci_model.hpp"
#include "session/agent_protocol.hpp"
#include "session/builds.hpp"
#include "session/session_model.hpp"
#include "session/usage_limit.hpp"
#include "core/files.hpp"
#include "engine/engine.hpp"

#include <algorithm>
#include <cctype>
#include <ctime>
#include <filesystem>
#include <format>
#include <fstream>
#include <functional>
#include <optional>
#include <regex>

namespace ed::board {

namespace fs = std::filesystem;

namespace {

constexpr size_t npos = static_cast<size_t>(-1);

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

std::string trim(std::string_view s) {
	while (!s.empty() && std::isspace(static_cast<unsigned char>(s.front()))) s.remove_prefix(1);
	while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back()))) s.remove_suffix(1);
	return std::string(s);
}

// cut at a UTF-8 boundary, "…" after
std::string cut(std::string_view s, size_t max) {
	if (s.size() <= max) return std::string(s);
	size_t n = max;
	while (n > 0 && (static_cast<unsigned char>(s[n]) & 0xC0) == 0x80) --n;
	return std::string(s.substr(0, n)) + "\xE2\x80\xA6";
}

// the first non-empty line, shortened
std::string first_line(std::string_view s, size_t max = 140) {
	size_t at = 0;
	while (at < s.size()) {
		const size_t nl = s.find('\n', at);
		const std::string line = trim(s.substr(at, nl == std::string_view::npos ? std::string_view::npos : nl - at));
		if (!line.empty()) return cut(line, max);
		if (nl == std::string_view::npos) break;
		at = nl + 1;
	}
	return {};
}

std::string lower(std::string_view s) {
	std::string out(s);
	for (char& c : out) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
	return out;
}

bool has_git(std::string_view command, std::string_view sub) {
	// "git commit", "git -C dir commit", "git -c x=y commit"
	size_t at = 0;
	while ((at = command.find("git ", at)) != std::string_view::npos) {
		if (at > 0 && !std::isspace(static_cast<unsigned char>(command[at - 1])) && command[at - 1] != ';' && command[at - 1] != '&' &&
			command[at - 1] != '|' && command[at - 1] != '(') {
			at += 4;
			continue;
		}
		size_t i = at + 4;
		for (int words = 0; words < 4 && i < command.size(); ++words) {
			while (i < command.size() && command[i] == ' ') ++i;
			size_t end = i;
			while (end < command.size() && !std::isspace(static_cast<unsigned char>(command[end])) && command[end] != ';' && command[end] != '&')
				++end;
			const std::string_view word = command.substr(i, end - i);
			if (word == sub) return true;
			if (word == "-C" || word == "-c") {
				// its argument
				i = end;
				while (i < command.size() && command[i] == ' ') ++i;
				while (i < command.size() && !std::isspace(static_cast<unsigned char>(command[i]))) ++i;
				continue;
			}
			if (word.empty() || word.front() != '-') break;
			i = end;
		}
		at += 4;
	}
	return false;
}

std::string word_after(std::string_view text, std::string_view key) {
	const size_t at = text.find(key);
	if (at == std::string_view::npos) return {};
	size_t i = at + key.size();
	while (i < text.size() && (text[i] == ' ' || text[i] == ':')) ++i;
	size_t end = i;
	while (end < text.size() && (std::isalnum(static_cast<unsigned char>(text[end])) || text[end] == '-' || text[end] == '_')) ++end;
	return std::string(text.substr(i, end - i));
}

Outcome outcome_of_status(std::string_view status, bool failed) {
	if (failed) return Outcome::Failed;
	if (status == "failed" || status == "error") return Outcome::Failed;
	if (status == "stopped" || status == "killed" || status == "cancelled" || status == "interrupted") return Outcome::Stopped;
	return Outcome::Done;
}

bool is_agent_tool(std::string_view name) { return name == "Agent" || name == "Task"; }

void tm_of(int64_t t, std::tm& out) {
	const std::time_t tt = static_cast<std::time_t>(t);
#ifdef _WIN32
	localtime_s(&out, &tt);
#else
	localtime_r(&tt, &out);
#endif
}

} // namespace

const char* kind_key(Kind k) {
	switch (k) {
	case Kind::Subagent: return "subagent";
	case Kind::Background: return "background";
	default: return "main";
	}
}

Kind kind_from(std::string_view s) { return s == "subagent" ? Kind::Subagent : s == "background" ? Kind::Background : Kind::Main; }

const char* outcome_key(Outcome o) {
	switch (o) {
	case Outcome::Done: return "done";
	case Outcome::Failed: return "failed";
	case Outcome::Stopped: return "stopped";
	case Outcome::Limit: return "limit";
	default: return "running";
	}
}

Outcome outcome_from(std::string_view s) {
	if (s == "done") return Outcome::Done;
	if (s == "failed") return Outcome::Failed;
	if (s == "stopped") return Outcome::Stopped;
	if (s == "limit") return Outcome::Limit;
	return Outcome::Running;
}

std::string outcome_label(Outcome o) {
	switch (o) {
	case Outcome::Done: return "\xE2\x9C\x93 done";
	case Outcome::Failed: return "\xE2\x9C\x95 failed";
	case Outcome::Stopped: return "\xE2\x96\xA0 stopped";
	case Outcome::Limit: return "\xE2\x8F\xB8 usage limit";
	default: return "\xE2\x97\x8F running";
	}
}

int Task::added() const {
	int n = 0;
	for (const FileChange& f : files) n += f.added;
	return n;
}

int Task::removed() const {
	int n = 0;
	for (const FileChange& f : files) n += f.removed;
	return n;
}

// ---------------------------------------------------------------------------
// what commands printed

bool parse_commit_line(std::string_view output, Commit& out) {
	// "[main 1a2b3c4] subject", "[feat/x (root-commit) 1a2b3c4] subject", "[detached HEAD 1a2b3c4] subject"
	static const std::regex re(R"(^\[([^\]\n]*?) ([0-9a-f]{7,40})\] ([^\n]*))", std::regex::multiline);
	std::cmatch m;
	if (!std::regex_search(output.data(), output.data() + output.size(), m, re)) return false;
	std::string branch = m[1].str();
	if (const size_t root = branch.find(" (root-commit)"); root != std::string::npos) branch.erase(root);
	out.branch = branch;
	out.hash = m[2].str();
	out.subject = trim(m[3].str());
	return true;
}

std::vector<std::string> mr_urls(std::string_view output) {
	static const std::regex re(R"(https?://[^\s'"<>)]+/(?:pull/\d+|-/merge_requests/\d+))");
	std::vector<std::string> out;
	for (std::cregex_iterator it(output.data(), output.data() + output.size(), re), end; it != end; ++it) {
		std::string url = it->str();
		if (std::find(out.begin(), out.end(), url) == out.end()) out.push_back(std::move(url));
	}
	return out;
}

std::string pipeline_url(std::string_view output) {
	static const std::regex re(R"(https?://[^\s'"<>)]+/(?:-/pipelines/\d+|actions/runs/\d+))");
	std::cmatch m;
	if (std::regex_search(output.data(), output.data() + output.size(), m, re)) return m.str();
	return {};
}

bool creates_mr(std::string_view command) {
	return command.find("gh pr create") != std::string_view::npos || command.find("glab mr create") != std::string_view::npos ||
		command.find("glab mr new") != std::string_view::npos;
}

bool is_test_label(std::string_view label) {
	const std::string l = lower(label);
	for (const char* w : { "test", "ctest", "pytest", "jest", "vitest", "spec", "check" }) {
		if (l.find(w) != std::string::npos) return true;
	}
	return false;
}

// ---------------------------------------------------------------------------
// the extractor

Extractor::Extractor(std::string session, std::string transcript, bool with_steps)
	: session_(std::move(session)), transcript_(std::move(transcript)), with_steps_(with_steps) {}

Task* Extractor::by_tool(const std::string& id) {
	if (id.empty()) return nullptr;
	for (Task& t : tasks_) {
		if (t.tool_use_id == id && t.kind != Kind::Main) return &t;
	}
	return nullptr;
}

void Extractor::add_step(size_t task, std::string tool, std::string label, int64_t when) {
	if (!with_steps_ || task >= tasks_.size()) return;
	auto& steps = tasks_[task].steps;
	if (steps.size() >= kMaxSteps) return;
	steps.push_back({ std::move(tool), cut(label, 200), false, when });
}

FileChange& Extractor::file_of(size_t task, const std::string& path) {
	auto& files = tasks_[task].files;
	for (FileChange& f : files) {
		if (f.path == path) return f;
	}
	files.push_back({ path, 0, 0, false });
	return files.back();
}

void Extractor::close_main(size_t index, int64_t when) {
	if (index >= tasks_.size()) return;
	if (when > tasks_[index].end) tasks_[index].end = when;
}

void Extractor::begin_main(const Json& line, std::string text, int64_t when) {
	(void)line;
	if (current_ != npos) close_main(current_, 0);
	Task t;
	t.id = std::format("{}#{}", session_, ++main_count_);
	t.kind = Kind::Main;
	t.session = session_;
	t.transcript = transcript_;
	std::string name, args;
	if (session::parse_command_tags(text, name, args)) text = "/" + name + (args.empty() ? "" : " " + args);
	t.title = first_line(text);
	if (t.title.empty()) t.title = "(empty prompt)";
	t.prompt = cut(trim(text), kMaxPrompt);
	t.cwd = cwd_;
	t.branch = branch_;
	t.start = t.end = when;
	tasks_.push_back(std::move(t));
	interrupted_.push_back(false);
	limited_.push_back(false);
	errored_.push_back(false);
	has_text_.push_back(false);
	open_tools_.emplace_back();
	current_ = tasks_.size() - 1;
}

size_t Extractor::link_sub(const std::string& agent_id, Agent& a) {
	if (a.task != npos) return a.task;
	for (size_t i = 0; i < tasks_.size(); ++i) {
		if (tasks_[i].kind == Kind::Subagent && tasks_[i].agent_id == agent_id) return a.task = i;
	}
	if (!a.first_prompt.empty()) {
		for (size_t i = 0; i < tasks_.size(); ++i) {
			const Task& t = tasks_[i];
			if (t.kind == Kind::Subagent && t.agent_id.empty() && !t.prompt.empty() &&
				(t.prompt == cut(trim(a.first_prompt), kMaxPrompt) || trim(a.first_prompt).starts_with(t.prompt.substr(0, std::min<size_t>(t.prompt.size(), 200))))) {
				tasks_[i].agent_id = agent_id;
				return a.task = i;
			}
		}
	}
	return npos;
}

void Extractor::apply_note(const std::string& text, int64_t when) {
	for (const session::UserPiece& piece : session::split_task_notifications(text)) {
		if (!piece.note) continue;
		const session::TaskNote& n = piece.task;
		Task* t = by_tool(n.tool_use_id);
		if (!t && !n.task_id.empty()) {
			for (Task& x : tasks_) {
				if (x.kind != Kind::Main && x.agent_id == n.task_id) t = &x;
			}
		}
		if (!t) continue;
		t->outcome = outcome_of_status(n.status, false);
		if (when > t->end) t->end = when;
		if (!n.result.empty()) t->summary = cut(n.result, kMaxSummary);
		else if (!n.summary.empty()) t->summary = cut(n.summary, kMaxSummary);
		if (n.tokens > 0 && t->tokens() == 0) t->tokens_out = n.tokens;
		if (n.tool_uses > t->tool_uses) t->tool_uses = static_cast<int>(n.tool_uses);
		if (n.duration_ms > 0 && t->start > 0 && t->end < t->start + n.duration_ms / 1000) t->end = t->start + n.duration_ms / 1000;
	}
}

void Extractor::tool_result(const Json& line, const Json& item, Agent* sub, int64_t when) {
	const std::string& id = item["tool_use_id"].as_string();
	auto& pending = sub ? sub->tools : pending_;
	const auto it = pending.find(id);
	if (it == pending.end()) return;
	const Pending p = it->second;
	pending.erase(it);
	if (p.task >= tasks_.size()) return;
	Task& task = tasks_[p.task];
	if (open_tools_.size() > p.task && open_tools_[p.task] == id) open_tools_[p.task].clear();
	if (when > task.end) task.end = when;
	const std::string text = text_of(item["content"]);
	const bool is_error = item["is_error"].as_bool();
	if (text.find("[Request interrupted by user") != std::string::npos && p.task < interrupted_.size() && !sub) interrupted_[p.task] = true;
	if (is_error && with_steps_) {
		// the step of that call (the last one of the task with its tool: close enough for a summary)
		for (auto s = task.steps.rbegin(); s != task.steps.rend(); ++s) {
			if (s->tool == p.name) {
				s->failed = true;
				break;
			}
		}
	}
	const Json& result = line["toolUseResult"];
	if (session::is_edit_tool(p.name)) {
		if (is_error || !result.is_object()) return;
		std::string path = result["filePath"].as_string();
		if (path.empty()) path = result["notebook_path"].as_string();
		if (path.empty()) return;
		path = files::generic(fs::path(path));
		FileChange& f = file_of(p.task, path);
		if (result["type"].as_string() == "create") f.created = true;
		bool counted = false;
		for (const Json& hunk : result["structuredPatch"].items()) {
			for (const Json& l : hunk["lines"].items()) {
				const std::string& s = l.as_string();
				if (s.starts_with('+')) ++f.added;
				else if (s.starts_with('-')) ++f.removed;
			}
			counted = true;
		}
		if (!counted && result["type"].as_string() == "create") {
			const std::string& content = result["content"].as_string();
			if (!content.empty()) f.added += static_cast<int>(std::count(content.begin(), content.end(), '\n') + (content.back() == '\n' ? 0 : 1));
		}
		return;
	}
	if (p.name == "Bash") {
		const std::string& command = p.command;
		if (p.background) {
			Task* bg = by_tool(id);
			if (!bg) return;
			if (std::string bid = word_after(text, "with ID"); !bid.empty()) bg->agent_id = bid;
			if (is_error) {
				bg->outcome = Outcome::Failed;
				bg->end = when;
			}
			return;
		}
		const int exit = session::exit_code_of(text);
		if (has_git(command, "commit") && !is_error) {
			Commit c;
			if (parse_commit_line(text, c)) {
				if (c.branch.empty()) c.branch = branch_;
				if (std::none_of(task.commits.begin(), task.commits.end(), [&](const Commit& x) { return x.hash == c.hash; })) task.commits.push_back(std::move(c));
			}
		}
		if (has_git(command, "push") && !is_error) {
			for (Commit& c : task.commits) c.pushed = true;
		}
		const std::string cwd = p.cwd.empty() ? cwd_ : p.cwd;
		const bool starts = ci::trigger_of(command, cwd).kind != ci::Trigger::Kind::None;
		if (starts || ci::link_of(command, p.description, cwd).found) {
			Pipeline pl;
			pl.command = session::short_command(command, 80);
			pl.url = pipeline_url(text);
			pl.starts = starts;
			pl.failed = is_error;
			// the same pipeline read again (a watch loop): one entry
			const bool same = !task.pipelines.empty() && task.pipelines.back().command == pl.command && !starts;
			if (!same && task.pipelines.size() < 30) task.pipelines.push_back(std::move(pl));
			else if (same && !pl.url.empty()) task.pipelines.back().url = pl.url;
		}
		if (creates_mr(command) && !is_error) {
			for (std::string& url : mr_urls(text)) {
				if (std::none_of(task.mrs.begin(), task.mrs.end(), [&](const MergeRequest& m) { return m.url == url; })) task.mrs.push_back({ std::move(url) });
			}
		}
		std::string build_cwd = cwd;
		const std::string label = session::match_build(command, session::BuildLog::patterns(), build_cwd);
		if (!label.empty() && task.checks.size() < 60) {
			Check c;
			c.label = session::short_command(label, 80);
			c.test = is_test_label(label);
			c.exit_code = exit;
			const std::string clean = session::strip_ansi(text);
			switch (session::judge(clean, is_error, exit)) {
			case session::Build::State::Passed: c.state = Check::State::Passed; break;
			case session::Build::State::Failed: c.state = Check::State::Failed; break;
			case session::Build::State::Stopped: c.state = Check::State::Stopped; break;
			default: c.state = is_error ? Check::State::Failed : Check::State::Passed; break;
			}
			if (text.find("[Request interrupted") != std::string::npos || text.find("was interrupted") != std::string::npos) c.state = Check::State::Stopped;
			task.checks.push_back(std::move(c));
		}
		return;
	}
	if (is_agent_tool(p.name)) {
		Task* t = by_tool(id);
		if (!t) return;
		if (std::string aid = result["agentId"].as_string(); !aid.empty()) t->agent_id = aid;
		else if (std::string w = word_after(text, "agentId"); !w.empty() && t->agent_id.empty()) t->agent_id = w;
		if (text.find("Async agent launched") != std::string::npos) {
			t->background = true;
			if (is_error) {
				t->outcome = Outcome::Failed;
				t->end = when;
			}
			return;
		}
		t->outcome = outcome_of_status(result["status"].as_string(), is_error);
		if (text.find("[Request interrupted") != std::string::npos) t->outcome = Outcome::Stopped;
		t->end = when;
		const std::string report = session::clean_agent_report(text);
		if (!report.empty()) t->summary = cut(report, kMaxSummary);
		const int64_t total = static_cast<int64_t>(result["totalTokens"].as_number());
		if (total > 0 && t->tokens() == 0) t->tokens_out = total;
		const int uses = result["totalToolUseCount"].as_int();
		if (uses > t->tool_uses) t->tool_uses = uses;
		if (const double ms = result["totalDurationMs"].as_number(); ms > 0 && t->start > 0) t->end = std::max(t->end, t->start + static_cast<int64_t>(ms / 1000.0));
	}
}

void Extractor::apply(const Json& line, std::string_view raw, Agent* sub, const std::string& agent_key) {
	(void)raw;
	const std::string& type = line["type"].as_string();
	if (type != "user" && type != "assistant") return;
	const int64_t when = session::parse_iso_time(line["timestamp"].as_string());
	if (!sub) {
		if (line["isSidechain"].as_bool()) return; // an old transcript's subagent lines (their file says it all)
		if (when > 0) last_ = when;
		if (const std::string& c = line["cwd"].as_string(); !c.empty()) cwd_ = files::generic(fs::path(c));
		if (const std::string& b = line["gitBranch"].as_string(); !b.empty() && b != "HEAD") branch_ = b;
	}
	const Json& message = line["message"];
	const Json& content = message["content"];
	if (type == "user") {
		if (line["isMeta"].as_bool() || line["isCompactSummary"].as_bool()) return;
		std::string text;
		bool any_result = false;
		if (content.is_string()) text = content.as_string();
		else {
			for (const Json& item : content.items()) {
				const std::string& kind = item["type"].as_string();
				if (kind == "text") text += (text.empty() ? "" : "\n") + item["text"].as_string();
				else if (kind == "tool_result") {
					any_result = true;
					tool_result(line, item, sub, when);
				}
			}
		}
		if (sub) {
			if (sub->first_prompt.empty() && !text.empty() && !any_result) {
				sub->first_prompt = text;
				link_sub(agent_key, *sub);
			}
			if (sub->task != npos && when > tasks_[sub->task].end) tasks_[sub->task].end = when;
			return;
		}
		if (text.empty()) {
			if (current_ != npos && when > tasks_[current_].end) tasks_[current_].end = when;
			return;
		}
		if (text.find("<task-notification") != std::string::npos) {
			apply_note(text, when);
			std::string plain;
			for (const session::UserPiece& piece : session::split_task_notifications(text)) {
				if (!piece.note) plain += (plain.empty() ? "" : "\n") + piece.text;
			}
			text = plain;
			if (text.empty()) return;
		}
		const std::string t = trim(text);
		if (t.starts_with("[Request interrupted by user")) {
			if (current_ != npos) {
				interrupted_[current_] = true;
				close_main(current_, when);
			}
			return;
		}
		// the editor's / Claude Code's own lines, not the user's
		if (t.starts_with("<local-command-stdout>") || t.starts_with("<local-command-stderr>") || t.starts_with("<local-command-caveat>") ||
			t.starts_with("Caveat: ") || t.starts_with("<bash-stdout>") || t.starts_with("<system-reminder>"))
			return;
		begin_main(line, t, when);
		return;
	}
	// assistant
	size_t task = npos;
	if (sub) task = link_sub(agent_key, *sub);
	else {
		if (current_ == npos) begin_main(line, "(session without a prompt)", when);
		task = current_;
	}
	if (task == npos) {
		// a subagent the main transcript does not show (yet): a task of its own
		Task t;
		t.id = std::format("{}@agent-{}", session_, agent_key);
		t.kind = Kind::Subagent;
		t.session = session_;
		t.transcript = transcript_;
		t.agent_id = agent_key;
		t.title = sub->first_prompt.empty() ? "Subagent " + agent_key : first_line(sub->first_prompt);
		t.prompt = cut(trim(sub->first_prompt), kMaxPrompt);
		t.cwd = cwd_;
		t.branch = branch_;
		t.start = t.end = when;
		if (!line["cwd"].as_string().empty()) t.cwd = files::generic(fs::path(line["cwd"].as_string()));
		tasks_.push_back(std::move(t));
		interrupted_.push_back(false);
		limited_.push_back(false);
		errored_.push_back(false);
		has_text_.push_back(false);
		open_tools_.emplace_back();
		task = sub->task = tasks_.size() - 1;
	}
	Task& t = tasks_[task];
	if (when > t.end) t.end = when;
	if (t.start == 0) t.start = when;
	// tokens: each message once (Claude Code writes a line per content block, each with the usage so far)
	if (const std::string& mid = message["id"].as_string(); !mid.empty() && message["usage"].is_object()) {
		const Json& u = message["usage"];
		const int64_t in = static_cast<int64_t>(u["input_tokens"].as_number() + u["cache_creation_input_tokens"].as_number());
		const int64_t out = static_cast<int64_t>(u["output_tokens"].as_number());
		auto& seen = (sub ? sub->usage : usage_)[mid];
		if (in > seen.first) {
			t.tokens_in += in - seen.first;
			seen.first = in;
		}
		if (out > seen.second) {
			t.tokens_out += out - seen.second;
			seen.second = out;
		}
	}
	const bool synthetic = message["model"].as_string() == "<synthetic>" || line["isApiErrorMessage"].as_bool() || !line["error"].as_string().empty();
	const std::string said = text_of(content);
	if (synthetic) {
		if (line["error"].as_string() == "rate_limit" || session::is_limit_text(said)) limited_[task] = true;
		else if (!said.starts_with("No response requested")) errored_[task] = true;
		if (sub && t.outcome == Outcome::Running) t.outcome = limited_[task] ? Outcome::Limit : Outcome::Failed;
		return;
	}
	for (const Json& item : content.items()) {
		const std::string& kind = item["type"].as_string();
		if (kind == "text") {
			const std::string text = trim(item["text"].as_string());
			if (text.empty()) continue;
			// a subagent's words are its report only until the main transcript gives the real one
			if (!sub || t.outcome == Outcome::Running) t.summary = cut(text, kMaxSummary);
			has_text_[task] = true;
			continue;
		}
		if (kind != "tool_use") continue;
		const std::string& id = item["id"].as_string();
		const std::string& name = item["name"].as_string();
		const Json& input = item["input"];
		has_text_[task] = false;
		++t.tool_uses;
		open_tools_[task] = id;
		Pending p;
		p.name = name;
		p.task = task;
		p.description = input["description"].as_string();
		if (name == "Bash") {
			p.command = input["command"].as_string();
			p.background = input["run_in_background"].as_bool();
			const std::vector<std::string> dirs = session::bash_dirs(p.command);
			p.cwd = cwd_;
			if (!dirs.empty() && fs::path(dirs.front()).is_absolute()) p.cwd = dirs.front();
		}
		(sub ? sub->tools : pending_)[id] = p;
		add_step(task, name, session::tool_label(name, input, t.cwd), when);
		if (is_agent_tool(name) || (name == "Bash" && p.background)) {
			Task s;
			s.kind = is_agent_tool(name) ? Kind::Subagent : Kind::Background;
			s.id = std::format("{}@{}", session_, id);
			s.session = session_;
			s.transcript = transcript_;
			s.tool_use_id = id;
			s.parent = t.id;
			s.cwd = t.cwd;
			s.branch = branch_;
			s.start = s.end = when;
			if (s.kind == Kind::Subagent) {
				s.agent = input["subagent_type"].as_string();
				if (s.agent.empty()) s.agent = "general-purpose";
				s.title = first_line(input["description"].as_string());
				s.prompt = cut(trim(input["prompt"].as_string()), kMaxPrompt);
				if (s.title.empty()) s.title = first_line(s.prompt);
				s.background = input["run_in_background"].as_bool();
			} else {
				s.agent = t.agent;
				s.title = !p.description.empty() ? first_line(p.description) : session::short_command(p.command, 120);
				s.prompt = cut(p.command, kMaxPrompt);
				s.background = true;
			}
			tasks_.push_back(std::move(s));
			interrupted_.push_back(false);
			limited_.push_back(false);
			errored_.push_back(false);
			has_text_.push_back(false);
			open_tools_.emplace_back();
		}
	}
}

namespace {
std::optional<Json> parse_line(std::string_view raw) {
	// the bulky part of a line (a file read, the content before an edit) is read only when it says something
	if (raw.find("\"structuredPatch\"") != std::string_view::npos || raw.find("\"agentId\"") != std::string_view::npos ||
		raw.find("\"totalTokens\"") != std::string_view::npos || raw.find("\"notebook_path\"") != std::string_view::npos)
		return Json::parse(raw);
	return Json::parse_skipping(raw, { "toolUseResult", "tool_use_result" });
}
} // namespace

void Extractor::main_line(std::string_view raw) {
	if (raw.empty()) return;
	const auto line = parse_line(raw);
	if (!line || !line->is_object()) return;
	apply(*line, raw, nullptr, {});
}

void Extractor::sub_line(const std::string& agent_id, std::string_view raw) {
	if (raw.empty()) return;
	const auto line = parse_line(raw);
	if (!line || !line->is_object()) return;
	apply(*line, raw, &subs_[agent_id], agent_id);
}

std::vector<Task> Extractor::tasks(int64_t now, bool live) const {
	std::vector<Task> out = tasks_;
	// the session's transcript stopped moving a while ago and no process writes it: nothing runs
	const bool quiet = !live && (last_ == 0 || now - last_ > 120);
	for (size_t i = 0; i < out.size(); ++i) {
		Task& t = out[i];
		if (t.kind == Kind::Main) {
			if (limited_[i]) t.outcome = Outcome::Limit;
			else if (interrupted_[i]) t.outcome = Outcome::Stopped;
			else if (i == current_ && !quiet) t.outcome = Outcome::Running;
			else if (errored_[i] && !has_text_[i]) t.outcome = Outcome::Failed;
			else if (has_text_[i]) t.outcome = Outcome::Done;
			else if (i == current_) t.outcome = Outcome::Stopped; // ended in the middle of a step, nobody went on
			else t.outcome = !open_tools_[i].empty() ? Outcome::Stopped : Outcome::Done;
			continue;
		}
		if (t.outcome != Outcome::Running) continue;
		if (limited_[i]) t.outcome = Outcome::Limit;
		else if (quiet) t.outcome = Outcome::Stopped; // its session is over without its end
	}
	return out;
}

std::vector<Task> extract_session(const std::string& path, int64_t now, bool with_steps, bool live) {
	const fs::path main(path);
	Extractor x(main.stem().string(), files::generic(main), with_steps);
	auto read_lines = [](const fs::path& file, const std::function<void(std::string_view)>& fn) {
		std::ifstream in(file, std::ios::binary);
		std::string line;
		while (std::getline(in, line)) fn(line);
	};
	read_lines(main, [&](std::string_view l) { x.main_line(l); });
	std::error_code error;
	const fs::path subs = main.parent_path() / main.stem() / "subagents";
	std::vector<fs::path> files;
	for (fs::directory_iterator it(subs, error), end; !error && it != end; it.increment(error)) {
		if (it->path().extension() == ".jsonl") files.push_back(it->path());
	}
	std::sort(files.begin(), files.end());
	for (const fs::path& f : files) {
		std::string id = f.stem().string();
		if (id.starts_with("agent-")) id = id.substr(6);
		read_lines(f, [&](std::string_view l) { x.sub_line(id, l); });
	}
	return x.tasks(now, live);
}

// ---------------------------------------------------------------------------
// filters, stats

std::string project_of(const Task& t) {
	if (t.cwd.empty()) return {};
	std::string_view s = t.cwd;
	while (s.size() > 1 && s.back() == '/') s.remove_suffix(1);
	const size_t slash = s.rfind('/');
	return std::string(slash == std::string_view::npos ? s : s.substr(slash + 1));
}

bool matches(const Task& t, const Filter& f, std::string_view engine) {
	const int64_t when = t.end ? t.end : t.start;
	if (f.from && when < f.from && t.outcome != Outcome::Running) return false;
	if (f.to && t.start >= f.to) return false;
	if (!f.project.empty() && project_of(t) != f.project) return false;
	if (!f.agent.empty()) {
		if (f.agent == "main") {
			if (t.kind != Kind::Main) return false;
		} else if (t.agent != f.agent) return false;
	}
	if (!f.engine.empty() && f.engine != engine::record_engine(std::string(engine))) return false;
	if (f.outcome == 10) {
		if (t.outcome != Outcome::Failed && t.outcome != Outcome::Stopped && t.outcome != Outcome::Limit) return false;
	} else if (f.outcome >= 0 && static_cast<int>(t.outcome) != f.outcome) return false;
	if (!f.text.empty()) {
		const std::string q = lower(f.text);
		bool hit = lower(t.title).find(q) != std::string::npos || lower(t.summary).find(q) != std::string::npos ||
			lower(t.prompt).find(q) != std::string::npos || lower(t.branch).find(q) != std::string::npos || lower(t.agent).find(q) != std::string::npos;
		for (size_t i = 0; !hit && i < t.files.size(); ++i) hit = lower(t.files[i].path).find(q) != std::string::npos;
		for (size_t i = 0; !hit && i < t.commits.size(); ++i)
			hit = t.commits[i].hash.starts_with(q) || lower(t.commits[i].subject).find(q) != std::string::npos;
		if (!hit) return false;
	}
	return true;
}

Stats stats_of(const std::vector<const Task*>& tasks, int64_t today, int64_t week) {
	Stats s;
	std::map<std::string, size_t> agents;
	for (const Task* t : tasks) {
		if (t->start >= today) ++s.today;
		if (t->start >= week) ++s.week;
		if (t->outcome == Outcome::Done) ++s.done;
		else if (t->outcome != Outcome::Running) ++s.failed;
		s.tokens += t->tokens();
		if (t->cost >= 0.0) {
			s.cost += t->cost;
			++s.with_cost;
		}
		s.added += t->added();
		s.removed += t->removed();
		s.commits += t->commits.size();
		++agents[t->kind == Kind::Main ? std::string() : t->agent];
	}
	s.per_agent.assign(agents.begin(), agents.end());
	std::stable_sort(s.per_agent.begin(), s.per_agent.end(), [](const auto& a, const auto& b) { return a.second > b.second; });
	return s;
}

int64_t local_midnight(int64_t t) {
	std::tm tm{};
	tm_of(t, tm);
	tm.tm_hour = tm.tm_min = tm.tm_sec = 0;
	tm.tm_isdst = -1;
	return static_cast<int64_t>(std::mktime(&tm));
}

int64_t local_week_start(int64_t t) {
	std::tm tm{};
	tm_of(t, tm);
	const int back = (tm.tm_wday + 6) % 7; // Monday first
	tm.tm_mday -= back;
	tm.tm_hour = tm.tm_min = tm.tm_sec = 0;
	tm.tm_isdst = -1;
	return static_cast<int64_t>(std::mktime(&tm));
}

std::string day_label(int64_t day, int64_t today) {
	static const char* kDays[] = { "Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat" };
	static const char* kMonths[] = { "Jan", "Feb", "Mar", "Apr", "May", "Jun", "Jul", "Aug", "Sep", "Oct", "Nov", "Dec" };
	if (day >= today) return "Today";
	// a day ago (DST days are 23 or 25 hours long)
	if (day >= today - 26 * 3600 && local_midnight(today - 3600) == day) return "Yesterday";
	std::tm tm{}, now{};
	tm_of(day + 3600, tm);
	tm_of(today + 3600, now);
	if (tm.tm_year == now.tm_year) return std::format("{} {} {}", kDays[tm.tm_wday], tm.tm_mday, kMonths[tm.tm_mon]);
	return std::format("{} {} {}", tm.tm_mday, kMonths[tm.tm_mon], tm.tm_year + 1900);
}

std::string clock_of(int64_t t) {
	if (t <= 0) return {};
	std::tm tm{};
	tm_of(t, tm);
	return std::format("{:02}:{:02}", tm.tm_hour, tm.tm_min);
}

std::string duration_label(int64_t s) {
	if (s < 0) s = 0;
	if (s < 60) return std::format("{}s", s);
	if (s < 3600) return std::format("{}m", s / 60);
	if (s < 86400) return std::format("{}h {:02}m", s / 3600, (s % 3600) / 60);
	return std::format("{}d {}h", s / 86400, (s % 86400) / 3600);
}

std::string tokens_label(int64_t n) {
	if (n < 1000) return std::to_string(n);
	if (n < 1000000) return std::format("{:.1f}k", static_cast<double>(n) / 1000.0);
	return std::format("{:.2f}M", static_cast<double>(n) / 1000000.0);
}

// ---------------------------------------------------------------------------
// export

std::string task_markdown(const Task& t, std::string_view agent_name) {
	std::string md = std::format("### {} {}\n\n", outcome_label(t.outcome), t.title);
	std::string who = !agent_name.empty() ? std::string(agent_name) : t.kind == Kind::Main ? std::string("main agent") : t.agent;
	md += std::format("- **Agent:** {}{}\n", who, t.kind == Kind::Subagent ? " (subagent)" : t.kind == Kind::Background ? " (background command)" : "");
	if (!t.cwd.empty()) md += std::format("- **Project:** `{}`{}\n", t.cwd, t.branch.empty() ? std::string() : " on `" + t.branch + "`");
	if (t.start) {
		std::tm tm{};
		tm_of(t.start, tm);
		md += std::format("- **When:** {:04}-{:02}-{:02} {} \xE2\x86\x92 {} ({})\n", tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday, clock_of(t.start),
			clock_of(t.end), duration_label(t.duration()));
	}
	if (t.tokens() > 0 || t.cost >= 0.0)
		md += std::format("- **Tokens:** {} in / {} out{}\n", tokens_label(t.tokens_in), tokens_label(t.tokens_out),
			t.cost >= 0.0 ? std::format(" \xC2\xB7 ${:.4f}", t.cost) : std::string());
	if (!t.session.empty()) md += std::format("- **Session:** `{}`\n", t.session);
	if (!t.files.empty()) {
		md += std::format("\n**Files changed** (+{} \xE2\x88\x92{}):\n\n", t.added(), t.removed());
		for (const FileChange& f : t.files) md += std::format("- `{}` +{} \xE2\x88\x92{}{}\n", f.path, f.added, f.removed, f.created ? " (new)" : "");
	}
	if (!t.commits.empty()) {
		md += "\n**Commits:**\n\n";
		for (const Commit& c : t.commits) md += std::format("- `{}` {}{}\n", c.hash, c.subject, c.pushed ? " (pushed)" : "");
	}
	if (!t.checks.empty()) {
		md += "\n**Builds & tests:**\n\n";
		for (const Check& c : t.checks) {
			const char* s = c.state == Check::State::Passed ? "\xE2\x9C\x93" : c.state == Check::State::Failed ? "\xE2\x9C\x95" : c.state == Check::State::Stopped ? "\xE2\x96\xA0" : "\xE2\x80\xA6";
			md += std::format("- {} `{}`\n", s, c.label);
		}
	}
	if (!t.pipelines.empty()) {
		md += "\n**Pipelines:**\n\n";
		for (const Pipeline& p : t.pipelines) md += std::format("- `{}`{}{}\n", p.command, p.url.empty() ? "" : " " + p.url, p.failed ? " (failed)" : "");
	}
	if (!t.mrs.empty()) {
		md += "\n**Merge requests:**\n\n";
		for (const MergeRequest& m : t.mrs) md += "- " + m.url + "\n";
	}
	if (!t.summary.empty()) md += "\n**Summary:**\n\n" + t.summary + "\n";
	return md;
}

namespace {
std::string csv_field(std::string_view s) {
	if (s.find_first_of(",\"\n\r") == std::string_view::npos) return std::string(s);
	std::string out = "\"";
	for (char c : s) {
		if (c == '"') out += '"';
		out += c;
	}
	return out + "\"";
}
std::string iso_local(int64_t t) {
	if (t <= 0) return {};
	std::tm tm{};
	tm_of(t, tm);
	return std::format("{:04}-{:02}-{:02} {:02}:{:02}:{:02}", tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday, tm.tm_hour, tm.tm_min, tm.tm_sec);
}
} // namespace

std::string history_csv(const std::vector<const Task*>& tasks) {
	std::string out = "start,end,duration_s,outcome,kind,agent,title,project,cwd,branch,session,files,added,removed,commits,checks,checks_failed,"
					  "pipelines,merge_requests,tokens_in,tokens_out,cost_usd\n";
	for (const Task* t : tasks) {
		std::string commits, mrs;
		for (const Commit& c : t->commits) commits += (commits.empty() ? "" : " ") + c.hash;
		for (const MergeRequest& m : t->mrs) mrs += (mrs.empty() ? "" : " ") + m.url;
		size_t failed = 0;
		for (const Check& c : t->checks) failed += c.state == Check::State::Failed ? 1 : 0;
		out += std::format("{},{},{},{},{},{},{},{},{},{},{},{},{},{},{},{},{},{},{},{},{},{}\n", iso_local(t->start), iso_local(t->end), t->duration(),
			outcome_key(t->outcome), kind_key(t->kind), csv_field(t->agent), csv_field(t->title), csv_field(project_of(*t)), csv_field(t->cwd),
			csv_field(t->branch), t->session, t->files.size(), t->added(), t->removed(), csv_field(commits), t->checks.size(), failed, t->pipelines.size(),
			csv_field(mrs), t->tokens_in, t->tokens_out, t->cost >= 0.0 ? std::format("{:.4f}", t->cost) : std::string());
	}
	return out;
}

// ---------------------------------------------------------------------------
// persistence

Json task_json(const Task& t) {
	Json files = Json::array(), commits = Json::array(), checks = Json::array(), pipes = Json::array(), mrs = Json::array();
	for (const FileChange& f : t.files) files.push(Json::array({ f.path, f.added, f.removed, f.created }));
	for (const Commit& c : t.commits) commits.push(Json::array({ c.hash, c.subject, c.branch, c.pushed }));
	for (const Check& c : t.checks) checks.push(Json::array({ c.label, c.test, static_cast<int>(c.state), c.exit_code }));
	for (const Pipeline& p : t.pipelines) pipes.push(Json::array({ p.command, p.url, p.starts, p.failed }));
	for (const MergeRequest& m : t.mrs) mrs.push(Json(m.url));
	Json j = Json::object({ { "id", t.id }, { "kind", kind_key(t.kind) }, { "outcome", outcome_key(t.outcome) }, { "title", t.title },
		{ "prompt", t.prompt }, { "agent", t.agent }, { "session", t.session }, { "cwd", t.cwd }, { "branch", t.branch }, { "parent", t.parent },
		{ "tool", t.tool_use_id }, { "agent_id", t.agent_id }, { "summary", t.summary }, { "bg", t.background },
		{ "start", static_cast<double>(t.start) }, { "end", static_cast<double>(t.end) }, { "in", static_cast<double>(t.tokens_in) },
		{ "out", static_cast<double>(t.tokens_out) }, { "uses", t.tool_uses } });
	if (t.cost >= 0.0) j.set("cost", t.cost);
	if (!t.files.empty()) j.set("files", std::move(files));
	if (!t.commits.empty()) j.set("commits", std::move(commits));
	if (!t.checks.empty()) j.set("checks", std::move(checks));
	if (!t.pipelines.empty()) j.set("pipelines", std::move(pipes));
	if (!t.mrs.empty()) j.set("mrs", std::move(mrs));
	return j;
}

bool task_from_json(const Json& j, Task& t) {
	if (!j.is_object() || j["id"].as_string().empty()) return false;
	t.id = j["id"].as_string();
	t.kind = kind_from(j["kind"].as_string());
	t.outcome = outcome_from(j["outcome"].as_string());
	t.title = j["title"].as_string();
	t.prompt = j["prompt"].as_string();
	t.agent = j["agent"].as_string();
	t.session = j["session"].as_string();
	t.cwd = j["cwd"].as_string();
	t.branch = j["branch"].as_string();
	t.parent = j["parent"].as_string();
	t.tool_use_id = j["tool"].as_string();
	t.agent_id = j["agent_id"].as_string();
	t.summary = j["summary"].as_string();
	t.background = j["bg"].as_bool();
	t.start = static_cast<int64_t>(j["start"].as_number());
	t.end = static_cast<int64_t>(j["end"].as_number());
	t.tokens_in = static_cast<int64_t>(j["in"].as_number());
	t.tokens_out = static_cast<int64_t>(j["out"].as_number());
	t.tool_uses = j["uses"].as_int();
	t.cost = j.has("cost") ? j["cost"].as_number() : -1.0;
	for (const Json& f : j["files"].items()) t.files.push_back({ f[size_t{ 0 }].as_string(), f[1].as_int(), f[2].as_int(), f[3].as_bool() });
	for (const Json& c : j["commits"].items()) t.commits.push_back({ c[size_t{ 0 }].as_string(), c[1].as_string(), c[2].as_string(), c[3].as_bool() });
	for (const Json& c : j["checks"].items()) {
		Check k;
		k.label = c[size_t{ 0 }].as_string();
		k.test = c[1].as_bool();
		k.state = static_cast<Check::State>(std::clamp(c[2].as_int(), 0, 3));
		k.exit_code = c[3].as_int(-1);
		t.checks.push_back(std::move(k));
	}
	for (const Json& p : j["pipelines"].items()) t.pipelines.push_back({ p[size_t{ 0 }].as_string(), p[1].as_string(), p[2].as_bool(), p[3].as_bool() });
	for (const Json& m : j["mrs"].items()) t.mrs.push_back({ m.as_string() });
	return true;
}

} // namespace ed::board
