#include "session/context_edit.hpp"

#include "session/tool_patterns.hpp"

#include <algorithm>
#include <cctype>
#include <format>
#include <fstream>
#include <map>
#include <sstream>
#include <system_error>

namespace ed::session {

namespace {

int64_t tokens_of(size_t chars) { return static_cast<int64_t>((chars + 3) / 4); }

bool blank(std::string_view text) { return text.find_first_not_of(" \n\t\r") == std::string_view::npos; }

// one line of at most `n` bytes, cut on a character boundary ("…" when cut)
std::string one_line(std::string_view text, size_t n) {
	std::string s;
	s.reserve(std::min(text.size(), n + 4));
	bool space = false;
	for (char c : text) {
		if (c == '\n' || c == '\r' || c == '\t') c = ' ';
		if (c == ' ') {
			if (space || s.empty()) continue;
			space = true;
		} else space = false;
		s += c;
		if (s.size() > n + 8) break;
	}
	while (!s.empty() && s.back() == ' ') s.pop_back();
	if (s.size() <= n) return s;
	size_t cut = n;
	while (cut > 0 && (static_cast<unsigned char>(s[cut]) & 0xC0) == 0x80) --cut;
	s.resize(cut);
	while (!s.empty() && s.back() == ' ') s.pop_back();
	return s + "\xE2\x80\xA6";
}

// the notices that say the context was reset there (session/agent_protocol, AgentView)
bool compaction_notice(std::string_view text) { return text.starts_with("Context compacted"); }
bool handoff_notice(std::string_view text) {
	for (std::string_view p : { "Earlier on ", "The conversation before was carried over", "Now on ", "Continuing fresh", "Context edited" }) {
		if (text.starts_with(p)) return true;
	}
	return false;
}

} // namespace

ContextEdit ContextEdit::from_blocks(const std::vector<Block>& blocks, const std::string& cwd) {
	ContextEdit e;
	e.blocks_ = blocks.size();
	ToolPatterns patterns(cwd);
	std::map<char, size_t> ordinals;
	int64_t prev_used = -1; // the window when the last turn ended (-1: not known, or reset since)
	std::vector<bool> unmeasurable;

	auto current_turn = [&]() -> CtxTurn& {
		if (e.turns_.empty()) {
			e.turns_.push_back({});
			unmeasurable.push_back(false);
		}
		return e.turns_.back();
	};
	auto add = [&](CtxItem item, size_t block) -> CtxItem& {
		item.block = block;
		item.turn = e.turns_.size() - 1;
		const char tag = item.kind == CtxItem::Kind::User ? 'u' : item.kind == CtxItem::Kind::Answer ? 'a' : item.kind == CtxItem::Kind::Tool ? 't' : 'm';
		const size_t n = ordinals[tag]++;
		if (item.kind == CtxItem::Kind::Tool && !blocks[block].tool_id.empty()) item.key = "t:" + blocks[block].tool_id;
		else item.key = std::format("{}:{}:{}", tag, n, item.title.substr(0, 32));
		e.items_.push_back(std::move(item));
		return e.items_.back();
	};

	for (size_t i = 0; i < blocks.size(); ++i) {
		const Block& b = blocks[i];
		switch (b.kind) {
		case Block::Kind::User: {
			const std::string text = without_image_lines(b.text);
			if (blank(text) && b.images.empty()) break;
			e.turns_.push_back({});
			unmeasurable.push_back(false);
			e.turns_.back().first = e.items_.size();
			e.turns_.back().user = e.items_.size();
			CtxItem item;
			item.kind = CtxItem::Kind::User;
			item.title = one_line(text, 160);
			if (item.title.empty()) item.title = std::format("({} image{})", b.images.size(), b.images.size() == 1 ? "" : "s");
			item.message = text;
			// an image costs about as much as 1.5k tokens of text
			item.tokens = tokens_of(text.size()) + static_cast<int64_t>(b.images.size()) * 1500;
			add(std::move(item), i);
			break;
		}
		case Block::Kind::Text: {
			if (blank(b.text)) break;
			current_turn();
			CtxItem item;
			item.kind = CtxItem::Kind::Answer;
			item.title = b.agent.empty() ? one_line(b.text, 160) : one_line(b.agent + " reported: " + b.text, 160);
			item.tokens = tokens_of(b.text.size());
			add(std::move(item), i);
			break;
		}
		case Block::Kind::Tool:
		case Block::Kind::Skill: {
			// a background task's card follows its task (the call is its own block); a prompt shown for another session is not this context's
			if (b.tool_id.starts_with("task-") || !b.forward_key.empty()) break;
			current_turn();
			CtxItem item;
			item.kind = CtxItem::Kind::Tool;
			if (b.kind == Block::Kind::Skill) item.title = "Skill " + (b.tool_arg.empty() ? std::string("(unnamed)") : b.tool_arg);
			else if (!b.label.empty()) item.title = one_line(b.label, 160);
			else item.title = one_line((b.tool_name.empty() ? std::string("Step") : b.tool_name) + (b.tool_arg.empty() ? std::string() : " " + b.tool_arg), 160);
			if (!b.agent.empty()) item.title = "(" + b.agent + ") " + item.title;
			item.detail = one_line(b.result, 140);
			const size_t result_chars = b.result_chars ? b.result_chars : b.result.size();
			item.result_tokens = tokens_of(result_chars + (b.kind == Block::Kind::Skill ? b.text.size() : 0));
			item.tokens = tokens_of(b.input_json.size()) + item.result_tokens;
			item.failed = b.state == Block::State::Failed;
			item.large = item.result_tokens > kLargeResultTokens;
			if (b.kind == Block::Kind::Tool && b.state != Block::State::Running) {
				const ToolStats before = patterns.session();
				ToolCall call;
				call.name = b.tool_name;
				call.input_json = b.input_json;
				call.result_chars = result_chars;
				call.failed = item.failed;
				patterns.add(call);
				item.reread = patterns.session().dup_reads > before.dup_reads;
				item.retry = patterns.session().retries > before.retries;
			}
			add(std::move(item), i);
			break;
		}
		case Block::Kind::Notice: {
			const bool compaction = compaction_notice(b.text), handoff = handoff_notice(b.text);
			if (!compaction && !handoff) break;
			current_turn();
			CtxItem item;
			item.kind = CtxItem::Kind::Marker;
			item.compaction = compaction;
			item.handoff = handoff;
			item.title = one_line(b.text, 200);
			item.keep = false; // not something to carry: the line the context was reset at
			add(std::move(item), i);
			if (compaction) patterns.compaction();
			prev_used = -1;
			break;
		}
		case Block::Kind::Result:
			if (b.context_used > 0) {
				CtxTurn& t = current_turn();
				if (prev_used > 0 && b.context_used >= prev_used) t.measured = std::max<int64_t>(t.measured, 0) + (b.context_used - prev_used);
				else unmeasurable.back() = true;
				prev_used = b.context_used;
			}
			break;
		default: break;
		}
	}
	for (size_t t = 0; t < e.turns_.size(); ++t) {
		CtxTurn& turn = e.turns_[t];
		turn.end = t + 1 < e.turns_.size() ? e.turns_[t + 1].first : e.items_.size();
		if (unmeasurable[t]) turn.measured = -1;
		for (size_t i = turn.first; i < turn.end; ++i) turn.estimate += e.items_[i].tokens;
	}
	// the turns with no item (nothing but a Result): out
	std::erase_if(e.turns_, [](const CtxTurn& t) { return t.end == t.first; });
	for (size_t t = 0; t < e.turns_.size(); ++t)
		for (size_t i = e.turns_[t].first; i < e.turns_[t].end; ++i) e.items_[i].turn = t;
	return e;
}

void ContextEdit::set_keep(size_t item, bool keep) {
	if (item < items_.size() && items_[item].toggles()) items_[item].keep = keep;
}

void ContextEdit::set_turn_keep(size_t turn, bool keep) {
	if (turn >= turns_.size()) return;
	for (size_t i = turns_[turn].first; i < turns_[turn].end; ++i) set_keep(i, keep);
}

void ContextEdit::keep_all() {
	for (CtxItem& it : items_)
		if (it.toggles()) it.keep = true;
	composer_.clear();
}

size_t ContextEdit::drop_large(int64_t threshold) {
	size_t n = 0;
	for (CtxItem& it : items_) {
		if (it.kind == CtxItem::Kind::Tool && it.keep && it.result_tokens > threshold) {
			it.keep = false;
			++n;
		}
	}
	return n;
}

size_t ContextEdit::drop_failed() {
	size_t n = 0;
	for (CtxItem& it : items_) {
		if (it.kind == CtxItem::Kind::Tool && it.keep && it.failed) {
			it.keep = false;
			++n;
		}
	}
	return n;
}

std::string ContextEdit::rewind(size_t item, bool to_composer, bool* done) {
	if (done) *done = false;
	if (item >= items_.size()) return {};
	const size_t u = items_[item].kind == CtxItem::Kind::User ? item : turns_[items_[item].turn].user;
	if (u == npos || u >= items_.size()) return {};
	for (size_t j = u + 1; j < items_.size(); ++j) set_keep(j, false);
	items_[u].keep = !to_composer;
	composer_ = to_composer ? items_[u].message : std::string();
	if (done) *done = true;
	return composer_;
}

size_t ContextEdit::total_count() const {
	return static_cast<size_t>(std::count_if(items_.begin(), items_.end(), [](const CtxItem& it) { return it.toggles(); }));
}

size_t ContextEdit::kept_count() const {
	return static_cast<size_t>(std::count_if(items_.begin(), items_.end(), [](const CtxItem& it) { return it.toggles() && it.keep; }));
}

int64_t ContextEdit::total_tokens() const {
	int64_t n = 0;
	for (const CtxTurn& t : turns_) n += t.measured >= 0 ? std::max(t.measured, t.estimate) : t.estimate;
	return n;
}

int64_t ContextEdit::kept_tokens() const {
	int64_t n = 0;
	for (const CtxTurn& t : turns_) {
		int64_t kept = 0;
		size_t kept_items = 0, items = 0;
		for (size_t i = t.first; i < t.end; ++i) {
			if (!items_[i].toggles()) continue;
			++items;
			if (items_[i].keep) {
				kept += items_[i].tokens;
				++kept_items;
			}
		}
		const int64_t whole = t.measured >= 0 ? std::max(t.measured, t.estimate) : t.estimate;
		if (t.estimate > 0) n += static_cast<int64_t>(static_cast<double>(whole) * static_cast<double>(kept) / static_cast<double>(t.estimate) + 0.5);
		else if (items > 0) n += whole * static_cast<int64_t>(kept_items) / static_cast<int64_t>(items);
	}
	return n;
}

bool ContextEdit::turn_all_kept(size_t turn) const {
	if (turn >= turns_.size()) return false;
	for (size_t i = turns_[turn].first; i < turns_[turn].end; ++i)
		if (items_[i].toggles() && !items_[i].keep) return false;
	return true;
}

bool ContextEdit::turn_none_kept(size_t turn) const {
	if (turn >= turns_.size()) return true;
	for (size_t i = turns_[turn].first; i < turns_[turn].end; ++i)
		if (items_[i].toggles() && items_[i].keep) return false;
	return true;
}

std::vector<bool> ContextEdit::keep_mask() const {
	std::vector<bool> mask(blocks_, false);
	for (const CtxItem& it : items_)
		if (it.toggles() && it.keep && it.block < mask.size()) mask[it.block] = true;
	return mask;
}

void ContextEdit::carry_from(const ContextEdit& old) {
	std::map<std::string, bool> kept;
	for (const CtxItem& it : old.items_) kept[it.key] = it.keep;
	for (CtxItem& it : items_) {
		if (!it.toggles()) continue;
		if (const auto f = kept.find(it.key); f != kept.end()) it.keep = f->second;
	}
	composer_ = old.composer_;
}

std::string ContextEdit::footer() const {
	return std::format("Keeps ~{} of ~{} tokens \xC2\xB7 {} of {} items", short_tokens(kept_tokens()), short_tokens(total_tokens()), kept_count(), total_count());
}

std::filesystem::path pinned_notes_file(const std::filesystem::path& config_dir, const std::string& key) {
	std::string name;
	for (char c : key) name += (std::isalnum(static_cast<unsigned char>(c)) || c == '-' || c == '_') ? c : '_';
	if (name.empty()) name = "_";
	return config_dir / "sessions-notes" / (name + ".md");
}

std::string read_pinned_notes(const std::filesystem::path& config_dir, const std::string& key) {
	std::ifstream in(pinned_notes_file(config_dir, key), std::ios::binary);
	if (!in) return {};
	std::stringstream ss;
	ss << in.rdbuf();
	return ss.str();
}

bool write_pinned_notes(const std::filesystem::path& config_dir, const std::string& key, const std::string& notes) {
	const std::filesystem::path file = pinned_notes_file(config_dir, key);
	std::error_code ec;
	if (blank(notes)) {
		std::filesystem::remove(file, ec);
		return true;
	}
	std::filesystem::create_directories(file.parent_path(), ec);
	std::ofstream out(file, std::ios::binary | std::ios::trunc);
	if (!out) return false;
	out << notes;
	if (!notes.ends_with('\n')) out << '\n';
	return static_cast<bool>(out);
}

std::string context_edited_notice(const ContextEdit& edit, const std::string& notes) {
	std::string text = std::format("Context edited: kept {} of {} items (~{} tokens)", edit.kept_count(), edit.total_count(), short_tokens(edit.kept_tokens()));
	if (!blank(notes)) {
		std::string joined;
		std::istringstream in(notes);
		for (std::string line; std::getline(in, line);) {
			if (blank(line)) continue;
			joined += (joined.empty() ? "" : "; ") + line;
		}
		text += ", notes: " + one_line(joined, 160);
	}
	text += ". The next message starts the engine afresh with only that; its old history stays on disk, the model just no longer sees it.";
	return text;
}

} // namespace ed::session
