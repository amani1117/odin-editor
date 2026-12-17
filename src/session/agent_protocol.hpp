// Claude Code's headless protocol, the pure part (no widgets, no process):
//
//   claude -p --input-format stream-json --output-format stream-json --verbose
//          --include-partial-messages --permission-prompt-tool stdio
//
// stdout is one JSON object per line: "system" (init, hooks), "stream_event"
// (partial message chunks: text and thinking deltas, tool input), "assistant"
// and "user" messages (whole content blocks, tool results), "result" (end of a
// turn: cost, tokens, duration) and "control_request" (Claude asks the host:
// can_use_tool). stdin takes "user" messages and the host's "control_request"
// (initialize, interrupt, set_permission_mode, set_model) and
// "control_response" (the answer to can_use_tool).
//
// A Conversation turns those lines (and the lines of a saved .jsonl
// transcript, which have the same "user" / "assistant" shape) into the blocks
// the chat view paints.
#pragma once

#include "engine/engine.hpp"

#include "session/activity.hpp"
#include "session/builds.hpp"
#include "session/attachments.hpp"
#include "session/tool_patterns.hpp"
#include "core/json.hpp"

#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace ed::session {

namespace fs = std::filesystem;

// an image of a user message: one the composer sent (its bytes), or one of a transcript
// (base64, decoded when it is shown)
struct BlockImage {
	std::string name;       // "shot.png", "image 1"
	std::string media_type; // image/png...
	std::string data;       // the bytes, or base64 text when `base64`; empty: too much to keep
	bool base64 = false;
};
using BlockImageRef = std::shared_ptr<const BlockImage>;

// text without the "[image: name]" lines older editors put under a message with images
std::string without_image_lines(std::string_view text);

struct Block {
	// Skill: a skill Claude (or a subagent, or the user's /name) loaded: tool_name "Skill", tool_arg
	// its name, text the body Claude Code injected (the SKILL.md without its frontmatter)
	enum class Kind : uint8_t { User, Text, Thinking, Tool, Approval, Result, Notice, Error, Skill };
	enum class State : uint8_t { Running, Done, Failed };
	enum class Answer : uint8_t { Pending, Allowed, AlwaysAllowed, Denied, Expired };

	Kind kind = Kind::Text;
	std::string text;      // markdown (text, thinking, user), the result line, a notice
	// tools
	std::string tool_name; // "Edit"
	std::string tool_arg;  // "src/app/main.cpp", "git status"
	std::string label;     // what the step does, for its card ("Locate summary line builders", "Read main.cpp:10–40")
	std::string tool_id;
	std::string result;    // the head of the tool's output
	size_t result_chars = 0; // the whole output's size (what it put into the context)
	int64_t context_used = 0; // a Result: the context window when the turn ended (0 not known; session/context_edit)
	std::vector<BlockImageRef> images; // a user message's images, shown above its text
	State state = State::Running;
	bool collapsed = true;
	// approvals (can_use_tool)
	std::string request_id;
	std::string input_json;       // the tool input, sent back as updatedInput
	std::string suggestions_json; // permission_suggestions, sent back for "always"
	// who asks: "" the session's own agent; a subagent / background agent / teammate: its agent_id
	// (can_use_tool's agent_id), its subagent_type in `agent` when the activity knows it
	std::string agent_id;
	// the control request: "" can_use_tool; "elicitation" an MCP server asks for input (input_json:
	// its requested_schema; Allow accepts, Deny declines)
	std::string request_kind;
	Answer answer = Answer::Pending;
	// an ACP agent's request offering allow_always: "Always allow…" (once the editor's rule is kept)
	// answers it with that option, not allow_once
	bool acp_always = false;
	// a prompt of ANOTHER session shown here (a delegated teammate's, in its caller's chat inside its
	// bubble: flow/flow_center): that session's key and the prompt's request id there. Answering it
	// answers that one (AgentSession's forwarder); its state follows that one's.
	std::string forward_key, forward_id;
	// streaming bookkeeping
	std::string message_id;
	bool streamed = false; // filled by deltas, waiting for its whole message
	// when it was said (Unix seconds): the transcript line's timestamp, else its arrival; 0 unknown
	int64_t when = 0;
	// a teammate's report (Text): the subagent_type of the agent that wrote it ("" the session's
	// own speaker) and the task it was given; tool_id "report-<tool_use_id>"; state Failed: it failed
	std::string agent, agent_task;
	// a bot's report shown friendly (flow/flow_center): `text` its answer folded ("▸ details" and the
	// chips), `expanded` the same with its details open (files, risks, questions, the raw report),
	// shown while `collapsed` is false; `raw_report` the report as it came (its STATUS, "Copy Raw Report")
	std::string expanded, raw_report;
	// a skill (Kind::Skill): the folder Claude Code loaded it from ("Base directory for this
	// skill: ..."; empty when it did not say), its arguments, the tools it allows (when the line
	// said), and whether the user typed it (/name) rather than Claude calling the Skill tool
	std::string skill_dir, skill_args;
	std::vector<std::string> skill_tools;
	bool skill_slash = false;
	// bumped on every change: the view re-lays the block out
	uint32_t revision = 0;
};

