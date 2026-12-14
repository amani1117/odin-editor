// What a subagent did, from its conversation: counts, the step it is on, its last build, its
// report and the task it was given. No UI: the subagent viewer shows it, the tests check it.
#pragma once

#include "session/agent_protocol.hpp"

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace ed::session {

// What an agent did so far, from its conversation: the counts and the step it is on.
struct AgentSummary {
	int reads = 0;                 // files read (distinct)
	int commands = 0;              // shell commands run
	int added = 0, removed = 0;    // lines its edits added / removed
	struct File {
		std::string path;          // as the agent wrote it
		int added = 0, removed = 0;
		int edits = 0;
	};
	std::vector<File> files;       // files it edited or wrote, in the order it first touched them
	std::string build;             // its last build / test: "mvn -pl app -am test"
	int build_state = 0;           // 0 none, 1 running, 2 passed, 3 failed
	std::string now;               // the step it is on ("" none): its label
	int64_t now_since = 0;         // when that step started (Unix seconds), 0 unknown
	std::string report;            // its last text (the final report once it ended)
};
AgentSummary summarize_agent(const Conversation& conversation);
// "## STATUS: READY", "## Decisões"...: the report's sections (heading lines), in order
std::vector<std::string> report_sections(std::string_view report);
// the first user message of an agent's transcript line ("" when the line is no prompt)
std::string prompt_of_line(std::string_view line);


} // namespace ed::session
