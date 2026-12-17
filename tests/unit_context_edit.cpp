// "Edit Context…" (session/context_edit, session/handoff): the items of a conversation as the model carries
// them (user messages, answers, tool calls with their results, the compaction / handoff markers), their
// token estimates and the turns the engine measured, the flags (large results, files read again, failed
// calls), the quick actions, the rewind, the carried choices, the pinned notes on disk, and the handoff
// built only from what is kept.
#include "session/agent_protocol.hpp"
#include "session/context_edit.hpp"
#include "session/handoff.hpp"
#include "core/json.hpp"

#include <cstdio>
#include <filesystem>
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
using session::Block;
using session::ContextEdit;
using session::Conversation;
using session::CtxItem;

void tool(Conversation& c, const std::string& id, const std::string& name, const std::string& input, const std::string& result, bool error = false) {
	c.apply_line(R"({"type":"assistant","message":{"id":"m_)" + id + R"(","role":"assistant","content":[{"type":"tool_use","id":")" + id + R"(","name":")" +
		name + R"(","input":)" + input + "}]}}");
	c.apply_line(R"({"type":"user","message":{"role":"user","content":[{"type":"tool_result","tool_use_id":")" + id + R"(","content":")" + result +
		R"(","is_error":)" + (error ? "true" : "false") + "}]}}");
}

void answer(Conversation& c, const std::string& id, const std::string& text) {
	c.apply_line(R"({"type":"assistant","message":{"id":")" + id + R"(","role":"assistant","content":[{"type":"text","text":")" + text + R"("}]}})");
}

// the turn's last model call held `used` tokens (its usage: what the window holds), then the result
void result(Conversation& c, int64_t used) {
	c.apply_line(R"({"type":"assistant","message":{"id":"u)" + std::to_string(used) + R"(","role":"assistant","content":[],"usage":{"input_tokens":)" +
		std::to_string(used) + R"(,"output_tokens":10}}})");
	c.apply_line(R"({"type":"result","subtype":"success","num_turns":1,"usage":{"input_tokens":)" + std::to_string(used) +
		R"(,"output_tokens":10},"modelUsage":{"claude-opus-5-5":{"inputTokens":)" + std::to_string(used) + R"(,"contextWindow":200000}}})");
}

// two turns: a big file read twice, a failing command, the answers; the engine measured both turns
Conversation sample() {
	Conversation c;
	c.apply_line(R"({"type":"system","subtype":"init","session_id":"s1","model":"claude-opus-5-5","cwd":"/proj"})");
	c.add_user("fix the build");
	tool(c, "t1", "Read", R"({"file_path":"/proj/main.go"})", std::string(30000, 'x'));
	tool(c, "t2", "Bash", R"({"command":"go build ./..."})", "exit status 1: undefined: Foo", true);
	tool(c, "t3", "Read", R"({"file_path":"/proj/main.go"})", std::string(30000, 'y'));
	answer(c, "a1", "The build fails on Foo.");
	result(c, 40000);
	c.add_user("use hello.go instead");
	tool(c, "t4", "Edit", R"({"file_path":"/proj/hello.go","old_string":"a","new_string":"b"})", "The file was updated.");
	answer(c, "a2", "Done: hello.go now defines Foo.");
	result(c, 52000);
	return c;
}

void test_items() {
	const Conversation c = sample();
	const ContextEdit e = ContextEdit::from_blocks(c.blocks(), "/proj");
	CHECK(e.turns().size() == 2);
	CHECK(e.items().size() == 8);
	CHECK(e.total_count() == 8 && e.kept_count() == 8); // nothing dropped by default
	const auto& it = e.items();
	CHECK(it[0].kind == CtxItem::Kind::User && it[0].title == "fix the build" && it[0].message == "fix the build");
	CHECK(it[1].kind == CtxItem::Kind::Tool && it[1].large && !it[1].reread && !it[1].failed);
	CHECK(it[1].result_tokens == 7500);
	CHECK(it[2].kind == CtxItem::Kind::Tool && it[2].failed && !it[2].large);
	CHECK(it[3].reread && it[3].large);
	CHECK(it[4].kind == CtxItem::Kind::Answer && it[4].title == "The build fails on Foo.");
	CHECK(it[5].kind == CtxItem::Kind::User && it[5].turn == 1);
	CHECK(it[6].kind == CtxItem::Kind::Tool && !it[6].reread && !it[6].large);
	// estimates: chars / 4
	CHECK(it[0].tokens == 4); // "fix the build": 13 chars
	CHECK(it[4].tokens == (23 + 3) / 4);
	CHECK(e.turns()[0].user == 0 && e.turns()[1].user == 5);
	CHECK(e.turns()[0].first == 0 && e.turns()[0].end == 5 && e.turns()[1].first == 5 && e.turns()[1].end == 8);
	// the first turn's growth is not known (the window held the system prompt too); the second's is
	CHECK(e.turns()[0].measured == -1);
	CHECK(e.turns()[1].measured == 12000);
	CHECK(e.total_tokens() == e.turns()[0].estimate + 12000);
	CHECK(e.kept_tokens() == e.total_tokens());
	// one flag per block
	const std::vector<bool> mask = e.keep_mask();
	CHECK(mask.size() == c.blocks().size());
	CHECK(mask[it[0].block] && mask[it[7].block]);
	for (size_t i = 0; i < c.blocks().size(); ++i)
		if (c.blocks()[i].kind == Block::Kind::Result) CHECK(!mask[i]);
}

