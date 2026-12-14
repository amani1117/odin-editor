// LSP <-> editor conversions: file URIs, positions (LSP counts UTF-16 code
// units unless the server agreed on UTF-8; Raven columns are UTF-8 bytes),
// text edits.
#pragma once

#include "core/json.hpp"

#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

namespace ed::lsp {

namespace fs = std::filesystem;

std::string path_to_uri(const fs::path& path);
fs::path uri_to_path(std::string_view uri);

// Language servers on a remote target (docs/remote.md, phase 3). The editor's URI of a remote
// file is path_to_uri of its ssh:// / wsl:// path ("file://ssh://acme-dev/srv/acme/main.go");
// the server, running there, knows "file:///srv/acme/main.go". Messages are mapped as text, both
// ways, at the client's wire (every "uri", "targetUri", workspace edit, diagnostic...).
// the editor's URI prefix of a remote root's target ("file://ssh://acme-dev"); "" for a local path
std::string remote_uri_prefix(const fs::path& root);
// the host's path of a remote path ("/srv/acme" of "ssh://acme-dev/srv/acme"); the path itself locally
std::string remote_host_path(const fs::path& path);
// a message for the server: the editor's URIs of `prefix` become the host's file:// URIs
std::string to_host_uris(std::string_view json, std::string_view prefix);
// a message from the server: its file:// URIs ("file:///x", "file:/x", "file:\/\/\/x") become
// the editor's URIs of `prefix`
std::string to_editor_uris(std::string_view json, std::string_view prefix);

// column conversions on one line of UTF-8 text
int utf16_to_byte(std::string_view line, int utf16_column);
int byte_to_utf16(std::string_view line, int byte_column);

struct LineColumn {
	int line = 0, column = 0; // column in bytes
};

struct TextEdit {
	LineColumn from, to;
	std::string text;
};

// The lines of a text, for converting columns of a file that is not open.
class LineSource {
public:
	virtual ~LineSource() = default;
	virtual std::string_view line(int index) const = 0;
	virtual int line_count() const = 0;
};

class TextLines final : public LineSource {
public:
	explicit TextLines(std::string text);
	std::string_view line(int index) const override;
	int line_count() const override { return static_cast<int>(starts_.size()); }
	const std::string& text() const { return text_; }
	// byte offset of a line/column, clamped
	size_t offset(LineColumn pos) const;

private:
	std::string text_;
	std::vector<size_t> starts_;
};

// A place from the server's index on `word`: when its line no longer has the word there (the
// server indexed the file before an edit moved its lines: a file not open in the editor), the
// nearest line within `reach` that has it as a whole word, at that column; else `pos` as it is.
LineColumn settle_on_word(const LineSource& lines, LineColumn pos, std::string_view word, int reach = 12);

// Mod+click on a declaration itself: the answer to textDocument/definition (Location |
// Location[] | LocationLink[]) has a place on this line of this file that covers this byte column
bool definition_is_here(const Json& result, const fs::path& here, int line, int column, std::string_view line_text, bool utf8);
// the peek sheet's title for a list of places: "definition", 3 -> "Definitions"; "references" -> "References"
std::string locations_title(std::string label, size_t count);

// {"line","character"} -> line / byte column
LineColumn position_from_json(const Json& position, const LineSource& lines, bool utf8);
// semanticTokens data -> (line, from_byte, to_byte, RToken) quadruples for
// Rtext_editor_set_token_spans; tokens of kinds the editor colors itself
// (keywords, strings, comments, numbers, operators) are left out
std::vector<int> decode_semantic_tokens(const Json& data, const std::vector<std::string>& types,
	const std::vector<std::string>& modifiers, std::string_view text, bool utf8);

Json position_to_json(int line, int byte_column, std::string_view line_text, bool utf8);

std::vector<TextEdit> edits_from_json(const Json& edits, const LineSource& lines, bool utf8);
// applies edits (any order) to a whole text
std::string apply_edits(const TextLines& lines, std::vector<TextEdit> edits);

// "${1:name}" / "$0" placeholders of snippet text removed
std::string strip_snippet(std::string_view text);
// markdown / MarkedString / MarkupContent of a hover -> text
std::string hover_text(const Json& contents);

} // namespace ed::lsp
