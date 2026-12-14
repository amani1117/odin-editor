// Session clips: the strings of a Claude session worth keeping at hand (a test scenario, a
// command, an id, some SQL) so they are not looked for again up the conversation. One list per
// session, newest first, in <config>/session-workspaces/<key>.clips.json.
#pragma once

#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

namespace ed::session {

struct Clip {
	std::string id;          // unique in its list
	std::string text;        // what is copied
	std::string label;       // shown; "" = the first line of the text
	std::string source;      // who said it: a teammate's name ("Maestro", "Revi"), "You", "Claude"
	std::string emoji;       // the source's emoji, if any
	int64_t created = 0;     // seconds since the epoch
	int block = -1;          // the conversation block it came from (-1: none, typed or from a file)
	std::string block_start; // the first characters of that block, to check it is still the same

	// what the list shows: the label, else the text's first non-empty line
	std::string title() const;
};

class ClipList {
public:
	static constexpr size_t kMaxClips = 500;
	static constexpr size_t kMaxBytes = 256 * 1024;

	ClipList() = default;
	explicit ClipList(std::filesystem::path file) : file_(std::move(file)) {}

	// reads the file (a missing or broken one: an empty list)
	void load();
	bool save() const;

	// newest first; the text is cut at kMaxBytes and the oldest clips go past kMaxClips.
	// Returns the new clip's id ("" for an empty text).
	std::string add(Clip clip);
	bool edit(std::string_view id, std::string text, std::string label);
	bool remove(std::string_view id);
	const Clip* find(std::string_view id) const;
	const std::vector<Clip>& items() const { return items_; }
	const std::filesystem::path& file() const { return file_; }

	// JSON round trip (exposed for tests)
	std::string to_json() const;
	void from_json(std::string_view text);

private:
	std::filesystem::path file_;
	std::vector<Clip> items_;
	uint64_t next_ = 0;
};

// <config>/session-workspaces/<key>.clips.json
std::filesystem::path clips_file(std::string_view session_key);

} // namespace ed::session
