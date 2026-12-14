#include "lsp/lsp_util.hpp"

#include "core/files.hpp"

#include <Raven.h>

#include <algorithm>
#include <cctype>
#include <cstdlib>

namespace ed::lsp {

namespace {

bool unreserved(unsigned char c) {
	return std::isalnum(c) || c == '-' || c == '.' || c == '_' || c == '~' || c == '/' || c == ':';
}

int hex_value(char c) {
	if (c >= '0' && c <= '9') return c - '0';
	if (c >= 'a' && c <= 'f') return c - 'a' + 10;
	if (c >= 'A' && c <= 'F') return c - 'A' + 10;
	return -1;
}

// length in bytes of the UTF-8 sequence starting with `lead`
int sequence_length(unsigned char lead) {
	if (lead < 0x80) return 1;
	if ((lead >> 5) == 0x6) return 2;
	if ((lead >> 4) == 0xE) return 3;
	if ((lead >> 3) == 0x1E) return 4;
	return 1;
}

} // namespace

std::string path_to_uri(const fs::path& path) {
	std::string generic = files::generic(path);
	std::string uri = "file://";
#ifdef _WIN32
	if (!files::is_remote(path)) uri += '/'; // file:///C:/... (a remote one: file://ssh://host/...)
#endif
	for (const char ch : generic) {
		const auto c = static_cast<unsigned char>(ch);
		if (unreserved(c)) uri += static_cast<char>(c);
		else {
			static const char* digits = "0123456789ABCDEF";
			uri += '%';
			uri += digits[c >> 4];
			uri += digits[c & 15];
		}
	}
	return uri;
}

fs::path uri_to_path(std::string_view uri) {
	if (uri.substr(0, 7) == "file://") uri.remove_prefix(7);
	std::string decoded;
	decoded.reserve(uri.size());
	for (size_t i = 0; i < uri.size(); ++i) {
		if (uri[i] == '%' && i + 2 < uri.size() && hex_value(uri[i + 1]) >= 0 && hex_value(uri[i + 2]) >= 0) {
			decoded += static_cast<char>(hex_value(uri[i + 1]) * 16 + hex_value(uri[i + 2]));
			i += 2;
		} else {
			decoded += uri[i];
		}
	}
#ifdef _WIN32
	if (decoded.size() > 2 && decoded[0] == '/' && decoded[2] == ':') decoded.erase(0, 1);
#endif
	return fs::path(decoded);
}

std::string remote_uri_prefix(const fs::path& root) {
	const std::string base = files::remote_base(files::generic(root));
	return base.empty() ? std::string() : path_to_uri(fs::path(base));
}

std::string remote_host_path(const fs::path& path) {
	const std::string generic = files::remote_canonical(files::generic(path));
	const std::string base = files::remote_base(generic);
	if (base.empty()) return generic;
	const std::string rest = generic.substr(base.size());
	return rest.empty() ? std::string("/") : rest;
}

namespace {
std::string replace_all(std::string_view text, std::initializer_list<std::pair<std::string_view, std::string>> pairs) {
	std::string out;
	out.reserve(text.size() + 64);
	size_t i = 0;
	while (i < text.size()) {
		const size_t quote = text.find('"', i);
		if (quote == std::string_view::npos) break;
		out.append(text.substr(i, quote - i));
		bool replaced = false;
		for (const auto& [from, to] : pairs) {
			if (text.compare(quote, from.size(), from) == 0) {
				out += to;
				i = quote + from.size();
				replaced = true;
				break;
			}
		}
		if (!replaced) {
			out += '"';
			i = quote + 1;
		}
	}
	out.append(text.substr(std::min(i, text.size())));
	return out;
}
} // namespace

std::string to_host_uris(std::string_view json, std::string_view prefix) {
	if (prefix.empty()) return std::string(json);
	const std::string from = "\"" + std::string(prefix) + "/";
	return replace_all(json, { { from, "\"file:///" } });
}

std::string to_editor_uris(std::string_view json, std::string_view prefix) {
	if (prefix.empty()) return std::string(json);
	const std::string to = "\"" + std::string(prefix) + "/";
	// longest first: "file:///x" (the usual), escaped slashes, then "file:/x" (Java's URIs); an
	// authority ("file://localhost/x") stays as it is
	return replace_all(json, { { "\"file:///", to }, { "\"file:\\/\\/\\/", to }, { "\"file://", "\"file://" }, { "\"file:/", to } });
}

int utf16_to_byte(std::string_view line, int utf16_column) {
	int units = 0;
	size_t i = 0;
	while (i < line.size() && units < utf16_column) {
		const int length = sequence_length(static_cast<unsigned char>(line[i]));
		units += length == 4 ? 2 : 1;
		i += static_cast<size_t>(length);
	}
	return static_cast<int>(std::min(i, line.size()));
}

int byte_to_utf16(std::string_view line, int byte_column) {
	int units = 0;
	size_t i = 0;
	const size_t end = std::min(line.size(), static_cast<size_t>(std::max(0, byte_column)));
	while (i < end) {
		const int length = sequence_length(static_cast<unsigned char>(line[i]));
		units += length == 4 ? 2 : 1;
		i += static_cast<size_t>(length);
	}
	return units;
}

TextLines::TextLines(std::string text) : text_(std::move(text)) {
	starts_.push_back(0);
	for (size_t i = 0; i < text_.size(); ++i) {
		if (text_[i] == '\n') starts_.push_back(i + 1);
	}
}

std::string_view TextLines::line(int index) const {
	if (index < 0 || index >= line_count()) return {};
	const size_t start = starts_[static_cast<size_t>(index)];
	size_t end = static_cast<size_t>(index) + 1 < starts_.size() ? starts_[static_cast<size_t>(index) + 1] - 1 : text_.size();
	if (end > start && text_[end - 1] == '\r') --end;
	return std::string_view(text_).substr(start, end - start);
}

LineColumn settle_on_word(const LineSource& lines, LineColumn pos, std::string_view word, int reach) {
	if (word.empty()) return pos;
	auto is_word = [](char c) { return std::isalnum(static_cast<unsigned char>(c)) || c == '_'; };
	// the column of `word` as a whole word on line `n` (the one nearest `near`), -1 none
	auto find = [&](int n, int near) {
		const std::string_view text = lines.line(n);
		int best = -1;
		for (size_t at = text.find(word); at != std::string_view::npos; at = text.find(word, at + 1)) {
			const bool left = at == 0 || !is_word(text[at - 1]);
			const bool right = at + word.size() >= text.size() || !is_word(text[at + word.size()]);
			if (!left || !right) continue;
			const int col = static_cast<int>(at);
			if (best < 0 || std::abs(col - near) < std::abs(best - near)) best = col;
		}
		return best;
	};
	{
		const std::string_view text = lines.line(pos.line);
		if (pos.column >= 0 && static_cast<size_t>(pos.column) + word.size() <= text.size() && text.substr(static_cast<size_t>(pos.column), word.size()) == word)
			return pos;
	}
	for (int d = 0; d <= reach; ++d) {
		for (const int n : { pos.line - d, pos.line + d }) {
			if (n < 0 || n >= lines.line_count() || (d == 0 && n != pos.line)) continue;
			if (const int col = find(n, pos.column); col >= 0) return { n, col };
			if (d == 0) break;
		}
	}
	return pos;
}

size_t TextLines::offset(LineColumn pos) const {
	if (pos.line < 0) return 0;
	if (pos.line >= line_count()) return text_.size();
	const std::string_view l = line(pos.line);
	return starts_[static_cast<size_t>(pos.line)] + std::min(l.size(), static_cast<size_t>(std::max(0, pos.column)));
}

LineColumn position_from_json(const Json& position, const LineSource& lines, bool utf8) {
	LineColumn pos;
	pos.line = position["line"].as_int();
	const int character = position["character"].as_int();
	pos.column = utf8 ? character : utf16_to_byte(lines.line(pos.line), character);
	if (utf8) pos.column = std::min(pos.column, static_cast<int>(lines.line(pos.line).size()));
	return pos;
}

Json position_to_json(int line, int byte_column, std::string_view line_text, bool utf8) {
	return Json::object({ { "line", line }, { "character", utf8 ? byte_column : byte_to_utf16(line_text, byte_column) } });
}

std::vector<TextEdit> edits_from_json(const Json& edits, const LineSource& lines, bool utf8) {
	std::vector<TextEdit> out;
	for (const Json& e : edits.items()) {
		TextEdit edit;
		edit.from = position_from_json(e["range"]["start"], lines, utf8);
		edit.to = position_from_json(e["range"]["end"], lines, utf8);
		edit.text = e["newText"].as_string();
		out.push_back(std::move(edit));
	}
	return out;
}

std::string apply_edits(const TextLines& lines, std::vector<TextEdit> edits) {
	// from the end, so earlier offsets stay valid
	std::stable_sort(edits.begin(), edits.end(), [](const TextEdit& a, const TextEdit& b) {
		return a.from.line != b.from.line ? a.from.line > b.from.line : a.from.column > b.from.column;
	});
	std::string text = lines.text();
	for (const TextEdit& e : edits) {
		const size_t from = lines.offset(e.from), to = std::max(from, lines.offset(e.to));
		text.replace(from, to - from, e.text);
	}
	return text;
}

std::string strip_snippet(std::string_view text) {
	std::string out;
	out.reserve(text.size());
	for (size_t i = 0; i < text.size(); ++i) {
		const char c = text[i];
		if (c == '\\' && i + 1 < text.size()) {
			out += text[++i];
			continue;
		}
		if (c != '$' || i + 1 >= text.size()) {
			out += c;
			continue;
		}
		if (std::isdigit(static_cast<unsigned char>(text[i + 1]))) {
			while (i + 1 < text.size() && std::isdigit(static_cast<unsigned char>(text[i + 1]))) ++i;
			continue;
		}
		if (text[i + 1] == '{') {
			// ${1:default} -> default ; ${1|a,b|} -> a
			size_t j = i + 2;
			while (j < text.size() && std::isdigit(static_cast<unsigned char>(text[j]))) ++j;
			int depth = 1;
			size_t k = j;
			while (k < text.size() && depth > 0) {
				if (text[k] == '{') ++depth;
				else if (text[k] == '}') --depth;
				if (depth > 0) ++k;
			}
			std::string_view inner = j < k ? text.substr(j, k - j) : std::string_view();
			if (!inner.empty() && inner.front() == ':') out += strip_snippet(inner.substr(1));
			else if (!inner.empty() && inner.front() == '|') {
				const size_t comma = inner.find_first_of(",|", 1);
				out += inner.substr(1, comma == std::string_view::npos ? std::string_view::npos : comma - 1);
			}
			i = k;
			continue;
		}
		out += c;
	}
	return out;
}

std::string hover_text(const Json& contents) {
	if (contents.is_string()) return contents.as_string();
	if (contents.is_object()) {
		if (contents.has("kind")) return contents["value"].as_string(); // MarkupContent
		const std::string& language = contents["language"].as_string(); // MarkedString
		return language.empty() ? contents["value"].as_string() : "```" + language + "\n" + contents["value"].as_string() + "\n```";
	}
	std::string out;
	for (const Json& part : contents.items()) {
		if (!out.empty()) out += "\n\n";
		out += hover_text(part);
	}
	return out;
}

std::vector<int> decode_semantic_tokens(const Json& data, const std::vector<std::string>& types,
	const std::vector<std::string>& modifiers, std::string_view text, bool utf8) {
	// the editor's kinds of token for the server's legend (index -> RToken, 0 = leave the language's color)
	auto kind_of = [](std::string_view type) -> int {
		if (type == "namespace") return R_TOKEN_NAMESPACE;
		if (type == "type" || type == "class" || type == "enum" || type == "interface" || type == "struct" || type == "typeParameter")
			return R_TOKEN_TYPE;
		if (type == "parameter") return R_TOKEN_PARAMETER;
		if (type == "variable") return R_TOKEN_VARIABLE;
		if (type == "property" || type == "event") return R_TOKEN_PROPERTY;
		if (type == "enumMember") return R_TOKEN_CONSTANT;
		if (type == "function") return R_TOKEN_FUNCTION;
		if (type == "method") return R_TOKEN_METHOD;
		if (type == "macro") return R_TOKEN_MACRO;
		if (type == "decorator") return R_TOKEN_DIRECTIVE;
		return 0; // keyword, string, comment, number, operator, regexp, modifier...
	};
	std::vector<int> kinds;
	kinds.reserve(types.size());
	for (const std::string& t : types) kinds.push_back(kind_of(t));
	int readonly_bit = -1;
	for (size_t i = 0; i < modifiers.size(); ++i) {
		if (modifiers[i] == "readonly") readonly_bit = static_cast<int>(i);
	}

	// line starts, for the UTF-16 -> byte columns
	std::vector<size_t> starts{ 0 };
	for (size_t i = 0; i < text.size(); ++i) {
		if (text[i] == '\n') starts.push_back(i + 1);
	}
	auto line_text = [&](int line) -> std::string_view {
		if (line < 0 || static_cast<size_t>(line) >= starts.size()) return {};
		const size_t from = starts[static_cast<size_t>(line)];
		size_t to = static_cast<size_t>(line) + 1 < starts.size() ? starts[static_cast<size_t>(line) + 1] - 1 : text.size();
		if (to > from && text[to - 1] == '\r') --to;
		return text.substr(from, to - from);
	};

	std::vector<int> out;
	const auto& items = data.items();
	out.reserve(items.size() / 5 * 4);
	int line = 0, start = 0;
	for (size_t i = 0; i + 4 < items.size(); i += 5) {
		const int delta_line = items[i].as_int(), delta_start = items[i + 1].as_int(), length = items[i + 2].as_int();
		const int type = items[i + 3].as_int(), mods = items[i + 4].as_int();
		if (delta_line > 0) {
			line += delta_line;
			start = delta_start;
		} else {
			start += delta_start;
		}
		if (type < 0 || static_cast<size_t>(type) >= kinds.size() || kinds[static_cast<size_t>(type)] == 0 || length <= 0) continue;
		int kind = kinds[static_cast<size_t>(type)];
		const std::string_view l = line_text(line);
		int from = start, to = start + length;
		if (!utf8) {
			from = utf16_to_byte(l, from);
			to = utf16_to_byte(l, to);
		}
		from = std::min(from, static_cast<int>(l.size()));
		to = std::min(to, static_cast<int>(l.size()));
		if (to <= from) continue;
		// a readonly variable named in capitals is a constant (MAX_SIZE), not every `const x`
		if (kind == R_TOKEN_VARIABLE && readonly_bit >= 0 && (mods >> readonly_bit) & 1) {
			bool caps = true;
			for (int k = from; k < to; ++k) {
				const char c = l[static_cast<size_t>(k)];
				if (c >= 'a' && c <= 'z') caps = false;
			}
			if (caps) kind = R_TOKEN_CONSTANT;
		}
		out.insert(out.end(), { line, from, to, kind });
	}
	return out;
}

bool definition_is_here(const Json& result, const fs::path& here, int line, int column, std::string_view line_text, bool utf8) {
	auto covers = [&](const Json& l) {
		if (!l.is_object()) return false;
		const bool link = l.has("targetUri");
		if (!link && !l.has("uri")) return false;
		const Json& range = link ? l["targetSelectionRange"] : l["range"];
		if (range["start"]["line"].as_int(-1) != line) return false;
		if (!files::same_path(uri_to_path((link ? l["targetUri"] : l["uri"]).as_string()), here)) return false;
		int from = range["start"]["character"].as_int(), to = range["end"]["character"].as_int();
		if (range["end"]["line"].as_int(line) != line) to = static_cast<int>(line_text.size());
		else if (!utf8) to = utf16_to_byte(line_text, to);
		if (!utf8) from = utf16_to_byte(line_text, from);
		return column >= from && column <= std::max(to, from + 1);
	};
	if (result.is_array()) {
		for (const Json& l : result.items()) {
			if (covers(l)) return true;
		}
		return false;
	}
	return covers(result);
}

std::string locations_title(std::string label, size_t count) {
	if (label.empty()) return label;
	label[0] = static_cast<char>(std::toupper(static_cast<unsigned char>(label[0])));
	if (count != 1 && label.back() != 's') label += 's';
	return label;
}

} // namespace ed::lsp
