#include "features/index_search.hpp"

#include "core/files.hpp"
#include "features/text_search.hpp"
#include "workspace/search_scope.hpp"

#include <algorithm>
#include <format>

namespace ed::index_search {

namespace {

constexpr size_t kLineMax = 200;   // bytes of a line shown
constexpr size_t kCountMax = 5000; // matches counted at most (then "at least")

std::string shown_line(std::string_view line) {
	size_t i = 0;
	while (i < line.size() && (line[i] == ' ' || line[i] == '\t')) ++i;
	std::string s(line.substr(i));
	if (s.size() > kLineMax) {
		size_t at = kLineMax;
		while (at > 0 && (static_cast<unsigned char>(s[at]) & 0xC0) == 0x80) --at;
		s = s.substr(0, at) + "\xE2\x80\xA6";
	}
	return s;
}

bool wanted(const File& f, std::string_view under, const GlobList& glob) {
	if (!under.empty() && !scope::is_under(f.index_path, under)) return false;
	return glob.empty() || glob.matches(f.index_path);
}

std::vector<std::string_view> split_lines(std::string_view text) {
	std::vector<std::string_view> lines;
	size_t start = 0;
	while (start <= text.size()) {
		const size_t end = text.find('\n', start);
		std::string_view line = text.substr(start, end == std::string_view::npos ? std::string_view::npos : end - start);
		if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
		lines.push_back(line);
		if (end == std::string_view::npos) break;
		start = end + 1;
	}
	if (!lines.empty() && lines.back().empty()) lines.pop_back(); // the newline at the end
	return lines;
}

} // namespace

std::string grep(const std::vector<File>& files, const Query& query, const std::atomic<bool>* cancelled) {
	if (query.text.empty()) return "search needs a query.";
	SearchOptions options;
	options.regex = query.regex;
	options.match_case = query.match_case;
	const Matcher matcher(query.text, options);
	if (!matcher.valid()) return matcher.bad_regex() ? "Bad regular expression: " + query.text : "search needs a query.";
	const GlobList glob(query.glob);
	const std::string under = scope::normalize(query.under);
	const int context = std::clamp(query.context, 0, 10);
	const size_t max_results = std::clamp<size_t>(query.max_results, 1, 1000);

	std::string out;
	size_t shown = 0, total = 0, files_with = 0, searched = 0;
	bool cut_by_size = false;
	std::string data;
	for (const File& f : files) {
		if (cancelled && cancelled->load()) break;
		if (total >= kCountMax) break;
		if (!wanted(f, under, glob)) continue;
		std::error_code ec;
		const auto size = fs::file_size(f.absolute, ec);
		if (ec || size == 0 || (query.max_file_size && size > query.max_file_size)) continue;
		if (!files::read(f.absolute, data) || text_search::looks_binary(data)) continue;
		++searched;
		const std::vector<std::string_view> lines = split_lines(data);
		std::vector<size_t> hits;
		for (size_t i = 0; i < lines.size(); ++i) {
			if (matcher.contains(lines[i])) hits.push_back(i);
		}
		if (hits.empty()) continue;
		++files_with;
		total += hits.size();
		if (shown >= max_results || cut_by_size) continue; // counted only
		// the hits shown of this file, their context merged into runs
		std::string block;
		const size_t shown_before = shown;
		size_t last = std::string::npos; // the last line written
		for (size_t h : hits) {
			if (shown >= max_results) break;
			const size_t from = h >= static_cast<size_t>(context) ? h - static_cast<size_t>(context) : 0;
			const size_t to = std::min(lines.size() - 1, h + static_cast<size_t>(context));
			if (last != std::string::npos && from > last + 1) block += "--\n";
			for (size_t i = (last == std::string::npos || from > last) ? from : last + 1; i <= to; ++i) {
				const bool is_hit = std::binary_search(hits.begin(), hits.end(), i);
				block += std::format("{}{}{}{} {}\n", f.shown, is_hit ? ':' : '-', i + 1, is_hit ? ':' : '-', shown_line(lines[i]));
				last = i;
			}
			++shown;
		}
		if (out.size() + block.size() > query.max_chars) {
			cut_by_size = true;
			shown = shown_before; // the hits of this file not shown after all
			continue;
		}
		if (!out.empty()) out += "--\n";
		out += block;
	}
	if (total == 0) return std::format("No match for {} in {} files of the workspace's index{}.", query.text, searched,
		under.empty() && query.glob.empty() ? "" : " (with the path / glob given)");
	std::string head = std::format("{}{} match{} in {} file{}", total >= kCountMax ? "at least " : "", total, total == 1 ? "" : "es", files_with,
		files_with == 1 ? "" : "s");
	if (shown < total) {
		head += std::format(", {} shown. {}{} more matches, narrow the query (a path, a glob, a more precise pattern).", shown,
			total >= kCountMax ? "at least " : "", total - shown);
	}
	return head + "\n" + out;
}

std::string find_files(const std::vector<File>& files, std::string_view query, size_t max_results, Scorer score, std::string_view under_raw,
	size_t max_chars) {
	if (query.empty()) return "find_files needs a query (part of a file name or path).";
	const std::string under = scope::normalize(under_raw);
	struct Hit {
		int score;
		size_t index;
	};
	std::vector<Hit> hits;
	for (size_t i = 0; i < files.size(); ++i) {
		const File& f = files[i];
		if (!under.empty() && !scope::is_under(f.index_path, under)) continue;
		int s = score(query, f.index_path);
		if (s < 0) continue;
		const size_t slash = f.index_path.rfind('/');
		const std::string_view base = slash == std::string::npos ? std::string_view(f.index_path) : std::string_view(f.index_path).substr(slash + 1);
		if (const int b = score(query, base); b >= 0) s = std::max(s, b + 60);
		hits.push_back({ s, i });
	}
	if (hits.empty()) return std::format("No file of the workspace's index matches {}.", query);
	const size_t keep = std::min(hits.size(), std::clamp<size_t>(max_results, 1, 1000));
	std::partial_sort(hits.begin(), hits.begin() + static_cast<std::ptrdiff_t>(keep), hits.end(), [&](const Hit& a, const Hit& b) {
		if (a.score != b.score) return a.score > b.score;
		return files[a.index].index_path.size() < files[b.index].index_path.size();
	});
	std::string out;
	size_t shown = 0;
	for (size_t k = 0; k < keep; ++k) {
		const std::string& line = files[hits[k].index].shown;
		if (out.size() + line.size() + 1 > max_chars) break;
		out += line + "\n";
		++shown;
	}
	std::string head = std::format("{} file{} match{}", hits.size(), hits.size() == 1 ? "" : "s", hits.size() == 1 ? "es" : "");
	if (shown < hits.size()) head += std::format(", the best {} shown; {} more, narrow the query.", shown, hits.size() - shown);
	return head + "\n" + out;
}

} // namespace ed::index_search