// "2026-11-24T23:16:20.123Z" -> Unix seconds (UTC); 0 when it is not such a time
int64_t parse_iso_time(std::string_view text);
// a message's time as a chat shows it, in local time: "15:27" today, "24 Nov 15:27" another day
// (`now`: the current Unix time, for "today")
std::string chat_time(int64_t when, int64_t now);

struct SessionInfo {
	std::string session_id, model, permission_mode, cwd;
};

// What Odin itself put into a turn's prompt besides the user's words (AgentSession::send), in
// characters: the engine switch's handoff, the editor's instructions (the system prompt: Claude Code
// gets it at its start, an ACP agent before its first message), the bot's carried persona, the
// skills carried with it, anything else. tokens(): an ESTIMATE, chars / 4.
struct Injected {
	int64_t handoff = 0, instructions = 0, persona = 0, skills = 0, other = 0;
	int64_t total() const { return handoff + instructions + persona + skills + other; }
	static int64_t tokens(int64_t chars) { return (chars + 3) / 4; }
	Injected& operator+=(const Injected& o) {
		handoff += o.handoff;
		instructions += o.instructions;
		persona += o.persona;
		skills += o.skills;
		other += o.other;
		return *this;
	}
};

struct TurnStats {
	bool error = false;
	int turns = 0;
	double seconds = 0.0, cost_usd = 0.0;
	// input_tokens: ALL the input of the turn (fresh + cache read + cache write), as before;
	// fresh_input the part not read from / written to the cache
	int64_t input_tokens = 0, output_tokens = 0;
	int64_t fresh_input = 0, cache_read = 0, cache_write = 0;
	// the context window when the turn ended: what it holds (the turn's LAST model call's input, not
	// the sum of its calls) and its size (0 unknown: the engine did not say)
	int64_t context_used = 0, context_size = 0;
	// compactions so far in the session (compact_boundary), and the last one's size before it
	int compactions = 0;
	int64_t compact_pre_tokens = 0;
	std::string model;       // the model that answered ("" not said)
	Injected injected;       // what Odin added to the prompts of this turn (AgentSession)
	ToolStats tools;         // how the turn used its tools (session/tool_patterns)
	std::string stop_reason; // "end_turn", "max_tokens", "refusal", "cancelled" (ACP's stopReason; Claude's stop_reason)
};