void test_actions() {
	const Conversation c = sample();
	ContextEdit e = ContextEdit::from_blocks(c.blocks(), "/proj");
	CHECK(e.drop_large() == 2);
	CHECK(!e.items()[1].keep && !e.items()[3].keep && e.items()[2].keep);
	CHECK(e.drop_large() == 0);
	CHECK(e.drop_failed() == 1 && !e.items()[2].keep);
	CHECK(e.kept_count() == 5);
	CHECK(e.kept_tokens() < e.total_tokens());
	CHECK(!e.turn_all_kept(0) && !e.turn_none_kept(0) && e.turn_all_kept(1));
	e.keep_all();
	CHECK(e.kept_count() == 8);
	// a whole turn
	e.set_turn_keep(1, false);
	CHECK(e.turn_none_kept(1) && e.kept_count() == 5);
	// the measured turn counts its share of the measure
	e.keep_all();
	e.set_keep(6, false); // the Edit: most of the second turn's estimate
	const int64_t t1 = e.turns()[1].estimate;
	const int64_t kept1 = e.items()[5].tokens + e.items()[7].tokens;
	CHECK(e.kept_tokens() == e.turns()[0].estimate + static_cast<int64_t>(12000.0 * static_cast<double>(kept1) / static_cast<double>(t1) + 0.5));
	CHECK(e.footer().starts_with("Keeps ~"));
	CHECK(e.footer().find("7 of 8 items") != std::string::npos);
}

void test_rewind() {
	const Conversation c = sample();
	ContextEdit e = ContextEdit::from_blocks(c.blocks(), "/proj");
	bool done = false;
	// on an answer of the first turn: back to its message
	CHECK(e.rewind(4, false, &done).empty() && done);
	CHECK(e.items()[0].keep);
	for (size_t i = 1; i < e.items().size(); ++i) CHECK(!e.items()[i].keep);
	CHECK(e.composer_text().empty());
	// the second message goes back to the composer: it is dropped too
	e.keep_all();
	CHECK(e.rewind(5, true, &done) == "use hello.go instead" && done);
	CHECK(!e.items()[5].keep && !e.items()[6].keep && !e.items()[7].keep && e.items()[4].keep);
	CHECK(e.composer_text() == "use hello.go instead");
	e.keep_all();
	CHECK(e.composer_text().empty());
	// out of range
	CHECK(e.rewind(99, false, &done).empty() && !done);
}

void test_markers_and_carry() {
	Conversation c = sample();
	c.apply_line(R"({"type":"system","subtype":"compact_boundary","compact_metadata":{"trigger":"auto","pre_tokens":180000}})");
	c.add_notice("Now on Codex: your next message goes to it, with the whole conversation so far on Claude Code.");
	c.add_notice("Something unrelated"); // not a marker
	ContextEdit before = ContextEdit::from_blocks(c.blocks(), "/proj");
	CHECK(before.items().size() == 10);
	CHECK(before.items()[8].kind == CtxItem::Kind::Marker && before.items()[8].compaction && !before.items()[8].toggles());
	CHECK(before.items()[9].handoff && !before.items()[9].compaction);
	CHECK(before.total_count() == 8);
	before.set_keep(8, true); // a marker does not toggle
	CHECK(!before.items()[8].keep);
	before.set_keep(1, false);
	before.set_keep(4, false);
	// the conversation grows (a turn ended while the modal was open): the choices stay
	c.add_user("and now the tests");
	tool(c, "t5", "Read", R"({"file_path":"/proj/main.go"})", "short");
	answer(c, "a3", "All green.");
	result(c, 20000);
	ContextEdit after = ContextEdit::from_blocks(c.blocks(), "/proj");
	after.carry_from(before);
	CHECK(after.turns().size() == 3);
	CHECK(!after.items()[1].keep && !after.items()[4].keep && after.items()[0].keep);
	CHECK(after.items().back().keep);
	// after a compaction a read is not a re-read; the turn after the reset is not measured
	CHECK(!after.items()[after.items().size() - 2].reread);
	CHECK(after.turns()[2].measured == -1);
}

