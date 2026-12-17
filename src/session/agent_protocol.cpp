#include "session/agent_protocol.hpp"
#include "core/brand.hpp"

#include <ctime>

#include "session/session_model.hpp"
#include "core/files.hpp"
#include "hub/hub_model.hpp"

#include <algorithm>
#include <cctype>
#include <cstring>
#include <cstdlib>
#include <format>
#include <optional>

namespace ed::session {

namespace {

// one line, at most `max` bytes (never inside a character)
std::string one_line(std::string_view text, size_t max) {
	std::string out;
	out.reserve(std::min(text.size(), max + 4));
	for (char c : text) {
		out += (c == '\n' || c == '\r' || c == '\t') ? ' ' : c;
		if (out.size() >= max) break;
	}
	if (out.size() >= max && text.size() > max) {
		size_t cut = max;
		while (cut > 0 && (static_cast<unsigned char>(out[cut]) & 0xC0) == 0x80) --cut;
		out.resize(cut);
		out += "…";
	}
	return out;
}

// the head of a tool's output: a few lines, a few hundred bytes
std::string preview(std::string_view text) {
	constexpr size_t kMaxBytes = 1200;
	constexpr int kMaxLines = 12;
	size_t end = 0;
	int lines = 0;
	while (end < text.size() && end < kMaxBytes && lines < kMaxLines) {
		if (text[end] == '\n') ++lines;
		++end;
	}
	std::string out(text.substr(0, end));
	while (!out.empty() && (out.back() == '\n' || out.back() == ' ')) out.pop_back();
	if (end < text.size()) out += "\n…";
	return out;
}

// "<tool_use_error>Unknown skill: x</tool_use_error>" -> "Unknown skill: x"
std::string without_error_tags(std::string text) {
	for (const std::string_view tag : { std::string_view("<tool_use_error>"), std::string_view("</tool_use_error>") }) {
		for (size_t at = text.find(tag); at != std::string::npos; at = text.find(tag)) text.erase(at, tag.size());
	}
	return text;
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

// prompts the CLI writes itself (slash commands, caveats, meta): not the user's words
bool hidden_user_text(std::string_view text) {
	return text.starts_with("<command-") || text.starts_with("<local-command") || text.starts_with("Caveat:") ||
		text.starts_with("<system-reminder>");
}

std::string humanize_tokens(int64_t n) {
	if (n >= 1000000) return std::format("{:.1f}M", static_cast<double>(n) / 1e6);
	if (n >= 1000) return std::format("{:.1f}k", static_cast<double>(n) / 1e3);
	return std::to_string(n);
}

} // namespace

std::string handoff_wrap(const std::string& from_engine, const std::string& file, const std::string& prompt) {
	auto attr = [](std::string v) {
		std::string out;
		for (char c : v) out += c == '"' ? std::string("'") : c == '\n' ? std::string(" ") : std::string(1, c);
		return out;
	};
	return std::format("<odin_handoff from=\"{}\" file=\"{}\">\n{}\n</odin_handoff>", attr(from_engine), attr(file), prompt);
}

std::optional<Unwrapped> handoff_unwrap(std::string_view text) {
	static constexpr std::string_view kOpen = "<odin_handoff", kClose = "</odin_handoff>";
	// a carried persona or instructions may come first: the handoff is the message's opening part
	const size_t at = text.find(kOpen);
	if (at == std::string_view::npos || at > 64 * 1024) return std::nullopt;
	const size_t end = text.find(kClose, at);
	if (end == std::string_view::npos) return std::nullopt;
	const std::string_view head = text.substr(at, text.find('>', at) - at);
	auto attr = [&](std::string_view name) {
		const std::string key = std::string(name) + "=\"";
		const size_t p = head.find(key);
		if (p == std::string_view::npos) return std::string();
		const size_t q = head.find('"', p + key.size());
		return std::string(head.substr(p + key.size(), q == std::string_view::npos ? std::string_view::npos : q - p - key.size()));
	};
	Unwrapped u;
	u.from = attr("from");
	u.file = attr("file");
	std::string_view rest = text.substr(end + kClose.size());
	while (!rest.empty() && (rest.front() == '\n' || rest.front() == ' ' || rest.front() == '\r')) rest.remove_prefix(1);
	// <instructions> (the editor's system prompt for an engine without one) is not the user's either
	if (rest.starts_with("<instructions>")) {
		const size_t e = rest.find("</instructions>");
		if (e != std::string_view::npos) {
			rest.remove_prefix(e + std::string_view("</instructions>").size());
			while (!rest.empty() && (rest.front() == '\n' || rest.front() == ' ' || rest.front() == '\r')) rest.remove_prefix(1);
		}
	}
	u.rest = std::string(rest);
	return u;
}


// ---------------------------------------------------------------------------
//  Conversation
// ---------------------------------------------------------------------------

int64_t parse_iso_time(std::string_view t) {
	// YYYY-MM-DDTHH:MM:SS[.fff][Z|+hh:mm]
	if (t.size() < 19 || t[4] != '-' || t[7] != '-' || (t[10] != 'T' && t[10] != ' ') || t[13] != ':' || t[16] != ':') return 0;
	auto num = [&](size_t at, size_t n) {
		int v = 0;
		for (size_t i = at; i < at + n; ++i) {
			if (t[i] < '0' || t[i] > '9') return -1;
			v = v * 10 + (t[i] - '0');
		}
		return v;
	};
	const int y = num(0, 4), mo = num(5, 2), d = num(8, 2), h = num(11, 2), mi = num(14, 2), se = num(17, 2);
	if (y < 1970 || mo < 1 || mo > 12 || d < 1 || d > 31 || h < 0 || h > 23 || mi < 0 || mi > 59 || se < 0 || se > 60) return 0;
	// days since the epoch (civil from Howard Hinnant's algorithm)
	const int yy = y - (mo <= 2 ? 1 : 0);
	const int era = yy / 400;
	const int yoe = yy - era * 400;
	const int doy = (153 * (mo + (mo > 2 ? -3 : 9)) + 2) / 5 + d - 1;
	const int doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
	const int64_t days = static_cast<int64_t>(era) * 146097 + doe - 719468;
	int64_t secs = days * 86400 + h * 3600 + mi * 60 + se;
	// an offset after the seconds (and fraction): +hh:mm / -hh:mm
	size_t i = 19;
	while (i < t.size() && (t[i] == '.' || (t[i] >= '0' && t[i] <= '9'))) ++i;
	if (i + 5 < t.size() + 0 && (t[i] == '+' || t[i] == '-') && t.size() >= i + 6) {
		const int oh = num(i + 1, 2), om = num(i + 4, 2);
		if (oh >= 0 && om >= 0) secs -= (t[i] == '+' ? 1 : -1) * (oh * 3600 + om * 60);
	}
	return secs;
}

std::string chat_time(int64_t when, int64_t now) {
	if (when <= 0) return {};
	const std::time_t a = static_cast<std::time_t>(when), b = static_cast<std::time_t>(now);
	std::tm at{}, today{};
#ifdef _WIN32
	localtime_s(&at, &a);
	localtime_s(&today, &b);
#else
	localtime_r(&a, &at);
	localtime_r(&b, &today);
#endif
	static const char* const kMonths[] = { "Jan", "Feb", "Mar", "Apr", "May", "Jun", "Jul", "Aug", "Sep", "Oct", "Nov", "Dec" };
	if (at.tm_year == today.tm_year && at.tm_yday == today.tm_yday) return std::format("{:02}:{:02}", at.tm_hour, at.tm_min);
	return std::format("{} {} {:02}:{:02}", at.tm_mday, kMonths[at.tm_mon % 12], at.tm_hour, at.tm_min);
}

Block& Conversation::push(Block::Kind kind) {
	Block& b = blocks_.emplace_back();
	b.kind = kind;
	b.when = line_time_ > 0 ? line_time_ : static_cast<int64_t>(std::time(nullptr));
	b.collapsed = kind == Block::Kind::Tool || kind == Block::Kind::Thinking || kind == Block::Kind::Skill;
	return b;
}

void Conversation::clear() {
	blocks_.clear();
	info_ = {};
	last_turn_ = {};
	context_ = {};
	tools_ = ToolPatterns();
	compactions_.clear();
	turn_finished_ = files_touched_ = false;
	edited_.clear();
	touched_dirs_.clear();
	title_.clear();
	prompt_.clear();
	activity_ = Activity();
	builds_ = BuildLog();
	synced_tasks_ = UINT32_MAX;
	stream_message_.clear();
	stream_blocks_.clear();
	stream_tool_input_.clear();
	skill_waiting_.clear();
	slash_name_.clear();
	slash_args_.clear();
}

// "[image: shot.png]" lines the composer used to add under the text
std::string without_image_lines(std::string_view text) {
	std::string out;
	size_t start = 0;
	while (start <= text.size()) {
		size_t end = text.find('\n', start);
		if (end == std::string_view::npos) end = text.size();
		const std::string_view line = text.substr(start, end - start);
		if (!(line.starts_with("[image: ") && line.ends_with("]"))) {
			if (!out.empty()) out += '\n';
			out.append(line);
		}
		if (end == text.size()) break;
		start = end + 1;
	}
	return out;
}

void Conversation::add_user(std::string text, std::vector<BlockImageRef> images) {
	// background tasks Claude Code reports inside a user turn: compact cards, not raw XML
	if (text.find("<task-notification") != std::string::npos) {
		for (UserPiece& piece : split_task_notifications(text)) {
			if (!piece.note) {
				if (piece.text.empty()) continue;
				if (title_.empty()) title_ = one_line(piece.text, 80), prompt_ = piece.text.substr(0, 2000);
				Block& b = push(Block::Kind::User);
				b.text = std::move(piece.text);
				continue;
			}
			const TaskNote& t = piece.task;
			Block& b = push(Block::Kind::Tool);
			b.tool_name = "Task";
			b.tool_arg = !t.summary.empty() ? one_line(t.summary, 140) : !t.task_id.empty() ? t.task_id : std::string("background task");
			b.tool_id = t.tool_use_id.empty() ? "task-" + t.task_id : "task-" + t.tool_use_id;
			b.result = describe_task(t) + (t.output_file.empty() ? std::string() : "\n" + t.output_file);
			b.state = t.status == "completed" || t.status.empty() ? Block::State::Done : Block::State::Failed;
			b.collapsed = true;
			// what the agent reported: a bubble of its own in the conversation
			if (!t.tool_use_id.empty()) add_report(t.tool_use_id, !t.result.empty() ? t.result : t.summary, b.state == Block::State::Failed);
		}
		return;
	}
	if (title_.empty() && !text.empty()) title_ = one_line(text, 80), prompt_ = text.substr(0, 2000);
	note_slash(text);
	Block& b = push(Block::Kind::User);
	b.text = std::move(text);
	b.images = std::move(images);
}

void Conversation::add_notice(std::string text, bool error) {
	Block& b = push(error ? Block::Kind::Error : Block::Kind::Notice);
	b.text = std::move(text);
}

// A teammate's report as a bubble of its own: the agent of the Agent call `tool_use_id`, its
// text (a later, longer one replaces a summary given first), failed or not.
void Conversation::add_report(const std::string& tool_use_id, std::string text, bool failed, const std::string& agent, const std::string& task) {
	add_report(tool_use_id, std::move(text), failed);
	for (Block& b : blocks_) {
		if (b.kind != Block::Kind::Text || b.tool_id != "report-" + tool_use_id) continue;
		if (!agent.empty()) b.agent = agent;
		if (!task.empty()) b.agent_task = task;
		++b.revision;
	}
}

void Conversation::add_report(const std::string& tool_use_id, std::string text, bool failed) {
	while (!text.empty() && std::isspace(static_cast<unsigned char>(text.back()))) text.pop_back();
	while (!text.empty() && std::isspace(static_cast<unsigned char>(text.front()))) text.erase(0, 1);
	if (tool_use_id.empty() || text.empty()) return;
	const std::string id = "report-" + tool_use_id;
	for (Block& b : blocks_) {
		if (b.kind != Block::Kind::Text || b.tool_id != id) continue;
		if (text.size() > b.text.size()) b.text = std::move(text);
		if (failed) b.state = Block::State::Failed;
		++b.revision;
		return;
	}
	std::string agent, task;
	if (const int at = find_tool(tool_use_id); at >= 0) {
		const Block& call = blocks_[static_cast<size_t>(at)];
		if (const auto input = Json::parse(call.input_json); input && input->is_object()) {
			agent = (*input)["subagent_type"].as_string();
			task = (*input)["description"].as_string();
		}
		if (task.empty()) task = call.tool_arg;
	}
	Block& b = push(Block::Kind::Text);
	b.text = std::move(text);
	b.tool_id = id;
	b.agent = agent.empty() ? std::string("agent") : agent;
	b.agent_task = std::move(task);
	b.state = failed ? Block::State::Failed : Block::State::Done;
}

bool Conversation::take_turn_finished() { return std::exchange(turn_finished_, false); }
bool Conversation::take_files_touched() { return std::exchange(files_touched_, false); }

int Conversation::find_tool(std::string_view id) const {
	if (id.empty()) return -1;
	for (size_t i = blocks_.size(); i-- > 0;) {
		if ((blocks_[i].kind == Block::Kind::Tool || blocks_[i].kind == Block::Kind::Skill) && blocks_[i].tool_id == id) return static_cast<int>(i);
	}
	return -1;
}

int Conversation::approval_index(std::string_view request_id) const {
	for (size_t i = blocks_.size(); i-- > 0;) {
		if (blocks_[i].kind == Block::Kind::Approval && blocks_[i].request_id == request_id) return static_cast<int>(i);
	}
	return -1;
}

void Conversation::note_edit(const std::string& name, const Json& input) {
	if (name == "Bash") {
		// where commands ran: a worktree or another repository Claude works in
		for (std::string& dir : bash_dirs(input["command"].as_string())) {
			if (std::find(touched_dirs_.begin(), touched_dirs_.end(), dir) == touched_dirs_.end()) touched_dirs_.push_back(std::move(dir));
		}
		return;
	}
	if (!is_edit_tool(name)) return;
	std::string path = input["file_path"].as_string();
	if (path.empty()) path = input["notebook_path"].as_string();
	if (path.empty()) return;
	for (auto& [p, n] : edited_) {
		if (p == path) {
			++n;
			return;
		}
	}
	edited_.emplace_back(std::move(path), 1);
}

std::string Conversation::argument(std::string_view name, const Json& input) const {
	std::string arg = tool_argument(name, input);
	const std::string& cwd = info_.cwd;
	if (!cwd.empty() && arg.size() > cwd.size() + 1 && arg.starts_with(cwd) && arg[cwd.size()] == '/') arg = arg.substr(cwd.size() + 1);
	return arg;
}

bool Conversation::apply_line(std::string_view text) {
	// the login shell may print before Claude starts: only objects count
	while (!text.empty() && (text.back() == '\r' || text.back() == ' ')) text.remove_suffix(1);
	if (text.empty() || text.front() != '{') return false;
	// the tool's whole result (a file read, the file before an edit) is not shown: a long
	// transcript's bulk, skipped unread (AI CHANGES reads it, session/ai_changes)
	const auto value = Json::parse_skipping(text, { "toolUseResult", "tool_use_result" });
	return value && value->is_object() && apply(*value);
}

bool Conversation::apply(const Json& line) {
	// the time of what this line adds (a transcript says it; a live line is now)
	line_time_ = parse_iso_time(line["timestamp"].as_string());
	struct Reset {
		int64_t& t;
		~Reset() { t = 0; }
	} reset_time{ line_time_ };
	const std::string& type = line["type"].as_string();
	// builds: the main agent's and its subagents' commands (a transcript line names its folder)
	{
		const std::string& line_cwd = line["cwd"].as_string();
		builds_.apply(line, line_cwd.empty() ? info_.cwd : line_cwd);
	}
	// a subagent's own messages (Agent / Task tool): its step in the activity, not the main chat
	if (const Json& parent = line["parent_tool_use_id"]; parent.is_string() && !parent.as_string().empty() &&
		(type == "assistant" || type == "user" || type == "stream_event")) {
		const bool skill = apply_sub_skill(parent.as_string(), line);
		return activity_.apply(line) || skill;
	}
	const bool active = activity_.apply(line);
	if (type == "system") {
		if (line["subtype"].as_string() == "init") {
			info_.session_id = line["session_id"].as_string();
			info_.model = line["model"].as_string();
			info_.permission_mode = line["permissionMode"].as_string();
			info_.cwd = line["cwd"].as_string();
			tools_.set_cwd(info_.cwd);
			hub::note_mcp_init(line); // the MCP servers' status, for the Connectors view
		}
		// the context was compacted (Claude Code's /compact or its automatic one): a notice, counted.
		// stream-json: compact_metadata {trigger, pre_tokens}; a transcript: compactMetadata {trigger, preTokens}
		if (line["subtype"].as_string() == "compact_boundary") {
			const Json& meta = line["compact_metadata"].is_object() ? line["compact_metadata"] : line["compactMetadata"];
			Compaction c;
			c.trigger = meta["trigger"].as_string().empty() ? std::string("auto") : meta["trigger"].as_string();
			c.pre_tokens = static_cast<int64_t>(meta["pre_tokens"].as_number(meta["preTokens"].as_number()));
			++context_.compactions;
			context_.last_pre_tokens = c.pre_tokens;
			context_.last_trigger = c.trigger;
			context_.compacted = true;
			tools_.observe(blocks_); // what was read before it, then forgotten by the context
			tools_.compaction();
			context_.used = 0; // not known again until the next model call
			++context_.revision;
			Block& b = push(Block::Kind::Notice);
			b.text = c.pre_tokens > 0 ? std::format("Context compacted ({}) \xC2\xB7 {} \xE2\x86\x92 summary", c.trigger, short_tokens(c.pre_tokens))
									  : std::format("Context compacted ({})", c.trigger);
			compactions_.push_back(std::move(c));
			return true;
		}
		// an engine's report of the context window (ACP's usage_update: {used, size}), mid-turn
		if (line["subtype"].as_string() == "context_usage") {
			note_context(static_cast<int64_t>(line["used"].as_number()), static_cast<int64_t>(line["size"].as_number()));
			return active;
		}
		// a background agent ended: what it reported (its summary is its final text) in the chat
		if (line["subtype"].as_string() == "task_notification" && !line["tool_use_id"].as_string().empty()) {
			const int at = find_tool(line["tool_use_id"].as_string());
			if (at >= 0 && (blocks_[static_cast<size_t>(at)].tool_name == "Agent" || blocks_[static_cast<size_t>(at)].tool_name == "Task")) {
				const std::string& status = line["status"].as_string();
				add_report(line["tool_use_id"].as_string(), clean_agent_report(line["summary"].as_string()),
					!(status.empty() || status == "completed"));
			}
		}
		sync_side_cards();
		return active; // hooks and the rest: not shown (task_* lines: the activity)
	}
	if (type == "stream_event") apply_stream_event(line["event"]);
	else if (type == "assistant") apply_assistant(line["message"]);
	else if (type == "user") apply_user(line);
	else if (type == "result") apply_result(line);
	else if (type == "control_request") apply_control_request(line);
	else if (type == "control_cancel_request") apply_control_cancel(line);
	else if (type == "attachment") {
		// a transcript: the tools a skill allows, right after its body
		const Json& a = line["attachment"];
		if (a["type"].as_string() != "command_permissions" || blocks_.empty() || blocks_.back().kind != Block::Kind::Skill) return active;
		Block& b = blocks_.back();
		b.skill_tools.clear();
		for (const Json& t : a["allowedTools"].items()) b.skill_tools.push_back(t.as_string());
		++b.revision;
	}
	else if (type == "summary") {
		Block& b = push(Block::Kind::Notice);
		b.text = "Summary: " + line["summary"].as_string();
	}
	else {
		sync_side_cards();
		return active;
	}
	if (!line["session_id"].as_string().empty() && info_.session_id.empty()) info_.session_id = line["session_id"].as_string();
	sync_side_cards();
	return true;
}

void Conversation::settle() {
	// nobody asks any more: the process that asked is gone
	for (Block& b : blocks_) {
		if (b.kind == Block::Kind::Approval && b.answer == Block::Answer::Pending) {
			b.answer = Block::Answer::Expired;
			++b.revision;
		}
		// a skill whose result never came (the process ended)
		if (b.kind == Block::Kind::Skill && b.state == Block::State::Running) {
			b.state = Block::State::Failed;
			if (b.result.empty()) b.result = "(interrupted)";
			++b.revision;
		}
	}
	skill_waiting_.clear();
	activity_.settle();
	builds_.settle();
	sync_side_cards();
}

void Conversation::sync_side_cards() {
	if (activity_.tasks_revision() == synced_tasks_) return;
	builds_.sync(activity_);
	synced_tasks_ = activity_.tasks_revision();
	// a tool call that started background work shows that work's state, not "the call returned"
	for (const SideTask& t : activity_.tasks()) {
		if (!t.background || t.tool_use_id.empty()) continue;
		const int at = find_tool(t.tool_use_id);
		if (at < 0) continue;
		Block& b = blocks_[static_cast<size_t>(at)];
		Block::State want = b.state;
		switch (t.state) {
		case SideTask::State::Running: want = Block::State::Running; break;
		case SideTask::State::Done: want = Block::State::Done; break;
		case SideTask::State::Failed:
		case SideTask::State::Stopped: want = Block::State::Failed; break;
		case SideTask::State::Unknown: want = Block::State::Done; break;
		}
		std::string result = b.result;
		if (t.state == SideTask::State::Running) result = "running in the background";
		else if (t.state == SideTask::State::Unknown) result = "no end recorded";
		else if (!t.summary.empty()) result = t.summary;
		if (want != b.state || result != b.result) {
			b.state = want;
			b.result = std::move(result);
			++b.revision;
		}
	}
}

void Conversation::apply_stream_event(const Json& event) {
	const std::string& type = event["type"].as_string();
	if (type == "message_start") {
		stream_message_ = event["message"]["id"].as_string();
		stream_blocks_.clear();
		stream_tool_input_.clear();
		return;
	}
	const int index = event["index"].as_int(-1);
	if (type == "content_block_start") {
		const Json& cb = event["content_block"];
		const std::string& kind = cb["type"].as_string();
		Block* b = nullptr;
		if (kind == "text") b = &push(Block::Kind::Text);
		else if (kind == "thinking") b = &push(Block::Kind::Thinking);
		else if (kind == "tool_use") {
			b = &push(cb["name"].as_string() == kSkillTool ? Block::Kind::Skill : Block::Kind::Tool);
			b->tool_name = cb["name"].as_string();
			b->tool_id = cb["id"].as_string();
		}
		if (!b) return;
		b->message_id = stream_message_;
		b->streamed = true;
		++b->revision;
		stream_blocks_[index] = blocks_.size() - 1;
		return;
	}
	const auto it = stream_blocks_.find(index);
	if (it == stream_blocks_.end() || it->second >= blocks_.size()) return;
	Block& b = blocks_[it->second];
	if (type == "content_block_delta") {
		const Json& delta = event["delta"];
		const std::string& dt = delta["type"].as_string();
		if (dt == "text_delta") b.text += delta["text"].as_string();
		else if (dt == "thinking_delta") b.text += delta["thinking"].as_string();
		else if (dt == "input_json_delta") {
			std::string& partial = stream_tool_input_[index];
			partial += delta["partial_json"].as_string();
			// the argument shows as soon as it parses (file_path comes first)
			if (b.tool_arg.empty()) {
				if (const auto input = Json::parse(partial)) {
					b.tool_arg = argument(b.tool_name, *input);
					b.label = tool_label(b.tool_name, *input, info_.cwd);
				}
			}
		} else return;
		++b.revision;
	}
}

std::string short_tokens(int64_t n) {
	if (n < 0) n = 0;
	if (n >= 1'000'000) {
		const double m = static_cast<double>(n) / 1e6;
		return m == static_cast<double>(static_cast<int64_t>(m)) ? std::format("{}M", static_cast<int64_t>(m)) : std::format("{:.1f}M", m);
	}
	if (n >= 10'000) return std::format("{}k", (n + 500) / 1000);
	if (n >= 1000) return std::format("{:.1f}k", static_cast<double>(n) / 1e3);
	return std::to_string(n);
}

int context_percent(int64_t used, int64_t size) {
	if (size <= 0 || used < 0) return -1;
	const int64_t p = (used * 100 + size / 2) / size;
	return static_cast<int>(p > 999 ? 999 : p);
}

std::string context_label(int64_t used, int64_t size) {
	const int p = context_percent(used, size);
	if (p < 0) return used > 0 ? short_tokens(used) : std::string();
	return std::format("{}% \xC2\xB7 {}/{}", p, short_tokens(used), short_tokens(size));
}

int64_t usage_context_tokens(const Json& usage) {
	if (!usage.is_object()) return 0;
	return static_cast<int64_t>(usage["input_tokens"].as_number() + usage["cache_read_input_tokens"].as_number() +
		usage["cache_creation_input_tokens"].as_number());
}

void Conversation::reset_context() {
	context_.used = 0;
	context_.size = 0;
	context_.compacted = false;
	++context_.revision;
	tools_.observe(blocks_);
	tools_.compaction();
}

void Conversation::note_context(int64_t used, int64_t size) {
	if (used <= 0 && size <= 0) return;
	if (used > 0) {
		context_.used = used;
		context_.compacted = false;
	}
	if (size > 0) context_.size = size;
	++context_.revision;
}

void Conversation::apply_assistant(const Json& message) {
	const std::string& id = message["id"].as_string();
	// the main agent's model call: its input is what the context window holds now
	if (const int64_t used = usage_context_tokens(message["usage"]); used > 0) note_context(used, 0);
	// Claude answers: a /name typed before is over (its body, if any, came already)
	slash_name_.clear();
	slash_args_.clear();
	skill_waiting_.erase(std::string());
	for (const Json& item : message["content"].items()) {
		const std::string& kind = item["type"].as_string();
		if (kind == "tool_use") {
			const std::string& tool_id = item["id"].as_string();
			int at = find_tool(tool_id);
			if (at < 0) {
				push(item["name"].as_string() == kSkillTool ? Block::Kind::Skill : Block::Kind::Tool);
				at = static_cast<int>(blocks_.size() - 1);
			}
			Block& b = blocks_[static_cast<size_t>(at)];
			if (b.kind == Block::Kind::Skill) b.skill_args = item["input"]["args"].as_string();
			b.tool_name = item["name"].as_string();
			b.tool_id = tool_id;
			b.tool_arg = argument(b.tool_name, item["input"]);
			b.label = tool_label(b.tool_name, item["input"], info_.cwd);
			b.input_json = item["input"].dump();
			b.streamed = false;
			b.message_id = id;
			++b.revision;
			note_edit(b.tool_name, item["input"]);
			continue;
		}
		if (kind != "text" && kind != "thinking") continue;
		const Block::Kind want = kind == "text" ? Block::Kind::Text : Block::Kind::Thinking;
		std::string text = kind == "text" ? item["text"].as_string() : item["thinking"].as_string();
		// the block that streamed it, if any: the whole text replaces the deltas
		Block* target = nullptr;
		if (!id.empty()) {
			for (Block& b : blocks_) {
				if (b.streamed && b.kind == want && b.message_id == id) {
					target = &b;
					break;
				}
			}
		}
		if (!target) {
			if (text.empty()) continue;
			target = &push(want);
			target->message_id = id;
		}
		target->text = std::move(text);
		target->streamed = false;
		++target->revision;
	}
}

void Conversation::apply_user(const Json& line) {
	const Json& content = line["message"]["content"];
	// the engine switch's handoff before a message: a line in the chat, the user's own words after it
	auto unwrap = [this](const std::string& text) -> std::string {
		std::optional<Unwrapped> u = handoff_unwrap(text);
		if (!u) return text;
		add_notice(u->from.empty() ? std::string("The conversation before was carried over from another engine")
								   : std::format("Earlier on {}: the whole conversation was carried over{}", u->from, u->file.empty() ? "" : " (" + u->file + ")"));
		return std::move(u->rest);
	};
	if (content.is_string()) {
		// a skill's body (after a Skill call or a /name), a card's, not a message
		if (apply_skill_body(line, content.as_string(), {})) return;
		// a transcript's prompt (the live stream does not echo the user's turn)
		if (hidden_user_text(content.as_string())) note_slash(content.as_string());
		if (line["isMeta"].as_bool() || hidden_user_text(content.as_string())) return;
		std::string text = unwrap(content.as_string());
		if (!text.empty()) add_user(std::move(text));
		return;
	}
	// the images of the message (a transcript: base64), kept up to a bound
	constexpr size_t kMaxImageBytes = 64u * 1024u * 1024u;
	std::vector<BlockImageRef> images;
	const size_t before = blocks_.size();
	for (const Json& item : content.items()) {
		if (item["type"].as_string() != "image" || line["isMeta"].as_bool()) continue;
		const Json& source = item["source"];
		auto image = std::make_shared<BlockImage>();
		image->name = std::format("image {}", images.size() + 1);
		image->media_type = source["media_type"].as_string();
		if (source["type"].as_string() == "base64" && image_bytes_ + source["data"].as_string().size() <= kMaxImageBytes) {
			image->data = source["data"].as_string();
			image->base64 = true;
			image_bytes_ += image->data.size();
		}
		images.push_back(std::move(image));
	}
	for (const Json& item : content.items()) {
		const std::string& kind = item["type"].as_string();
		if (kind == "text") {
			const std::string& text = item["text"].as_string();
			if (apply_skill_body(line, text, {})) continue;
			if (hidden_user_text(text)) note_slash(text);
			if (!line["isMeta"].as_bool() && !hidden_user_text(text)) {
				// the composer's own "[image: name]" lines (older editors): the pictures stand for them
				// (the text first: the arguments' order of evaluation is the compiler's)
				const std::string own = unwrap(text);
				if (own.empty() && images.empty()) continue;
				std::string shown = images.empty() ? own : without_image_lines(own);
				add_user(std::move(shown), std::exchange(images, {}));
			}
		} else if (kind == "tool_result") {
			const int at = find_tool(item["tool_use_id"].as_string());
			if (at < 0) continue;
			Block& b = blocks_[static_cast<size_t>(at)];
			const bool failed = item["is_error"].as_bool();
			b.state = failed ? Block::State::Failed : Block::State::Done;
			{
				const std::string full = text_of(item["content"]);
				b.result_chars = full.size(); // what it put into the context (session/tool_patterns)
				b.result = preview(without_error_tags(full));
			}
			if (failed && b.kind != Block::Kind::Skill) b.collapsed = false; // errors are worth seeing
			++b.revision;
			// a skill loaded: its body is the next user message (a forked one ran in a subagent: none)
			if (b.kind == Block::Kind::Skill) {
				if (!failed && b.text.empty() && b.result.find("(forked execution") == std::string::npos) skill_waiting_[""] = static_cast<size_t>(at);
				continue;
			}
			// (copies: add_report below grows blocks_, which moves `b`)
			const std::string tool_name = b.tool_name, tool_id = b.tool_id;
			if (!failed && is_edit_tool(tool_name)) files_touched_ = true;
			if (!failed && tool_name == "Bash") files_touched_ = true; // a command may write files too
			// a foreground agent's answer is its report (a background one only says it was launched)
			if (tool_name == "Agent" || tool_name == "Task") {
				const std::string full = text_of(item["content"]);
				if (full.find("Async agent launched") == std::string::npos) add_report(tool_id, clean_agent_report(full), failed);
			}
		}
	}
	// images without text: a message of their own
	if (!images.empty()) {
		if (blocks_.size() > before && blocks_.back().kind == Block::Kind::User) {
			Block& last = blocks_.back();
			for (auto& image : images) last.images.push_back(std::move(image));
			++last.revision;
		} else {
			add_user(std::string(), std::move(images));
		}
	}
}

void Conversation::apply_result(const Json& line) {
	builds_.turn_ended();
	TurnStats s;
	s.error = line["is_error"].as_bool() || (line["subtype"].as_string() != "success" && !line["subtype"].as_string().empty());
	s.turns = line["num_turns"].as_int();
	s.seconds = line["duration_ms"].as_number() / 1000.0;
	s.cost_usd = line["total_cost_usd"].as_number();
	const Json& usage = line["usage"];
	s.fresh_input = static_cast<int64_t>(usage["input_tokens"].as_number());
	s.cache_read = static_cast<int64_t>(usage["cache_read_input_tokens"].as_number());
	s.cache_write = static_cast<int64_t>(usage["cache_creation_input_tokens"].as_number());
	s.input_tokens = s.fresh_input + s.cache_read + s.cache_write;
	s.output_tokens = static_cast<int64_t>(usage["output_tokens"].as_number());
	s.stop_reason = line["stop_reason"].as_string();
	// the context window: Claude Code's modelUsage.<model>.contextWindow (the session's model, else
	// the one that did the most); an ACP agent's report (the client's odin_context: {used, size})
	s.model = info_.model;
	{
		const Json& per_model = line["modelUsage"];
		int64_t window = 0;
		double most = -1.0;
		std::string busiest;
		for (const auto& [name, m] : per_model.members()) {
			if (!info_.model.empty() && name == info_.model) {
				window = static_cast<int64_t>(m["contextWindow"].as_number());
				busiest = name;
				break;
			}
			const double did = m["inputTokens"].as_number() + m["cacheReadInputTokens"].as_number() + m["outputTokens"].as_number();
			if (did > most) {
				most = did;
				busiest = name;
				window = static_cast<int64_t>(m["contextWindow"].as_number());
			}
		}
		if (s.model.empty()) s.model = busiest;
		const Json& reported = line["odin_context"];
		note_context(static_cast<int64_t>(reported["used"].as_number()), window > 0 ? window : static_cast<int64_t>(reported["size"].as_number()));
	}
	s.context_used = context_.used;
	s.context_size = context_.size;
	s.compactions = context_.compactions;
	s.compact_pre_tokens = context_.last_pre_tokens;
	last_turn_ = s;
	turn_finished_ = true;
	// tools still "running" when the turn ended (interrupted): stopped
	auto in_background = [this](const std::string& id) {
		for (const SideTask& t : activity_.tasks()) {
			if (t.background && t.state == SideTask::State::Running && t.tool_use_id == id) return true;
		}
		return false;
	};
	for (Block& b : blocks_) {
		// a skill a background agent loads goes on after the main turn
		const bool skill_runs_on = b.kind == Block::Kind::Skill && !b.agent.empty();
		if ((b.kind == Block::Kind::Tool || (b.kind == Block::Kind::Skill && !skill_runs_on)) && b.state == Block::State::Running &&
			!in_background(b.tool_id)) {
			b.state = Block::State::Failed;
			if (b.result.empty()) b.result = "(interrupted)";
			++b.revision;
		}
		// the main agent's prompts end with its turn; a background agent's (agent_id) still waits:
		// Claude Code keeps it open until it is answered or withdrawn (control_cancel_request)
		if (b.kind == Block::Kind::Approval && b.answer == Block::Answer::Pending && !outlives_turn(b)) {
			b.answer = Block::Answer::Expired;
			++b.revision;
		}
	}
	// the turn's tool calls (the interrupted ones failed above)
	tools_.observe(blocks_);
	last_turn_.tools = tools_.take_turn();
	Block& b = push(s.error ? Block::Kind::Error : Block::Kind::Result);
	b.text = format_turn(s);
	b.context_used = s.context_used;
	if (s.error && !line["result"].as_string().empty()) b.text += "\n" + line["result"].as_string();
	else if (s.error && !line["errors"].items().empty()) b.text += "\n" + line["errors"][size_t{ 0 }].as_string();
	keep_prompts_last();
}

// The prompts still pending after a turn (a background agent's: Claude Code waits for them for
// hours) go to the bottom of the chat, under what the turn added. Left where they came, the later
// turns buried them out of sight while the agent waited. Their order is kept; every block that
// moves gets a revision never used before (the views lay out by index and revision).
void Conversation::keep_prompts_last() {
	const size_t n = blocks_.size();
	auto pending = [&](size_t i) { return blocks_[i].kind == Block::Kind::Approval && blocks_[i].answer == Block::Answer::Pending; };
	size_t tail = n; // the pending ones already at the end stay
	while (tail > 0 && pending(tail - 1)) --tail;
	std::vector<size_t> order; // new index -> old index
	order.reserve(n);
	for (size_t i = 0; i < tail; ++i) {
		if (!pending(i)) order.push_back(i);
	}
	if (order.size() == tail) return; // none above the end
	for (size_t i = 0; i < tail; ++i) {
		if (pending(i)) order.push_back(i);
	}
	for (size_t i = tail; i < n; ++i) order.push_back(i);
	std::vector<size_t> moved_to(n);
	std::vector<Block> moved;
	moved.reserve(n);
	for (size_t at = 0; at < n; ++at) {
		moved_to[order[at]] = at;
		moved.push_back(std::move(blocks_[order[at]]));
		if (order[at] != at) moved.back().revision = ++moved_revision_;
	}
	blocks_ = std::move(moved);
	for (auto& [content, index] : stream_blocks_) index = index < n ? moved_to[index] : index;
	for (auto& [agent, index] : skill_waiting_) index = index < n ? moved_to[index] : index;
}

bool Conversation::outlives_turn(const Block& b) const {
	if (!b.forward_key.empty()) return true; // another session's prompt: that session says when it is over
	if (b.agent_id.empty()) return false; // the main agent's own
	for (const SideTask& t : activity_.tasks()) {
		if (t.task_id == b.agent_id || t.agent_id == b.agent_id)
			return t.background && t.state == SideTask::State::Running; // a foreground subagent ends with the turn
	}
	return true; // an agent the activity does not know (a teammate): Claude Code withdraws it when it is over
}

size_t Conversation::pending_approvals(bool forwarded) const {
	size_t n = 0;
	for (const Block& b : blocks_) n += b.kind == Block::Kind::Approval && b.answer == Block::Answer::Pending && (forwarded || b.forward_key.empty()) ? 1 : 0;
	return n;
}

int Conversation::forwarded_index(std::string_view key, std::string_view request_id) const {
	for (size_t i = blocks_.size(); i-- > 0;) {
		const Block& b = blocks_[i];
		if (b.kind == Block::Kind::Approval && b.forward_key == key && b.forward_id == request_id) return static_cast<int>(i);
	}
	return -1;
}

size_t Conversation::add_forwarded(Block approval) {
	approval.kind = Block::Kind::Approval;
	approval.collapsed = false;
	if (approval.when == 0) approval.when = static_cast<int64_t>(std::time(nullptr));
	blocks_.push_back(std::move(approval));
	++blocks_.back().revision;
	return blocks_.size() - 1;
}

std::string approval_diff(std::string_view tool, std::string_view input_json, size_t max_lines) {
	if (tool != "Edit" && tool != "MultiEdit" && tool != "Write") return {};
	const auto input = Json::parse(input_json);
	if (!input) return {};
	std::vector<std::string> lines;
	auto add = [&](std::string_view text, char sign) {
		if (text.empty()) return;
		size_t at = 0;
		while (at <= text.size()) {
			const size_t nl = text.find('\n', at);
			const std::string_view line = text.substr(at, nl == std::string_view::npos ? std::string_view::npos : nl - at);
			if (nl == std::string_view::npos && line.empty()) break;
			lines.push_back(std::string(1, sign) + " " + std::string(line));
			if (nl == std::string_view::npos) break;
			at = nl + 1;
		}
	};
	if (tool == "Write") add((*input)["content"].as_string(), '+');
	else if (tool == "Edit") {
		add((*input)["old_string"].as_string(), '-');
		add((*input)["new_string"].as_string(), '+');
	} else {
		for (const Json& e : (*input)["edits"].items()) {
			add(e["old_string"].as_string(), '-');
			add(e["new_string"].as_string(), '+');
		}
	}
	if (lines.empty()) return {};
	std::string out;
	for (size_t i = 0; i < lines.size() && i < max_lines; ++i) out += (i ? "\n" : "") + lines[i];
	if (lines.size() > max_lines) out += std::format("\n\xE2\x80\xA6 {} more lines", lines.size() - max_lines);
	return out;
}

bool sync_forwarded(const Conversation& callee, Conversation& caller, const ForwardFace& face) {
	bool changed = false;
	const auto& blocks = callee.blocks();
	for (const Block& b : blocks) {
		if (b.kind != Block::Kind::Approval || b.request_id.empty()) continue;
		const int at = caller.forwarded_index(face.key, b.request_id);
		if (at < 0) {
			if (b.answer != Block::Answer::Pending) continue; // answered before it was ever shown here
			Block copy = b;
			copy.forward_key = face.key;
			copy.forward_id = b.request_id;
			copy.request_id = "fwd:" + face.key + ":" + b.request_id;
			// who asks: the teammate (a subagent of its own: named in the task line); a prompt it shows for
			// a teammate it delegated to (nested): still that one, asking through it
			if (!b.forward_key.empty() && !b.agent.empty()) {
				copy.agent_task = b.agent_task + " \xC2\xB7 through " + face.agent;
			} else {
				copy.agent_task = face.task + (b.agent.empty() || b.agent == face.agent ? std::string() : " \xC2\xB7 its " + b.agent + " agent");
				copy.agent = face.agent;
			}
			copy.agent_id = face.agent_id;
			copy.revision = 0;
			caller.add_forwarded(std::move(copy));
			changed = true;
			continue;
		}
		Block& mine = caller.block(static_cast<size_t>(at));
		if (mine.answer != b.answer || (mine.result != b.result && !b.result.empty())) {
			mine.answer = b.answer;
			if (!b.result.empty()) mine.result = b.result;
			++mine.revision;
			changed = true;
		}
	}
	return changed;
}

bool expire_forwarded(Conversation& caller, std::string_view key) {
	bool changed = false;
	for (size_t i = 0; i < caller.size(); ++i) {
		Block& b = caller.block(i);
		if (b.kind == Block::Kind::Approval && b.forward_key == key && b.answer == Block::Answer::Pending) {
			b.answer = Block::Answer::Expired;
			++b.revision;
			changed = true;
		}
	}
	return changed;
}

// can_use_tool (a tool to allow: the main agent's, a subagent's, a background agent's: agent_id)
// and elicitation (an MCP server asks for input): one approval block each, once per request_id
// (Claude Code may send one again: initialize's pending_permission_requests, a replayed frame)
void Conversation::apply_control_request(const Json& line) {
	const Json& request = line["request"];
	const std::string& subtype = request["subtype"].as_string();
	if (subtype != "can_use_tool" && subtype != "elicitation") return;
	const std::string& request_id = line["request_id"].as_string();
	if (!request_id.empty() && approval_index(request_id) >= 0) return;
	Block& b = push(Block::Kind::Approval);
	b.request_id = request_id;
	b.collapsed = false;
	if (subtype == "elicitation") {
		b.request_kind = "elicitation";
		const std::string& server = request["mcp_server_name"].as_string();
		b.tool_name = server.empty() ? std::string("MCP server") : "MCP " + server;
		std::string what = request["title"].as_string();
		if (what.empty()) what = request["message"].as_string();
		else if (!request["message"].as_string().empty()) what += "\n" + request["message"].as_string();
		if (!request["url"].as_string().empty()) what += (what.empty() ? "" : "\n") + request["url"].as_string();
		b.tool_arg = what;
		b.input_json = request["requested_schema"].is_object() ? request["requested_schema"].dump() : "{}";
		b.text = request["description"].as_string();
		return;
	}
	b.tool_name = request["tool_name"].as_string();
	b.tool_arg = argument(b.tool_name, request["input"]);
	b.input_json = request["input"].dump();
	b.suggestions_json = request["permission_suggestions"].is_array() ? request["permission_suggestions"].dump() : "";
	// an ACP agent's options: "always" only when it offers allow_always
	for (const Json& o : request["acp_options"].items()) b.acp_always = b.acp_always || o["kind"].as_string() == "allow_always";
	b.tool_id = request["tool_use_id"].as_string();
	// who asks: a subagent, a background agent, a teammate (its subagent_type when its task is known)
	b.agent_id = request["agent_id"].as_string();
	if (!b.agent_id.empty()) {
		for (const SideTask& t : activity_.tasks()) {
			if ((t.task_id == b.agent_id || t.agent_id == b.agent_id) && !t.agent_type.empty()) b.agent = t.agent_type;
		}
		if (b.agent.empty()) b.agent = "subagent";
	}
	std::string why = request["decision_reason"].as_string();
	if (why.empty()) why = request["blocked_path"].as_string();
	b.text = why;
}

// Claude Code withdrew a request (the agent that asked stopped, was interrupted, timed out)
void Conversation::apply_control_cancel(const Json& line) {
	const int at = approval_index(line["request_id"].as_string());
	if (at < 0) return;
	Block& b = blocks_[static_cast<size_t>(at)];
	if (b.answer != Block::Answer::Pending) return;
	b.answer = Block::Answer::Expired;
	++b.revision;
}

// ---------------------------------------------------------------------------
//  Lines for stdin
// ---------------------------------------------------------------------------

std::string user_message_line(std::string_view text) {
	Json line = Json::object({ { "type", "user" },
		{ "message", Json::object({ { "role", "user" }, { "content", Json(text) } }) },
		{ "parent_tool_use_id", Json() } });
	return line.dump() + "\n";
}

std::string user_message_line(std::string_view text, const std::vector<ImageAttachment>& images) {
	if (images.empty()) return user_message_line(text);
	Json content = Json::array();
	for (const ImageAttachment& image : images) {
		Json source = Json::object({ { "type", "base64" }, { "media_type", Json(image.media_type) }, { "data", Json(base64(image.data)) } });
		content.push(Json::object({ { "type", "image" }, { "source", std::move(source) } }));
	}
	if (!text.empty()) content.push(Json::object({ { "type", "text" }, { "text", Json(text) } }));
	Json line = Json::object({ { "type", "user" },
		{ "message", Json::object({ { "role", "user" }, { "content", std::move(content) } }) },
		{ "parent_tool_use_id", Json() } });
	return line.dump() + "\n";
}

std::string control_log_line(std::string_view direction, const Json& line) {
	const std::string& type = line["type"].as_string();
	if (!type.starts_with("control_")) return {};
	std::string out = std::format("claude control {}: {}", direction, type);
	if (type == "control_request") {
		const Json& request = line["request"];
		out += " " + request["subtype"].as_string() + " request=" + line["request_id"].as_string();
		if (const std::string& tool = request["tool_name"].as_string(); !tool.empty()) out += " tool=" + tool;
		if (const std::string& agent = request["agent_id"].as_string(); !agent.empty()) out += " agent=" + agent;
		if (const std::string& why = request["decision_reason_type"].as_string(); !why.empty()) out += " reason=" + why;
	} else if (type == "control_response") {
		const Json& response = line["response"];
		out += " " + response["subtype"].as_string() + " request=" + response["request_id"].as_string();
		if (const std::string& behavior = response["response"]["behavior"].as_string(); !behavior.empty()) out += " behavior=" + behavior;
		for (const char* list : { "pending_permission_requests", "pending_elicitation_requests" }) {
			if (const size_t n = response[list].items().size(); n > 0) out += std::format(" {}={}", list, n);
		}
	} else {
		out += " request=" + line["request_id"].as_string(); // control_cancel_request
	}
	return out;
}

std::string control_request_line(std::string_view request_id, Json request) {
	Json line = Json::object({ { "type", "control_request" }, { "request_id", Json(request_id) }, { "request", std::move(request) } });
	return line.dump() + "\n";
}

std::string elicitation_response_line(std::string_view request_id, bool accept, std::string_view schema_json) {
	Json answer = Json::object({ { "action", Json(accept ? "accept" : "decline") } });
	if (accept) {
		Json content = Json::object();
		if (const auto schema = Json::parse(schema_json)) {
			for (const auto& [name, prop] : (*schema)["properties"].members()) {
				if (!prop["default"].is_null()) content.set(name, prop["default"]);
				else if (prop["enum"].is_array() && !prop["enum"].items().empty()) content.set(name, prop["enum"][size_t{ 0 }]);
				else if (prop["type"].as_string() == "boolean") content.set(name, Json(false));
			}
		}
		answer.set("content", std::move(content));
	}
	Json line = Json::object({ { "type", "control_response" },
		{ "response", Json::object({ { "subtype", "success" }, { "request_id", Json(request_id) }, { "response", std::move(answer) } }) } });
	return line.dump() + "\n";
}

std::string permission_response_line(std::string_view request_id, bool allow, std::string_view input_json,
	std::string_view suggestions_json, bool always, std::string_view deny_message) {
	Json answer = Json::object();
	if (allow) {
		answer.set("behavior", "allow");
		answer.set("updatedInput", Json::parse(input_json).value_or(Json::object()));
		if (always && !suggestions_json.empty()) {
			if (auto suggestions = Json::parse(suggestions_json)) answer.set("updatedPermissions", std::move(*suggestions));
		}
	} else {
		answer.set("behavior", "deny");
		answer.set("message", Json(deny_message.empty() ? std::string_view("The user denied this in the editor.") : deny_message));
	}
	Json line = Json::object({ { "type", "control_response" },
		{ "response", Json::object({ { "subtype", "success" }, { "request_id", Json(request_id) }, { "response", std::move(answer) } }) } });
	return line.dump() + "\n";
}

std::vector<AskQuestion> ask_questions(std::string_view input_json) {
	std::vector<AskQuestion> out;
	const auto input = Json::parse(input_json);
	if (!input) return out;
	for (const Json& q : (*input)["questions"].items()) {
		AskQuestion question;
		question.question = q["question"].as_string();
		question.header = q["header"].as_string();
		question.multi = q["multiSelect"].as_bool();
		for (const Json& o : q["options"].items()) {
			AskOption option;
			option.label = o["label"].as_string();
			option.description = o["description"].as_string();
			option.preview = o["preview"].as_string();
			constexpr std::string_view kMark = "(Recommended)";
			if (option.label.ends_with(kMark)) {
				option.recommended = true;
				option.label.resize(option.label.size() - kMark.size());
				while (!option.label.empty() && option.label.back() == ' ') option.label.pop_back();
			}
			if (!option.label.empty()) question.options.push_back(std::move(option));
		}
		if (!question.question.empty()) out.push_back(std::move(question));
	}
	return out;
}

std::string ask_answer(const AskQuestion& question, const std::vector<size_t>& picked, std::string_view other) {
	std::string answer;
	for (size_t i : picked) {
		if (i >= question.options.size()) continue;
		if (!answer.empty()) answer += ", ";
		answer += question.options[i].label;
	}
	std::string_view typed = other;
	while (!typed.empty() && (typed.front() == ' ' || typed.front() == '\n')) typed.remove_prefix(1);
	while (!typed.empty() && (typed.back() == ' ' || typed.back() == '\n')) typed.remove_suffix(1);
	if (!typed.empty()) {
		if (!answer.empty()) answer += ", ";
		answer += typed;
	}
	return answer;
}

std::string question_response_line(std::string_view request_id, std::string_view input_json,
	const std::vector<std::pair<std::string, std::string>>& answers) {
	Json input = Json::parse(input_json).value_or(Json::object());
	Json map = Json::object();
	for (const auto& [question, answer] : answers) {
		if (!answer.empty()) map.set(question, Json(answer));
	}
	input.set("answers", std::move(map));
	Json answer = Json::object({ { "behavior", "allow" }, { "updatedInput", std::move(input) } });
	Json line = Json::object({ { "type", "control_response" },
		{ "response", Json::object({ { "subtype", "success" }, { "request_id", Json(request_id) }, { "response", std::move(answer) } }) } });
	return line.dump() + "\n";
}

// ---------------------------------------------------------------------------
//  Helpers
// ---------------------------------------------------------------------------

bool is_edit_tool(std::string_view name) {
	return name == "Edit" || name == "Write" || name == "MultiEdit" || name == "NotebookEdit";
}

std::string tool_argument(std::string_view name, const Json& input) {
	// a skill: its name ("/name" as the model may write it: without the slash)
	if (name == kSkillTool) {
		std::string_view skill = input["skill"].as_string();
		while (!skill.empty() && (skill.front() == '/' || skill.front() == ' ')) skill.remove_prefix(1);
		return std::string(skill);
	}
	// the plan tools: what changed, in one line ("3/7 · Reviewing M4", "#4 → completed")
	if (name == "TodoWrite") {
		size_t done = 0, total = 0;
		std::string current;
		for (const Json& todo : input["todos"].items()) {
			++total;
			const std::string& status = todo["status"].as_string();
			if (status == "completed") ++done;
			else if (status == "in_progress" && current.empty()) {
				current = todo["activeForm"].as_string().empty() ? todo["content"].as_string() : todo["activeForm"].as_string();
			}
		}
		return current.empty() ? std::format("{}/{}", done, total) : std::format("{}/{} \xC2\xB7 {}", done, total, one_line(current, 100));
	}
	if (name == "TaskCreate") return one_line(input["subject"].as_string(), 120);
	if (name == "TaskUpdate") {
		const Json& id = input["taskId"];
		std::string out = "#" + (id.is_number() ? std::to_string(static_cast<int64_t>(id.as_number())) : id.as_string());
		if (const std::string& status = input["status"].as_string(); !status.empty()) out += " \xE2\x86\x92 " + status;
		if (const std::string& subject = input["subject"].as_string(); !subject.empty()) out += " " + one_line(subject, 80);
		return out;
	}
	for (const char* key : { "file_path", "notebook_path", "path" }) {
		if (const std::string& p = input[key].as_string(); !p.empty()) return p;
	}
	if (const std::string& c = input["command"].as_string(); !c.empty()) return one_line(c, 160);
	if (const std::string& p = input["pattern"].as_string(); !p.empty()) return one_line(p, 120);
	if (const std::string& u = input["url"].as_string(); !u.empty()) return u;
	if (const std::string& q = input["query"].as_string(); !q.empty()) return one_line(q, 120);
	if (const std::string& d = input["description"].as_string(); !d.empty()) return one_line(d, 120);
	if (const std::string& p = input["prompt"].as_string(); !p.empty()) return one_line(p, 120);
	return {};
}

namespace {

std::string base_name(std::string_view path) {
	while (!path.empty() && (path.back() == '/' || path.back() == '\\')) path.remove_suffix(1);
	const size_t slash = path.find_last_of("/\\");
	return std::string(slash == std::string_view::npos ? path : path.substr(slash + 1));
}

std::string below(std::string_view path, std::string_view cwd) {
	while (!cwd.empty() && (cwd.back() == '/' || cwd.back() == '\\')) cwd.remove_suffix(1);
	if (!cwd.empty() && path.size() > cwd.size() + 1 && path.starts_with(cwd) && (path[cwd.size()] == '/' || path[cwd.size()] == '\\'))
		return std::string(path.substr(cwd.size() + 1));
	return std::string(path);
}

size_t line_count(std::string_view text) {
	if (text.empty()) return 0;
	size_t n = static_cast<size_t>(std::count(text.begin(), text.end(), '\n'));
	return text.back() == '\n' ? n : n + 1;
}

// the words of a shell command, quotes kept as written; segments end at && || ; | and new lines
std::vector<std::vector<std::string>> shell_segments(std::string_view command) {
	std::vector<std::vector<std::string>> segments(1);
	std::string word;
	char quote = 0;
	auto end_word = [&] {
		if (!word.empty()) segments.back().push_back(std::move(word));
		word.clear();
	};
	auto end_segment = [&] {
		end_word();
		if (!segments.back().empty()) segments.emplace_back();
	};
	for (size_t i = 0; i < command.size(); ++i) {
		const char c = command[i];
		if (quote) {
			word += c;
			if (c == quote) quote = 0;
			else if (c == '\\' && quote == '"' && i + 1 < command.size()) word += command[++i];
			continue;
		}
		if (c == '\'' || c == '"') {
			quote = c;
			word += c;
		} else if (c == '\\' && i + 1 < command.size() && command[i + 1] != '\n') {
			word += c;
			word += command[++i];
		} else if (c == ' ' || c == '\t' || c == '\r') {
			end_word();
		} else if (c == '\n' || c == ';') {
			end_segment();
		} else if (c == '&' && i + 1 < command.size() && command[i + 1] == '&') {
			end_segment();
			++i;
		} else if (c == '|') {
			end_segment();
			if (i + 1 < command.size() && command[i + 1] == '|') ++i;
		} else {
			word += c;
		}
	}
	end_word();
	if (segments.back().empty()) segments.pop_back();
	return segments;
}

std::string unquote(std::string_view word) {
	if (word.size() >= 2 && (word.front() == '"' || word.front() == '\'') && word.back() == word.front()) return std::string(word.substr(1, word.size() - 2));
	return std::string(word);
}

std::string lower(std::string text) {
	for (char& c : text) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
	return text;
}

// "git", "python3", "cmake": a program word without its folder and Windows extension
std::string program_of(std::string_view word) {
	std::string name = base_name(unquote(word));
	const std::string low = lower(name);
	for (const char* ext : { ".exe", ".cmd", ".bat", ".ps1" }) {
		if (low.size() > std::strlen(ext) && low.ends_with(ext)) return name.substr(0, name.size() - std::strlen(ext));
	}
	return name;
}

bool changes_folder(const std::vector<std::string>& words) {
	if (words.empty()) return false;
	const std::string p = lower(program_of(words[0]));
	return p == "cd" || p == "pushd" || p == "chdir" || p == "set-location" || p == "sl" ||
		(p == "set" && words.size() > 1 && words[1].starts_with('-')); // set -e, set -o pipefail
}

std::string describe_segment(const std::vector<std::string>& words, std::string_view cwd, int depth);

std::string describe_words(std::string_view command, std::string_view cwd, int depth) {
	const auto segments = shell_segments(command);
	for (const auto& words : segments) {
		if (words.empty() || changes_folder(words)) continue;
		std::string out = describe_segment(words, cwd, depth);
		if (!out.empty()) return out;
	}
	return {};
}

std::string describe_segment(const std::vector<std::string>& words, std::string_view cwd, int depth) {
	size_t i = 0;
	// VAR=value, env, time, sudo, nice, exec, timeout N before the program
	while (i < words.size()) {
		const std::string& w = words[i];
		const size_t eq = w.find('=');
		if (eq != std::string::npos && eq > 0 && w.find_first_of("\"'/") > eq) {
			++i;
			continue;
		}
		const std::string p = program_of(w);
		if (p == "env" || p == "time" || p == "sudo" || p == "nice" || p == "exec" || p == "command") {
			++i;
			continue;
		}
		if (p == "timeout" && i + 1 < words.size()) {
			i += 2;
			continue;
		}
		break;
	}
	if (i >= words.size()) return {};
	const std::string program = program_of(words[i]);
	const std::string low = lower(program);
	++i;
	// a shell running a command string: that command
	if (depth < 2 && (low == "sh" || low == "bash" || low == "zsh" || low == "cmd" || low == "powershell" || low == "pwsh")) {
		for (size_t k = i; k + 1 < words.size(); ++k) {
			const std::string flag = lower(words[k]);
			if (flag == "-c" || flag == "/c" || flag == "-command") return describe_words(unquote(words[k + 1]), cwd, depth + 1);
		}
	}
	const bool interpreter = low.starts_with("python") || low == "node" || low == "ruby" || low == "perl" || low == "sh" ||
		low == "bash" || low == "zsh" || low == "deno" || low == "bun";
	std::vector<std::string> main;
	for (; i < words.size() && main.size() < 2; ++i) {
		const std::string& w = words[i];
		if (w.starts_with("<<")) {
			if (interpreter) return program + " script";
			break; // a here-document: its text is no argument
		}
		if (w == "<" || w == ">" || w == ">>" || w == "2>" || w == "&>") {
			++i;
			continue;
		}
		if (w.starts_with('>') || w.starts_with("2>") || w.starts_with("1>") || w.starts_with("&>") || w.starts_with('<')) continue;
		if (w == "-" && interpreter) return program + " script";
		if (w.starts_with('-') && w.size() > 1) {
			if (interpreter && (w == "-c" || w == "-e")) return program + " inline script";
			if (low == "cmake" && main.empty() && (w == "--build" || w == "--install" || w == "-S")) {
				main.push_back(w);
				continue;
			}
			// flags that take the next word (git -c k=v, -C dir, -m message, -f file, -o out)
			if (w == "-c" || w == "-C" || w == "-m" || w == "-f" || w == "-o" || w == "-e" || w == "-F") ++i;
			continue;
		}
		main.push_back(w.starts_with('/') || (w.size() > 2 && w[1] == ':') ? below(w, cwd) : w);
	}
	std::string out = program;
	for (const std::string& m : main) out += " " + m;
	return out;
}

} // namespace

std::string command_label(std::string_view command, std::string_view cwd) {
	std::string out = describe_words(command, cwd, 0);
	if (out.empty()) out = one_line(command, 120);
	return one_line(out, 120);
}

std::string tool_label(std::string_view name, const Json& input, std::string_view cwd) {
	if (name == kSkillTool) return "Using skill " + tool_argument(name, input);
	if (name == "Bash" || name == "PowerShell") {
		if (const std::string& d = input["description"].as_string(); !d.empty()) return one_line(d, 120);
		return command_label(input["command"].as_string(), cwd);
	}
	const std::string file = base_name(input["file_path"].as_string().empty() ? input["notebook_path"].as_string() : input["file_path"].as_string());
	if (name == "Read" && !file.empty()) {
		const int64_t offset = input["offset"].is_number() ? static_cast<int64_t>(input["offset"].as_number()) : 0;
		const int64_t limit = input["limit"].is_number() ? static_cast<int64_t>(input["limit"].as_number()) : 0;
		if (offset > 0 && limit > 0) return std::format("Read {}:{}\xE2\x80\x93{}", file, offset, offset + limit - 1);
		if (offset > 0) return std::format("Read {} from line {}", file, offset);
		if (limit > 0) return std::format("Read {}:1\xE2\x80\x93{}", file, limit);
		return "Read " + file;
	}
	if ((name == "Edit" || name == "MultiEdit") && !file.empty()) {
		size_t added = 0, removed = 0;
		if (name == "Edit") {
			added = line_count(input["new_string"].as_string());
			removed = line_count(input["old_string"].as_string());
		} else {
			for (const Json& e : input["edits"].items()) {
				added += line_count(e["new_string"].as_string());
				removed += line_count(e["old_string"].as_string());
			}
		}
		return std::format("Edit {} (+{} \xE2\x88\x92{})", file, added, removed);
	}
	if (name == "Write" && !file.empty()) return std::format("Write {} ({} line{})", file, line_count(input["content"].as_string()),
		line_count(input["content"].as_string()) == 1 ? "" : "s");
	if (name == "NotebookEdit" && !file.empty()) return "Edit " + file;
	if (name == "Grep") {
		std::string out = "Search \"" + one_line(input["pattern"].as_string(), 60) + "\"";
		if (const std::string& p = input["path"].as_string(); !p.empty()) out += " in " + below(p, cwd);
		else if (const std::string& g = input["glob"].as_string(); !g.empty()) out += " in " + g;
		return out;
	}
	if (name == "Glob") {
		std::string out = "Find " + one_line(input["pattern"].as_string(), 80);
		if (const std::string& p = input["path"].as_string(); !p.empty()) out += " in " + below(p, cwd);
		return out;
	}
	if (name == "WebFetch") {
		std::string url = input["url"].as_string();
		if (const size_t scheme = url.find("://"); scheme != std::string::npos) url = url.substr(scheme + 3);
		return "Fetch " + url.substr(0, url.find('/'));
	}
	if (name == "WebSearch") return "Search the web: " + one_line(input["query"].as_string(), 80);
	if (name == "Agent" || name == "Task") {
		const std::string& d = input["description"].as_string();
		const std::string& type = input["subagent_type"].as_string();
		// a teammate: its name says who works ("Revi · Review PlanService")
		if (const std::string who = agent_display_name(type); !who.empty() && !d.empty()) return who + " \xC2\xB7 " + one_line(d, 90);
		if (!d.empty()) return "Agent: " + one_line(d, 90) + (type.empty() ? std::string() : " (" + type + ")");
	}
	const std::string arg = tool_argument(name, input);
	if (name == "TodoWrite" || name == "TaskCreate" || name == "TaskUpdate") return arg;
	// an MCP tool: its own name without the server prefix (mcp__server__tool)
	std::string shown(name);
	if (name.starts_with("mcp__")) {
		const size_t last = name.rfind("__");
		shown = std::string(name.substr(last + 2));
		std::replace(shown.begin(), shown.end(), '_', ' ');
	}
	return arg.empty() ? shown : shown + " " + below(arg, cwd);
}

// ---------------------------------------------------------------------------
//  Skills
// ---------------------------------------------------------------------------

bool is_skill_body(std::string_view text) { return text.starts_with(kSkillBaseDir); }

std::pair<std::string, std::string> split_skill_body(std::string_view text) {
	if (!is_skill_body(text)) return { std::string(), std::string(text) };
	text.remove_prefix(kSkillBaseDir.size());
	const size_t eol = text.find('\n');
	std::string_view dir = text.substr(0, eol);
	while (!dir.empty() && (dir.front() == ' ' || dir.front() == '\t')) dir.remove_prefix(1);
	while (!dir.empty() && (dir.back() == ' ' || dir.back() == '\r')) dir.remove_suffix(1);
	std::string_view body = eol == std::string_view::npos ? std::string_view() : text.substr(eol + 1);
	while (!body.empty() && (body.front() == '\n' || body.front() == '\r')) body.remove_prefix(1);
	return { std::string(dir), std::string(body) };
}

bool parse_command_tags(std::string_view text, std::string& name, std::string& args) {
	auto inner = [&](std::string_view tag) -> std::optional<std::string_view> {
		const std::string open = "<" + std::string(tag) + ">", close = "</" + std::string(tag) + ">";
		const size_t a = text.find(open);
		if (a == std::string_view::npos) return std::nullopt;
		const size_t from = a + open.size(), z = text.find(close, from);
		if (z == std::string_view::npos) return std::nullopt;
		return text.substr(from, z - from);
	};
	const auto command = inner("command-name");
	if (!command) return false;
	std::string_view n = *command;
	while (!n.empty() && (n.front() == '/' || n.front() == ' ')) n.remove_prefix(1);
	while (!n.empty() && n.back() == ' ') n.remove_suffix(1);
	if (n.empty()) return false;
	name = std::string(n);
	const auto a = inner("command-args");
	args = a ? std::string(*a) : std::string();
	return true;
}

// a /name the user typed (the composer's own words, or the tags a transcript keeps): its body
// may come without a Skill call
void Conversation::note_slash(std::string_view text) {
	std::string name, args;
	if (parse_command_tags(text, name, args)) {
		slash_name_ = std::move(name);
		slash_args_ = std::move(args);
		return;
	}
	slash_name_.clear();
	slash_args_.clear();
	if (text.size() < 2 || text.front() != '/' || text[1] == '/' || text[1] == ' ') return;
	const size_t end = text.find_first_of(" \t\n");
	const std::string_view word = text.substr(1, end == std::string_view::npos ? std::string_view::npos : end - 1);
	// "/name", "/plugin:name": no path ("/usr/bin")
	if (word.empty() || word.find('/') != std::string_view::npos) return;
	slash_name_ = std::string(word);
	if (end != std::string_view::npos) {
		std::string_view rest = text.substr(end);
		while (!rest.empty() && std::isspace(static_cast<unsigned char>(rest.front()))) rest.remove_prefix(1);
		slash_args_ = std::string(rest);
	}
}

Block& Conversation::push_skill(const Json& tool_use, const std::string& parent) {
	Block& b = push(Block::Kind::Skill);
	b.tool_name = std::string(kSkillTool);
	b.tool_id = tool_use["id"].as_string();
	b.tool_arg = tool_argument(kSkillTool, tool_use["input"]);
	b.label = tool_label(kSkillTool, tool_use["input"]);
	b.skill_args = tool_use["input"]["args"].as_string();
	b.input_json = tool_use["input"].dump();
	if (!parent.empty()) {
		// a subagent's: who it is (its subagent_type) and the task it was given
		for (const SideTask& t : activity_.tasks()) {
			if (t.tool_use_id != parent) continue;
			b.agent = t.agent_type;
			b.agent_task = t.description;
		}
		if (const int at = find_tool(parent); at >= 0 && b.agent.empty()) {
			if (const auto input = Json::parse(blocks_[static_cast<size_t>(at)].input_json); input && input->is_object()) {
				b.agent = (*input)["subagent_type"].as_string();
				if (b.agent_task.empty()) b.agent_task = (*input)["description"].as_string();
			}
		}
		if (b.agent.empty()) b.agent = "subagent";
	}
	return b;
}

// A user message that is a skill's body: it fills the Skill call it belongs to (the transcript's
// sourceToolUseID, else the call whose result just came), or a /name the user typed; true when
// it was one (it is not shown as a message then).
bool Conversation::apply_skill_body(const Json& line, std::string_view text, const std::string& parent) {
	const bool meta = line["isMeta"].as_bool() || line["isSynthetic"].as_bool() || !line["sourceToolUseID"].as_string().empty();
	const bool marked = is_skill_body(text);
	if (!marked && (!meta || hidden_user_text(text) || text.empty())) return false;
	int at = -1;
	if (const std::string& source = line["sourceToolUseID"].as_string(); !source.empty()) {
		at = find_tool(source);
		if (at >= 0 && blocks_[static_cast<size_t>(at)].kind != Block::Kind::Skill) return false; // another tool's companion
	}
	if (at < 0) {
		if (const auto it = skill_waiting_.find(parent); it != skill_waiting_.end() && it->second < blocks_.size() &&
			blocks_[it->second].kind == Block::Kind::Skill && blocks_[it->second].text.empty())
			at = static_cast<int>(it->second);
	}
	auto [dir, body] = split_skill_body(text);
	if (at < 0) {
		// the user's /name (main agent only), or a body nothing announced: only with the folder
		// line, which only a skill's body starts with (a /compact's summary is synthetic too)
		if (!parent.empty() || !marked) return false;
		Block& b = push(Block::Kind::Skill);
		b.tool_name = std::string(kSkillTool);
		b.tool_arg = slash_name_;
		if (b.tool_arg.empty()) {
			const size_t slash = dir.find_last_of("/\\");
			b.tool_arg = slash == std::string::npos ? dir : dir.substr(slash + 1);
		}
		b.label = "Using skill " + b.tool_arg;
		b.skill_args = slash_args_;
		b.skill_slash = !slash_name_.empty();
		b.state = Block::State::Done;
		b.result = "Loaded by /" + b.tool_arg;
		slash_name_.clear();
		slash_args_.clear();
		at = static_cast<int>(blocks_.size() - 1);
	}
	Block& b = blocks_[static_cast<size_t>(at)];
	b.skill_dir = std::move(dir);
	b.text = std::move(body);
	if (b.state == Block::State::Running) b.state = Block::State::Done;
	++b.revision;
	skill_waiting_.erase(parent);
	return true;
}

// a subagent's line: its Skill calls, their results and bodies, as cards of the main chat (the
// rest of what it does is its activity)
bool Conversation::apply_sub_skill(const std::string& parent, const Json& line) {
	const std::string& type = line["type"].as_string();
	bool changed = false;
	if (type == "assistant") {
		skill_waiting_.erase(parent);
		for (const Json& item : line["message"]["content"].items()) {
			if (item["type"].as_string() != "tool_use" || item["name"].as_string() != kSkillTool) continue;
			if (find_tool(item["id"].as_string()) >= 0) continue;
			push_skill(item, parent);
			changed = true;
		}
		return changed;
	}
	if (type != "user") return false;
	const Json& content = line["message"]["content"];
	if (content.is_string()) return apply_skill_body(line, content.as_string(), parent);
	for (const Json& item : content.items()) {
		const std::string& kind = item["type"].as_string();
		if (kind == "text") {
			changed = apply_skill_body(line, item["text"].as_string(), parent) || changed;
			continue;
		}
		if (kind != "tool_result") continue;
		const int at = find_tool(item["tool_use_id"].as_string());
		if (at < 0 || blocks_[static_cast<size_t>(at)].kind != Block::Kind::Skill) continue;
		Block& b = blocks_[static_cast<size_t>(at)];
		const bool failed = item["is_error"].as_bool();
		b.state = failed ? Block::State::Failed : Block::State::Done;
		b.result = preview(without_error_tags(text_of(item["content"])));
		++b.revision;
		if (!failed && b.text.empty() && b.result.find("(forked execution") == std::string::npos) skill_waiting_[parent] = static_cast<size_t>(at);
		changed = true;
	}
	return changed;
}

bool groupable_tool(const Block& b) {
	if (b.kind != Block::Kind::Tool || b.tool_id.starts_with("task-")) return false;
	static constexpr std::string_view kAlone[] = { "TodoWrite", "TaskCreate", "TaskUpdate", "TaskList", "Agent", "Task", "AskUserQuestion",
		"ExitPlanMode" };
	for (std::string_view n : kAlone) {
		if (b.tool_name == n) return false;
	}
	// a command left running in the background: its card says so, on its own
	return b.input_json.find("\"run_in_background\":true") == std::string::npos;
}

std::vector<ToolGroup> group_tools(const std::vector<Block>& blocks) {
	std::vector<ToolGroup> out;
	size_t i = 0;
	while (i < blocks.size()) {
		if (!groupable_tool(blocks[i])) {
			++i;
			continue;
		}
		ToolGroup g;
		g.first = i;
		size_t j = i, last_tool = i;
		while (j < blocks.size()) {
			if (groupable_tool(blocks[j])) {
				++g.steps;
				last_tool = j;
				++j;
				continue;
			}
			// thinking between two steps belongs to the group
			if (blocks[j].kind == Block::Kind::Thinking) {
				size_t k = j;
				while (k < blocks.size() && blocks[k].kind == Block::Kind::Thinking) ++k;
				if (k < blocks.size() && groupable_tool(blocks[k])) {
					j = k;
					continue;
				}
			}
			break;
		}
		g.end = last_tool + 1;
		if (g.steps >= 2) {
			g.shown = g.first;
			for (size_t k = g.first; k < g.end; ++k) {
				if (blocks[k].kind == Block::Kind::Tool && blocks[k].state == Block::State::Failed && !g.failed) {
					g.failed = true;
					g.shown = k;
				}
			}
			if (blocks[last_tool].state == Block::State::Running) {
				g.running = true;
				g.shown = last_tool;
			}
			out.push_back(g);
		}
		i = g.end;
	}
	return out;
}

bool folded_step(const Block& b) {
	switch (b.kind) {
	case Block::Kind::Thinking:
	case Block::Kind::Result: return true;
	// a background task's card: in the flow while it runs (its live line says so), in the footer once it ended
	case Block::Kind::Tool: return !b.tool_id.starts_with("task-") || b.state != Block::State::Running;
	default: return false;
	}
}

std::vector<TurnInfo> turns_of(const std::vector<Block>& blocks) {
	std::vector<TurnInfo> out;
	TurnInfo t;
	auto close = [&](size_t end) {
		t.end = end;
		if (t.end > t.first) out.push_back(t);
	};
	for (size_t i = 0; i < blocks.size(); ++i) {
		const Block& b = blocks[i];
		if (b.kind == Block::Kind::User) {
			close(i);
			t = TurnInfo{};
			t.first = i + 1;
			continue;
		}
		switch (b.kind) {
		case Block::Kind::Text:
			if (b.agent.empty()) t.answer = i; // a teammate's report is not the turn's answer (its footer stays under the speaker's)
			break;
		case Block::Kind::Result:
			// the end of a turn: what comes next (Claude answering on its own, a task that ended) is a new one
			t.result = i;
			close(i + 1);
			t = TurnInfo{};
			t.first = i + 1;
			continue;
		case Block::Kind::Thinking: ++t.thoughts; break;
		case Block::Kind::Skill:
			++t.skills;
			if (b.state == Block::State::Failed) ++t.failed;
			break;
		case Block::Kind::Tool:
			if (!folded_step(b)) break;
			if (b.tool_id.starts_with("task-")) {
				++t.background;
				if (b.state == Block::State::Failed) ++t.failed;
				break;
			}
			if (b.tool_name == "Agent" || b.tool_name == "Task") ++t.handoffs;
			else if (b.tool_name == "TodoWrite" || b.tool_name == "TaskCreate" || b.tool_name == "TaskUpdate" || b.tool_name == "TaskList") ++t.plans;
			else ++t.steps;
			if (b.state == Block::State::Failed) ++t.failed;
			if (b.state == Block::State::Running) ++t.running;
			break;
		default: break;
		}
	}
	close(blocks.size());
	return out;
}

std::string turn_footer(const TurnInfo& t, const std::vector<Block>& blocks) {
	std::vector<std::string> parts;
	if (t.steps) parts.push_back(std::format("\xF0\x9F\x9B\xA0 {} step{}", t.steps, t.steps == 1 ? "" : "s")); // 🛠
	if (t.skills) parts.push_back(std::format("\xF0\x9F\xA7\xA9 {} skill{}", t.skills, t.skills == 1 ? "" : "s")); // 🧩
	if (t.failed) parts.push_back(std::format("{} failed", t.failed));
	if (t.thoughts) parts.push_back("\xF0\x9F\x92\xAD thought"); // 💭
	if (t.handoffs) parts.push_back(std::format("\xF0\x9F\x93\xA3 {} hand-off{}", t.handoffs, t.handoffs == 1 ? "" : "s")); // 📣
	if (t.plans && !t.steps) parts.push_back("\xF0\x9F\x93\x8B plan updated"); // 📋
	if (t.background) parts.push_back(std::format("{} background task{} \xE2\x9C\x93", t.background, t.background == 1 ? "" : "s"));
	// the time and the cost of the turn, from its "Done" line
	if (t.result != TurnInfo::kNone && t.result < blocks.size()) {
		std::string_view line = blocks[t.result].text;
		size_t at = 0;
		while (at <= line.size()) {
			const size_t next = line.find(" \xC2\xB7 ", at);
			const std::string_view part = line.substr(at, next == std::string_view::npos ? std::string_view::npos : next - at);
			if (part.ends_with(" s") || part.starts_with("$") || part.starts_with("<$") || (part.find("m ") != std::string_view::npos && part.ends_with("s")))
				parts.emplace_back(part);
			if (next == std::string_view::npos) break;
			at = next + 4;
		}
	}
	std::string out;
	for (const std::string& p : parts) out += (out.empty() ? "" : " \xC2\xB7 ") + p;
	return out;
}

std::string format_turn(const TurnStats& s) {
	std::string out = s.error ? "✕ Turn failed" : "✓ Done";
	if (s.turns > 0) out += std::format(" · {} turn{}", s.turns, s.turns == 1 ? "" : "s");
	if (s.seconds > 0.0) out += s.seconds >= 60.0 ? std::format(" · {}m {:02}s", static_cast<int>(s.seconds) / 60, static_cast<int>(s.seconds) % 60)
											   : std::format(" · {:.1f} s", s.seconds);
	if (s.cost_usd >= 0.01) out += std::format(" · ${:.2f}", s.cost_usd);
	else if (s.cost_usd > 0.0) out += " · <$0.01";
	if (s.input_tokens || s.output_tokens) out += std::format(" · {} in / {} out", humanize_tokens(s.input_tokens), humanize_tokens(s.output_tokens));
	return out;
}

namespace {
std::string (*g_agent_namer)(std::string_view) = nullptr;
}

std::string agent_display_name(std::string_view subagent_type) { return g_agent_namer ? g_agent_namer(subagent_type) : std::string(); }
void set_agent_namer(std::string (*namer)(std::string_view)) { g_agent_namer = namer; }

std::vector<std::string> agent_argv(std::string_view resume_id, std::string_view model, std::string_view permission_mode,
	std::string_view agents_file, std::string_view agent, const std::vector<std::string>& add_dirs) {
	const char* override_cmd = brand::env(kCommandEnv);
	const std::string cmd = override_cmd && *override_cmd ? override_cmd : "claude";
	std::vector<std::string> args = { "-p", "--input-format", "stream-json", "--output-format", "stream-json", "--verbose",
		"--include-partial-messages", "--permission-prompt-tool", "stdio" };
	if (!resume_id.empty()) {
		args.emplace_back("--resume");
		args.emplace_back(resume_id);
	}
	if (!model.empty()) {
		args.emplace_back("--model");
		args.emplace_back(model);
	}
	if (!permission_mode.empty()) {
		args.emplace_back("--permission-mode");
		args.emplace_back(permission_mode);
	}
	if (!agents_file.empty()) {
		args.emplace_back("--agents");
		args.emplace_back(agents_file);
	}
	if (!agent.empty()) {
		args.emplace_back("--agent");
		args.emplace_back(agent);
	}
	// the workspace's other folders: Claude Code reads and edits them as it does its own
	for (const std::string& dir : add_dirs) {
		if (dir.empty()) continue;
		args.emplace_back("--add-dir");
		args.emplace_back(dir);
	}
	// run directly: the PATH of the login shell is already ours (core/environment),
	// and on Windows Process finds claude.exe / claude.cmd through PATHEXT
	std::vector<std::string> argv = command_words(cmd);
	argv.insert(argv.end(), args.begin(), args.end());
	return argv;
}

namespace {

std::string_view between(std::string_view text, std::string_view open, std::string_view close) {
	const size_t a = text.find(open);
	if (a == std::string_view::npos) return {};
	const size_t from = a + open.size();
	const size_t b = text.find(close, from);
	return text.substr(from, b == std::string_view::npos ? std::string_view::npos : b - from);
}

std::string trim_copy(std::string_view s) {
	while (!s.empty() && (s.front() == ' ' || s.front() == '\n' || s.front() == '\r' || s.front() == '\t')) s.remove_prefix(1);
	while (!s.empty() && (s.back() == ' ' || s.back() == '\n' || s.back() == '\r' || s.back() == '\t')) s.remove_suffix(1);
	return std::string(s);
}

// &amp; &lt; &gt; &quot; &#39;: the summary is XML text
std::string xml_unescape(std::string_view s) {
	std::string out;
	out.reserve(s.size());
	for (size_t i = 0; i < s.size(); ++i) {
		if (s[i] != '&') {
			out += s[i];
			continue;
		}
		static const std::pair<std::string_view, char> named[] = { { "&amp;", '&' }, { "&lt;", '<' }, { "&gt;", '>' }, { "&quot;", '"' }, { "&#39;", '\'' }, { "&apos;", '\'' } };
		bool done = false;
		for (const auto& [entity, c] : named) {
			if (s.substr(i, entity.size()) == entity) {
				out += c;
				i += entity.size() - 1;
				done = true;
				break;
			}
		}
		if (!done) out += '&';
	}
	return out;
}

int64_t number_in(std::string_view text, std::string_view tag) {
	const std::string open = "<" + std::string(tag) + ">", close = "</" + std::string(tag) + ">";
	const std::string value = trim_copy(between(text, open, close));
	if (value.empty()) return -1;
	int64_t n = 0;
	for (char c : value) {
		if (c < '0' || c > '9') return -1;
		n = n * 10 + (c - '0');
	}
	return n;
}

} // namespace

std::vector<UserPiece> split_task_notifications(std::string_view text) {
	std::vector<UserPiece> pieces;
	auto add_text = [&](std::string_view t) {
		std::string trimmed = trim_copy(t);
		if (!trimmed.empty()) pieces.push_back({ false, std::move(trimmed), {} });
	};
	constexpr std::string_view kOpen = "<task-notification>", kClose = "</task-notification>";
	size_t at = 0;
	while (at < text.size()) {
		const size_t open = text.find(kOpen, at);
		if (open == std::string_view::npos) {
			add_text(text.substr(at));
			break;
		}
		add_text(text.substr(at, open - at));
		const size_t body_from = open + kOpen.size();
		const size_t close = text.find(kClose, body_from);
		const std::string_view body = text.substr(body_from, close == std::string_view::npos ? std::string_view::npos : close - body_from);
		UserPiece piece;
		piece.note = true;
		TaskNote& t = piece.task;
		t.task_id = trim_copy(between(body, "<task-id>", "</task-id>"));
		t.tool_use_id = trim_copy(between(body, "<tool-use-id>", "</tool-use-id>"));
		t.status = trim_copy(between(body, "<status>", "</status>"));
		t.summary = xml_unescape(trim_copy(between(body, "<summary>", "</summary>")));
		t.output_file = trim_copy(between(body, "<output-file>", "</output-file>"));
		t.result = clean_agent_report(xml_unescape(trim_copy(between(body, "<result>", "</result>"))));
		const std::string_view usage = between(body, "<usage>", "</usage>");
		t.tokens = number_in(usage.empty() ? body : usage, "subagent_tokens");
		if (t.tokens < 0) t.tokens = number_in(usage.empty() ? body : usage, "total_tokens");
		t.duration_ms = number_in(usage.empty() ? body : usage, "duration_ms");
		t.tool_uses = number_in(usage.empty() ? body : usage, "tool_uses");
		pieces.push_back(std::move(piece));
		at = close == std::string_view::npos ? text.size() : close + kClose.size();
	}
	return pieces;
}

std::string clean_agent_report(std::string_view text) {
	std::string out(text);
	// "agentId: a1b2 (use SendMessage ...)" and "<usage>...</usage>": the harness's, not the agent's
	for (const std::string_view mark : { std::string_view("\nagentId:"), std::string_view("\n<usage>"), std::string_view("agentId: ") }) {
		const size_t at = out.find(mark);
		if (at != std::string::npos && (mark.front() == '\n' || at == 0)) out.erase(at);
	}
	return trim_copy(out);
}

std::string describe_task(const TaskNote& t) {
	std::string out = t.status.empty() ? std::string("finished") : t.status;
	if (t.duration_ms >= 0) {
		const int64_t s = t.duration_ms / 1000;
		out += s >= 60 ? std::format(" · {}m {:02}s", s / 60, s % 60) : std::format(" · {:.1f} s", static_cast<double>(t.duration_ms) / 1000.0);
	}
	if (t.tokens >= 0) out += " · " + humanize_tokens(t.tokens) + " tokens";
	if (t.tool_uses >= 0) out += std::format(" · {} tool{}", t.tool_uses, t.tool_uses == 1 ? "" : "s");
	return out;
}

} // namespace ed::session

namespace ed::session {

// The neutral events of another engine, written as the stream-json lines the model reads: one
// model of the conversation for every engine.
bool Conversation::apply(const engine::Event& e) {
	using Kind = engine::Event::Kind;
	auto parent = [&] { return e.parent.empty() ? Json() : Json(e.parent); };
	auto assistant = [&](Json block) {
		Json content = Json::array();
		content.push(std::move(block));
		const std::string id = e.id.empty() ? std::format("ev_{}", size()) : e.id;
		return apply(Json::object({ { "type", "assistant" }, { "message", Json::object({ { "id", id }, { "role", "assistant" }, { "content", std::move(content) } }) },
			{ "parent_tool_use_id", parent() } }));
	};
	switch (e.kind) {
	case Kind::Line:
	case Kind::ApprovalRequest: return apply(e.json);
	case Kind::Init:
		return apply(Json::object({ { "type", "system" }, { "subtype", "init" }, { "session_id", e.session_id }, { "model", e.model }, { "cwd", e.cwd } }));
	case Kind::Text: return assistant(Json::object({ { "type", "text" }, { "text", e.text } }));
	case Kind::Thinking: return assistant(Json::object({ { "type", "thinking" }, { "thinking", e.text } }));
	case Kind::ToolStarted: return assistant(Json::object({ { "type", "tool_use" }, { "id", e.id }, { "name", e.name }, { "input", e.json } }));
	case Kind::ToolFinished: {
		Json content = Json::array();
		content.push(Json::object({ { "type", "tool_result" }, { "tool_use_id", e.id }, { "content", e.text }, { "is_error", e.error } }));
		return apply(Json::object({ { "type", "user" }, { "message", Json::object({ { "role", "user" }, { "content", std::move(content) } }) },
			{ "parent_tool_use_id", parent() } }));
	}
	case Kind::TaskStarted:
		return apply(Json::object({ { "type", "system" }, { "subtype", "task_started" }, { "task_id", e.id }, { "tool_use_id", e.tool_id },
			{ "description", e.name }, { "subagent_type", e.agent_type }, { "is_backgrounded", e.background },
			{ "task_type", e.agent_type.empty() ? "local_bash" : "local_agent" } }));
	case Kind::TaskProgress:
		return apply(Json::object({ { "type", "system" }, { "subtype", "task_progress" }, { "task_id", e.id }, { "tool_use_id", e.tool_id },
			{ "description", e.text } }));
	case Kind::TaskEnded:
		return apply(Json::object({ { "type", "system" }, { "subtype", "task_notification" }, { "task_id", e.id }, { "tool_use_id", e.tool_id },
			{ "status", e.error ? "failed" : "completed" }, { "summary", e.text } }));
	case Kind::TurnResult:
		return apply(Json::object({ { "type", "result" }, { "subtype", e.error ? "error" : "success" }, { "is_error", e.error },
			{ "total_cost_usd", e.cost_usd }, { "duration_ms", static_cast<double>(e.duration_ms) },
			{ "usage", Json::object({ { "output_tokens", static_cast<double>(e.tokens) } }) } }));
	case Kind::Notice: add_notice(e.text, e.error); return true;
	case Kind::Ready:
	case Kind::Title:
	case Kind::Commands:
	case Kind::McpStatus:
	case Kind::AuthUrl:
	case Kind::Status:
	case Kind::OpResult:
	case Kind::Exited: return false; // the session's business, not the conversation's
	}
	return false;
}

} // namespace ed::session