// How full the session's context window is, kept up to date while a turn works (Claude Code: each
// assistant message's usage; ACP: each usage_update) and at its end.
struct ContextUsage {
	int64_t used = 0;          // tokens in the window now (0 unknown / just compacted)
	int64_t size = 0;          // the window (0 unknown: AgentSession fills an estimate)
	int compactions = 0;       // compact_boundary lines seen
	int64_t last_pre_tokens = 0; // the last compaction: the context it summarized
	std::string last_trigger;  // "auto" / "manual"
	bool compacted = false;    // a compaction is the last thing seen (used is not known again yet)
	uint32_t revision = 0;     // bumped on every change
};
// One compaction (compact_boundary): for the usage log
struct Compaction {
	std::string trigger; // "auto" | "manual"
	int64_t pre_tokens = 0;
};
// the input a model call's `usage` counts (input + cache read + cache creation; ACP-shaped keys too)
int64_t usage_context_tokens(const Json& usage);
// tokens in a few characters: "950", "1.2k", "128k", "1M", "1.5M"
std::string short_tokens(int64_t tokens);
// how full the window is, rounded (-1: its size is not known)
int context_percent(int64_t used, int64_t size);
// the context meter's text: "64% · 128k/200k"; the size unknown: "128k"; nothing known: ""
std::string context_label(int64_t used, int64_t size);

// The engine switch's handoff (session/handoff.hpp): the conversation so far, sent unseen before a
// message to the engine that took the session over.
// <odin_handoff from="Claude Code" file="...">\n<prompt>\n</odin_handoff>: what AgentSession sends first
std::string handoff_wrap(const std::string& from_engine, const std::string& file, const std::string& prompt);

// A message read back from a transcript that starts with a handoff: the rest of it (the user's own
// words) and, in from / file, where the conversation came from. nullopt: not one.
struct Unwrapped {
	std::string rest, from, file;
};
std::optional<Unwrapped> handoff_unwrap(std::string_view text);

class Conversation {
public:
	// one line of the stream or of a transcript; returns true when blocks changed
	bool apply(const Json& line);
	// a typed event of an engine whose wire format is not stream-json (engine/engine.hpp):
	// mapped onto the same model
	bool apply(const engine::Event& event);
	bool apply_line(std::string_view text);

	const std::vector<Block>& blocks() const { return blocks_; }
	Block& block(size_t index) { return blocks_[index]; }
	size_t size() const { return blocks_.size(); }
	// the user's own message, shown at once (the stream does not echo it)
	void add_user(std::string text, std::vector<BlockImageRef> images = {});
	void add_notice(std::string text, bool error = false);
	void clear();

