// The pieces of GitHub-flavored Markdown the chat draws that are worth parsing on their own
// (tables, rules, task items): pure functions over a line of text, unit-tested.
#pragma once

#include <cstddef>
#include <string>
#include <string_view>
#include <vector>

namespace ed::session::md {

enum class Align : unsigned char { Left, Center, Right };

struct Cell {
	std::string text; // the cell's markdown, `\|` unescaped, trimmed
	size_t offset = 0; // where its text starts in the row's line (bytes)
};

// "| a | b |" or "a | b" (outer pipes optional): its cells. A `|` inside a code span or
// escaped as `\|` belongs to the cell. Empty when the line has no unescaped `|`.
std::vector<Cell> table_row(std::string_view line);
// "|---|:---:|---:|": true and the columns' alignment
bool table_separator(std::string_view line, std::vector<Align>& aligns);
// a table starts at `header` when the next line is a separator with as many columns or more
bool table_start(std::string_view header, std::string_view separator);
// "---", "***", "___" (3 or more, spaces allowed) alone on a line
bool horizontal_rule(std::string_view line);
// "[ ] rest" / "[x] rest" after a bullet: 0 none, 1 open, 2 done; `rest` is what follows
int task_item(std::string_view body, std::string_view& rest);

} // namespace ed::session::md
