#include "session/handoff.hpp"

#include <algorithm>
#include <format>

namespace ed::session {

namespace {

// at most `n` bytes, cut on a character boundary, one line ("…" when cut)
std::string clip(std::string_view text, size_t n, bool one_line = true) {
	std::string s;
	s.reserve(std::min(text.size(), n + 4));
	bool space = false;
	for (char c : text) {
		if (one_line && (c == '\n' || c == '\r' || c == '\t')) c = ' ';
		if (one_line && c == ' ') {
			if (space || s.empty()) continue;
			space = true;
		} else space = false;
		s += c;
	}
	while (!s.empty() && s.back() == ' ') s.pop_back();
	if (s.size() <= n) return s;
	size_t cut = n;
	while (cut > 0 && (static_cast<unsigned char>(s[cut]) & 0xC0) == 0x80) --cut;
	s.resize(cut);
	while (!s.empty() && s.back() == ' ') s.pop_back();
	return s + "\xE2\x80\xA6";
}

struct Turn {
	std::string request, answer;
};

} // namespace

std::string handoff_summary(const std::vector<Block>& blocks, const HandoffInfo& info, size_t max_chars) {
	std::vector<Turn> turns;
	std::vector<std::string> edited;
	for (const Block& b : blocks) {
		if (b.kind == Block::Kind::User) {
			const std::string text = without_image_lines(b.text);
			if (text.find_first_not_of(" \n\t") == std::string::npos) continue;
			turns.push_back({ text, {} });
		} else if (b.kind == Block::Kind::Text && b.agent.empty() && !turns.empty()) {
			// the session's own answers (a teammate's report is not one); the last one of a turn wins
			if (b.text.find_first_not_of(" \n\t") != std::string::npos) turns.back().answer = b.text;
		} else if (b.kind == Block::Kind::Tool && !b.tool_arg.empty() &&
				   (b.tool_name == "Edit" || b.tool_name == "Write" || b.tool_name == "MultiEdit" || b.tool_name == "NotebookEdit")) {
			std::erase(edited, b.tool_arg);
			edited.insert(edited.begin(), b.tool_arg);
		}
	}
	const std::vector<std::string>& files = info.files.empty() ? edited : info.files;
	const std::string from = info.from_engine.empty() ? std::string("another engine") : info.from_engine;

	std::string head = std::format("I'm continuing a session I started in {}", from);
	if (!info.cwd.empty()) head += std::format(" in {}", info.cwd);
	if (!info.title.empty()) head += std::format(" (\"{}\")", clip(info.title, 80));
	head += ". Here is where it got to.\n";

	std::string first;
	if (!turns.empty()) first = std::format("\nWhat I asked first:\n> {}\n", clip(turns.front().request, 600));

	std::string files_part;
	if (!files.empty()) {
		files_part = "\nFiles changed so far: ";
		const size_t shown = std::min<size_t>(files.size(), 15);
		for (size_t i = 0; i < shown; ++i) files_part += (i ? ", " : "") + files[i];
		if (files.size() > shown) files_part += std::format(" (and {} more)", files.size() - shown);
		files_part += "\n";
	}

	const std::string tail = std::format(
		"\nRead those files for the current state and go on from where {} stopped; check with me before redoing work that is already done.", from);

	// the latest exchanges, newest kept first when room runs out
	auto exchanges = [&](size_t count) {
		if (count == 0 || turns.empty()) return std::string();
		const size_t start = turns.size() > count ? turns.size() - count : 0;
		// the first request is already above: an only turn has nothing more to say but its answer
		std::string out = "\nLatest exchanges:\n";
		for (size_t i = start; i < turns.size(); ++i) {
			if (i > 0 || turns.size() > 1) out += std::format("- Me: {}\n", clip(turns[i].request, 300));
			if (!turns[i].answer.empty()) out += std::format("- {}: {}\n", from, clip(turns[i].answer, 500));
		}
		return out == "\nLatest exchanges:\n" ? std::string() : out;
	};
	std::string text;
	for (size_t count = 3;; --count) {
		text = head + first + exchanges(count) + files_part + tail;
		if (text.size() <= max_chars || count == 0) break;
	}
	if (text.size() > max_chars) text = clip(text, max_chars > 1 ? max_chars - 3 : 0, false);
	return text;
}

std::string handoff_transcript(const std::vector<Block>& blocks, const HandoffInfo& info) {
	const std::string from = info.from_engine.empty() ? std::string("Agent") : info.from_engine;
	std::string out = std::format("# Conversation{}\n", info.title.empty() ? std::string() : " \xC2\xB7 " + clip(info.title, 120));
	if (!info.cwd.empty()) out += std::format("Folder: {}\n", info.cwd);
	out += std::format("Engine: {}\n", from);
	bool steps = false; // a run of steps is a list under the answer before it
	for (const Block& b : blocks) {
		switch (b.kind) {
		case Block::Kind::User: {
			const std::string text = without_image_lines(b.text);
			if (text.find_first_not_of(" \n\t") == std::string::npos) break;
			out += "\n## Me\n\n" + text + "\n";
			steps = false;
			break;
		}
		case Block::Kind::Text:
			if (b.text.find_first_not_of(" \n\t") == std::string::npos) break;
			out += b.agent.empty() ? std::format("\n## {}\n\n", from) : std::format("\n### {} reported\n\n", b.agent);
			out += b.text + "\n";
			steps = false;
			break;
		case Block::Kind::Tool:
		case Block::Kind::Skill:
			if (!steps) out += "\n";
			out += std::format("- {}{}{}\n", b.agent.empty() ? std::string() : "(" + b.agent + ") ", b.tool_name.empty() ? std::string("step") : b.tool_name,
				b.tool_arg.empty() ? std::string() : ": " + clip(b.tool_arg, 200));
			steps = true;
			break;
		case Block::Kind::Error:
		case Block::Kind::Notice:
			if (b.text.empty()) break;
			out += std::format("\n> {}\n", clip(b.text, 400));
			steps = false;
			break;
		default: break;
		}
	}
	return out;
}

std::string handoff_prompt(const std::vector<Block>& blocks, const HandoffInfo& info, const std::string& transcript_file, size_t inline_max) {
	const std::string from = info.from_engine.empty() ? std::string("another engine") : info.from_engine;
	const std::string to = info.to_engine.empty() ? std::string("this engine") : info.to_engine;
	const std::string whole = handoff_transcript(blocks, info);
	std::string text = std::format(
		"I switched this session from {} to {}. You take over exactly where {} stopped: same folder, same task. "
		"Below is the whole conversation so far (my requests, the answers, every step): it is yours now, read it, then "
		"answer my message after it as if you had been here all along; check with me before redoing work that is done.\n",
		from, to, from);
	if (whole.size() <= inline_max) {
		text += "\n<conversation>\n" + whole + "</conversation>\n";
		return text;
	}
	// too long for one prompt: the file has it all, its latest part is inline
	size_t cut = whole.size() - inline_max / 2;
	while (cut < whole.size() && (static_cast<unsigned char>(whole[cut]) & 0xC0) == 0x80) ++cut;
	const size_t para = whole.find("\n## ", cut);
	if (para != std::string::npos) cut = para + 1;
	text += std::format("\nThe whole conversation ({} KB) is in {}: read it when you need something that is not below.\n", whole.size() / 1024, transcript_file);
	text += "\n" + handoff_summary(blocks, info, 3000) + "\n";
	text += "\n<latest_part_of_the_conversation>\n" + whole.substr(cut) + "</latest_part_of_the_conversation>\n";
	return text;
}

namespace {

bool is_blank(std::string_view text) { return text.find_first_not_of(" \n\t\r") == std::string_view::npos; }

// a tool's result as a kept step carries it: its head, indented under the step (at most `max` bytes, 40 lines)
std::string result_lines(std::string_view result, size_t max = 1500) {
	std::string head = clip(result, max, false);
	std::string out;
	size_t lines = 0;
	for (size_t at = 0; at < head.size() && lines < 40; ++lines) {
		size_t end = head.find('\n', at);
		if (end == std::string::npos) end = head.size();
		std::string_view line(head.data() + at, end - at);
		while (!line.empty() && line.back() == '\r') line.remove_suffix(1);
		out += "    " + std::string(line) + "\n";
		at = end + 1;
	}
	if (lines == 40) out += "    \xE2\x80\xA6\n";
	return out;
}

} // namespace

std::string curated_transcript(const std::vector<Block>& blocks, const std::vector<bool>& keep, const HandoffInfo& info) {
	const std::string from = info.from_engine.empty() ? std::string("Agent") : info.from_engine;
	std::string out = std::format("# Conversation{} (curated: only what was kept)\n", info.title.empty() ? std::string() : " \xC2\xB7 " + clip(info.title, 120));
	if (!info.cwd.empty()) out += std::format("Folder: {}\n", info.cwd);
	out += std::format("Engine: {}\n", from);
	bool steps = false;
	for (size_t i = 0; i < blocks.size() && i < keep.size(); ++i) {
		if (!keep[i]) continue;
		const Block& b = blocks[i];
		switch (b.kind) {
		case Block::Kind::User: {
			const std::string text = without_image_lines(b.text);
			if (is_blank(text)) break;
			out += "\n## Me\n\n" + text + "\n";
			steps = false;
			break;
		}
		case Block::Kind::Text:
			if (is_blank(b.text)) break;
			out += b.agent.empty() ? std::format("\n## {}\n\n", from) : std::format("\n### {} reported\n\n", b.agent);
			out += b.text + "\n";
			steps = false;
			break;
		case Block::Kind::Tool:
		case Block::Kind::Skill: {
			if (!steps) out += "\n";
			out += std::format("- {}{}{}{}\n", b.agent.empty() ? std::string() : "(" + b.agent + ") ", b.tool_name.empty() ? std::string("step") : b.tool_name,
				b.tool_arg.empty() ? std::string() : ": " + clip(b.tool_arg, 200), b.state == Block::State::Failed ? " (failed)" : "");
			if (!is_blank(b.result)) out += result_lines(b.result);
			steps = true;
			break;
		}
		default: break;
		}
	}
	return out;
}

std::string handoff_from_selection(const std::vector<Block>& blocks, const std::vector<bool>& keep, const HandoffInfo& info, const std::string& notes,
	const std::string& summary, const std::string& transcript_file, size_t inline_max) {
	const std::string engine = info.from_engine.empty() ? std::string("this engine") : info.from_engine;
	std::string text = std::format(
		"I edited the context of this session on {}: you start afresh with only what I chose to keep of the conversation so far. "
		"What is not below was left out on purpose: do not look for it or redo it unless I ask. Read it, then answer my message after it "
		"as if you had been here all along.\n",
		engine);
	text += pinned_notes_section(notes);
	if (!is_blank(summary)) text += "\n<summary>\n" + summary + (summary.ends_with('\n') ? "" : "\n") + "</summary>\n";
	bool any = false;
	for (size_t i = 0; i < blocks.size() && i < keep.size() && !any; ++i) {
		const Block::Kind k = blocks[i].kind;
		any = keep[i] && (k == Block::Kind::User || k == Block::Kind::Text || k == Block::Kind::Tool || k == Block::Kind::Skill);
	}
	if (!any) return text + "\n(Nothing of the conversation itself was kept.)\n";
	const std::string whole = curated_transcript(blocks, keep, info);
	if (whole.size() <= inline_max) return text + "\n<conversation>\n" + whole + "</conversation>\n";
	size_t cut = whole.size() - inline_max / 2;
	while (cut < whole.size() && (static_cast<unsigned char>(whole[cut]) & 0xC0) == 0x80) ++cut;
	const size_t para = whole.find("\n## ", cut);
	if (para != std::string::npos) cut = para + 1;
	text += std::format("\nThe kept conversation ({} KB) is in {}: read it when you need something that is not below.\n", whole.size() / 1024, transcript_file);
	text += "\n<latest_part_of_the_conversation>\n" + whole.substr(cut) + "</latest_part_of_the_conversation>\n";
	return text;
}

std::string pinned_notes_section(const std::string& notes) {
	if (is_blank(notes)) return {};
	std::string body = notes;
	while (!body.empty() && (body.back() == '\n' || body.back() == ' ' || body.back() == '\r')) body.pop_back();
	return "\n<pinned_notes>\nFacts I pinned for this session: they hold for the whole session, keep them in mind in everything you do.\n" + body +
		"\n</pinned_notes>\n";
}

} // namespace ed::session
