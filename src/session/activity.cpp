#include "session/activity.hpp"

#include "session/agent_protocol.hpp"
#include "session/text_fit.hpp"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <format>

namespace ed::session {

namespace {

double steady_now() {
	using namespace std::chrono;
	return duration<double>(steady_clock::now().time_since_epoch()).count();
}

Activity::Clock g_clock = &steady_now;

// one line, at most `max` bytes (never inside a character)
std::string short_line(std::string_view text, size_t max) {
	std::string out;
	for (char c : text) {
		if (c == '\n' || c == '\r') break;
		out += c == '\t' ? ' ' : c;
	}
	if (out.size() > max) {
		size_t cut = max;
		while (cut > 0 && (static_cast<unsigned char>(out[cut]) & 0xC0) == 0x80) --cut;
		out.resize(cut);
		out += "\xE2\x80\xA6";
	}
	return out;
}

// at most `max` bytes, newlines kept (never inside a character)
std::string short_line_keep(std::string_view text, size_t max) {
	std::string out(text);
	if (out.size() > max) {
		size_t cut = max;
		while (cut > 0 && (static_cast<unsigned char>(out[cut]) & 0xC0) == 0x80) --cut;
		out.resize(cut);
		out += "\xE2\x80\xA6";
	}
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

// the word after `key` in `text` ("agentId: a1b2c3" -> "a1b2c3")
std::string word_after(std::string_view text, std::string_view key) {
	const size_t at = text.find(key);
	if (at == std::string_view::npos) return {};
	size_t i = at + key.size();
	while (i < text.size() && (text[i] == ' ' || text[i] == ':')) ++i;
	size_t end = i;
	while (end < text.size() && (std::isalnum(static_cast<unsigned char>(text[end])) || text[end] == '-' || text[end] == '_')) ++end;
	return std::string(text.substr(i, end - i));
}

bool is_agent_tool(std::string_view name) { return name == "Agent" || name == "Task"; }

SideTask::State state_of(std::string_view status) {
	if (status == "completed" || status == "done" || status == "success") return SideTask::State::Done;
	if (status == "failed" || status == "error") return SideTask::State::Failed;
	if (status == "stopped" || status == "killed" || status == "cancelled") return SideTask::State::Stopped;
	// "paused" and statuses this editor does not know yet: not over (the end comes as its own event)
	return SideTask::State::Running;
}

std::string humanize_tokens(int64_t n) {
	if (n >= 1000000) return std::format("{:.1f}M", static_cast<double>(n) / 1e6);
	if (n >= 1000) return std::format("{:.1f}k", static_cast<double>(n) / 1e3);
	return std::to_string(n);
}

// a step as Claude Code tells it ("Running cd C:/Users/me/dev; grep -rl X ...", "Searching
// C:/Users/me/dev/repo/src/...") made short: a shell line as its program and main argument,
// absolute paths as their last two components
bool looks_like_shell(std::string_view command) {
	return command.starts_with("cd ") || command.find("&&") != std::string_view::npos || command.find(';') != std::string_view::npos ||
		command.find(" | ") != std::string_view::npos;
}

std::string compact_step_line(std::string_view text) {
	std::string out(text);
	if (out.starts_with("Running ") && looks_like_shell(std::string_view(out).substr(8))) out = "Running " + command_label(std::string_view(out).substr(8));
	return compact_paths(out);
}

// "Editing src/x.cpp", "Running npm test", "Searching TODO"
std::string step_of(std::string_view tool, std::string_view arg) {
	const std::string a = short_line(tool == "Bash" && looks_like_shell(arg) ? command_label(arg) : compact_paths(arg), 70);
	// "Starting an agent: x"; without its argument (not streamed yet) no dangling colon
	auto with = [&](std::string_view verb) {
		if (!a.empty()) return std::format("{} {}", verb, a);
		std::string v(verb);
		if (!v.empty() && v.back() == ':') v.pop_back();
		return v;
	};
	if (tool == "Edit" || tool == "MultiEdit" || tool == "NotebookEdit") return with("Editing");
	if (tool == "Write") return with("Writing");
	if (tool == "Read") return with("Reading");
	if (tool == "Bash") return with("Running");
	if (tool == "Grep" || tool == "Glob") return with("Searching");
	if (tool == "WebFetch") return with("Fetching");
	if (tool == "WebSearch") return with("Searching the web:");
	if (tool == "TodoWrite") return "Updating the plan";
	if (is_agent_tool(tool)) return with("Starting an agent:");
	// a skill (session/agent_protocol: kSkillTool): its name, while Claude Code loads it
	if (tool == "Skill") return a.empty() ? std::string("Loading a skill\xE2\x80\xA6") : std::format("Loading skill {}\xE2\x80\xA6", a);
	if (tool.starts_with("mcp__")) {
		const size_t at = tool.rfind("__");
		return with(std::format("Using {}", tool.substr(at + 2)));
	}
	return a.empty() ? std::format("Running {}", tool) : std::format("{}: {}", tool, a);
}

// a tool's argument: the description of an agent, the command of Bash
std::string arg_of(std::string_view tool, const Json& input) {
	if (is_agent_tool(tool)) return input["description"].as_string();
	// a command: what Claude says it does ("Run the unit tests"), not the shell line
	if (tool == "Bash" && !input["description"].as_string().empty()) return input["description"].as_string();
	return tool_argument(tool, input);
}

bool is_plan_tool(std::string_view name) { return name == "TodoWrite" || name == "TaskCreate" || name == "TaskUpdate"; }

PlanItem::Status plan_status(std::string_view status) {
	if (status == "in_progress") return PlanItem::Status::InProgress;
	if (status == "completed") return PlanItem::Status::Completed;
	return PlanItem::Status::Pending;
}

// "Task #12 created successfully: ..." -> "12"
std::string created_id(std::string_view text) {
	const size_t at = text.find("Task #");
	if (at == std::string_view::npos) return {};
	size_t i = at + 6, end = i;
	while (end < text.size() && std::isdigit(static_cast<unsigned char>(text[end]))) ++end;
	return std::string(text.substr(i, end - i));
}

// the file a tool call works on ("" none) and whether it changes it
std::string file_of(std::string_view tool, const Json& input, bool& edit) {
	edit = tool == "Edit" || tool == "MultiEdit" || tool == "Write" || tool == "NotebookEdit";
	for (const char* key : { "file_path", "notebook_path" }) {
		if (input[key].is_string() && !input[key].as_string().empty()) return input[key].as_string();
	}
	edit = false;
	return {};
}

std::string trimmed(std::string_view text) {
	const size_t a = text.find_first_not_of(" \t\r\n");
	if (a == std::string_view::npos) return {};
	return std::string(text.substr(a, text.find_last_not_of(" \t\r\n") - a + 1));
}

// an agent's final report, its first lines (the harness's trailing metadata left out)
std::string report_of(std::string_view text) {
	const std::string clean = clean_agent_report(text);
	std::string out;
	int lines = 0;
	size_t at = 0;
	while (at < clean.size() && lines < 6) {
		size_t nl = clean.find('\n', at);
		if (nl == std::string::npos) nl = clean.size();
		const std::string line = trimmed(std::string_view(clean).substr(at, nl - at));
		at = nl + 1;
		if (line.empty()) continue;
		if (!out.empty()) out += '\n';
		out += line;
		++lines;
	}
	return short_line_keep(out, 600);
}

} // namespace

std::string compact_step(std::string_view text) { return compact_step_line(text); }

void Activity::set_clock(Clock clock) { g_clock = clock ? clock : &steady_now; }
double Activity::now() { return g_clock(); }

void Activity::set_phase(Phase phase, std::string tool, std::string arg) {
	if (phase == phase_ && tool == tool_ && arg == tool_arg_) return;
	phase_ = phase;
	tool_ = std::move(tool);
	tool_arg_ = std::move(arg);
	since_ = now();
	if (phase != Phase::Idle && turn_since_ == 0.0) turn_since_ = since_;
	if (phase == Phase::Idle) turn_since_ = 0.0;
}

void Activity::begin_turn() {
	turn_since_ = 0.0;
	set_phase(Phase::Working);
}

void Activity::permission_answered() {
	if (phase_ == Phase::Permission) set_phase(Phase::Tool, tool_, tool_arg_);
}

void Activity::settle() {
	phase_ = Phase::Idle;
	tool_.clear();
	tool_arg_.clear();
	turn_since_ = 0.0;
	bool any = false;
	for (SideTask& t : tasks_) {
		if (t.state == SideTask::State::Running) {
			t.state = SideTask::State::Unknown;
			t.doing.clear();
			any = true;
		}
	}
	if (any) changed_tasks();
}

size_t Activity::running() const {
	return static_cast<size_t>(std::count_if(tasks_.begin(), tasks_.end(), [](const SideTask& t) { return t.state == SideTask::State::Running; }));
}

size_t Activity::running_agents() const {
	return static_cast<size_t>(std::count_if(tasks_.begin(), tasks_.end(),
		[](const SideTask& t) { return t.state == SideTask::State::Running && t.kind == SideTask::Kind::Agent; }));
}

SideTask* Activity::find(std::string_view tool_use_id, std::string_view task_id) {
	for (SideTask& t : tasks_) {
		if (!tool_use_id.empty() && t.tool_use_id == tool_use_id) return &t;
	}
	for (SideTask& t : tasks_) {
		if (!task_id.empty() && (t.task_id == task_id || t.agent_id == task_id)) return &t;
	}
	return nullptr;
}

// an entry made from a task event before its Agent call was known: folded into the call's entry
SideTask* Activity::merge_into(SideTask& keep, std::string_view id) {
	const SideTask* keep_ptr = &keep;
	const size_t keep_index = static_cast<size_t>(keep_ptr - tasks_.data());
	for (auto it = tasks_.begin(); it != tasks_.end(); ++it) {
		if (&*it == keep_ptr || (it->task_id != id && it->agent_id != id)) continue;
		// only an orphan made from task events (no call of its own) is folded in: an entry of a real
		// call is another task, never erased (the running agent vanished from the list otherwise)
		if (!it->tool_use_id.empty()) continue;
		if (keep.task_id.empty()) keep.task_id = it->task_id;
		if (keep.doing.empty()) {
			keep.doing = it->doing;
			keep.doing_since = it->doing_since;
		}
		if (keep.agent_type.empty()) keep.agent_type = it->agent_type;
		if (keep.tokens < 0) keep.tokens = it->tokens;
		if (keep.tool_uses < 0) keep.tool_uses = it->tool_uses;
		if (it->state != SideTask::State::Running && keep.state == SideTask::State::Running) {
			keep.state = it->state;
			keep.ended = it->ended;
			keep.summary = it->summary;
		}
		const size_t erased = static_cast<size_t>(&*it - tasks_.data());
		tasks_.erase(it);
		changed_tasks();
		return &tasks_[erased < keep_index ? keep_index - 1 : keep_index]; // the vector moved
	}
	return &keep;
}

SideTask& Activity::find_or_add(std::string_view tool_use_id, std::string_view task_id) {
	if (SideTask* t = find(tool_use_id, task_id)) return *t;
	SideTask& t = tasks_.emplace_back();
	t.tool_use_id = tool_use_id;
	t.task_id = task_id;
	t.started = now();
	t.kind = SideTask::Kind::Other;
	changed_tasks();
	return t;
}

bool Activity::apply(const Json& line) {
	const std::string& type = line["type"].as_string();
	// a subagent's own messages: its step, never the main agent's
	if (const Json& parent = line["parent_tool_use_id"]; parent.is_string() && !parent.as_string().empty() &&
		(type == "assistant" || type == "user" || type == "stream_event")) {
		apply_sub(parent.as_string(), line);
		return true;
	}
	if (type == "system") return apply_system(line);
	if (type == "stream_event") {
		const Json& event = line["event"];
		const std::string& et = event["type"].as_string();
		if (et == "content_block_start") {
			const Json& cb = event["content_block"];
			const std::string& kind = cb["type"].as_string();
			if (phase_ == Phase::Permission) return false;
			if (kind == "thinking" || kind == "redacted_thinking") set_phase(Phase::Thinking);
			else if (kind == "text") set_phase(Phase::Writing);
			else if (kind == "tool_use") {
				tool_id_ = cb["id"].as_string();
				set_phase(Phase::Tool, cb["name"].as_string());
			}
			return true;
		}
		if (et == "message_start" && phase_ == Phase::Idle) {
			set_phase(Phase::Working);
			return true;
		}
		return false;
	}
	if (type == "assistant") {
		bool changed = false;
		for (const Json& item : line["message"]["content"].items()) {
			if (item["type"].as_string() != "tool_use") continue;
			const std::string& name = item["name"].as_string();
			const Json& input = item["input"];
			const std::string& id = item["id"].as_string();
			if (phase_ != Phase::Permission) {
				tool_id_ = id;
				set_phase(Phase::Tool, name, arg_of(name, input));
			}
			if (is_plan_tool(name)) {
				apply_plan_call(name, input, id);
			} else if (is_agent_tool(name)) {
				SideTask& t = find_or_add(id, {});
				t.kind = SideTask::Kind::Agent;
				t.description = input["description"].as_string();
				t.agent_type = input["subagent_type"].as_string();
				t.background = input["run_in_background"].as_bool();
				changed_tasks();
			} else if (name == "Bash" && input["run_in_background"].as_bool()) {
				SideTask& t = find_or_add(id, {});
				t.kind = SideTask::Kind::Bash;
				t.background = true;
				t.command = input["command"].as_string();
				t.description = input["description"].as_string();
				changed_tasks();
			}
			changed = true;
		}
		return changed;
	}
	if (type == "user") {
		const Json& content = line["message"]["content"];
		if (content.is_string()) {
			if (content.as_string().find("<task-notification") != std::string::npos) apply_note(content.as_string());
			return true;
		}
		for (const Json& item : content.items()) {
			const std::string& kind = item["type"].as_string();
			if (kind == "text") {
				const std::string& text = item["text"].as_string();
				if (text.find("<task-notification") != std::string::npos) apply_note(text);
				continue;
			}
			if (kind != "tool_result") continue;
			const std::string& id = item["tool_use_id"].as_string();
			if (id == tool_id_ && phase_ != Phase::Permission) set_phase(Phase::Working);
			if (apply_plan_result(id, text_of(item["content"]))) continue;
			SideTask* t = find(id, {});
			if (!t) continue;
			const std::string text = text_of(item["content"]);
			const bool failed = item["is_error"].as_bool();
			if (t->kind == SideTask::Kind::Bash) {
				apply_bash_result(*t, text, failed);
			} else if (text.find("Async agent launched") != std::string::npos || text.find("agentId") != std::string::npos) {
				// launched in the background: it ends with a notification
				t->background = t->background || text.find("Async agent launched") != std::string::npos;
				if (std::string agent = word_after(text, "agentId"); !agent.empty()) {
					t->agent_id = agent;
					t = merge_into(*t, agent);
				}
				if (!t->background) {
					t->state = failed ? SideTask::State::Failed : SideTask::State::Done;
					t->ended = now();
					t->doing.clear();
				}
			} else {
				// a foreground agent returned its answer
				t->state = failed ? SideTask::State::Failed : SideTask::State::Done;
				t->ended = now();
				t->doing.clear();
				if (t->summary.empty()) t->summary = short_line(text, 140);
				if (t->report.empty()) t->report = report_of(text);
			}
			changed_tasks();
		}
		return true;
	}
	if (type == "control_request") {
		const Json& request = line["request"];
		if (request["subtype"].as_string() != "can_use_tool") return false;
		// a subagent / background agent asks: its own line says it waits (the main step goes on)
		if (const std::string& agent = request["agent_id"].as_string(); !agent.empty()) {
			if (SideTask* t = find({}, agent)) {
				t->doing = "Waiting for your permission: " + step_of(request["tool_name"].as_string(), arg_of(request["tool_name"].as_string(), request["input"]));
				changed_tasks();
				return true;
			}
		}
		set_phase(Phase::Permission, request["tool_name"].as_string(), arg_of(request["tool_name"].as_string(), request["input"]));
		return true;
	}
	if (type == "result") {
		const double cost = line["total_cost_usd"].as_number();
		const double seconds = line["duration_ms"].as_number() / 1000.0;
		const Json& usage = line["usage"];
		const auto tokens = static_cast<int64_t>(usage["input_tokens"].as_number() + usage["cache_read_input_tokens"].as_number() +
			usage["cache_creation_input_tokens"].as_number() + usage["output_tokens"].as_number());
		last_turn_ = std::format("last turn {}", elapsed(seconds));
		if (tokens > 0) last_turn_ += std::format(" \xC2\xB7 {} tokens", humanize_tokens(tokens));
		if (cost > 0.0) last_turn_ += std::format(" \xC2\xB7 ${:.2f}", cost);
		// the turn is over: what ran in its foreground ended with it (background work goes on)
		bool ended = false;
		for (SideTask& t : tasks_) {
			if (t.state != SideTask::State::Running || t.background) continue;
			t.state = SideTask::State::Done;
			t.ended = now();
			t.doing.clear();
			ended = true;
		}
		if (ended) changed_tasks();
		set_phase(Phase::Idle);
		return true;
	}
	return false;
}

void Activity::add_step(SideTask& t, std::string label, std::string file, bool edit) {
	if (label.empty()) return;
	if (!t.steps.empty() && t.steps.back().label == label && t.steps.back().file == file) return;
	if (edit && !file.empty() && std::find(t.files.begin(), t.files.end(), file) == t.files.end()) t.files.push_back(file);
	if (t.steps.size() >= SideTask::kMaxSteps) t.steps.erase(t.steps.begin());
	t.steps.push_back({ std::move(label), std::move(file), edit, now() });
}

// "Command running in background with ID: b1x2y3. Output is being written to: <file>"
void Activity::apply_bash_result(SideTask& t, const std::string& text, bool failed) {
	if (std::string bg = word_after(text, "with ID"); !bg.empty()) t.task_id = bg;
	// where its output goes (the Background drawer follows it)
	if (const size_t at = text.find("Output is being written to:"); at != std::string::npos && t.output_file.empty()) {
		std::string file = text.substr(at + 27);
		const size_t from = file.find_first_not_of(' ');
		file = from == std::string::npos ? std::string() : file.substr(from, file.find_first_of("\r\n", from) - from);
		while (!file.empty() && (file.back() == '.' || file.back() == ' ')) file.pop_back();
		t.output_file = file;
	}
	if (failed) {
		t.state = SideTask::State::Failed;
		t.ended = now();
	}
}

void Activity::apply_sub(const std::string& parent, const Json& line) {
	// only an agent this session started: a line whose parent is unknown (an agent of an agent, a
	// late line) must not make a task of its own, which nothing would ever end
	SideTask* found = find(parent, {});
	if (!found) return;
	if (found->kind == SideTask::Kind::Other) found->kind = SideTask::Kind::Agent;
	const std::string& type = line["type"].as_string();
	// the results of the background shells it started (they may come after it ended)
	if (type == "user") {
		for (const Json& item : line["message"]["content"].items()) {
			if (item["type"].as_string() != "tool_result") continue;
			SideTask* shell = find(item["tool_use_id"].as_string(), {});
			if (!shell || shell->kind != SideTask::Kind::Bash || shell->parent.empty()) continue;
			apply_bash_result(*shell, text_of(item["content"]), item["is_error"].as_bool());
			changed_tasks();
		}
	}
	if (found->state != SideTask::State::Running) return; // a late line of a finished agent
	std::string doing = found->doing;
	// the background shells it starts: nested under it (added once its own entry is updated)
	struct Shell {
		std::string id, command, description;
	};
	std::vector<Shell> shells;
	bool changed = false;
	if (type == "stream_event") {
		const Json& event = line["event"];
		if (event["type"].as_string() == "content_block_start") {
			const Json& cb = event["content_block"];
			const std::string& kind = cb["type"].as_string();
			if (kind == "thinking" || kind == "redacted_thinking") doing = "Thinking";
			else if (kind == "text") doing = "Writing";
			else if (kind == "tool_use") doing = step_of(cb["name"].as_string(), "");
		}
	} else if (type == "assistant") {
		for (const Json& item : line["message"]["content"].items()) {
			const std::string& kind = item["type"].as_string();
			if (kind == "tool_use") {
				const std::string& name = item["name"].as_string();
				const Json& input = item["input"];
				doing = step_of(name, arg_of(name, input));
				bool edit = false;
				std::string file = file_of(name, input, edit);
				add_step(*found, doing, std::move(file), edit);
				changed = true;
				if (name == "Bash" && input["run_in_background"].as_bool())
					shells.push_back({ item["id"].as_string(), input["command"].as_string(), input["description"].as_string() });
			} else if (kind == "thinking") {
				doing = "Thinking";
			} else if (kind == "text") {
				if (std::string text = trimmed(item["text"].as_string()); !text.empty()) {
					found->last_text = short_line_keep(text, 600);
					changed = true;
				}
				if (doing.empty()) doing = "Writing";
			}
		}
	} else if (type == "user" && doing.empty()) {
		doing = "Working"; // a tool's result: its last step stays its line until the next one
	}
	if (doing != found->doing) {
		found->doing = std::move(doing);
		found->doing_since = now();
		changed = true;
	}
	const std::string owner = found->tool_use_id.empty() ? found->task_id : found->tool_use_id;
	for (const Shell& sh : shells) {
		if (sh.id.empty()) continue;
		SideTask& t = find_or_add(sh.id, {}); // may move the vector: `found` is not used after this
		t.kind = SideTask::Kind::Bash;
		t.background = true;
		t.command = sh.command;
		t.description = sh.description;
		t.parent = owner;
	}
	if (changed || !shells.empty()) changed_tasks();
}

// Claude Code's level signal: every background task alive now (replace semantics). A task
// missing from it has ended, whatever bookend was missed; one in it runs.
bool Activity::apply_live_set(const Json& live) {
	if (!live.is_array()) return false;
	std::vector<const SideTask*> alive;
	for (const Json& item : live.items()) {
		if (!item["parent_task_id"].as_string().empty()) continue; // a subagent's own task: under it, not here
		const std::string& id = item["task_id"].as_string();
		if (id.empty()) continue;
		SideTask* t = find({}, id);
		if (!t) {
			// its Agent / Bash call, by the description, before the call's result named it
			const std::string& description = item["description"].as_string();
			for (auto it = tasks_.rbegin(); it != tasks_.rend() && !t; ++it) {
				if (it->task_id.empty() && it->agent_id.empty() && !description.empty() && it->description == description) t = &*it;
			}
			if (t) t->task_id = id;
		}
		if (!t) {
			t = &find_or_add({}, id);
			t->description = item["description"].as_string();
		}
		const std::string& type = item["task_type"].as_string();
		if (type == "local_agent" || type == "remote_agent") t->kind = SideTask::Kind::Agent;
		else if (type == "local_bash") t->kind = SideTask::Kind::Bash;
		if (t->agent_type.empty()) t->agent_type = item["subagent_type"].as_string();
		if (t->kind == SideTask::Kind::Agent && t->agent_id.empty()) t->agent_id = id;
		t->background = true;
		if (t->state != SideTask::State::Running) {
			t->state = SideTask::State::Running;
			t->ended = 0.0;
		}
		alive.push_back(t);
	}
	for (SideTask& t : tasks_) {
		// every running task but the main turn's current foreground call: the set is the truth
		if (t.state != SideTask::State::Running || (!t.background && !t.tool_use_id.empty() && t.tool_use_id == tool_id_)) continue;
		if (std::find(alive.begin(), alive.end(), &t) != alive.end()) continue;
		if (!t.parent.empty()) continue; // one of an agent's own: the set lists only the top level
		if (t.background && t.task_id.empty() && t.agent_id.empty()) continue; // launched, not in the set yet
		t.state = SideTask::State::Done;
		t.ended = now();
		t.doing.clear();
	}
	changed_tasks();
	return true;
}

// cloud_session_status / cloud_session_delta: their shape is not documented; read tolerantly (the
// session under "session" / "cloud_session" or at the top: its id, title / name / description,
// status / state, and what changed as a summary / message / delta text)
bool Activity::apply_cloud(const Json& line) {
	const Json* s = &line;
	for (const char* key : { "cloud_session", "session" }) {
		if (line[key].is_object()) s = &line[key];
	}
	auto first = [&](std::initializer_list<const char*> keys) {
		for (const char* k : keys) {
			if ((*s)[k].is_string() && !(*s)[k].as_string().empty()) return (*s)[k].as_string();
			if (line[k].is_string() && !line[k].as_string().empty()) return line[k].as_string();
		}
		return std::string();
	};
	const std::string id = first({ "cloud_session_id", "id", "session_id", "remote_session_id" });
	if (id.empty()) return false;
	auto it = std::find_if(cloud_.begin(), cloud_.end(), [&](const CloudSession& c) { return c.id == id; });
	if (it == cloud_.end()) {
		cloud_.push_back({ id, {}, {}, {}, now(), now() });
		it = cloud_.end() - 1;
	}
	if (std::string t = first({ "title", "name", "description" }); !t.empty()) it->title = t;
	if (std::string st = first({ "status", "state" }); !st.empty()) it->status = st;
	if (std::string d = first({ "summary", "message", "delta", "text" }); !d.empty()) it->detail = d;
	it->updated = now();
	return true;
}

bool Activity::apply_system(const Json& line) {
	const std::string& subtype = line["subtype"].as_string();
	if (subtype == "background_tasks_changed") return apply_live_set(line["tasks"]);
	if (subtype.starts_with("cloud_session")) return apply_cloud(line);
	if (!subtype.starts_with("task_")) return false;
	const std::string& tool_use_id = line["tool_use_id"].as_string();
	const std::string& task_id = line["task_id"].as_string();
	if (subtype == "task_started") {
		// a command in the foreground is the current step (the bar's line), not side work
		if (line["task_type"].as_string() == "local_bash" && !line["is_backgrounded"].as_bool() && !find(tool_use_id, task_id)) return true;
		// without the tool call's id, the Agent / Bash call it came from is the running one with
		// the same description and no task id yet: one entry, not two
		if (!find(tool_use_id, task_id)) {
			const std::string& description = line["description"].as_string();
			for (auto it = tasks_.rbegin(); it != tasks_.rend(); ++it) {
				if (it->state == SideTask::State::Running && it->task_id.empty() && it->agent_id.empty() && !description.empty() &&
					it->description == description) {
					it->task_id = task_id;
					break;
				}
			}
		}
		SideTask& t = find_or_add(tool_use_id, task_id);
		if (t.task_id.empty()) t.task_id = task_id;
		const std::string& task_type = line["task_type"].as_string();
		if (task_type == "local_agent" || task_type == "remote_agent") t.kind = SideTask::Kind::Agent;
		else if (task_type == "local_bash") t.kind = SideTask::Kind::Bash;
		if (t.description.empty()) t.description = line["description"].as_string();
		if (t.agent_type.empty()) t.agent_type = line["subagent_type"].as_string();
		if (line["is_backgrounded"].is_bool()) t.background = line["is_backgrounded"].as_bool();
		if (t.kind == SideTask::Kind::Agent && t.agent_id.empty()) t.agent_id = task_id;
		// a shell (or an agent) one of its agents started: under that agent
		if (t.parent.empty()) t.parent = line["parent_tool_use_id"].as_string();
		t.state = SideTask::State::Running;
		changed_tasks();
		return true;
	}
	SideTask* found = find(tool_use_id, task_id);
	if (subtype == "task_progress") {
		SideTask& t = found ? *found : find_or_add(tool_use_id, task_id);
		if (t.task_id.empty()) t.task_id = task_id;
		if (t.description.empty()) t.description = line["description"].as_string();
		const Json& usage = line["usage"];
		if (usage["total_tokens"].is_number()) t.tokens = static_cast<int64_t>(usage["total_tokens"].as_number());
		if (usage["tool_uses"].is_number()) t.tool_uses = static_cast<int64_t>(usage["tool_uses"].as_number());
		if (usage["duration_ms"].is_number()) t.duration_ms = static_cast<int64_t>(usage["duration_ms"].as_number());
		std::string doing = line["summary"].as_string();
		// Claude Code puts the current step in the progress line's description ("Running Sleep 25 seconds")
		if (doing.empty() && line["description"].as_string() != t.description) doing = line["description"].as_string();
		if (doing.empty() && !line["last_tool_name"].as_string().empty()) doing = step_of(line["last_tool_name"].as_string(), "");
		if (!doing.empty() && doing != t.doing) {
			t.doing = short_line(compact_step_line(doing), 120);
			t.doing_since = now();
			if (t.kind == SideTask::Kind::Agent) add_step(t, t.doing, {}, false);
		}
		if (t.parent.empty()) t.parent = line["parent_tool_use_id"].as_string();
		changed_tasks();
		return true;
	}
	if (subtype == "task_updated") {
		if (!found) return false;
		const Json& patch = line["patch"];
		if (patch["status"].is_string()) {
			const SideTask::State s = state_of(patch["status"].as_string());
			if (s != found->state) {
				found->state = s;
				if (s != SideTask::State::Running) {
					found->ended = now();
					found->doing.clear();
				}
			}
		}
		if (patch["is_backgrounded"].is_bool()) found->background = patch["is_backgrounded"].as_bool();
		if (patch["description"].is_string()) found->description = patch["description"].as_string();
		changed_tasks();
		return true;
	}
	if (subtype == "task_notification") {
		SideTask& t = found ? *found : find_or_add(tool_use_id, task_id);
		if (t.task_id.empty()) t.task_id = task_id;
		t.state = state_of(line["status"].as_string());
		t.ended = now();
		t.doing.clear();
		if (!line["summary"].as_string().empty()) t.summary = short_line(line["summary"].as_string(), 160);
		if (!line["output_file"].as_string().empty()) t.output_file = line["output_file"].as_string();
		if (line["result"].is_string() && t.report.empty()) t.report = report_of(line["result"].as_string());
		const Json& usage = line["usage"];
		if (usage["total_tokens"].is_number()) t.tokens = static_cast<int64_t>(usage["total_tokens"].as_number());
		if (usage["tool_uses"].is_number()) t.tool_uses = static_cast<int64_t>(usage["tool_uses"].as_number());
		if (usage["duration_ms"].is_number()) t.duration_ms = static_cast<int64_t>(usage["duration_ms"].as_number());
		changed_tasks();
		return true;
	}
	return false;
}

void Activity::apply_note(std::string_view text) {
	for (const UserPiece& piece : split_task_notifications(text)) {
		if (!piece.note) continue;
		const TaskNote& n = piece.task;
		SideTask& t = find_or_add(n.tool_use_id, n.task_id);
		if (t.task_id.empty()) t.task_id = n.task_id;
		t.state = state_of(n.status.empty() ? std::string_view("completed") : std::string_view(n.status));
		if (t.ended == 0.0) t.ended = now();
		t.doing.clear();
		if (!n.summary.empty()) t.summary = short_line(n.summary, 160);
		if (t.description.empty()) t.description = short_line(n.summary, 80);
		if (!n.output_file.empty()) t.output_file = n.output_file;
		if (!n.result.empty() && t.report.empty()) t.report = report_of(n.result);
		if (n.tokens >= 0) t.tokens = n.tokens;
		if (n.tool_uses >= 0) t.tool_uses = n.tool_uses;
		if (n.duration_ms >= 0) t.duration_ms = n.duration_ms;
		changed_tasks();
	}
}

PlanItem* Activity::plan_item(std::string_view id) {
	if (id.empty()) return nullptr;
	for (PlanItem& item : plan_) {
		if (item.id == id) return &item;
	}
	return nullptr;
}

void Activity::set_status(PlanItem& item, PlanItem::Status status) {
	if (item.status == status && item.since > 0.0) return;
	item.status = status;
	item.since = now();
}

bool Activity::apply_plan_call(std::string_view name, const Json& input, std::string_view tool_use_id) {
	if (name == "TodoWrite") {
		// the whole list each time: an item keeps its "since" when its words and status stay
		std::vector<PlanItem> next;
		size_t index = 0;
		for (const Json& todo : input["todos"].items()) {
			PlanItem item;
			item.id = std::to_string(++index);
			item.subject = todo["content"].as_string();
			item.active_form = todo["activeForm"].as_string();
			item.status = plan_status(todo["status"].as_string());
			for (const PlanItem& old : plan_) {
				if (old.subject == item.subject && old.status == item.status) item.since = old.since;
			}
			if (item.since == 0.0) item.since = now();
			next.push_back(std::move(item));
		}
		plan_ = std::move(next);
		++plan_revision_;
		return true;
	}
	if (name == "TaskCreate") {
		// its id comes with the result ("Task #4 created successfully: ...")
		for (const PlanItem& item : plan_) {
			if (item.pending_use == tool_use_id) return false; // the same call again (stream, then message)
		}
		PlanItem item;
		item.pending_use = tool_use_id;
		item.subject = input["subject"].as_string();
		item.active_form = input["activeForm"].as_string();
		item.since = now();
		plan_.push_back(std::move(item));
		++plan_revision_;
		return true;
	}
	if (name == "TaskUpdate") {
		const Json& id_value = input["taskId"];
		const std::string id = id_value.is_number() ? std::to_string(static_cast<int64_t>(id_value.as_number())) : id_value.as_string();
		PlanItem* item = plan_item(id);
		const std::string& status = input["status"].as_string();
		if (!item) {
			// created before what we read (a resumed session): known from now on
			if (id.empty() || status == "deleted") return false;
			PlanItem added;
			added.id = id;
			added.subject = std::format("Task #{}", id);
			plan_.push_back(std::move(added));
			item = &plan_.back();
		}
		if (status == "deleted") {
			std::erase_if(plan_, [&](const PlanItem& p) { return p.id == id; });
			++plan_revision_;
			return true;
		}
		if (!status.empty()) set_status(*item, plan_status(status));
		if (const std::string& subject = input["subject"].as_string(); !subject.empty()) item->subject = subject;
		if (const std::string& form = input["activeForm"].as_string(); !form.empty()) item->active_form = form;
		++plan_revision_;
		return true;
	}
	return false;
}

bool Activity::apply_plan_result(std::string_view tool_use_id, std::string_view text) {
	for (PlanItem& item : plan_) {
		if (item.pending_use.empty() || item.pending_use != tool_use_id) continue;
		item.pending_use.clear();
		item.id = created_id(text);
		if (item.id.empty()) std::erase_if(plan_, [&](const PlanItem& p) { return &p == &item; }); // it failed
		++plan_revision_;
		return true;
	}
	return false;
}

size_t Activity::plan_done() const {
	return static_cast<size_t>(std::count_if(plan_.begin(), plan_.end(), [](const PlanItem& p) { return p.status == PlanItem::Status::Completed; }));
}

const PlanItem* Activity::plan_current() const {
	for (const PlanItem& p : plan_) {
		if (p.status == PlanItem::Status::InProgress) return &p;
	}
	for (const PlanItem& p : plan_) {
		if (p.status == PlanItem::Status::Pending) return &p;
	}
	return nullptr;
}

std::string Activity::plan_line() const {
	if (plan_.empty()) return {};
	const size_t done = plan_done();
	if (done == plan_.size()) return std::format("{}/{} done", done, plan_.size());
	std::string line = std::format("{}/{}", done, plan_.size());
	if (const PlanItem* p = plan_current()) {
		const std::string& words = p->status == PlanItem::Status::InProgress && !p->active_form.empty() ? p->active_form : p->subject;
		line += " \xC2\xB7 " + short_line(words, 60);
		if (p->status == PlanItem::Status::Pending) line += " (next)";
	}
	return line;
}

std::string Activity::elapsed(double seconds) {
	const auto s = static_cast<int64_t>(std::max(0.0, seconds));
	if (s < 60) return std::format("{}s", s);
	if (s < 3600) return std::format("{}m {:02}s", s / 60, s % 60);
	return std::format("{}h {:02}m", s / 3600, (s % 3600) / 60);
}

std::string Activity::label(double at) const {
	const double t = at - since_;
	const std::string time = t >= 1.0 ? std::format(" \xC2\xB7 {}", elapsed(t)) : std::string();
	switch (phase_) {
	case Phase::Thinking: return "Thinking\xE2\x80\xA6" + (t >= 1.0 ? " " + elapsed(t) : std::string());
	case Phase::Writing: return "Writing the reply\xE2\x80\xA6";
	case Phase::Working: return "Working\xE2\x80\xA6" + (t >= 1.0 ? " " + elapsed(t) : std::string());
	case Phase::Tool: return step_of(tool_, tool_arg_) + time;
	case Phase::Permission:
		if (tool_ == kAskTool) return "The agent is asking you" + time;
		return tool_.empty() ? std::string("Waiting for your permission") : std::format("Waiting for your permission: {}", step_of(tool_, tool_arg_));
	case Phase::Idle: break;
	}
	const size_t n = running();
	if (n == 0) return {};
	// the turn is over, side work runs: say which, for how long, and what it does now
	const SideTask* latest = nullptr;
	for (const SideTask& t : tasks_) {
		if (t.state == SideTask::State::Running && (!latest || t.doing_since > latest->doing_since)) latest = &t;
	}
	auto name_of = [](const SideTask& t) {
		if (t.kind == SideTask::Kind::Bash) return std::format("command {}", short_line(t.description.empty() ? t.command : t.description, 50));
		const std::string who = t.agent_type.empty() || t.agent_type == "general-purpose" ? std::string("bot") : t.agent_type;
		return t.description.empty() ? who : std::format("{} ({})", who, short_line(t.description, 50));
	};
	std::string out;
	if (n == 1) {
		out = "Waiting for " + name_of(*latest);
		if (latest->started > 0.0 && at - latest->started >= 1.0) out += " \xC2\xB7 " + elapsed(at - latest->started);
	} else {
		const size_t agents = running_agents();
		out = agents == n ? std::format("Waiting: {} background bots", n) : std::format("Waiting: {} background tasks", n);
		out += " \xC2\xB7 " + name_of(*latest);
	}
	if (!latest->doing.empty()) out += " \xE2\x80\x94 " + latest->doing;
	return out;
}

std::string Activity::summary() const {
	std::string state = state_summary();
	const size_t done = plan_done();
	if (!plan_.empty() && done < plan_.size()) {
		// "working · 3/7 · Reviewing M4"
		const std::string line = plan_line();
		state = state.empty() ? line : state + " \xC2\xB7 " + line;
	}
	return state;
}

std::string Activity::state_summary() const {
	if (phase_ == Phase::Permission) return "needs you";
	const size_t agents = running_agents(), n = running();
	auto side = [&] {
		if (agents > 0) return std::format("{} bot{}", agents, agents == 1 ? "" : "s");
		return std::format("{} task{}", n, n == 1 ? "" : "s");
	};
	if (phase_ != Phase::Idle) return n > 0 ? "working \xC2\xB7 " + side() : std::string("working");
	if (n > 0) return side() + " running";
	return {};
}

std::string Activity::describe(const SideTask& task, double at) {
	std::string out;
	switch (task.state) {
	case SideTask::State::Running: {
		out = task.doing.empty() ? std::string("running") : task.doing;
		const double since = task.started > 0.0 ? at - task.started : -1.0;
		if (since >= 1.0) out += " \xC2\xB7 " + elapsed(since);
		break;
	}
	case SideTask::State::Done: out = "done"; break;
	case SideTask::State::Failed: out = "failed"; break;
	case SideTask::State::Stopped: out = "stopped"; break;
	case SideTask::State::Unknown: out = "no end recorded"; break;
	}
	if (task.state != SideTask::State::Running) {
		if (task.duration_ms >= 0) out += " \xC2\xB7 " + elapsed(static_cast<double>(task.duration_ms) / 1000.0);
		else if (task.ended > 0.0 && task.started > 0.0 && task.ended > task.started + 1.0) out += " \xC2\xB7 " + elapsed(task.ended - task.started);
	}
	if (task.tokens > 0) out += std::format(" \xC2\xB7 {} tokens", humanize_tokens(task.tokens));
	if (task.tool_uses > 0) out += std::format(" \xC2\xB7 {} tool{}", task.tool_uses, task.tool_uses == 1 ? "" : "s");
	return out;
}

} // namespace ed::session