	const SessionInfo& info() const { return info_; }
	// the engine behind the conversation changed (AgentSession::switch_engine): its session, model and
	// mode were the old engine's; the blocks stay
	void forget_session() { info_ = {}; }
	const TurnStats& last_turn() const { return last_turn_; }
	// AgentSession: what Odin injected into this turn's prompts, on its stats
	void note_injected(const Injected& injected) { last_turn_.injected = injected; }
	// the context window now (session/agent_protocol: usage, compact_boundary, ACP's context_usage)
	const ContextUsage& context() const { return context_; }
	// compactions seen since the last call (live ones: AgentSession logs them)
	std::vector<Compaction> take_compactions() { return std::exchange(compactions_, {}); }
	// how the session uses its tools: its totals so far (each turn's: last_turn().tools)
	const ToolStats& tool_totals() const { return tools_.session(); }
	// a new context starts (the engine switch, a fresh restart): nothing in it yet, its size unknown;
	// what was read before is no longer in it (the compactions counted stay)
	void reset_context();
	// a "result" arrived since the last call (the turn is over)
	bool take_turn_finished();
	void add_report(const std::string& tool_use_id, std::string text, bool failed);
	// a delegated teammate's report (flow/): its speaker and the task line given, not read from the call
	void add_report(const std::string& tool_use_id, std::string text, bool failed, const std::string& agent, const std::string& task);
	// the approval block of a control request, -1 when none
	int approval_index(std::string_view request_id) const;
	// approvals still waiting for the user (any agent's); a prompt shown for another session
	// (forward_key) counts there, not here, unless `forwarded`
	size_t pending_approvals(bool forwarded = false) const;
	// the block showing another session's prompt (forward_key / forward_id), -1 when none
	int forwarded_index(std::string_view key, std::string_view request_id) const;
	// another session's prompt, shown here: a copy of `approval` (its answer buttons answer it there)
	size_t add_forwarded(Block approval);
	// files the session wrote (Edit / Write / MultiEdit / NotebookEdit), in order, with counts
	const std::vector<std::pair<std::string, int>>& edited() const { return edited_; }
	// folders shell commands moved to or ran git in (cd X, git -C X), as written
	const std::vector<std::string>& touched_dirs() const { return touched_dirs_; }
	// a tool that edits files finished since the last call (the changes pane refreshes)
	bool take_files_touched();
	// the first prompt, shortened (a session's title)
	const std::string& title() const { return title_; }
	// the first prompt as typed (its start: a title is derived from it)
	const std::string& first_prompt() const { return prompt_; }
	// what the session is doing: its step, its subagents and background commands (session/activity)
	Activity& activity() { return activity_; }
	const Activity& activity() const { return activity_; }
	// the builds and tests it (and its subagents) ran (session/builds)
	BuildLog& builds() { return builds_; }
	const BuildLog& builds() const { return builds_; }
	// nothing runs any more (a saved transcript, the process ended)
	void settle();

private:
	Block& push(Block::Kind kind);
	int64_t line_time_ = 0; // the timestamp of the line being applied (0: none, now)
	void apply_stream_event(const Json& event);
	void apply_assistant(const Json& message);
	void apply_user(const Json& line);
	void apply_result(const Json& line);
	void apply_control_request(const Json& line);
	void apply_control_cancel(const Json& line);
	// skills: a Skill call (the main agent's or a subagent's: `parent`), its body after its result,
	// a /name the user typed; true when blocks changed
	Block& push_skill(const Json& tool_use, const std::string& parent);
	bool apply_skill_body(const Json& line, std::string_view text, const std::string& parent);
	bool apply_sub_skill(const std::string& parent, const Json& line);
	void note_slash(std::string_view text);
	// a pending approval asked by a background agent (or a teammate) that still runs: it outlives
	// the main agent's turn
	bool outlives_turn(const Block& approval) const;
	// the prompts still pending, moved under the blocks after them (at a turn's end)
	void keep_prompts_last();
	uint32_t moved_revision_ = 0x80000000u; // the revisions of moved blocks: never one a view saw
	void note_edit(const std::string& name, const Json& input);
	// the cards of Agent / Bash calls that run in the background follow their task
	void sync_side_cards();
	int find_tool(std::string_view id) const;
	// a tool's argument, paths shown relative to where the session runs
	std::string argument(std::string_view name, const Json& input) const;

	std::vector<Block> blocks_;
	size_t image_bytes_ = 0; // the images' bytes kept (a transcript can hold many)
	SessionInfo info_;
	TurnStats last_turn_;
	ContextUsage context_;
	ToolPatterns tools_;
	std::vector<Compaction> compactions_;
	void note_context(int64_t used, int64_t size);
	bool turn_finished_ = false, files_touched_ = false;
	std::vector<std::pair<std::string, int>> edited_;
	std::vector<std::string> touched_dirs_;
	std::string title_, prompt_;
	Activity activity_;
	BuildLog builds_;
	uint32_t synced_tasks_ = UINT32_MAX;
	// skills: the Skill call whose body comes next, per agent ("" the main one), and the /name
	// the user typed last (its body may follow without a Skill call)
	std::unordered_map<std::string, size_t> skill_waiting_;
	std::string slash_name_, slash_args_;
	// partial messages: the message being streamed and its blocks by content index
	std::string stream_message_;
	std::unordered_map<int, size_t> stream_blocks_;
	std::unordered_map<int, std::string> stream_tool_input_;
};

// ---- lines the host writes on stdin ----
// A delegated session's prompts in its caller's chat (flow/flow_center): every approval of `callee`
// still pending gets a card in `caller` (once), speaking as `agent` (the teammate) with `task` on it
// ("on Antigravity · gemini-…") and `agent_id` (the delegation's task: its bubble, its Background
// card); a card whose prompt was answered / withdrawn there follows. True when `caller` changed.
struct ForwardFace {
	std::string key;      // the callee session's key
	std::string agent;    // the teammate's id
	std::string agent_id; // the caller's task of the delegation ("dlg-d1")
	std::string task;     // "on Antigravity · gemini-3-flash"
};
// what an edit an approval asks for changes (Edit: old_string / new_string; MultiEdit: its edits;
// Write: content): "- old line" / "+ new line", at most `max_lines` ("… N more lines"); "" none
std::string approval_diff(std::string_view tool, std::string_view input_json, size_t max_lines = 12);
bool sync_forwarded(const Conversation& callee, Conversation& caller, const ForwardFace& face);
// the delegation is over: its cards still pending in the caller expire. True when one did.
bool expire_forwarded(Conversation& caller, std::string_view key);

