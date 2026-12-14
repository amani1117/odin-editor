#include "session/markdown.hpp"

#include <algorithm>

namespace ed::session::md {

namespace {

std::string_view trim(std::string_view s) {
	while (!s.empty() && (s.front() == ' ' || s.front() == '\t')) s.remove_prefix(1);
	while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r')) s.remove_suffix(1);
	return s;
}

} // namespace

std::vector<Cell> table_row(std::string_view line) {
	std::vector<Cell> cells;
	// the cut points: unescaped pipes outside code spans
	std::vector<size_t> cuts;
	bool code = false;
	for (size_t i = 0; i < line.size(); ++i) {
		const char c = line[i];
		if (c == '\\' && i + 1 < line.size()) {
			++i;
			continue;
		}
		if (c == '`') code = !code;
		else if (c == '|' && !code) cuts.push_back(i);
	}
	if (cuts.empty()) return cells;
	size_t from = 0;
	auto add = [&](size_t a, size_t b) {
		std::string_view raw = line.substr(a, b - a);
		size_t lead = 0;
		while (lead < raw.size() && (raw[lead] == ' ' || raw[lead] == '\t')) ++lead;
		const std::string_view t = trim(raw);
		Cell cell;
		cell.offset = a + lead;
		cell.text.reserve(t.size());
		for (size_t k = 0; k < t.size(); ++k) {
			if (t[k] == '\\' && k + 1 < t.size() && t[k + 1] == '|') continue; // \| is a pipe
			cell.text += t[k];
		}
		cells.push_back(std::move(cell));
	};
	const std::string_view tl = trim(line);
	const size_t lead = static_cast<size_t>(tl.data() - line.data());
	const bool outer_left = !tl.empty() && tl.front() == '|';
	const bool outer_right = !tl.empty() && tl.back() == '|' && !(tl.size() >= 2 && tl[tl.size() - 2] == '\\');
	size_t first = 0;
	if (outer_left) {
		from = lead + 1;
		first = 1;
	}
	for (size_t k = first; k < cuts.size(); ++k) {
		if (outer_right && k + 1 == cuts.size() && cuts[k] == lead + tl.size() - 1) break;
		add(from, cuts[k]);
		from = cuts[k] + 1;
	}
	const size_t end = outer_right ? lead + tl.size() - 1 : line.size();
	if (end > from || !outer_right) add(from, std::max(from, end));
	return cells;
}

bool table_separator(std::string_view line, std::vector<Align>& aligns) {
	aligns.clear();
	const std::vector<Cell> cells = table_row(line);
	if (cells.empty()) return false;
	for (const Cell& c : cells) {
		std::string_view t = c.text;
		if (t.empty()) return false;
		const bool left = t.front() == ':', right = t.back() == ':';
		if (left) t.remove_prefix(1);
		if (right && !t.empty()) t.remove_suffix(1);
		if (t.empty()) return false;
		for (char ch : t) {
			if (ch != '-') return false;
		}
		aligns.push_back(left && right ? Align::Center : right ? Align::Right : Align::Left);
	}
	return true;
}

bool table_start(std::string_view header, std::string_view separator) {
	std::vector<Align> aligns;
	const auto cells = table_row(header);
	return cells.size() >= 1 && table_separator(separator, aligns) && aligns.size() >= 1 &&
		(trim(header).find('|') != std::string_view::npos);
}

bool horizontal_rule(std::string_view line) {
	const std::string_view t = trim(line);
	if (t.size() < 3) return false;
	const char c = t.front();
	if (c != '-' && c != '*' && c != '_') return false;
	size_t n = 0;
	for (char ch : t) {
		if (ch == c) ++n;
		else if (ch != ' ') return false;
	}
	return n >= 3;
}

int task_item(std::string_view body, std::string_view& rest) {
	if (body.size() < 4 || body[0] != '[' || body[2] != ']' || body[3] != ' ') return 0;
	const char m = body[1];
	if (m != ' ' && m != 'x' && m != 'X') return 0;
	rest = body.substr(4);
	return m == ' ' ? 1 : 2;
}

} // namespace ed::session::md