void test_handoff() {
	const Conversation c = sample();
	ContextEdit e = ContextEdit::from_blocks(c.blocks(), "/proj");
	e.drop_large();
	e.drop_failed();
	session::HandoffInfo info;
	info.from_engine = info.to_engine = "Claude Code";
	info.cwd = "/proj";
	const std::vector<bool> keep = e.keep_mask();
	const std::string notes = "the right file is hello.go\ndon't use Foo2";
	const std::string text = session::handoff_from_selection(c.blocks(), keep, info, notes, "We are fixing the build.", "/cfg/handoffs/x.md");
	CHECK(text.find("I edited the context of this session on Claude Code") != std::string::npos);
	CHECK(text.find("<pinned_notes>") != std::string::npos && text.find("the right file is hello.go\ndon't use Foo2") != std::string::npos);
	CHECK(text.find("<summary>\nWe are fixing the build.\n</summary>") != std::string::npos);
	CHECK(text.find("fix the build") != std::string::npos);
	CHECK(text.find("The build fails on Foo.") != std::string::npos);
	CHECK(text.find("use hello.go instead") != std::string::npos);
	CHECK(text.find("- Edit: ") != std::string::npos && text.find("The file was updated.") != std::string::npos);
	// what was dropped is not there at all
	CHECK(text.find("xxxx") == std::string::npos && text.find("yyyy") == std::string::npos);
	CHECK(text.find("go build") == std::string::npos && text.find("undefined: Foo") == std::string::npos);
	CHECK(text.find("/cfg/handoffs/x.md") == std::string::npos); // inline: no file to read
	// too big to go inline: the file is referenced, the latest part inline
	const std::string big = session::handoff_from_selection(c.blocks(), keep, info, "", "", "/cfg/handoffs/x.md", 200);
	CHECK(big.find("/cfg/handoffs/x.md") != std::string::npos && big.find("<latest_part_of_the_conversation>") != std::string::npos);
	CHECK(big.find("<pinned_notes>") == std::string::npos && big.find("<summary>") == std::string::npos);
	// nothing kept: said so
	const std::string none = session::handoff_from_selection(c.blocks(), std::vector<bool>(c.blocks().size(), false), info, notes, "", "/f");
	CHECK(none.find("Nothing of the conversation itself was kept") != std::string::npos && none.find("hello.go") != std::string::npos);
	// the curated transcript: kept only
	const std::string copy = session::curated_transcript(c.blocks(), keep, info);
	CHECK(copy.find("## Me\n\nfix the build") != std::string::npos && copy.find("undefined: Foo") == std::string::npos);
	// the notes section
	CHECK(session::pinned_notes_section("  \n").empty());
	CHECK(session::pinned_notes_section("x\n\n").ends_with("x\n</pinned_notes>\n"));
	// the notice
	const std::string notice = session::context_edited_notice(e, notes);
	CHECK(notice.starts_with("Context edited: kept 5 of 8 items (~"));
	CHECK(notice.find("notes: the right file is hello.go; don't use Foo2") != std::string::npos);
	CHECK(notice.find("stays on disk") != std::string::npos);
	// the notice is a marker the next time
	Conversation c2 = sample();
	c2.add_notice(notice);
	const ContextEdit e2 = ContextEdit::from_blocks(c2.blocks());
	CHECK(e2.items().back().handoff);
}

void test_notes_file() {
	const fs::path dir = fs::temp_directory_path() / "odin_context_edit_tests";
	std::error_code ec;
	fs::remove_all(dir, ec);
	CHECK(session::read_pinned_notes(dir, "abc-123").empty());
	CHECK(session::write_pinned_notes(dir, "abc-123", "the right file is X"));
	CHECK(session::pinned_notes_file(dir, "abc-123") == dir / "sessions-notes" / "abc-123.md");
	CHECK(session::read_pinned_notes(dir, "abc-123") == "the right file is X\n");
	// a key with odd characters stays inside the folder
	CHECK(session::pinned_notes_file(dir, "../x/y").parent_path() == dir / "sessions-notes");
	// blank notes: the file goes
	CHECK(session::write_pinned_notes(dir, "abc-123", "  \n"));
	CHECK(!fs::exists(session::pinned_notes_file(dir, "abc-123")));
	fs::remove_all(dir, ec);
}

void test_acp_shaped() {
	// an ACP agent's events go through the same model (engine::Event -> blocks)
	Conversation c;
	c.add_user("hello");
	engine::Event call;
	call.kind = engine::Event::Kind::ToolStarted;
	call.id = "call_1";
	call.name = "Read";
	call.json = Json::object({ { "path", "/p/a.txt" } });
	c.apply(call);
	engine::Event done;
	done.kind = engine::Event::Kind::ToolFinished;
	done.id = "call_1";
	done.text = std::string(24000, 'z');
	c.apply(done);
	const ContextEdit e = ContextEdit::from_blocks(c.blocks());
	CHECK(e.items().size() == 2);
	CHECK(e.items()[1].kind == CtxItem::Kind::Tool && e.items()[1].large);
}

} // namespace

int main() {
	test_items();
	test_actions();
	test_rewind();
	test_markers_and_carry();
	test_handoff();
	test_notes_file();
	test_acp_shaped();
	std::printf("%d checks, %d failures\n", g_checks, g_failures);
	return g_failures == 0 ? 0 : 1;
}
