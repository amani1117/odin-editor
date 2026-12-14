// The Agents Board's history: every task of every transcript under every engine's history folders
// (Claude Code's projects folders, the ACP engines' transcripts the editor keeps: the same format),
// kept in a small index (<config>/board/index.json) keyed by each transcript's size and write time,
// so the board fills at once and only new or changed transcripts are read again. A transcript that
// grows (a session that works) is read from where it was left: its extractor is kept in memory
// (the few most recent ones), only the appended lines are parsed.
//
// The costs the editor sees in the results of its live sessions (transcripts carry no cost) are kept
// beside it (<config>/board/costs.json) and given to the tasks whose time they fall in.
//
// Thread-safe: a worker updates, the UI thread asks for the tasks.
#pragma once

#include "board/board_model.hpp"

#include <cstdint>
#include <filesystem>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <vector>

namespace ed::board {

namespace fs = std::filesystem;

class BoardIndex {
public:
	explicit BoardIndex(fs::path dir);
	~BoardIndex();

	// the saved index read (once; later calls do nothing)
	void load();
	// Every .jsonl of these projects folders: unchanged ones kept, new / changed ones read (grown
	// ones from where they were left), gone ones dropped; saved when something changed.
	// `live`: Claude Code session ids whose process runs (their last task is running).
	// Returns how many transcripts were read (wholly or their new part).
	size_t update(const std::vector<fs::path>& project_folders, int64_t now, const std::set<std::string>& live = {});
	// one transcript only (a live session's)
	bool update_one(const fs::path& transcript, int64_t now, bool live);

	// every task, the newest first (costs applied)
	std::vector<Task> tasks() const;
	size_t transcripts() const;
	uint64_t revision() const;
	// how many lines bytes were parsed since it was made (tests: an update reads only what was appended)
	uintmax_t bytes_parsed() const { return bytes_parsed_; }

	// the cost of a turn of a live session (its result), kept with the index
	void add_cost(const std::string& session, int64_t when, double usd);

	// the projects folders of Claude Code's home (<home>/projects/*)
	static std::vector<fs::path> project_folders(const fs::path& claude_home);
	// the project folders of an engine's history root (<root>/*: Engine::history().root())
	static std::vector<fs::path> history_folders(const fs::path& root);

	static constexpr size_t kKeepLive = 12; // extractors kept in memory (the most recent transcripts)

private:
	struct Entry {
		std::string path;
		uintmax_t size = 0;
		int64_t stamp = 0;
		uintmax_t subs = 0; // its subagents' files: their sizes summed, plus their count
		std::vector<Task> tasks;
	};
	struct Reader;
	bool read(Entry& entry, const fs::path& path, uintmax_t size, int64_t stamp, uintmax_t subs, int64_t now, bool live);
	void save_locked() const;
	void save_costs_locked() const;

	fs::path dir_;
	mutable std::mutex mutex_;
	std::mutex update_mutex_; // one update at a time (the readers are its own)
	bool loaded_ = false;
	std::map<std::string, Entry> entries_;                     // by path
	std::map<std::string, std::unique_ptr<Reader>> readers_;   // by path
	std::map<std::string, std::vector<std::pair<int64_t, double>>> costs_; // by session id
	uint64_t revision_ = 0;
	uintmax_t bytes_parsed_ = 0;
	int64_t clock_ = 0; // readers' last use
};

} // namespace ed::board
