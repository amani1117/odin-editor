// Mod+F in a Claude conversation: what is searched. Every block's source (the
// text a bubble shows, a tool's output, a question and its options) is cut in
// lines; a match is a (line, column) of those, mapped back to a block and a
// byte of its source, which the chat view paints.
#pragma once

#include "session/agent_protocol.hpp"

#include <cstddef>
#include <string>
#include <vector>

namespace ed::session {

struct SearchLine {
	size_t block = 0, offset = 0; // the line starts at this byte of the block's source
	std::string text;
};

// the source a block is searched in (the same the chat lays out and copies)
std::string searchable_source(const Block& block);
// every non-empty line of every block, in order
std::vector<SearchLine> search_lines(const std::vector<Block>& blocks);
// (line, column) -> (block, byte); out of range: block 0, byte 0
void search_to_source(const std::vector<SearchLine>& lines, int line, int column, size_t& block, size_t& offset);
// (block, byte) -> (line, column): the line holding that byte (else the next line of a later block)
void source_to_search(const std::vector<SearchLine>& lines, size_t block, size_t offset, int& line, int& column);

} // namespace ed::session