std::string user_message_line(std::string_view text);
// with images: content blocks, the images first, then the text
std::string user_message_line(std::string_view text, const std::vector<ImageAttachment>& images);
std::string control_request_line(std::string_view request_id, Json request);
// a control line (control_request / control_response / control_cancel_request, either way) in one
// line for the application log: its subtype, request id, tool, asking agent, answer; never a
// prompt, an input or a reason's words. "" for any other line. direction: "in" / "out"
std::string control_log_line(std::string_view direction, const Json& line);
// the answer to can_use_tool
// the answer to an MCP elicitation (control request "elicitation"): accept with the content built
// from its requested_schema (each property's default; a boolean false, an enum its first value),
// or decline
std::string elicitation_response_line(std::string_view request_id, bool accept, std::string_view schema_json);
std::string permission_response_line(std::string_view request_id, bool allow, std::string_view input_json,
	std::string_view suggestions_json, bool always, std::string_view deny_message = {});

// AskUserQuestion: Claude's questions come as a can_use_tool request for that tool; the host
// answers "allow" with the input plus `answers` ({question text: answer}) — Claude Code then
// tells Claude "Your questions have been answered: ...". Allowed without answers, Claude reads
// "The user did not answer the questions."
inline constexpr std::string_view kAskTool = "AskUserQuestion";
struct AskOption {
	std::string label, description, preview;
	bool recommended = false; // its label ends with "(Recommended)" (shown without it)
};
struct AskQuestion {
	std::string question, header;
	bool multi = false;
	std::vector<AskOption> options;
};
std::vector<AskQuestion> ask_questions(std::string_view input_json);
// what is sent for one question: the labels picked (", " between them), then the typed text
std::string ask_answer(const AskQuestion& question, const std::vector<size_t>& picked, std::string_view other);
// the answer to the can_use_tool of AskUserQuestion
std::string question_response_line(std::string_view request_id, std::string_view input_json,
	const std::vector<std::pair<std::string, std::string>>& answers);

// "src/app/main.cpp", "git status -s", "**/*.cpp": what a tool works on, for its card
std::string tool_argument(std::string_view name, const Json& input);
bool is_edit_tool(std::string_view name);
// What a step does, in words for its card: Claude's description of a command, else the
// command's program and main argument; "Read main.cpp:10–40", "Edit main.cpp (+3 −1)",
// "Search \"foo\" in src/". `cwd`: the session's folder (paths below it are shown relative).
std::string tool_label(std::string_view name, const Json& input, std::string_view cwd = {});
// a subagent type -> the name of the teammate it is ("revi" -> "Revi"; "" when none): set by the team
std::string agent_display_name(std::string_view subagent_type);
void set_agent_namer(std::string (*namer)(std::string_view subagent_type));
// a shell command in a few words: a leading `cd dir;` / `cd /d C:\x &&` / Set-Location left out,
// the first program and its main arguments ("git commit", "cmake --build build", "python3 script")
std::string command_label(std::string_view command, std::string_view cwd = {});

