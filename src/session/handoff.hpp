// The engine switch: a session goes on in place on another engine (AgentView::follow_engine) and the
// new engine gets the whole conversation, unseen, before the next message (handoff_prompt wrapped in
// handoff_wrap; a transcript read back hides it again: handoff_unwrap). handoff_summary: a short one
// (what was asked, where it got to, the files touched). Pure (unit tested in tests/unit_engines.cpp).
#pragma once

#include "session/agent_protocol.hpp"

#include <string>
#include <vector>

namespace ed::session {

struct HandoffInfo {
	std::string from_engine; // "Claude Code"
	std::string to_engine;   // "Codex"
	std::string title;       // the session's title ("" none)
	std::string cwd;         // its folder
	std::string session_id;  // the old session's id ("" not known)
	std::vector<std::string> files; // what it changed (relative paths); empty: its Edit / Write steps say
};

// at most `max_chars` (the composer is no place for a whole transcript): the first request, the
// latest requests and answers, the files, then what to do next
std::string handoff_summary(const std::vector<Block>& blocks, const HandoffInfo& info, size_t max_chars = 3500);

// the WHOLE conversation as markdown: every request and answer, each step as one line (tool and
// its argument), what a bot reported; for an engine switch that carries everything
std::string handoff_transcript(const std::vector<Block>& blocks, const HandoffInfo& info);

// the first prompt of a session that takes over on another engine (the engine switcher, Mod+Alt+E):
// the summary, then the whole conversation inline when it fits in `inline_max`, else where the
// file `transcript_file` holds it (written by the caller) and its latest part inline
std::string handoff_prompt(const std::vector<Block>& blocks, const HandoffInfo& info, const std::string& transcript_file,
	size_t inline_max = 60000);

// how much of the conversation goes inline before the file is referenced (~100k tokens)
inline constexpr size_t kHandoffInline = 400000;

// handoff_wrap / handoff_unwrap: session/agent_protocol.hpp (a transcript read back needs them)

} // namespace ed::session
