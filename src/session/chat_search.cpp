#include "session/chat_search.hpp"

#include <algorithm>

namespace ed::session {

std::string searchable_source(const Block& block) {
	switch (block.kind) {
	case Block::Kind::Tool: return block.result;
	case Block::Kind::Approval: return block.tool_arg + "\n" + block.text;
	default: return block.text;
	}
}

std::vector<SearchLine> search_lines(const std::vector<Block>& blocks) {
	std::vector<SearchLine> out;
	for (size_t i = 0; i < blocks.size(); ++i) {
		const std::string source = searchable_source(blocks[i]);
		size_t start = 0;
		while (start <= source.size()) {
			size_t end = source.find('\n', start);
			if (end == std::string::npos) end = source.size();
			if (end > start) out.push_back({ i, start, source.substr(start, end - start) });
			if (end == source.size()) break;
			start = end + 1;
		}
	}
	return out;
}

void search_to_source(const std::vector<SearchLine>& lines, int line, int column, size_t& block, size_t& offset) {
	block = 0;
	offset = 0;
	if (line < 0 || static_cast<size_t>(line) >= lines.size()) return;
	const SearchLine& l = lines[static_cast<size_t>(line)];
	block = l.block;
	offset = l.offset + static_cast<size_t>(std::clamp(column, 0, static_cast<int>(l.text.size())));
}

void source_to_search(const std::vector<SearchLine>& lines, size_t block, size_t offset, int& line, int& column) {
	line = 0;
	column = 0;
	for (size_t i = 0; i < lines.size(); ++i) {
		const SearchLine& l = lines[i];
		if (l.block == block && offset >= l.offset && offset <= l.offset + l.text.size()) {
			line = static_cast<int>(i);
			column = static_cast<int>(offset - l.offset);
			return;
		}
		if (l.block > block || (l.block == block && l.offset > offset)) {
			line = static_cast<int>(i);
			return;
		}
	}
	if (!lines.empty()) {
		line = static_cast<int>(lines.size() - 1);
		column = static_cast<int>(lines.back().text.size());
	}
}

} // namespace ed::session
