// The measurement of a session's usage, every engine: Claude Code's result line with its cache split
// and context window, its compact_boundary, an ACP agent's usage_update (used / size) and PromptResponse
// usage through the client, the context-window estimates (engine/context_window), the meter's text and
// the usage log's JSON lines (session/usage_log), its rotation.
#include "session/agent_protocol.hpp"
#include "session/usage_log.hpp"
#include "session/tool_patterns.hpp"
#include "engine/acp_protocol.hpp"
#include "engine/context_window.hpp"

#include <cstdio>
#include <fstream>
#include <string>

namespace {

int g_failures = 0;
int g_checks = 0;

#define CHECK(condition)                                                                  \
	do {                                                                                  \
		++g_checks;                                                                       \
		if (!(condition)) {                                                               \
			++g_failures;                                                                 \
			std::fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #condition); \
		}                                                                                 \
	} while (0)

namespace fs = std::filesystem;
using namespace ed;
using session::Conversation;

void test_claude_result() {
	Conversation c;
	c.apply_line(R"({"type":"system","subtype":"init","session_id":"s1","model":"claude-opus-5-5","cwd":"/p"})");
	// a model call: its input (fresh + cache) is what the window holds now, while the turn works
	c.apply_line(R"({"type":"assistant","message":{"id":"m1","role":"assistant","content":[{"type":"text","text":"a"}],
		"usage":{"input_tokens":10,"cache_read_input_tokens":40000,"cache_creation_input_tokens":2000,"output_tokens":50}}})");
	CHECK(c.context().used == 42010);
	CHECK(c.context().size == 0);
	c.apply_line(R"({"type":"assistant","message":{"id":"m2","role":"assistant","content":[{"type":"text","text":"b"}],
		"usage":{"input_tokens":5,"cache_read_input_tokens":42000,"cache_creation_input_tokens":3000,"output_tokens":80}}})");
	CHECK(c.context().used == 45005);
	// a subagent's call is not the main context
	c.apply_line(R"({"type":"assistant","parent_tool_use_id":"tu1","message":{"id":"m3","role":"assistant","content":[{"type":"text","text":"x"}],
		"usage":{"input_tokens":5,"cache_read_input_tokens":190000,"output_tokens":1}}})");
	CHECK(c.context().used == 45005);
	// the result: the turn's sums (cache split kept) and the window from modelUsage (the session's model)
	c.apply_line(R"({"type":"result","subtype":"success","is_error":false,"num_turns":2,"duration_ms":4200,"total_cost_usd":0.12,
		"usage":{"input_tokens":15,"cache_read_input_tokens":82000,"cache_creation_input_tokens":5000,"output_tokens":130},
		"modelUsage":{"claude-haiku-4-5":{"inputTokens":900,"outputTokens":10,"contextWindow":200000},
			"claude-opus-5-5":{"inputTokens":15,"cacheReadInputTokens":82000,"outputTokens":130,"contextWindow":1000000}}})");
	CHECK(c.take_turn_finished());
	const session::TurnStats& t = c.last_turn();
	CHECK(t.fresh_input == 15 && t.cache_read == 82000 && t.cache_write == 5000);
	CHECK(t.input_tokens == 87015); // total input, as before (format_turn, the status bar)
	CHECK(t.output_tokens == 130);
	CHECK(t.context_used == 45005);  // the last call, not the turn's sum
	CHECK(t.context_size == 1000000);
	CHECK(t.model == "claude-opus-5-5");
	CHECK(c.context().size == 1000000);
}

