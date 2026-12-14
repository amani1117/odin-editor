// Fitting text into a width, independent of any font (the caller measures):
// where to break a token too long for its line, and "…" in the middle or at
// the end of a one-line summary. UTF-8 safe: pieces never split a character.
#pragma once

#include <functional>
#include <string>
#include <string_view>

namespace ed::session {

using Measure = std::function<float(std::string_view)>;

// How many bytes of `text` fit in `room`. Prefers to end the piece right after
// a '/', '\\', '-', '_' or '.', else breaks between any two characters. When
// nothing fits and `force` is set, one character is returned anyway (a line
// must make progress); else 0.
size_t fit_prefix(std::string_view text, float room, const Measure& measure, bool force);

// "C:/Users/me/very/long/…/file-name.ts": the head and the last path component
// kept, the middle replaced by "…"; plain text keeps its start ("git commit -m …").
std::string ellipsize_middle(std::string_view text, float max_width, const Measure& measure);
std::string ellipsize_end(std::string_view text, float max_width, const Measure& measure);

// A path shortened to "…/parent/name" when longer than `max_chars` (C:\ and / both; backslashes
// shown as '/'); a short one unchanged.
std::string compact_path(std::string_view path, size_t max_chars = 32);
// Every absolute path in a line of text ("Searching C:/Users/me/dev/repo/src/x.ts", "cd /home/me/a && ...")
// shortened with compact_path; the rest of the text unchanged.
std::string compact_paths(std::string_view text, size_t max_chars = 32);

} // namespace ed::session
