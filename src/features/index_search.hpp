// Odin's MCP tools `search` and `find_files` (docs/features.md, "Search scope"): the agents' way to find
// code in the workspace's INDEX, the files Search in Files and quick open look in (in the search scope,
// without .git, node_modules, build folders...). The output is made for a model: "path:line: text"
// (grep's shape, context lines "path-line- text", "--" between groups), capped, with what was left out
// said ("N more matches, narrow the query").
//
// Pure (reads the files it is given, no UI): the editor's bridge runs it on a worker
// (app/editor_bridge.cpp); tested in tests/unit_scope.cpp.
#pragma once

#include <atomic>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

namespace ed::index_search {

struct File {
	std::string index_path; // as the index has it ("src/a.go", "api/src/a.go" with several roots)
	std::string shown;      // as the output names it (relative to the session's folder, else absolute)
	std::filesystem::path absolute;
};

struct Query {
	std::string text;
	bool regex = false, match_case = false;
	std::string glob;  // "*.go, src/**" on the index path (GlobList)
	std::string under; // only files under this index path ("" everything)
	size_t max_results = 50;
	int context = 1;
	size_t max_chars = 32000; // ~8k tokens
	std::uintmax_t max_file_size = 2u * 1024u * 1024u;
};

// `files` searched in order; "" when the query is empty or a bad regex says so in the text
std::string grep(const std::vector<File>& files, const Query& query, const std::atomic<bool>* cancelled = nullptr);

// fuzzy file names (quick open's score: the whole path, the file name worth more), best first
using Scorer = int (*)(std::string_view query, std::string_view candidate);
std::string find_files(const std::vector<File>& files, std::string_view query, size_t max_results, Scorer score, std::string_view under = {},
	size_t max_chars = 32000);

} // namespace ed::index_search
