// File references in Claude's text, found without touching the disk (the chat
// checks which ones exist on a worker): "src/app/main.cpp:42:7", "`menu.ts:32-36`",
// "C:\Users\me\x.md", "C:/Users/me/x.md", "~/notes/a.md", "/abs/file.h#L10-L20",
// "CommitGraph.tsx" (a bare name), with trailing punctuation left out.
#pragma once

#include <string>
#include <string_view>
#include <vector>

namespace ed::session {

struct LinkCandidate {
	size_t from = 0, to = 0; // the bytes to underline (the :line suffix included)
	std::string path;        // as written ('\' kept: resolved by the caller)
	int line = 0, column = 0; // 1-based, 0 = none
	int end_line = 0;         // a range ":32-36", "#L10-L20": the last line; 0 = none
};

// one token (no spaces): false when it does not look like a file
bool parse_link(std::string_view token, LinkCandidate& out);
// every candidate of a text, in order (at most 300)
std::vector<LinkCandidate> find_link_candidates(std::string_view text);

} // namespace ed::session
