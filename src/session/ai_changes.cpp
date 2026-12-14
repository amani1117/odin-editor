#include "session/ai_changes.hpp"

#include "session/session_model.hpp"
#include "core/files.hpp"

#include <algorithm>
#include <format>
#include <fstream>

namespace ed::session {

namespace {

std::vector<std::string> split_text(std::string_view text) {
	std::vector<std::string> lines;
	size_t start = 0;
	while (true) {
		const size_t end = text.find('\n', start);
		if (end == std::string_view::npos) {
			lines.emplace_back(text.substr(start));
			break;
		}
		lines.emplace_back(text.substr(start, end - start));
		start = end + 1;
	}
	return lines;
}

std::string join_lines(const std::vector<std::string>& lines) {
	std::string out;
	for (size_t i = 0; i < lines.size(); ++i) {
		if (i) out += '\n';
		out += lines[i];
	}
	return out;
}

// a CRLF file's lines end in '\r'; the hunks' lines may not
std::string_view bare(std::string_view s) {
	if (!s.empty() && s.back() == '\r') s.remove_suffix(1);
	return s;
}

bool block_at(const std::vector<std::string>& lines, const std::vector<std::string>& block, size_t at) {
	if (at + block.size() > lines.size()) return false;
	for (size_t i = 0; i < block.size(); ++i) {
		if (bare(lines[at + i]) != bare(block[i])) return false;
	}
	return true;
}

// the whole file before a step: its own field names differ between tools and versions
const Json* content_before(const Json& result) {
	for (const char* key : { "originalFile", "originalFileContents", "original_file" }) {
		if (const Json& v = result[key]; v.is_string()) return &v;
	}
	return nullptr;
}

std::vector<AiHunk> read_hunks(const Json& patch) {
	std::vector<AiHunk> hunks;
	if (!patch.is_array()) return hunks;
	for (const Json& h : patch.items()) {
		AiHunk hunk;
		hunk.old_start = h["oldStart"].as_int();
		hunk.old_lines = h["oldLines"].as_int();
		hunk.new_start = h["newStart"].as_int();
		hunk.new_lines = h["newLines"].as_int();
		for (const Json& line : h["lines"].items()) {
			const std::string& text = line.as_string();
			if (!text.empty() && text[0] == '\\') continue; // "\ No newline at end of file"
			hunk.lines.push_back(text);
		}
		hunks.push_back(std::move(hunk));
	}
	return hunks;
}

} // namespace

namespace {
// "ssh://acme-dev" of a remote transcript's path (also its "ssh:/acme-dev/..." spelling); "" locally
std::string uri_base(const std::string& generic) {
	const size_t colon = generic.find(":/");
	if (colon == std::string::npos || colon < 3 || generic.find('/') < colon) return {};
	size_t authority = colon + 2;
	if (authority < generic.size() && generic[authority] == '/') ++authority;
	const size_t slash = generic.find('/', authority);
	return generic.substr(0, colon) + "://" + generic.substr(authority, slash == std::string::npos ? std::string::npos : slash - authority);
}
} // namespace

AiFile& AiChangeLog::file(const std::string& host_path) {
	// a remote session's paths are its host's: the editor's are URIs of the target
	const std::string path = !uri_base_.empty() && host_path.starts_with("/") ? uri_base_ + host_path : host_path;
	if (const auto it = index_.find(path); it != index_.end()) return files_[it->second];
	index_.emplace(path, files_.size());
	files_.push_back(AiFile{});
	files_.back().path = path;
	return files_.back();
}

void AiChangeLog::apply_line(std::string_view text) {
	// most lines are neither a tool call nor its result: not parsed at all
	if (text.find("\"tool_use\"") == std::string_view::npos && text.find("\"tool_result\"") == std::string_view::npos) return;
	const auto parsed = Json::parse(text);
	if (!parsed || !parsed->is_object()) return;
	const Json& line = *parsed;
	const std::string& type = line["type"].as_string();
	const Json& content = line["message"]["content"];
	if (!content.is_array()) return;
	if (type == "assistant") {
		for (const Json& item : content.items()) {
			if (item["type"].as_string() != "tool_use") continue;
			const std::string& name = item["name"].as_string();
			if (name == "Bash") {
				ran_commands_ = true;
				for (std::string& dir : bash_dirs(item["input"]["command"].as_string())) {
					if (std::find(command_dirs_.begin(), command_dirs_.end(), dir) == command_dirs_.end()) command_dirs_.push_back(std::move(dir));
				}
			}
			const Json& input = item["input"];
			std::string path = input["file_path"].as_string();
			if (path.empty()) path = input["notebook_path"].as_string();
			if (name == "Bash") path = input["command"].as_string(); // a command: its text (for its output, below)
			tools_[item["id"].as_string()] = Pending{ name, std::move(path) };
		}
	} else if (type == "user") {
		const Json* result = &line["toolUseResult"];
		if (!result->is_object()) result = &line["tool_use_result"];
		for (const Json& item : content.items()) {
			if (item["type"].as_string() != "tool_result" || item["is_error"].as_bool()) continue;
			// a command's output: the worktrees it made or went to (git-wt, git worktree add)
			// only a command that makes a worktree: a listing (git worktree list) names worktrees it never worked in
			if (const auto t = tools_.find(item["tool_use_id"].as_string()); t != tools_.end() && t->second.name == "Bash" &&
				(t->second.path.find("worktree add") != std::string::npos ||
					(t->second.path.find("git-wt") != std::string::npos &&
						(t->second.path.find("--create") != std::string::npos || t->second.path.find(" -c ") != std::string::npos ||
							t->second.path.find(" new") != std::string::npos || t->second.path.find(" add") != std::string::npos)))) {
				std::string text = result->is_object() ? (*result)["stdout"].as_string() : std::string();
				if (text.empty()) {
					const Json& c = item["content"];
					if (c.is_string()) text = c.as_string();
					else for (const Json& part : c.items()) text += part["text"].as_string() + "\n";
				}
				if (text.size() < 64 * 1024 && (text.find("worktree") != std::string::npos || text.find("Worktree") != std::string::npos)) {
					for (std::string& p : session::printed_paths(text)) {
						if (printed_paths_.size() < 200 && std::find(printed_paths_.begin(), printed_paths_.end(), p) == printed_paths_.end())
							printed_paths_.push_back(std::move(p));
					}
				}
			}
			apply_result(line, *result, item["tool_use_id"].as_string());
		}
	}
}

void AiChangeLog::apply_result(const Json& line, const Json& result, const std::string& tool_id) {
	const auto it = tools_.find(tool_id);
	if (it == tools_.end()) return;
	const Pending tool = it->second;
	tools_.erase(it);
	if (tool.name != "Edit" && tool.name != "Write" && tool.name != "MultiEdit" && tool.name != "NotebookEdit") return;
	std::string path = result["filePath"].as_string();
	if (path.empty()) path = result["notebook_path"].as_string();
	if (path.empty()) path = tool.path;
	if (path.empty()) return;
#ifdef _WIN32
	path = files::windows_path(path); // the same file however the tool wrote it
#endif
	path = files::generic(fs::path(path));

	AiStep step;
	step.tool = tool.name;
	step.time = line["timestamp"].as_string();
	if (step.time.empty()) step.time = std::format("~{:016}", ++sequence_); // after any timestamp
	step.created = result["type"].as_string() == "create";
	step.hunks = read_hunks(result["structuredPatch"]);
	if (step.created && step.hunks.empty()) {
		// a new file: one hunk of every line written (what it was, even once it is gone)
		const std::string& written = result["content"].as_string();
		if (!written.empty()) {
			AiHunk hunk;
			std::vector<std::string> lines = split_text(written);
			if (!lines.empty() && lines.back().empty()) lines.pop_back();
			for (std::string& l : lines) hunk.lines.push_back("+" + std::move(l));
			hunk.new_start = 1;
			hunk.new_lines = static_cast<int>(hunk.lines.size());
			step.hunks.push_back(std::move(hunk));
		}
	}
	AiFile& f = file(path);
	for (const AiHunk& h : step.hunks) {
		for (const std::string& l : h.lines) {
			if (l.empty()) continue;
			if (l[0] == '+') ++f.added;
			else if (l[0] == '-') ++f.removed;
		}
	}
	// the content before this step, kept for the earliest step only (a transcript and its
	// subagents' are read one after the other: an earlier step may come later)
	const Json* before = content_before(result);
	if ((before || step.created) && (!f.has_before || step.time < f.before_time)) {
		for (AiStep& s : f.steps) s.anchor = false;
		f.before = before && !step.created ? before->as_string() : std::string();
		f.before_absent = step.created;
		f.before_time = step.time;
		f.has_before = true;
		step.anchor = true;
	}
	f.steps.push_back(std::move(step));
}

bool AiChangeLog::read_file(const fs::path& jsonl) {
	const std::string key = files::generic(jsonl);
	std::string text;
	uintmax_t& offset = offsets_[key];
	if (files::is_remote(jsonl)) {
		// a session on a remote (docs/remote.md): its transcript read there (worker thread)
		uri_base_ = uri_base(key);
		std::string all;
		if (!files::read(jsonl, all)) return false;
		if (all.size() < offset) offset = 0;
		if (all.size() == offset) return false;
		text = all.substr(static_cast<size_t>(offset));
	} else {
		std::error_code error;
		const uintmax_t size = fs::file_size(jsonl, error);
		if (error) return false;
		if (size < offset) offset = 0; // rewritten: read again (steps already seen are kept)
		if (size == offset) return false;
		std::ifstream in(jsonl, std::ios::binary);
		if (!in) return false;
		in.seekg(static_cast<std::streamoff>(offset));
		text.assign(static_cast<size_t>(size - offset), '\0');
		in.read(text.data(), static_cast<std::streamsize>(text.size()));
		text.resize(static_cast<size_t>(in.gcount()));
	}
	offset += text.size();
	std::string& partial = partial_[key];
	text.insert(0, partial);
	partial.clear();
	size_t start = 0;
	while (start < text.size()) {
		const size_t end = text.find('\n', start);
		if (end == std::string::npos) {
			partial = text.substr(start); // still being written
			break;
		}
		apply_line(std::string_view(text).substr(start, end - start));
		start = end + 1;
	}
	return true;
}

bool AiChangeLog::read_session(const fs::path& jsonl) {
	bool changed = read_file(jsonl);
	// subagents (Task, forks) edit files too: <id>/subagents/agent-*.jsonl
	const fs::path dir = jsonl.parent_path() / jsonl.stem() / "subagents";
	std::error_code error;
	if (files::is_remote(dir)) {
		std::vector<std::string> names = files::names(dir);
		std::sort(names.begin(), names.end());
		for (const std::string& n : names) {
			if (n.ends_with(".jsonl")) changed = read_file(dir / n) || changed;
		}
	} else if (fs::is_directory(dir, error)) {
		std::vector<fs::path> list;
		for (const auto& entry : fs::directory_iterator(dir, error)) {
			if (entry.path().extension() == ".jsonl") list.push_back(entry.path());
		}
		std::sort(list.begin(), list.end());
		for (const fs::path& p : list) changed = read_file(p) || changed;
	}
	return changed;
}

bool ai_undo_step(const AiStep& step, std::string& text) {
	std::vector<std::string> lines = split_text(text);
	// the last hunk first: the earlier ones keep their line numbers
	for (auto h = step.hunks.rbegin(); h != step.hunks.rend(); ++h) {
		std::vector<std::string> after, before;
		for (const std::string& l : h->lines) {
			const char c = l.empty() ? ' ' : l[0];
			const std::string body = l.empty() ? std::string() : l.substr(1);
			if (c == ' ' || c == '+') after.push_back(body);
			if (c == ' ' || c == '-') before.push_back(body);
		}
		size_t at = 0;
		if (after.empty()) {
			// nothing to find: it went in after line new_start
			at = static_cast<size_t>(std::clamp(h->new_start, 0, static_cast<int>(lines.size())));
		} else {
			const size_t expected = static_cast<size_t>(std::max(0, h->new_start - 1));
			if (block_at(lines, after, expected)) at = expected;
			else {
				// moved (the file changed outside the session): the nearest place it matches
				size_t best = std::string::npos, best_distance = std::string::npos;
				for (size_t i = 0; i + after.size() <= lines.size(); ++i) {
					if (!block_at(lines, after, i)) continue;
					const size_t distance = i > expected ? i - expected : expected - i;
					if (distance < best_distance) {
						best = i;
						best_distance = distance;
					}
				}
				if (best == std::string::npos) return false;
				at = best;
			}
		}
		lines.erase(lines.begin() + static_cast<std::ptrdiff_t>(at), lines.begin() + static_cast<std::ptrdiff_t>(at + after.size()));
		lines.insert(lines.begin() + static_cast<std::ptrdiff_t>(at), before.begin(), before.end());
	}
	text = join_lines(lines);
	return true;
}

AiBaseline ai_baseline(const AiFile& file, const std::optional<std::string>& current) {
	AiBaseline out;
	std::vector<const AiStep*> steps;
	for (const AiStep& s : file.steps) steps.push_back(&s);
	std::stable_sort(steps.begin(), steps.end(), [](const AiStep* a, const AiStep* b) { return a->time < b->time; });
	size_t anchor = steps.size();
	for (size_t i = 0; i < steps.size(); ++i) {
		if (steps[i]->anchor) {
			anchor = i;
			break;
		}
	}
	std::string text;
	size_t undo_from = 0; // steps [0, undo_from) are undone, the last first
	if (anchor < steps.size()) {
		if (file.before_absent) {
			// created by the session: before its first step it did not exist (a later
			// re-creation after steps on an older file cannot be undone through)
			out.known = anchor == 0;
			out.absent = out.known;
			return out;
		}
		text = file.before;
		undo_from = anchor;
	} else {
		if (!current) return out;
		text = *current;
		undo_from = steps.size();
	}
	for (size_t i = undo_from; i-- > 0;) {
		const AiStep& s = *steps[i];
		if (s.created) {
			// undoing a creation: nothing before it, unless more steps come first
			if (i != 0) return out;
			out.known = true;
			out.absent = true;
			return out;
		}
		if (s.hunks.empty() || !ai_undo_step(s, text)) return out;
	}
	out.known = true;
	out.text = std::move(text);
	return out;
}

std::string ai_steps_diff(const AiFile& file, const std::string& shown_path) {
	std::string out;
	std::vector<const AiStep*> steps;
	for (const AiStep& s : file.steps) steps.push_back(&s);
	std::stable_sort(steps.begin(), steps.end(), [](const AiStep* a, const AiStep* b) { return a->time < b->time; });
	for (const AiStep* s : steps) {
		if (s->hunks.empty()) continue;
		out += std::format("diff --git a/{0} b/{0}\n--- a/{0}\n+++ b/{0}\n", shown_path);
		for (const AiHunk& h : s->hunks) {
			out += std::format("@@ -{},{} +{},{} @@ {}\n", h.old_start, h.old_lines, h.new_start, h.new_lines, s->tool);
			for (const std::string& l : h.lines) out += (l.empty() ? std::string(" ") : l) + "\n";
		}
	}
	return out;
}

} // namespace ed::session
