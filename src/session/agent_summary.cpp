#include "session/agent_summary.hpp"

#include "session/builds.hpp"
#include "core/json.hpp"

#include <algorithm>
#include <cctype>

namespace ed::session {

namespace {

bool edits_files(std::string_view name) { return name == "Edit" || name == "MultiEdit" || name == "Write" || name == "NotebookEdit"; }

// "(+12 −3)" in an edit step's label
void edit_counts(std::string_view label, int& added, int& removed) {
	added = removed = 0;
	const size_t open = label.rfind("(+");
	if (open == std::string_view::npos) return;
	size_t i = open + 2;
	while (i < label.size() && std::isdigit(static_cast<unsigned char>(label[i]))) added = added * 10 + (label[i++] - '0');
	const size_t minus = label.find("\xE2\x88\x92", i); // −
	if (minus == std::string_view::npos) return;
	i = minus + 3;
	while (i < label.size() && std::isdigit(static_cast<unsigned char>(label[i]))) removed = removed * 10 + (label[i++] - '0');
}

} // namespace

AgentSummary summarize_agent(const Conversation& conversation) {
	AgentSummary out;
	std::vector<std::string> read;
	for (const Block& b : conversation.blocks()) {
		if (b.kind == Block::Kind::Text && !b.text.empty()) out.report = b.text;
		if (b.kind != Block::Kind::Tool) continue;
		if (b.tool_name == "Read") {
			if (std::find(read.begin(), read.end(), b.tool_arg) == read.end()) read.push_back(b.tool_arg);
		} else if (b.tool_name == "Bash") {
			++out.commands;
		} else if (edits_files(b.tool_name) && !b.tool_arg.empty()) {
			int a = 0, r = 0;
			edit_counts(b.label, a, r);
			auto it = std::find_if(out.files.begin(), out.files.end(), [&](const AgentSummary::File& f) { return f.path == b.tool_arg; });
			if (it == out.files.end()) {
				out.files.push_back({ b.tool_arg, 0, 0, 0 });
				it = out.files.end() - 1;
			}
			it->added += a;
			it->removed += r;
			++it->edits;
			out.added += a;
			out.removed += r;
		}
		if (b.state == Block::State::Running) {
			out.now = b.label.empty() ? b.tool_name + (b.tool_arg.empty() ? "" : " " + b.tool_arg) : b.label;
			out.now_since = b.when;
		}
	}
	out.reads = static_cast<int>(read.size());
	if (!conversation.builds().builds().empty()) {
		const Build& last = conversation.builds().builds().back();
		out.build = last.label.empty() ? last.command : last.label;
		out.build_state = last.state == Build::State::Running ? 1 : last.state == Build::State::Passed ? 2 : last.state == Build::State::Failed ? 3 : 0;
	}
	return out;
}

std::vector<std::string> report_sections(std::string_view report) {
	std::vector<std::string> out;
	size_t start = 0;
	while (start < report.size()) {
		size_t end = report.find('\n', start);
		if (end == std::string_view::npos) end = report.size();
		std::string_view line = report.substr(start, end - start);
		if (line.starts_with("#")) {
			while (!line.empty() && (line.front() == '#' || line.front() == ' ')) line.remove_prefix(1);
			while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) line.remove_suffix(1);
			if (!line.empty()) out.emplace_back(line);
		}
		start = end + 1;
	}
	return out;
}

std::string prompt_of_line(std::string_view line) {
	if (line.find("\"user\"") == std::string_view::npos || line.find("tool_result") != std::string_view::npos) return {};
	const auto v = Json::parse(line);
	if (!v || !v->is_object() || (*v)["type"].as_string() != "user") return {};
	const Json& content = (*v)["message"]["content"];
	if (content.is_string()) return content.as_string();
	for (const Json& item : content.items()) {
		if (item["type"].as_string() == "text") return item["text"].as_string();
	}
	return {};
}

} // namespace ed::session