// Consecutive tool steps (no text between them, thinking allowed) shown as one row.
struct ToolGroup {
	size_t first = 0, end = 0; // blocks [first, end)
	size_t steps = 0;          // the tool blocks in it
	bool running = false;      // its last step runs
	bool failed = false;
	size_t shown = 0;          // the step the row names first: the running / failed one, else `first`
};
// a step that can be grouped: not the plan, an agent, a question, a background command, a task card
bool groupable_tool(const Block& block);
// the groups of two steps or more, in order
std::vector<ToolGroup> group_tools(const std::vector<Block>& blocks);
// A turn of the conversation: what Claude did after one message of the user. Its steps
// (thinking, tools, hand-offs, the plan) fold under its last answer as one footer line;
// background task cards, questions, errors and the answers stay in the flow.
struct TurnInfo {
	static constexpr size_t kNone = static_cast<size_t>(-1);
	size_t first = 0, end = 0;  // blocks [first, end): after the user's message, up to the next one
	size_t answer = kNone;      // its last answer (Text): the footer goes under it
	size_t result = kNone;      // its "Done" line (Result), folded into the footer
	size_t steps = 0, failed = 0, running = 0, thoughts = 0, handoffs = 0, background = 0, plans = 0; // background: tasks that ended; plans: plan updates
	size_t skills = 0; // skills loaded (Kind::Skill)
	bool finished() const { return result != kNone; }
};
// a block folded into its turn's footer (shown only when the turn is opened)
bool folded_step(const Block& block);
std::vector<TurnInfo> turns_of(const std::vector<Block>& blocks);
// the footer: "🛠 9 steps · 🧩 1 skill · 💭 thought · 📣 2 hand-offs · 16.5 s · $0.41"
std::string turn_footer(const TurnInfo& turn, const std::vector<Block>& blocks);

// ---- skills, as Claude Code 2.1 writes them ----
// The Skill tool: tool_use {"name":"Skill","input":{"skill":"name" | "plugin:name","args":"..."}},
// its tool_result "Launching skill: name" (an error: "Unknown skill: x"), then a user message
// with the body: "Base directory for this skill: <dir>\n\n<SKILL.md without frontmatter>"
// (a transcript: isMeta, sourceToolUseID = the call; stream-json: isSynthetic, nothing else
// ties it to the call, it comes right after the result). A subagent's: the same lines with its
// parent_tool_use_id. The user's /name: "<command-message>name</command-message>
// <command-name>/name</command-name><command-args>..</command-args>", then the body.
inline constexpr std::string_view kSkillTool = "Skill";
inline constexpr std::string_view kSkillBaseDir = "Base directory for this skill:";
bool is_skill_body(std::string_view text);
// the injected text -> the folder it names ("" none) and the body after it
std::pair<std::string, std::string> split_skill_body(std::string_view text);
// a slash command's tags -> its name (without "/") and arguments; false when it is not one
bool parse_command_tags(std::string_view text, std::string& name, std::string& args);

// "✓ 3 turns · 12.4 s · $0.0123 · 12.3k in / 845 out"
std::string format_turn(const TurnStats& stats);

// A <task-notification> Claude Code puts in a user turn (a background task / subagent ended)
struct TaskNote {
	std::string task_id, tool_use_id, status, summary, output_file;
	std::string result; // the agent's final report (<result>), when the note carries it
	int64_t tokens = -1, duration_ms = -1, tool_uses = -1;
};
// the text of a user turn cut into plain text and task notifications, in order (tolerant:
// a missing closing tag ends the note at the end of the text)
struct UserPiece {
	bool note = false;
	std::string text; // plain text (trimmed); empty for a note
	TaskNote task;
};
std::vector<UserPiece> split_task_notifications(std::string_view text);
// an agent's final text without the harness's trailing metadata (agentId / usage lines)
std::string clean_agent_report(std::string_view text);
// "completed · 2m 05s · 21.4k tokens · 12 tools"
std::string describe_task(const TaskNote& note);

// the argv that starts a headless session (through the login shell on Unix, so
// `claude` is found on the PATH the user's profile sets); ODIN_CLAUDE_CMD overrides `claude`
// agents_file: the team (claude --agents <file>); agent: the teammate the session runs as (--agent)
// add_dirs: the workspace's other folders it may work in too (one --add-dir each)
std::vector<std::string> agent_argv(std::string_view resume_id, std::string_view model, std::string_view permission_mode,
	std::string_view agents_file = {}, std::string_view agent = {}, const std::vector<std::string>& add_dirs = {});

} // namespace ed::session