void test_compact_boundary() {
	Conversation c;
	c.apply_line(R"({"type":"assistant","message":{"id":"m1","role":"assistant","content":[{"type":"text","text":"a"}],"usage":{"input_tokens":150000}}})");
	const size_t before = c.size();
	c.apply_line(R"({"type":"system","subtype":"compact_boundary","compact_metadata":{"trigger":"auto","pre_tokens":142000}})");
	CHECK(c.size() == before + 1);
	CHECK(c.blocks().back().kind == session::Block::Kind::Notice);
	CHECK(c.blocks().back().text.find("Context compacted (auto)") == 0);
	CHECK(c.blocks().back().text.find("142k") != std::string::npos);
	CHECK(c.context().compactions == 1 && c.context().last_pre_tokens == 142000 && c.context().compacted && c.context().used == 0);
	// a transcript's spelling
	c.apply_line(R"({"type":"system","subtype":"compact_boundary","compactMetadata":{"trigger":"manual","preTokens":90000},"timestamp":"2026-12-01T10:00:00Z"})");
	CHECK(c.context().compactions == 2 && c.context().last_trigger == "manual" && c.context().last_pre_tokens == 90000);
	const auto seen = c.take_compactions();
	CHECK(seen.size() == 2 && seen[0].trigger == "auto" && seen[0].pre_tokens == 142000 && seen[1].trigger == "manual");
	CHECK(c.take_compactions().empty());
	// the next call measures it again
	c.apply_line(R"({"type":"assistant","message":{"id":"m2","role":"assistant","content":[{"type":"text","text":"b"}],"usage":{"input_tokens":12000}}})");
	CHECK(c.context().used == 12000 && !c.context().compacted);
	c.apply_line(R"({"type":"result","subtype":"success","usage":{"input_tokens":12000,"output_tokens":3}})");
	CHECK(c.last_turn().compactions == 2 && c.last_turn().compact_pre_tokens == 90000);
}

std::string rpc_update(const Json& u) {
	return Json::object({ { "jsonrpc", "2.0" }, { "method", "session/update" }, { "params", Json::object({ { "sessionId", "s-1" }, { "update", u } }) } }).dump();
}

void test_acp_usage() {
	engine::acp::Client client;
	client.now_iso = [] { return std::string("2026-12-01T10:00:00.000Z"); };
	Conversation chat;
	auto take = [&](engine::acp::Out out) {
		for (const engine::Event& e : out.events) chat.apply(e);
		return out;
	};
	auto feed = [&](const std::string& line) {
		engine::acp::Out out;
		client.receive(line, out);
		return take(std::move(out));
	};
	engine::acp::Options o;
	o.cwd = "/proj";
	engine::acp::Out begin;
	client.begin(o, begin);
	feed(R"({"jsonrpc":"2.0","id":0,"result":{"protocolVersion":1,"agentCapabilities":{}}})");
	feed(R"({"jsonrpc":"2.0","id":1,"result":{"sessionId":"s-1"}})");
	engine::acp::Out p;
	client.prompt("hello", {}, p);
	int prompt_id = -1;
	for (const std::string& s : p.send) {
		if (auto j = Json::parse(s); j && (*j)["method"].as_string() == "session/prompt") prompt_id = (*j)["id"].as_int();
	}
	take(std::move(p));
	CHECK(prompt_id >= 0);
	// usage_update: the meter moves mid-turn
	feed(rpc_update(*Json::parse(R"({"sessionUpdate":"usage_update","used":53000,"size":272000,"cost":{"amount":0.02,"currency":"USD"}})")));
	CHECK(chat.context().used == 53000 && chat.context().size == 272000);
	feed(rpc_update(*Json::parse(R"({"sessionUpdate":"usage_update","used":61000,"size":272000})")));
	CHECK(chat.context().used == 61000);
	// the PromptResponse's usage: the cached part inside inputTokens (OpenAI's way)
	auto end = feed(Json::object({ { "jsonrpc", "2.0" }, { "id", prompt_id },
		{ "result", *Json::parse(R"({"stopReason":"end_turn","usage":{"inputTokens":70000,"outputTokens":900,"cachedReadTokens":60000,"cachedWriteTokens":4000,"thoughtTokens":300,"totalTokens":70900}})") } }).dump());
	CHECK(chat.take_turn_finished());
	const session::TurnStats& t = chat.last_turn();
	CHECK(t.fresh_input == 6000 && t.cache_read == 60000 && t.cache_write == 4000 && t.output_tokens == 900);
	CHECK(t.context_used == 61000 && t.context_size == 272000);
	CHECK(t.cost_usd > 0.019 && t.cost_usd < 0.021);
	// the transcript's result line keeps the context (a reloaded session shows it)
	bool kept = false;
	for (const std::string& l : end.transcript) {
		if (auto j = Json::parse(l); j && (*j)["type"].as_string() == "result") kept = (*j)["odin_context"]["used"].as_int() == 61000;
	}
	CHECK(kept);
	// an agent counting the cache beside the input
	const Json beside = engine::acp::result_usage(*Json::parse(R"({"inputTokens":500,"cachedReadTokens":9000,"outputTokens":7})"));
	CHECK(beside["input_tokens"].as_int() == 500 && beside["cache_read_input_tokens"].as_int() == 9000);
}

