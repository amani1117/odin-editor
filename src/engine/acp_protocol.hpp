// The Agent Client Protocol (https://agentclientprotocol.com), the pure part (no process, no
// widgets): the editor as an ACP client of an agent such as `kiro-cli acp`, `gemini --acp`,
// OpenCode... JSON-RPC 2.0 over the agent's stdin / stdout, one message per line.
//
//   initialize -> session/new (or session/load, session/resume) -> session/prompt ...
//   the agent streams session/update notifications (message and thought chunks, tool calls
//   and their updates with diffs, the plan, the mode) and asks session/request_permission
//
// The editor's conversation model reads Claude Code's stream-json (session/agent_protocol), so
// the client translates ACP into those lines: text and thoughts stream as stream_event deltas
// and end as one assistant message; a tool call is an assistant tool_use named the way the
// editor knows tools (Edit, Write, Read, Bash, Grep, WebFetch, TodoWrite for the plan) and
// its end a user tool_result (with the diff as Claude's toolUseResult: AI CHANGES reads it);
// a permission request is a can_use_tool control_request. The same lines, without the
// deltas, make the session's transcript (its history, AI CHANGES, the chat when reopened).
#pragma once

#include "core/json.hpp"
#include "engine/engine.hpp"

#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace ed::engine::acp {

inline constexpr int kProtocolVersion = 1;

// What a step of the client produced.
struct Out {
	std::vector<std::string> send;       // JSON-RPC lines for the agent's stdin ("\n" ended)
	std::vector<Event> events;           // for the UI (Line, Ready, ApprovalRequest, Notice)
	std::vector<std::string> transcript; // lines for the session's transcript (Claude's .jsonl shape)
};

struct Options {
	std::string cwd;
	std::string resume_id;     // the editor's id of the session to go on with ("" a new one)
	std::string model;         // wanted model id ("" the agent's default)
	std::string mode;          // wanted mode / agent id ("" the agent's default; "a|b" the first one offered)
	Json mcp_servers = Json::array(); // ACP McpServer[]: {name, command, args, env: [{name, value}]}
	bool client_fs = false;    // offer fs/read_text_file and fs/write_text_file
	// the workspace's other folders (absolute): ACP's additionalDirectories when the agent offers
	// it (sessionCapabilities.additionalDirectories), else told in a new session's first turn
	std::vector<std::string> additional_directories;
	std::string client_name = "odin", client_version = "1";
};

// what a new session is told with its first turn when the agent cannot take additionalDirectories:
// "This workspace also includes these folders: …" ("" when there are none)
std::string additional_dirs_note(const std::vector<std::string>& dirs);
// the agent takes additionalDirectories (its initialize answer's agentCapabilities)
bool supports_additional_dirs(const Json& agent_capabilities);

// The line-diff hunks of an edit, in Claude's structuredPatch shape ({oldStart, oldLines,
// newStart, newLines, lines: [" ctx", "-old", "+new"]}); `offset`: the line (0-based) of the
// file where `old_text` starts (an edit of a part of a file)
Json structured_patch(std::string_view old_text, std::string_view new_text, int offset = 0, int context = 3);

// The tool the editor shows for an ACP tool call ({kind, title, name, rawInput, locations,
// content}): its name (Edit, Write, Read, Bash, Grep, WebFetch, or the call's own) and input.
struct MappedTool {
	std::string name;
	Json input;
};
MappedTool map_tool(const Json& call);

// The answer to a session/request_permission: the optionId of the option the user's choice maps to
// (Allow once -> allow_once; Always allow -> allow_always, else allow_once; Deny -> reject_once, else
// reject_always), "" when the agent offers none of those (answered "cancelled")
std::string choose_permission_option(const Json& options, bool allow, bool always);
// the RequestPermissionResponse's result: {outcome: {outcome: "selected", optionId}} / {outcome: {outcome: "cancelled"}}
Json permission_outcome(const std::string& option_id);

class Client {
public:
	// reads a file for a diff's place in it and for fs/read_text_file (nullopt: cannot)
	std::function<std::optional<std::string>(const std::string& path)> read_file;
	// writes for fs/write_text_file; false: refused (outside the session's folder)
	std::function<bool(const std::string& path, const std::string& text)> write_file;
	// the time of a transcript line (ISO 8601); tests pin it
	std::function<std::string()> now_iso;

