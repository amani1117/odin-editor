#include "engine/acp_protocol.hpp"

#include "engine/slash_commands.hpp"
#include "git/merge3.hpp"

#include <algorithm>
#include <chrono>
#include <ctime>
#include <format>

namespace ed::engine::acp {

namespace {

int64_t now_ms() {
	return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

std::string iso_now() {
	const auto now = std::chrono::system_clock::now();
	const std::time_t t = std::chrono::system_clock::to_time_t(now);
	const int ms = static_cast<int>(std::chrono::duration_cast<std::chrono::milliseconds>(now.time_since_epoch()).count() % 1000);
	std::tm tm{};
#ifdef _WIN32
	gmtime_s(&tm, &t);
#else
	gmtime_r(&t, &tm);
#endif
	return std::format("{:04}-{:02}-{:02}T{:02}:{:02}:{:02}.{:03}Z", tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday, tm.tm_hour, tm.tm_min, tm.tm_sec, ms);
}

std::string jsonrpc(const Json& body) { return body.dump() + "\n"; }

const Json* first_diff(const Json& call) {
	for (const Json& c : call["content"].items()) {
		if (c["type"].as_string() == "diff") return &c;
	}
	return nullptr;
}

std::string first_location(const Json& call) {
	for (const Json& l : call["locations"].items()) {
		if (!l["path"].as_string().empty()) return l["path"].as_string();
	}
	const Json& raw = call["rawInput"];
	for (const char* key : { "path", "file_path", "filePath", "file" }) {
		if (raw[key].is_string()) return raw[key].as_string();
	}
	return {};
}

std::string command_of(const Json& raw) {
	const Json& c = raw["command"].is_null() ? raw["cmd"] : raw["command"];
	if (c.is_string()) return c.as_string();
	if (c.is_array()) {
		std::string out;
		for (const Json& part : c.items()) {
			if (!out.empty()) out += ' ';
			out += part.as_string();
		}
		return out;
	}
	return {};
}

// a tool's text result: its content blocks, else its raw output
std::string result_text(const Json& call) {
	std::string out;
	for (const Json& c : call["content"].items()) {
		const std::string& type = c["type"].as_string();
		if (type == "content") {
			const Json& inner = c["content"];
			if (inner["type"].as_string() == "text") {
				if (!out.empty()) out += '\n';
				out += inner["text"].as_string();
			}
		} else if (type == "diff") {
			if (!out.empty()) out += '\n';
			out += (c["oldText"].is_string() ? "Edited " : "Wrote ") + c["path"].as_string();
		}
	}
	if (out.empty()) {
		const Json& raw = call["rawOutput"];
		if (raw.is_string()) out = raw.as_string();
		else if (raw.is_object() || raw.is_array()) {
			// a shell's output in the common shapes
			for (const char* key : { "output", "stdout", "result", "text" }) {
				if (raw[key].is_string()) {
					out = raw[key].as_string();
					break;
				}
			}
			if (out.empty()) out = raw.dump();
		}
	}
	if (out.size() > 16000) out = out.substr(0, 16000) + "\n…";
	return out;
}

int lines_before(std::string_view text, size_t pos) {
	return static_cast<int>(std::count(text.begin(), text.begin() + static_cast<std::ptrdiff_t>(std::min(pos, text.size())), '\n'));
}

} // namespace

// ---------------------------------------------------------------------------
//  Diffs and tools
// ---------------------------------------------------------------------------

Json structured_patch(std::string_view old_text, std::string_view new_text, int offset, int context) {
	const std::vector<std::string> a = merge3::split_lines(old_text), b = merge3::split_lines(new_text);
	const std::vector<merge3::Hunk> changes = merge3::diff_lines(a, b);
	Json patch = Json::array();
	size_t i = 0;
	while (i < changes.size()) {
		// changes closer than 2 * context lines share a hunk
		size_t j = i;
		while (j + 1 < changes.size() && changes[j + 1].b.start - changes[j].b.end <= 2 * context) ++j;
		const int a_from = std::max(0, changes[i].b.start - context);
		const int a_to = std::min(static_cast<int>(a.size()), changes[j].b.end + context);
		const int b_from = changes[i].s.start - (changes[i].b.start - a_from);
		Json lines = Json::array();
		int at = a_from;
		for (size_t k = i; k <= j; ++k) {
			for (; at < changes[k].b.start; ++at) lines.push(Json(" " + a[static_cast<size_t>(at)]));
			for (int x = changes[k].b.start; x < changes[k].b.end; ++x) lines.push(Json("-" + a[static_cast<size_t>(x)]));
			for (int x = changes[k].s.start; x < changes[k].s.end; ++x) lines.push(Json("+" + b[static_cast<size_t>(x)]));
			at = changes[k].b.end;
		}
		for (; at < a_to; ++at) lines.push(Json(" " + a[static_cast<size_t>(at)]));
		int old_lines = 0, new_lines = 0;
		for (const Json& l : lines.items()) {
			const char c = l.as_string().empty() ? ' ' : l.as_string()[0];
			if (c != '+') ++old_lines;
			if (c != '-') ++new_lines;
		}
		patch.push(Json::object({ { "oldStart", offset + a_from + 1 }, { "oldLines", old_lines }, { "newStart", offset + b_from + 1 },
			{ "newLines", new_lines }, { "lines", std::move(lines) } }));
		i = j + 1;
	}
	return patch;
}

MappedTool map_tool(const Json& call) {
	const std::string& kind = call["kind"].as_string();
	const std::string& title = call["title"].as_string();
	const Json& raw = call["rawInput"];
	MappedTool m;
	Json input = raw.is_object() ? raw : Json::object();
	auto put = [&](const char* key, std::string value) {
		if (!value.empty()) input.set(key, Json(std::move(value)));
	};
	const std::string path = first_location(call);
	// an MCP tool of the agent (Antigravity: rawInput {ServerName, ToolName, Arguments}, kind "execute",
	// title "MCP Tool delegate"): Claude Code's name for it, mcp__<server>__<tool>, with its arguments, so
	// the card names it and the approval rules written for it ("mcp__odin__delegate") answer it
	if (const std::string server = raw["ServerName"].as_string(), tool = raw["ToolName"].as_string(); !server.empty() && !tool.empty()) {
		m.name = "mcp__" + server + "__" + tool;
		m.input = raw["Arguments"].is_object() ? raw["Arguments"] : Json::object();
		if (!title.empty() && !m.input.has("description")) m.input.set("description", Json(title));
		return m;
	}
	if (const Json* d = first_diff(call); d || kind == "edit") {
		if (d && !(*d)["oldText"].is_string() && kind != "delete") {
			m.name = "Write";
			put("file_path", (*d)["path"].as_string());
			input.set("content", Json((*d)["newText"].as_string()));
		} else {
			m.name = "Edit";
			put("file_path", d ? (*d)["path"].as_string() : path);
			if (d) {
				input.set("old_string", Json((*d)["oldText"].as_string()));
				input.set("new_string", Json((*d)["newText"].as_string()));
			}
		}
	} else if (kind == "read") {
		m.name = "Read";
		put("file_path", path);
	} else if (kind == "execute" || (kind != "search" && kind != "fetch" && !command_of(raw).empty())) {
		m.name = "Bash";
		std::string command = command_of(raw);
		put("command", command.empty() ? title : command);
	} else if (kind == "search") {
		m.name = "Grep";
		std::string pattern = raw["pattern"].as_string();
		if (pattern.empty()) pattern = raw["query"].as_string();
		put("pattern", pattern.empty() ? title : pattern);
		put("path", path);
	} else if (kind == "fetch") {
		m.name = "WebFetch";
		std::string url = raw["url"].as_string();
		put("url", url.empty() ? title : url);
	} else if (kind == "delete") {
		m.name = "Delete";
		put("file_path", path);
	} else if (kind == "move") {
		m.name = "Move";
		put("file_path", path);
	} else if (kind == "think") {
		m.name = "Think";
	} else {
		m.name = call["name"].as_string();
		if (m.name.empty()) m.name = "Tool";
		put("file_path", input.has("file_path") ? std::string() : path);
	}
	// what it does, as the agent says it: the step's line in the chat
	if (!title.empty() && !input.has("description")) input.set("description", Json(title));
	m.input = std::move(input);
	return m;
}

std::string transcript_folder_name(std::string_view cwd) {
	std::string out;
	for (char c : cwd) out += std::isalnum(static_cast<unsigned char>(c)) ? c : '-';
	if (out.empty()) out = "-";
	return out;
}

// ---------------------------------------------------------------------------
//  The client
// ---------------------------------------------------------------------------

std::string Client::stamp() { return now_iso ? now_iso() : iso_now(); }

int Client::request(std::string method, Json params, Out& out) {
	const int id = next_id_++;
	out.send.push_back(jsonrpc(Json::object({ { "jsonrpc", "2.0" }, { "id", id }, { "method", Json(method) }, { "params", std::move(params) } })));
	pending_[id] = std::move(method);
	return id;
}

void Client::respond(const Json& id, Json result, Out& out) {
	out.send.push_back(jsonrpc(Json::object({ { "jsonrpc", "2.0" }, { "id", id }, { "result", std::move(result) } })));
}

void Client::respond_error(const Json& id, int code, const std::string& message, Out& out) {
	out.send.push_back(jsonrpc(Json::object({ { "jsonrpc", "2.0" }, { "id", id },
		{ "error", Json::object({ { "code", code }, { "message", Json(message) } }) } })));
}

void Client::live(Json line, Out& out) {
	Event e;
	e.kind = Event::Kind::Line;
	e.text = line.dump();
	e.json = std::move(line);
	out.events.push_back(std::move(e));
}

void Client::record(Json line, Out& out) { out.transcript.push_back(line.dump()); }

void Client::both(Json line, Out& out) {
	line.set("timestamp", Json(stamp()));
	if (!editor_session_.empty()) line.set("sessionId", Json(editor_session_));
	if (!options_.cwd.empty()) line.set("cwd", Json(options_.cwd));
	record(line, out);
	live(std::move(line), out);
}

std::string Client::out_id(Tool& t, const std::string& id) {
	if (t.out_id.empty()) t.out_id = std::format("{}-{}", nonce_, id);
	return t.out_id;
}

void Client::begin(const Options& options, Out& out) {
	options_ = options;
	static int runs = 0;
	nonce_ = std::format("acp{}{}", std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count() % 100000000, ++runs);
	model_ = options.model;
	editor_session_ = options.resume_id;
	init_id_ = request("initialize",
		Json::object({ { "protocolVersion", kProtocolVersion },
			{ "clientCapabilities", Json::object({ { "fs", Json::object({ { "readTextFile", options.client_fs }, { "writeTextFile", options.client_fs } }) },
										{ "terminal", false } }) },
			{ "clientInfo", Json::object({ { "name", Json(options.client_name) }, { "title", "Odin" }, { "version", Json(options.client_version) } }) } }),
		out);
}

void Client::receive(std::string_view text, Out& out) {
	while (!text.empty() && (text.back() == '\r' || text.back() == ' ')) text.remove_suffix(1);
	if (text.empty() || text.front() != '{') return; // a log line on stdout
	const auto parsed = Json::parse(text);
	if (!parsed || !parsed->is_object()) return;
	const Json& msg = *parsed;
	if (msg.has("method")) {
		if (msg.has("id") && !msg["id"].is_null()) on_request(msg, out);
		else if (msg["method"].as_string() == "session/update" && !loading_) on_update(msg["params"]["update"], out);
		return;
	}
	if (msg.has("id")) on_response(msg, out);
}

void Client::on_response(const Json& msg, Out& out) {
	const int id = msg["id"].as_int(-1);
	const auto it = pending_.find(id);
	if (it == pending_.end()) return;
	const std::string method = it->second;
	pending_.erase(it);
	const Json& error = msg["error"];
	const bool failed = error.is_object();
	const std::string why = failed ? error["message"].as_string_or("error") : std::string();
	if (method == "initialize") {
		if (failed) {
			Event e;
			e.kind = Event::Kind::Notice;
			e.error = true;
			e.text = std::format("The agent refused to start: {}", why);
			out.events.push_back(std::move(e));
			return;
		}
		const Json& result = msg["result"];
		agent_caps_ = result["agentCapabilities"];
		auth_methods_ = result["authMethods"].is_array() ? result["authMethods"] : Json::array();
		agent_name_ = result["agentInfo"]["title"].as_string();
		if (agent_name_.empty()) agent_name_ = result["agentInfo"]["name"].as_string();
		// an agent that needs a sign-in first says so with its auth methods; session/new then fails
		open_session(out);
		return;
	}
	if (method == "session/new" || method == "session/load" || method == "session/resume") {
		if (failed) {
			loading_ = false;
			if (method != "session/new") {
				// the old conversation cannot go on with the agent: a new one, the chat stays
				Event e;
				e.kind = Event::Kind::Notice;
				e.text = std::format("The agent could not resume that session ({}): this goes on in a new one.", why);
				out.events.push_back(std::move(e));
				Json params = Json::object({ { "cwd", Json(options_.cwd) }, { "mcpServers", options_.mcp_servers } });
				add_dirs_to(params, true);
				session_req_ = request("session/new", std::move(params), out);
				return;
			}
			Event e;
			e.kind = Event::Kind::Notice;
			e.error = true;
			e.text = std::format("The agent could not open a session: {}{}", why,
				why.find("auth") != std::string::npos || why.find("login") != std::string::npos ? " (sign in with its CLI first)" : "");
			out.events.push_back(std::move(e));
			return;
		}
		session_ready(msg["result"], out);
		if (method != "session/new") acp_session_ = options_.resume_id;
		return;
	}
	if (method == "session/prompt") {
		turn_ended(msg["result"], failed, why, out);
		return;
	}
	if (method == "authenticate") {
		Event e;
		e.kind = Event::Kind::OpResult;
		e.name = "login";
		e.error = failed;
		e.text = failed ? why : std::string("signed in");
		out.events.push_back(std::move(e));
		// a session that could not open before the sign-in: now
		const bool opening = std::any_of(pending_.begin(), pending_.end(), [](const auto& p) { return p.second.starts_with("session/"); });
		if (!failed && acp_session_.empty() && !opening) open_session(out);
		return;
	}
	if (failed && (method == "session/set_model" || method == "session/set_config_option" || method == "session/set_mode")) {
		Event e;
		e.kind = Event::Kind::Notice;
		e.text = std::format("The agent did not change that ({}).", why);
		out.events.push_back(std::move(e));
	}
}

bool Client::authenticate(Out& out) {
	const Json& methods = auth_methods_;
	if (methods.items().empty()) return false;
	request("authenticate", Json::object({ { "methodId", methods.items().front()["id"] } }), out);
	return true;
}

std::string additional_dirs_note(const std::vector<std::string>& dirs) {
	std::string list;
	for (const std::string& d : dirs) {
		if (!d.empty()) list += "\n- " + d;
	}
	if (list.empty()) return {};
	return "This workspace also includes these folders (besides the working directory), you may read and edit them:" + list;
}

bool supports_additional_dirs(const Json& caps) { return caps["sessionCapabilities"]["additionalDirectories"].is_object(); }

// the workspace's other folders: the protocol's field when the agent takes it, else the first turn tells
// a new session (a resumed one was told when it began)
void Client::add_dirs_to(Json& params, bool fresh) {
	std::vector<std::string> dirs;
	for (const std::string& d : options_.additional_directories)
		if (!d.empty()) dirs.push_back(d);
	if (dirs.empty()) return;
	if (supports_additional_dirs(agent_caps_)) {
		Json list = Json::array();
		for (const std::string& d : dirs) list.push(Json(d));
		params.set("additionalDirectories", std::move(list));
		dirs_note_pending_ = false;
	} else if (fresh) {
		dirs_note_pending_ = true;
	}
}

void Client::open_session(Out& out) {
	Json params = Json::object({ { "cwd", Json(options_.cwd) }, { "mcpServers", options_.mcp_servers } });
	add_dirs_to(params, options_.resume_id.empty());
	if (!options_.resume_id.empty()) {
		params.set("sessionId", Json(options_.resume_id));
		if (agent_caps_["sessionCapabilities"]["resume"].is_object()) {
			session_req_ = request("session/resume", std::move(params), out);
			return;
		}
		if (agent_caps_["loadSession"].as_bool()) {
			loading_ = true; // its replay is the conversation the transcript already shows
			session_req_ = request("session/load", std::move(params), out);
			return;
		}
		Event e;
		e.kind = Event::Kind::Notice;
		e.text = "This agent cannot resume a session: the conversation goes on in a new one (it does not remember the chat above).";
		out.events.push_back(std::move(e));
		Json fresh = Json::object({ { "cwd", Json(options_.cwd) }, { "mcpServers", options_.mcp_servers } });
		add_dirs_to(fresh, true);
		session_req_ = request("session/new", std::move(fresh), out);
		return;
	}
	// Kiro reads the mode (its agent) and model to start with from _meta; others ignore it
	if (!options_.mode.empty() || !options_.model.empty()) {
		Json kiro = Json::object();
		if (!options_.mode.empty()) kiro.set("modeId", Json(options_.mode));
		if (!options_.model.empty()) kiro.set("modelId", Json(options_.model));
		params.set("_meta", Json::object({ { "kiro", std::move(kiro) } }));
	}
	session_req_ = request("session/new", std::move(params), out);
}

void Client::session_ready(const Json& result, Out& out) {
	const bool resumed = !options_.resume_id.empty();
	loading_ = false;
	acp_session_ = result["sessionId"].as_string();
	if (acp_session_.empty()) acp_session_ = options_.resume_id;
	if (editor_session_.empty()) editor_session_ = acp_session_;
	// the models: the "model" config option (ACP's session config), else the older `models`
	models_.clear();
	std::string current_model;
	for (const Json& opt : result["configOptions"].items()) {
		if (opt["category"].as_string() != "model" && opt["id"].as_string() != "model") continue;
		model_by_config_ = true;
		model_config_id_ = opt["id"].as_string();
		current_model = opt["currentValue"].as_string();
		auto add = [&](const Json& o) { models_.push_back({ o["value"].as_string(), o["name"].as_string_or(o["value"].as_string()), {} }); };
		for (const Json& o : opt["options"].items()) {
			if (o["options"].is_array()) {
				for (const Json& inner : o["options"].items()) add(inner);
			} else add(o);
		}
		break;
	}
	// an agent may give both: the older `models` is the one to use when it lists more (Antigravity's
	// "model" option has one entry, the family; its `models` has every variant: gemini-…-low/-high)
	if (!models_.empty() && result["models"]["availableModels"].items().size() > models_.size()) {
		models_.clear();
		model_by_config_ = false;
	}
	if (models_.empty()) {
		const Json& m = result["models"];
		current_model = m["currentModelId"].as_string();
		for (const Json& o : m["availableModels"].items())
			models_.push_back({ o["modelId"].as_string(), o["name"].as_string_or(o["modelId"].as_string()), {} });
	}
	modes_.clear();
	mode_ = result["modes"]["currentModeId"].as_string();
	for (const Json& m : result["modes"]["availableModes"].items()) modes_.push_back(m["id"].as_string());
	// the session line (the transcript's first line for a new one)
	Json init = Json::object({ { "type", "system" }, { "subtype", "init" }, { "session_id", Json(editor_session_) },
		{ "model", Json(current_model.empty() ? model_ : current_model) }, { "cwd", Json(options_.cwd) }, { "permissionMode", Json(mode_) },
		{ "engine_agent", Json(agent_name_) } });
	if (resumed) live(std::move(init), out);
	else both(std::move(init), out);
	Event ready;
	ready.kind = Event::Kind::Ready;
	ready.models = models_;
	ready.permission_mode = mode_;
	out.events.push_back(std::move(ready));
	// the commands the editor does for every engine, until the agent lists its own (available_commands_update)
	Event commands;
	commands.kind = Event::Kind::Commands;
	commands.commands = slash::merge({}, slash::editor_common(!auth_methods_.items().empty()));
	out.events.push_back(std::move(commands));
	// what the editor wanted that the session did not start with
	// the wanted mode: "a|b" the first of them the agent offers
	for (size_t start = 0; start <= options_.mode.size() && !options_.mode.empty();) {
		const size_t bar = options_.mode.find('|', start);
		const std::string want = options_.mode.substr(start, bar == std::string::npos ? std::string::npos : bar - start);
		if (!want.empty() && std::find(modes_.begin(), modes_.end(), want) != modes_.end()) {
			if (want != mode_) set_mode(want, out);
			break;
		}
		if (bar == std::string::npos) break;
		start = bar + 1;
	}
	if (!model_.empty() && model_ != current_model && !models_.empty()) {
		const bool offered = std::any_of(models_.begin(), models_.end(), [&](const Event::Model& m) { return m.value == model_; });
		if (offered) set_model(model_, out);
	}
	auto queued = std::move(queued_);
	queued_.clear();
	for (auto& [text, images] : queued) prompt(text, images, out);
}

void Client::prompt(const std::string& text, const std::vector<std::pair<std::string, std::string>>& images, Out& out) {
	if (!ready() || busy()) {
		queued_.emplace_back(text, images);
		return;
	}
	send_prompt(text, images, out);
}

void Client::send_prompt(const std::string& text, const std::vector<std::pair<std::string, std::string>>& images, Out& out) {
	Json blocks = Json::array();
	Json shown = Json::array(); // the transcript's user message
	const bool can_image = agent_caps_["promptCapabilities"]["image"].as_bool();
	for (const auto& [media, data] : images) {
		if (!can_image) continue;
		blocks.push(Json::object({ { "type", "image" }, { "mimeType", Json(media) }, { "data", Json(data) } }));
		shown.push(Json::object({ { "type", "image" }, { "source", Json::object({ { "type", "base64" }, { "media_type", Json(media) }, { "data", Json(data) } }) } }));
	}
	if (!images.empty() && !can_image) {
		Event e;
		e.kind = Event::Kind::Notice;
		e.text = "This agent does not take images: only the text was sent.";
		out.events.push_back(std::move(e));
	}
	// a new session of a multi-folder workspace hears of its other folders once (the chat shows what was typed)
	const std::string note = dirs_note_pending_ ? additional_dirs_note(options_.additional_directories) : std::string();
	dirs_note_pending_ = false;
	blocks.push(Json::object({ { "type", "text" }, { "text", Json(note.empty() ? text : note + "\n\n" + text) } }));
	shown.push(Json::object({ { "type", "text" }, { "text", Json(text) } }));
	Json line = Json::object({ { "type", "user" }, { "message", Json::object({ { "role", "user" }, { "content", std::move(shown) } }) },
		{ "timestamp", Json(stamp()) }, { "sessionId", Json(editor_session_) }, { "cwd", Json(options_.cwd) } });
	record(std::move(line), out); // the chat shows the message already
	turn_started_ms_ = now_ms();
	prompt_id_ = request("session/prompt", Json::object({ { "sessionId", Json(acp_session_) }, { "prompt", std::move(blocks) } }), out);
}

Json result_usage(const Json& usage) {
	// ACP's Usage {inputTokens, outputTokens, totalTokens, thoughtTokens, cachedReadTokens, cachedWriteTokens}
	// (snake_case accepted too) -> Claude's shape, input_tokens the FRESH input. The agents count the
	// cached part inside inputTokens (OpenAI's way) or beside it: inside when it is at least the cached part.
	auto num = [&](const char* camel, const char* snake) { return usage[camel].as_number(usage[snake].as_number()); };
	const double read = num("cachedReadTokens", "cached_read_tokens");
	const double write = num("cachedWriteTokens", "cached_write_tokens");
	double input = num("inputTokens", "input_tokens");
	if (input >= read + write) input -= read + write;
	Json out = Json::object({ { "input_tokens", input }, { "output_tokens", num("outputTokens", "output_tokens") },
		{ "cache_read_input_tokens", read }, { "cache_creation_input_tokens", write } });
	if (const double thought = num("thoughtTokens", "thought_tokens"); thought > 0) out.set("thought_tokens", thought);
	return out;
}

void Client::turn_ended(const Json& result, bool error, std::string_view message, Out& out) {
	flush(out);
	prompt_id_ = -1;
	const std::string& stop = result["stopReason"].as_string();
	if (error) {
		Event e;
		e.kind = Event::Kind::Notice;
		e.error = true;
		e.text = std::format("The agent failed: {}", message);
		out.events.push_back(std::move(e));
	} else if (stop == "refusal" || stop == "max_tokens" || stop == "max_turn_requests") {
		Event e;
		e.kind = Event::Kind::Notice;
		e.error = stop == "refusal";
		e.text = stop == "refusal" ? "The agent refused to go on." : stop == "max_tokens" ? "The agent stopped: too long an answer (max tokens)."
																							   : "The agent stopped: too many steps in one turn.";
		out.events.push_back(std::move(e));
	}
	// pending questions of this turn are over
	for (auto& [rid, ask] : asks_) respond(ask.id, Json::object({ { "outcome", Json::object({ { "outcome", "cancelled" } }) } }), out);
	asks_.clear();
	Json line = Json::object({ { "type", "result" }, { "subtype", error ? "error_during_execution" : "success" }, { "is_error", error },
		{ "duration_ms", static_cast<double>(now_ms() - turn_started_ms_) }, { "num_turns", 1 }, { "total_cost_usd", cost_usd_ },
		{ "stop_reason", Json(stop) }, { "usage", result_usage(result["usage"]) } });
	if (context_used_ > 0 || context_size_ > 0)
		line.set("odin_context", Json::object({ { "used", static_cast<double>(context_used_) }, { "size", static_cast<double>(context_size_) } }));
	both(std::move(line), out);
	if (!queued_.empty()) {
		auto next = std::move(queued_.front());
		queued_.erase(queued_.begin());
		send_prompt(next.first, next.second, out);
	}
}

void Client::cancel(Out& out) {
	for (auto& [rid, ask] : asks_) respond(ask.id, permission_outcome({}), out);
	asks_.clear();
	queued_.clear();
	if (acp_session_.empty() || !busy()) return;
	out.send.push_back(jsonrpc(Json::object({ { "jsonrpc", "2.0" }, { "method", "session/cancel" },
		{ "params", Json::object({ { "sessionId", Json(acp_session_) } }) } })));
}

std::string choose_permission_option(const Json& options, bool allow, bool always) {
	// ACP's PermissionOptionKind: allow_once, allow_always, reject_once, reject_always. Never more
	// than the user said: "Allow once" never picks allow_always (an agent offering no allow_once is
	// answered "cancelled"); "Always allow" falls back to allow_once; a denial to reject_always.
	std::vector<std::string_view> order;
	if (allow) order = always ? std::vector<std::string_view>{ "allow_always", "allow_once" } : std::vector<std::string_view>{ "allow_once" };
	else order = { "reject_once", "reject_always" };
	for (std::string_view kind : order) {
		for (const Json& o : options.items()) {
			if (o["kind"].as_string() == kind && !o["optionId"].as_string().empty()) return o["optionId"].as_string();
		}
	}
	return {};
}

Json permission_outcome(const std::string& option_id) {
	if (option_id.empty()) return Json::object({ { "outcome", Json::object({ { "outcome", "cancelled" } }) } });
	return Json::object({ { "outcome", Json::object({ { "outcome", "selected" }, { "optionId", Json(option_id) } }) } });
}

void Client::answer_permission(const std::string& request_id, bool allow, bool always, Out& out) {
	const auto it = asks_.find(request_id);
	if (it == asks_.end()) return;
	const Ask ask = it->second;
	asks_.erase(it);
	respond(ask.id, permission_outcome(choose_permission_option(ask.options, allow, always)), out);
}

void Client::set_model(const std::string& model, Out& out) {
	model_ = model;
	if (!ready() || model.empty()) return;
	if (model_by_config_)
		request("session/set_config_option",
			Json::object({ { "sessionId", Json(acp_session_) }, { "configId", Json(model_config_id_) }, { "value", Json(model) } }), out);
	else request("session/set_model", Json::object({ { "sessionId", Json(acp_session_) }, { "modelId", Json(model) } }), out);
}

void Client::set_mode(const std::string& mode, Out& out) {
	// only one of the agent's own modes (the editor's permission modes are Claude Code's)
	if (!ready() || mode.empty() || mode == mode_ || std::find(modes_.begin(), modes_.end(), mode) == modes_.end()) return;
	mode_ = mode;
	request("session/set_mode", Json::object({ { "sessionId", Json(acp_session_) }, { "modeId", Json(mode) } }), out);
}

void Client::on_request(const Json& msg, Out& out) {
	const std::string& method = msg["method"].as_string();
	const Json& id = msg["id"];
	const Json& params = msg["params"];
	if (method == "session/request_permission") {
		flush(out);
		const Json& call = params["toolCall"];
		const std::string tool_id = call["toolCallId"].as_string();
		// the call as the agent described it before, with what this request adds
		Json merged = tool_id.empty() || !tools_.count(tool_id) ? Json::object() : tools_[tool_id].call;
		const std::string shown_id = tool_id.empty() ? std::string() : out_id(tools_[tool_id], tool_id);
		for (const auto& [k, v] : call.members()) merged.set(k, v);
		const MappedTool m = map_tool(merged);
		// unique across the agent's runs (a restarted / switched / resumed session numbers its requests
		// from scratch: an id an answered card already has would hide the new prompt)
		const std::string rid = std::format("acp-perm-{}-{}", nonce_, id.dump());
		asks_[rid] = Ask{ id, params["options"] };
		bool can_always = false;
		for (const Json& o : params["options"].items()) can_always = can_always || o["kind"].as_string() == "allow_always";
		Json request_body = Json::object({ { "subtype", "can_use_tool" }, { "tool_name", Json(m.name) }, { "input", m.input },
			{ "tool_use_id", Json(shown_id) }, { "decision_reason", Json(merged["title"].as_string()) },
			{ "acp_options", params["options"].is_array() ? params["options"] : Json::array() } });
		if (can_always) request_body.set("permission_suggestions", Json::array({ Json::object({ { "type", "acp" }, { "kind", "allow_always" } }) }));
		Event e;
		e.kind = Event::Kind::ApprovalRequest;
		e.json = Json::object({ { "type", "control_request" }, { "request_id", Json(rid) }, { "request", std::move(request_body) } });
		out.events.push_back(std::move(e));
		return;
	}
	if (method == "fs/read_text_file") {
		if (!options_.client_fs || !read_file) {
			respond_error(id, -32601, "fs/read_text_file is not offered", out);
			return;
		}
		const auto text = read_file(params["path"].as_string());
		if (!text) {
			respond_error(id, -32002, "cannot read " + params["path"].as_string(), out);
			return;
		}
		std::string content = *text;
		const int line = params["line"].as_int(0), limit = params["limit"].as_int(0);
		if (line > 1 || limit > 0) {
			size_t start = 0;
			for (int i = 1; i < line && start != std::string::npos; ++i) {
				start = content.find('\n', start);
				if (start != std::string::npos) ++start;
			}
			if (start == std::string::npos) content.clear();
			else {
				size_t end = start;
				for (int i = 0; limit > 0 && i < limit && end != std::string::npos; ++i) {
					end = content.find('\n', end);
					if (end != std::string::npos) ++end;
				}
				content = limit > 0 && end != std::string::npos ? content.substr(start, end - start) : content.substr(start);
			}
		}
		respond(id, Json::object({ { "content", Json(content) } }), out);
		return;
	}
	if (method == "fs/write_text_file") {
		if (!options_.client_fs || !write_file) {
			respond_error(id, -32601, "fs/write_text_file is not offered", out);
			return;
		}
		const std::string path = params["path"].as_string();
		const std::string content = params["content"].as_string();
		const std::optional<std::string> before = read_file ? read_file(path) : std::nullopt;
		if (!write_file(path, content)) {
			respond_error(id, -32003, "the editor does not write outside the session's folder: " + path, out);
			return;
		}
		respond(id, Json(), out);
		// the change for AI CHANGES: on the edit in progress, else as a step of its own
		Json diff = Json::object({ { "type", "diff" }, { "path", Json(path) }, { "oldText", before ? Json(*before) : Json() }, { "newText", Json(content) } });
		for (auto& [tid, t] : tools_) {
			if (!t.finished && !first_diff(t.call) && (t.call["kind"].as_string() == "edit" || t.call["kind"].as_string().empty())) {
				Json content_items = t.call["content"].is_array() ? t.call["content"] : Json::array();
				content_items.push(std::move(diff));
				t.call.set("content", std::move(content_items));
				return;
			}
		}
		const std::string tid = std::format("acp-write-{}", ++message_counter_);
		Json update = Json::object({ { "toolCallId", Json(tid) }, { "title", Json("Write " + path) }, { "kind", "edit" }, { "status", "completed" },
			{ "content", Json::array({ std::move(diff) }) } });
		tool_call(update, true, out);
		return;
	}
	// terminals and anything else: not offered
	respond_error(id, -32601, "method not found: " + method, out);
}

void Client::on_update(const Json& update, Out& out) {
	const std::string& kind = update["sessionUpdate"].as_string();
	if (kind == "agent_message_chunk" || kind == "agent_thought_chunk") {
		const Json& content = update["content"];
		if (content["type"].as_string() == "text") chunk(kind == "agent_thought_chunk", content["text"].as_string(), out);
		return;
	}
	if (kind == "tool_call" || kind == "tool_call_update") {
		tool_call(update, kind == "tool_call", out);
		return;
	}
	if (kind == "plan") {
		plan(update["entries"], out);
		return;
	}
	if (kind == "current_mode_update") {
		mode_ = update["currentModeId"].as_string();
		return;
	}
	if (kind == "usage_update") {
		// the session's cost so far (when the agent counts it in dollars): the turn's result line carries it
		const Json& cost = update["cost"];
		if (cost.is_object() && (cost["currency"].as_string().empty() || cost["currency"].as_string() == "USD"))
			cost_usd_ = cost["amount"].as_number(cost_usd_);
		// the context window: what it holds and its size (ACP's context usage). Shown live (the
		// session's context meter moves while it works); the result line keeps the last one
		const int64_t used = static_cast<int64_t>(update["used"].as_number(-1.0));
		const int64_t size = static_cast<int64_t>(update["size"].as_number(-1.0));
		if (used >= 0 || size > 0) {
			if (used >= 0) context_used_ = used;
			if (size > 0) context_size_ = size;
			live(Json::object({ { "type", "system" }, { "subtype", "context_usage" }, { "used", static_cast<double>(context_used_) },
					 { "size", static_cast<double>(context_size_) } }),
				out);
		}
		return;
	}
	// the agent named the session (ACP's session_info_update: {title, updatedAt})
	if (kind == "session_info_update") {
		if (const std::string& title = update["title"].as_string(); !title.empty()) {
			Event e;
			e.kind = Event::Kind::Title;
			e.text = title;
			e.name = "ai";
			out.events.push_back(std::move(e));
		}
		return;
	}
	if (kind == "notice") {
		Event e;
		e.kind = Event::Kind::Notice;
		e.error = update["severity"].as_string() == "error";
		e.text = update["title"].as_string();
		if (!update["description"].as_string().empty()) e.text += ": " + update["description"].as_string();
		out.events.push_back(std::move(e));
	}
	// the agent's slash commands (sent as a prompt "/name args", as ACP says), with the editor's own
	if (kind == "available_commands_update") {
		Event e;
		e.kind = Event::Kind::Commands;
		e.commands = slash::merge(slash::from_acp(update["availableCommands"]), slash::editor_common(!auth_methods_.items().empty()));
		out.events.push_back(std::move(e));
		return;
	}
	// user_message_chunk (the chat has it), config updates: nothing to show
}

void Client::chunk(bool thought, std::string_view text, Out& out) {
	const Open want = thought ? Open::Thought : Open::Text;
	if (open_ != want) {
		flush(out);
		open_ = want;
		open_id_ = std::format("{}-msg-{}", nonce_, ++message_counter_);
		live(Json::object({ { "type", "stream_event" }, { "event", Json::object({ { "type", "message_start" }, { "message", Json::object({ { "id", Json(open_id_) } }) } }) },
				 { "parent_tool_use_id", Json() } }),
			out);
		live(Json::object({ { "type", "stream_event" },
				 { "event", Json::object({ { "type", "content_block_start" }, { "index", 0 },
								{ "content_block", Json::object({ { "type", thought ? "thinking" : "text" } }) } }) },
				 { "parent_tool_use_id", Json() } }),
			out);
	}
	open_text_ += text;
	Json delta = thought ? Json::object({ { "type", "thinking_delta" }, { "thinking", Json(text) } }) : Json::object({ { "type", "text_delta" }, { "text", Json(text) } });
	live(Json::object({ { "type", "stream_event" }, { "event", Json::object({ { "type", "content_block_delta" }, { "index", 0 }, { "delta", std::move(delta) } }) },
			 { "parent_tool_use_id", Json() } }),
		out);
}

void Client::flush(Out& out) {
	if (open_ == Open::None) return;
	const bool thought = open_ == Open::Thought;
	Json block = thought ? Json::object({ { "type", "thinking" }, { "thinking", Json(open_text_) } }) : Json::object({ { "type", "text" }, { "text", Json(open_text_) } });
	both(Json::object({ { "type", "assistant" },
			 { "message", Json::object({ { "id", Json(open_id_) }, { "role", "assistant" }, { "content", Json::array({ std::move(block) }) } }) },
			 { "parent_tool_use_id", Json() } }),
		out);
	open_ = Open::None;
	open_text_.clear();
	open_id_.clear();
}

void Client::tool_call(const Json& update, bool first, Out& out) {
	flush(out);
	const std::string id = update["toolCallId"].as_string();
	if (id.empty()) return;
	Tool& t = tools_[id];
	if (first && t.finished) t = Tool{}; // an id used again: a new call (a new editor id too)
	for (const auto& [k, v] : update.members()) {
		if (k == "sessionUpdate" || v.is_null()) continue;
		t.call.set(k, v);
	}
	if (t.finished) return;
	const std::string oid = out_id(t, id);
	const MappedTool m = map_tool(t.call);
	const std::string& status = t.call["status"].as_string();
	const bool done = status == "completed" || status == "failed";
	// the call, once (again when what it does became clear: its diff, its command)
	const std::string shown = m.name + m.input.dump();
	if (!t.announced || shown != t.name) {
		both(Json::object({ { "type", "assistant" },
				 { "message", Json::object({ { "id", Json("acp_tool_" + oid) }, { "role", "assistant" },
								  { "content", Json::array({ Json::object({ { "type", "tool_use" }, { "id", Json(oid) }, { "name", Json(m.name) }, { "input", m.input } }) }) } }) },
				 { "parent_tool_use_id", Json() } }),
			out);
		t.announced = true;
		t.name = shown;
	}
	if (!done) return;
	t.finished = true;
	const bool failed = status == "failed";
	std::vector<const Json*> diffs;
	for (const Json& c : t.call["content"].items()) {
		if (c["type"].as_string() == "diff") diffs.push_back(&c);
	}
	auto result_line = [&](const std::string& tool_id, const Json* diff) {
		Json line = Json::object({ { "type", "user" },
			{ "message", Json::object({ { "role", "user" },
							 { "content", Json::array({ Json::object({ { "type", "tool_result" }, { "tool_use_id", Json(tool_id) },
											  { "content", Json(result_text(t.call)) }, { "is_error", failed } }) }) } }) },
			{ "parent_tool_use_id", Json() } });
		if (diff && !failed) {
			const std::string& path = (*diff)["path"].as_string();
			const bool created = !(*diff)["oldText"].is_string();
			const std::string old_text = (*diff)["oldText"].as_string(), new_text = (*diff)["newText"].as_string();
			Json r = Json::object({ { "type", created ? "create" : "update" }, { "filePath", Json(path) } });
			// a whole file, or a part of one: where it sits in the file now
			int offset = 0;
			bool whole = created;
			if (!created && read_file) {
				if (const auto now = read_file(path)) {
					if (*now == new_text) whole = true;
					else if (!new_text.empty()) {
						const size_t at = now->find(new_text);
						if (at != std::string::npos) offset = lines_before(*now, at);
					}
				}
			}
			if (created) r.set("content", Json(new_text));
			else {
				r.set("structuredPatch", structured_patch(old_text, new_text, offset));
				if (whole) r.set("originalFile", Json(old_text));
			}
			line.set("toolUseResult", std::move(r));
		}
		both(std::move(line), out);
	};
	if (diffs.empty()) {
		result_line(oid, nullptr);
		return;
	}
	result_line(oid, diffs[0]);
	// one step per further file: each its own call and result
	for (size_t i = 1; i < diffs.size(); ++i) {
		const std::string sub = std::format("{}~{}", oid, i);
		Json one = t.call;
		one.set("content", Json::array({ *diffs[i] }));
		const MappedTool sm = map_tool(one);
		both(Json::object({ { "type", "assistant" },
				 { "message", Json::object({ { "id", Json("acp_tool_" + sub) }, { "role", "assistant" },
								  { "content", Json::array({ Json::object({ { "type", "tool_use" }, { "id", Json(sub) }, { "name", Json(sm.name) }, { "input", sm.input } }) }) } }) },
				 { "parent_tool_use_id", Json() } }),
			out);
		result_line(sub, diffs[i]);
	}
}

void Client::plan(const Json& entries, Out& out) {
	flush(out);
	Json todos = Json::array();
	for (const Json& e : entries.items()) {
		std::string status = e["status"].as_string();
		if (status != "in_progress" && status != "completed") status = "pending";
		todos.push(Json::object({ { "content", e["content"] }, { "status", Json(status) }, { "activeForm", e["content"] } }));
	}
	const std::string id = std::format("{}-plan-{}", nonce_, ++plan_counter_);
	both(Json::object({ { "type", "assistant" },
			 { "message", Json::object({ { "id", Json("acp_msg_" + id) }, { "role", "assistant" },
							  { "content", Json::array({ Json::object({ { "type", "tool_use" }, { "id", Json(id) }, { "name", "TodoWrite" },
												{ "input", Json::object({ { "todos", std::move(todos) } }) } }) }) } }) },
			 { "parent_tool_use_id", Json() } }),
		out);
	both(Json::object({ { "type", "user" },
			 { "message", Json::object({ { "role", "user" },
							  { "content", Json::array({ Json::object({ { "type", "tool_result" }, { "tool_use_id", Json(id) }, { "content", "Plan updated" } }) }) } }) },
			 { "parent_tool_use_id", Json() } }),
		out);
}

} // namespace ed::engine::acp