void test_context_window() {
	using engine::context_window_estimate;
	CHECK(context_window_estimate("claude", "claude-opus-5-5") == 200000);
	CHECK(context_window_estimate("claude", "opus[1m]") == 1000000);
	CHECK(context_window_estimate("claude", "claude-sonnet-4-5[1m]") == 1000000);
	CHECK(context_window_estimate("claude", "") == 200000);
	CHECK(context_window_estimate("codex", "gpt-5-codex") == 272000);
	CHECK(context_window_estimate("codex", "gpt-5.2") == 400000);
	CHECK(context_window_estimate("codex", "") == 272000);
	CHECK(context_window_estimate("agy", "gemini-3-pro") == 1000000);
	CHECK(context_window_estimate("opencode", "anthropic/claude-sonnet-4-5") == 200000);
	CHECK(context_window_estimate("kiro", "mystery-model") == 0);
	// the meter's words
	CHECK(session::context_label(128000, 200000) == "64% \xC2\xB7 128k/200k");
	CHECK(session::context_label(128000, 0) == "128k");
	CHECK(session::context_label(0, 0).empty());
	CHECK(session::context_percent(181000, 200000) == 91);
	CHECK(session::context_percent(5, 0) == -1);
	CHECK(session::short_tokens(950) == "950" && session::short_tokens(1234) == "1.2k" && session::short_tokens(1000000) == "1M" &&
		session::short_tokens(1500000) == "1.5M");
}

void test_log_lines(const fs::path& dir) {
	session::UsageMeta m;
	m.session = "1765-1";
	m.title = "Fix \"main\" — açúcar";
	m.engine = "";
	m.model = "claude-opus-5-5";
	m.cwd = "/p";
	m.bot = "revi";
	m.origin = "flow";
	session::TurnStats s;
	s.fresh_input = 15;
	s.cache_read = 82000;
	s.cache_write = 5000;
	s.output_tokens = 130;
	s.cost_usd = 0.12;
	s.seconds = 4.2;
	s.context_used = 45005;
	s.context_size = 200000;
	s.injected.instructions = 4000; // chars -> 1000 tokens
	s.injected.persona = 10;
	const std::string line = session::usage_turn_line(m, s, 1765000000);
	CHECK(line.starts_with(R"({"v":1,"kind":"turn","t":1765000000,"session":"1765-1","title":"Fix \"main\" — açúcar","engine":"claude","model":"claude-opus-5-5","cwd":"/p","bot":"revi","origin":"flow","in":15,"cache_read":82000,"cache_write":5000,"out":130,"cost":0.12,"seconds":4.2,"ctx_used":45005,"ctx_size":200000,"injected":{"handoff":0,"instructions":1000,"persona":3,"skills":0,"other":0},"error":false,)"));
	CHECK(line.find(R"("error":false,"tools":{"calls":0,)") != std::string::npos);
	const auto j = Json::parse(line);
	CHECK(j && (*j)["title"].as_string() == m.title && line.find('\n') == std::string::npos);
	session::Compaction cp{ "manual", 142000 };
	const std::string cl = session::usage_compaction_line(m, cp, 1765000001);
	CHECK(cl == R"({"v":1,"kind":"compaction","t":1765000001,"session":"1765-1","title":"Fix \"main\" — açúcar","engine":"claude","model":"claude-opus-5-5","cwd":"/p","bot":"revi","origin":"flow","trigger":"manual","pre_tokens":142000})");
	// appended one per line; rotated past the limit
	const uintmax_t limit = line.size() + cl.size() + 2; // reached by these two lines
	CHECK(session::usage_append(dir, line, 1765000000, limit));
	CHECK(session::usage_append(dir, cl, 1765000000, limit));
	std::ifstream in(dir / "turns.jsonl", std::ios::binary);
	std::string all((std::istreambuf_iterator<char>(in)), {});
	CHECK(all == line + "\n" + cl + "\n");
	in.close();
	CHECK(session::usage_append(dir, cl, 1765000000, limit)); // the file is at the limit: rotated first
	CHECK(fs::exists(dir / "turns-2025-12-06.jsonl"));
	CHECK(fs::file_size(dir / "turns.jsonl") == cl.size() + 1);
}