	void begin(const Options& options, Out& out);
	// one line of the agent's stdout
	void receive(std::string_view line, Out& out);
	// a turn (text, images: {media_type, base64 data}); queued until the session is ready
	void prompt(const std::string& text, const std::vector<std::pair<std::string, std::string>>& images, Out& out);
	// session/cancel; pending permission requests answered "cancelled"
	void cancel(Out& out);
	// the answer to an ApprovalRequest (`request_id` as the event gave it)
	void answer_permission(const std::string& request_id, bool allow, bool always, Out& out);
	void set_model(const std::string& model, Out& out);
	void set_mode(const std::string& mode, Out& out);
	// ACP's `authenticate` with the first of the agent's authMethods (initialize's answer): its
	// answer is an OpResult "login"; false when the agent offers none
	bool authenticate(Out& out);
	// the agent's sign-in ways ([{id, name, description}])
	const Json& auth_methods() const { return auth_methods_; }

	bool ready() const { return !acp_session_.empty() && !loading_; }
	bool busy() const { return prompt_id_ >= 0; }
	// the session id the editor knows it by (the one it resumed, else the agent's)
	const std::string& session_id() const { return editor_session_; }
	const std::string& acp_session_id() const { return acp_session_; }
	const Json& agent_capabilities() const { return agent_caps_; }
	const std::string& agent_name() const { return agent_name_; }
	bool can_load() const { return agent_caps_["loadSession"].as_bool(); }
	const std::vector<std::string>& modes() const { return modes_; }
	const std::string& mode() const { return mode_; }

private:
	int request(std::string method, Json params, Out& out);
	void respond(const Json& id, Json result, Out& out);
	void respond_error(const Json& id, int code, const std::string& message, Out& out);
	void on_response(const Json& msg, Out& out);
	void on_request(const Json& msg, Out& out);
	void on_update(const Json& update, Out& out);
	void open_session(Out& out);
	void session_ready(const Json& result, Out& out);
	void send_prompt(const std::string& text, const std::vector<std::pair<std::string, std::string>>& images, Out& out);
	void turn_ended(const Json& result, bool error, std::string_view message, Out& out);
	// streaming text / thought: the open message, closed as one assistant line
	void chunk(bool thought, std::string_view text, Out& out);
	void flush(Out& out);
	void live(Json line, Out& out);                 // the UI only (stream events)
	void both(Json line, Out& out);                 // the UI and the transcript
	void record(Json line, Out& out);               // the transcript only
	void tool_call(const Json& update, bool first, Out& out);
	void plan(const Json& entries, Out& out);
	std::string stamp();

	Options options_;
	int next_id_ = 0;
	int init_id_ = -1, session_req_ = -1, prompt_id_ = -1;
	std::map<int, std::string> pending_; // request id -> method
	Json agent_caps_;
	Json auth_methods_ = Json::array();
	std::string agent_name_;
	std::string acp_session_, editor_session_;
	bool loading_ = false; // session/load replays history: not shown again (the transcript has it)
	bool dirs_note_pending_ = false; // the next prompt carries additional_dirs_note (not shown in the chat)
	void add_dirs_to(Json& params, bool fresh);
	std::vector<std::pair<std::string, std::vector<std::pair<std::string, std::string>>>> queued_;
	int64_t turn_started_ms_ = 0;
	// the models and modes the agent offers
	std::vector<Event::Model> models_;
	std::string model_, mode_, model_config_id_;
	std::vector<std::string> modes_; // the agent's modes (Kiro: its agents)
	bool model_by_config_ = false;
	// usage_update: the session's cost so far (USD), the context window (used / size; 0 unknown)
	double cost_usd_ = 0.0;
	int64_t context_used_ = 0, context_size_ = 0;
	// the message being streamed
	enum class Open { None, Text, Thought } open_ = Open::None;
	std::string open_id_, open_text_;
	int message_counter_ = 0, plan_counter_ = 0;
	// an agent's tool call ids repeat across runs of a resumed session (t1, t2...): the editor's are made unique
	std::string nonce_;
	// tool calls: their state across updates
	struct Tool {
		Json call = Json::object(); // the merged ToolCall
		std::string name;
		std::string out_id; // the id the editor's lines give it (unique across the session's runs)
		bool announced = false, finished = false;
	};
	std::map<std::string, Tool> tools_;
	std::string out_id(Tool& t, const std::string& id);
	// permission requests waiting for the user: our request id -> (JSON-RPC id, options)
	struct Ask {
		Json id;
		Json options;
	};
	std::map<std::string, Ask> asks_;
};

// a PromptResponse's usage (ACP: inputTokens, cachedReadTokens, cachedWriteTokens, thoughtTokens...) in
// the shape of Claude's result usage (input_tokens = the fresh input, cache_read_input_tokens...)
Json result_usage(const Json& usage);

// ---- the transcript of an ACP session (Claude's .jsonl shape) ----
// where the editor keeps the transcripts of `engine` sessions run in `cwd`:
// <config>/acp-sessions/<engine>/<cwd as one folder name>
std::string transcript_folder_name(std::string_view cwd);

} // namespace ed::engine::acp
