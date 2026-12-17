// "Edit Context…": the conversation as the model carries it, item by item, so the user can curate it (a
// wrong context makes the AI keep failing). Every engine: the items come from the Conversation's blocks
// (Claude Code's stream-json and an ACP agent's events are mapped onto the same ones).
//
// The items, grouped by turn (a turn starts with a message of the user): the user's messages, the
// answers (a bot's report too), each tool call with its result, and markers (a compaction, a handoff /
// fresh restart: the context was reset there). Each has its tokens, an ESTIMATE (chars / 4); a turn whose
// growth of the window the engine measured (Block::context_used on its Result) counts that instead.
// Flags: a large tool result (> 5k tokens), a file read again (session/tool_patterns), a failed call, a
// marker. Nothing is dropped by default; quick actions drop the large results or the failed attempts,
// "rewind" drops everything after a message (and the message too, when it goes back to the composer).
//
// What is kept becomes the handoff of a fresh restart of the same engine (handoff_from_selection in
// session/handoff), with the pinned notes (facts the model must keep, kept per session in
// <config>/sessions-notes/<key>.md and re-sent on later fresh restarts / engine switches) and a summary.
// Pure: tests/unit_context_edit.cpp. The modal: session/context_editor.
#pragma once

#include "session/agent_protocol.hpp"

#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

namespace ed::session {

// a tool result past this is flagged large (and "Drop large tool results" drops it)
inline constexpr int64_t kLargeResultTokens = 5000;

struct CtxItem {
	enum class Kind : uint8_t { User, Answer, Tool, Marker };
	Kind kind = Kind::Answer;
	size_t block = 0;      // its block in the conversation
	size_t turn = 0;       // its turn (ContextEdit::turns)
	std::string title;     // one line: the message, the answer, "Read main.cpp", "Context compacted (auto)"
	std::string detail;    // a tool's result head (one line), "" none
	std::string message;   // a user message: its whole text (a rewind puts it back in the composer)
	int64_t tokens = 0;    // estimate (chars / 4)
	int64_t result_tokens = 0; // a tool's result alone
	bool large = false, reread = false, failed = false, retry = false;
	bool compaction = false, handoff = false; // markers
	bool keep = true;
	std::string key;       // what it is across a rebuild (carry_from): its tool id, else kind + ordinal
	bool toggles() const { return kind != Kind::Marker; }
};

struct CtxTurn {
	size_t first = 0, end = 0;               // items [first, end)
	size_t user = static_cast<size_t>(-1);   // its user message (an item), none before the first message
	int64_t estimate = 0;                    // its items' estimates
	int64_t measured = -1;                   // the window's growth over it, as the engine reported (-1 unknown)
};

class ContextEdit {
public:
	static constexpr size_t npos = static_cast<size_t>(-1);
	// `cwd`: the session's folder (tool paths relative to it)
	static ContextEdit from_blocks(const std::vector<Block>& blocks, const std::string& cwd = {});

	const std::vector<CtxItem>& items() const { return items_; }
	const std::vector<CtxTurn>& turns() const { return turns_; }
	size_t block_count() const { return blocks_; }

	void set_keep(size_t item, bool keep);
	void set_turn_keep(size_t turn, bool keep);
	void keep_all();
	// the quick actions: how many items they dropped
	size_t drop_large(int64_t threshold = kLargeResultTokens);
	size_t drop_failed();
	// drops everything after the user message of `item`'s turn (`item` itself when it is one); with
	// `to_composer` the message too, and its text is returned (it goes back to the composer); "" else.
	// False-y (nothing done) when the turn has no user message.
	std::string rewind(size_t item, bool to_composer, bool* done = nullptr);
	// the user's message of a turn that was rewound "to the composer" ("" none)
	const std::string& composer_text() const { return composer_; }
	void clear_composer() { composer_.clear(); }

	// the toggling items, those kept, their tokens (the measured turns: their measure, scaled by the
	// share of their estimate kept)
	size_t total_count() const;
	size_t kept_count() const;
	int64_t total_tokens() const;
	int64_t kept_tokens() const;
	// all of a turn's items kept / none of them
	bool turn_all_kept(size_t turn) const;
	bool turn_none_kept(size_t turn) const;
	// per block of the conversation: kept (only items can be; every other block is not)
	std::vector<bool> keep_mask() const;
	// the dropped / kept choices of `old` (the conversation grew while the modal was open) kept here
	void carry_from(const ContextEdit& old);
	// the line under the list: "Keeps ~42k of ~214k tokens · 12 of 15 items"
	std::string footer() const;

private:
	std::vector<CtxItem> items_;
	std::vector<CtxTurn> turns_;
	size_t blocks_ = 0;
	std::string composer_;
};

// the notes pinned to a session ("Facts the model must keep"): read / written under
// <config_dir>/sessions-notes/<key>.md ("" when there are none)
std::filesystem::path pinned_notes_file(const std::filesystem::path& config_dir, const std::string& key);
std::string read_pinned_notes(const std::filesystem::path& config_dir, const std::string& key);
bool write_pinned_notes(const std::filesystem::path& config_dir, const std::string& key, const std::string& notes);
// what goes into a handoff for them: pinned_notes_section (session/handoff)
// "Context edited: kept 12 of 15 items (~42k tokens), notes: the right file is hello.go"
std::string context_edited_notice(const ContextEdit& edit, const std::string& notes);

} // namespace ed::session