session::ToolCall call(const std::string& name, const std::string& input, size_t chars = 400, bool failed = false) {
	return { name, input, chars, failed };
}

void test_tool_patterns() {
	using session::ToolPatterns;
	ToolPatterns p("/proj");
	// a file read twice with nothing written in between: one duplicate, its tokens wasted
	p.add(call("Read", R"({"file_path":"/proj/src/a.cpp"})", 4000));
	p.add(call("Read", R"({"file_path":"/proj/src/a.cpp"})", 4000));
	// read, written, read again: not a duplicate
	p.add(call("Read", R"({"file_path":"/proj/b.cpp"})"));
	p.add(call("Edit", R"({"file_path":"/proj/b.cpp","old_string":"x","new_string":"y"})"));
	p.add(call("Read", R"({"file_path":"/proj/b.cpp"})"));
	// ranges: lines 1-100 then 50-80 overlap; 200-250 does not
	p.add(call("Read", R"({"file_path":"/proj/c.cpp","offset":1,"limit":100})"));
	p.add(call("Read", R"({"file_path":"/proj/c.cpp","offset":200,"limit":50})"));
	p.add(call("Read", R"({"file_path":"/proj/c.cpp","offset":50,"limit":30})", 800));
	session::ToolStats t = p.take_turn();
	CHECK(t.calls == 8 && t.by_tool["Read"] == 7 && t.by_tool["Edit"] == 1);
	CHECK(t.dup_reads == 2);
	CHECK(t.dup_read_tokens == 1000 + 200);
	CHECK(t.dup_files.size() == 2 && t.dup_files[0].path == "src/a.cpp" && t.dup_files[0].reads == 1 && t.dup_files[0].tokens == 1000);
	CHECK(t.result_tokens == (4000 * 2 + 400 * 5 + 800) / 4);
	// a compaction: reading again what was read before it is expected, counted apart
	p.compaction();
	p.add(call("Read", R"({"file_path":"/proj/src/a.cpp"})", 4000));
	p.add(call("Read", R"({"file_path":"/proj/src/a.cpp"})", 4000)); // and again after that: a duplicate
	t = p.take_turn();
	CHECK(t.reads_after_compact == 1 && t.dup_reads == 1);
	CHECK(p.session().dup_reads == 3 && p.session().files_reread == 2 && p.session().calls == 10);

	// searches: the same one (normalized) again with no edit between; an edit makes it fresh
	p.add(call("Grep", R"({"pattern":"foo","path":"src"})"));
	p.add(call("Grep", R"({"path":"src","pattern":"foo"})"));
	p.add(call("Bash", R"({"command":"cd /proj &&  rg   foo src"})"));
	p.add(call("Bash", R"({"command":"rg foo src"})"));
	p.add(call("Bash", R"({"command":"make test"})"));
	p.add(call("Bash", R"({"command":"make test"})")); // not a search
	p.add(call("Write", R"({"file_path":"/proj/n.cpp","content":"x"})"));
	p.add(call("Grep", R"({"pattern":"foo","path":"src"})"));
	t = p.take_turn();
	CHECK(t.dup_searches == 2);
	CHECK(t.by_tool["Grep"] == 3 && t.by_tool["Bash"] == 4 && t.by_tool["Write"] == 1);

	// a failed call, then the same call again: an error and a retry; another call between: no retry
	p.add(call("Bash", R"({"command":"make"})", 100, true));
	p.add(call("Bash", R"({"command":"make"})", 100, false));
	p.add(call("Bash", R"({"command":"ninja"})", 100, true));
	p.add(call("Read", R"({"file_path":"/proj/x"})"));
	p.add(call("Bash", R"({"command":"ninja"})"));
	// churn: one file edited 4 times in a turn
	for (int i = 0; i < 4; ++i) p.add(call("Edit", R"({"file_path":"/proj/hot.cpp"})"));
	p.add(call("Edit", R"({"file_path":"/proj/cold.cpp"})"));
	// a delegation and an MCP call
	p.add(call("Agent", R"({"subagent_type":"revi","prompt":"review"})", 2000));
	p.add(call("mcp__odin__mark_for_review", R"({"files":[]})"));
	// big results: the 3 biggest over 8k tokens, said safely
	p.add(call("Bash", R"({"command":"GITHUB_TOKEN=abc123 ./build/run.sh --key ghp_abcdefghijklmnopqrstuvwxyz0123 all"})", 40000 * 4));
	p.add(call("Read", R"({"file_path":"/proj/deep/huge.log"})", 30000 * 4));
	p.add(call("Grep", R"({"pattern":"TODO"})", 9000 * 4));
	p.add(call("Bash", R"({"command":"cat x"})", 8500 * 4));
	p.add(call("Bash", R"({"command":"cat small"})", 100));
	t = p.take_turn();
	CHECK(t.errors == 2 && t.retries == 1);
	CHECK(t.edit_churn == 1);
	CHECK(t.subagents == 1 && t.by_tool["Agent"] == 1 && t.by_tool["MCP:odin"] == 1);
	CHECK(t.big.size() == 3 && t.big[0].tool == "Bash" && t.big[0].tokens == 40000 && t.big[1].what == "huge.log" && t.big[2].tokens == 9000);
	CHECK(t.big[0].what == "run.sh --key *** all");
	CHECK(t.big[0].what.find("abc123") == std::string::npos && t.big[0].what.find("GITHUB") == std::string::npos);
	// the log's object
	const std::string j = session::tool_stats_json(t).dump();
	CHECK(j.starts_with(R"({"calls":)") && j.find(R"("by_tool":{)") != std::string::npos && j.find(R"("big":[{"tool":"Bash","tokens":40000,"what":"run.sh --key *** all"})") != std::string::npos);
	CHECK(j.find(R"("dup_files":[])") != std::string::npos);

	// the tool blocks of a conversation, each once
	Conversation c;
	c.apply_line(R"({"type":"system","subtype":"init","session_id":"s","model":"m","cwd":"/proj"})");
	for (int i = 0; i < 2; ++i) {
		const std::string id = "toolu_" + std::to_string(i);
		c.apply_line(R"({"type":"assistant","message":{"id":"m)" + std::to_string(i) + R"(","role":"assistant","content":[{"type":"tool_use","id":")" + id +
			R"(","name":"Read","input":{"file_path":"/proj/a.cpp"}}]}})");
		c.apply_line(R"({"type":"user","message":{"role":"user","content":[{"type":"tool_result","tool_use_id":")" + id + R"(","content":")" +
			std::string(2000, 'x') + R"("}]}})");
	}
	c.apply_line(R"({"type":"result","subtype":"success","usage":{"input_tokens":1,"output_tokens":1}})");
	const session::ToolStats& lt = c.last_turn().tools;
	CHECK(lt.calls == 2 && lt.dup_reads == 1 && lt.dup_read_tokens == 500 && lt.result_tokens == 1000);
	CHECK(lt.dup_files.size() == 1 && lt.dup_files[0].path == "a.cpp");
	c.apply_line(R"({"type":"result","subtype":"success","usage":{"input_tokens":1,"output_tokens":1}})");
	CHECK(c.last_turn().tools.calls == 0 && c.tool_totals().calls == 2);
}

} // namespace

int main() {
	const fs::path dir = fs::temp_directory_path() / "odin_usage_tests";
	std::error_code error;
	fs::remove_all(dir, error);
	test_claude_result();
	test_compact_boundary();
	test_acp_usage();
	test_context_window();
	test_log_lines(dir);
	test_tool_patterns();
	fs::remove_all(dir, error);
	std::printf("%d checks, %d failures\n", g_checks, g_failures);
	return g_failures == 0 ? 0 : 1;
}
