#include "session/link_parse.hpp"

#include <algorithm>
#include <cctype>
#include <cstdlib>

namespace ed::session {

namespace {

constexpr std::string_view kTrailing = ".,;:!?)]}>'\"";

bool all_digits(std::string_view s) { return !s.empty() && std::all_of(s.begin(), s.end(), [](char c) { return c >= '0' && c <= '9'; }); }

int number(std::string_view s) { return std::atoi(std::string(s).c_str()); }

// "32" or "32-36": the line, and the last one of a range
bool line_spec(std::string_view s, int& line, int& end_line) {
	const size_t dash = s.find('-');
	if (dash == std::string_view::npos) {
		if (!all_digits(s)) return false;
		line = number(s);
		return true;
	}
	std::string_view a = s.substr(0, dash), b = s.substr(dash + 1);
	if (b.starts_with("L")) b.remove_prefix(1); // "#L10-L20"
	if (!all_digits(a) || !all_digits(b)) return false;
	line = number(a);
	end_line = number(b);
	return true;
}

} // namespace

bool parse_link(std::string_view token, LinkCandidate& c) {
	while (!token.empty() && kTrailing.find(token.back()) != std::string_view::npos) token.remove_suffix(1);
	if (token.starts_with("@")) token.remove_prefix(1);
	if (token.size() < 3 || token.find("://") != std::string_view::npos || token.starts_with("-")) return false;
	std::string_view path = token;
	if (const size_t hash = path.rfind("#L"); hash != std::string_view::npos) {
		int line = 0, end_line = 0;
		if (line_spec(path.substr(hash + 2), line, end_line)) {
			c.line = line;
			c.end_line = end_line;
			path = path.substr(0, hash);
		}
	} else {
		// ":32", ":32-36", ":12:5" (not the "C:" of a drive)
		std::string_view parts[2];
		int count = 0;
		while (count < 2) {
			const size_t colon = path.rfind(':');
			if (colon == std::string_view::npos || colon < 2) break;
			const std::string_view after = path.substr(colon + 1);
			int l = 0, e = 0;
			if (!line_spec(after, l, e)) break;
			parts[count++] = after;
			path = path.substr(0, colon);
		}
		if (count == 1) line_spec(parts[0], c.line, c.end_line);
		if (count == 2) {
			int unused = 0;
			line_spec(parts[1], c.line, c.end_line);
			line_spec(parts[0], c.column, unused);
		}
	}
	while (!path.empty() && (path.back() == '.' || path.back() == ':')) path.remove_suffix(1);
	if (path.size() < 3) return false;
	// a path: a folder separator, or a name with an extension that has a letter
	const size_t slash = path.find_last_of("/\\");
	const size_t dot = path.rfind('.');
	const bool has_ext = dot != std::string_view::npos && (slash == std::string_view::npos || dot > slash) && dot > 0 &&
		dot + 1 < path.size() && path.size() - dot <= 8 &&
		std::any_of(path.begin() + static_cast<std::ptrdiff_t>(dot + 1), path.end(), [](char ch) { return std::isalpha(static_cast<unsigned char>(ch)); }) &&
		std::all_of(path.begin() + static_cast<std::ptrdiff_t>(dot + 1), path.end(), [](char ch) { return std::isalnum(static_cast<unsigned char>(ch)) || ch == '_'; });
	if (!has_ext && slash == std::string_view::npos) return false;
	// a bare name of one letter and a one-letter extension is prose ("e.g."), not a file
	if (slash == std::string_view::npos && dot <= 1 && path.size() - dot <= 2) return false;
	if (!std::any_of(path.begin(), path.end(), [](char ch) { return std::isalpha(static_cast<unsigned char>(ch)); })) return false;
	c.path = std::string(path);
	return true;
}

std::vector<LinkCandidate> find_link_candidates(std::string_view text) {
	std::vector<LinkCandidate> out;
	// tokens between spaces, quotes, brackets and backticks
	constexpr std::string_view kStops = " \t\n\r`'\"()[]{}<>,;|*";
	size_t i = 0;
	while (i < text.size() && out.size() < 300) {
		while (i < text.size() && kStops.find(text[i]) != std::string_view::npos) ++i;
		size_t j = i;
		while (j < text.size() && kStops.find(text[j]) == std::string_view::npos) ++j;
		if (j > i) {
			LinkCandidate c;
			const std::string_view token = text.substr(i, j - i);
			if (parse_link(token, c)) {
				// underline what was kept: the leading @ and trailing punctuation off
				size_t len = token.size();
				while (len > 0 && kTrailing.find(token[len - 1]) != std::string_view::npos) --len;
				c.from = i + (token.starts_with("@") ? 1 : 0);
				c.to = i + len;
				out.push_back(std::move(c));
			}
		}
		i = j;
	}
	return out;
}

} // namespace ed::session
