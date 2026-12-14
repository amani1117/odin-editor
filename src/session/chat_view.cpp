#include "session/chat_view.hpp"

#include "browser/links.hpp"
#include "session/chat_search.hpp"
#include "session/markdown.hpp"

#include <ctime>

#include "session/image_preview.hpp"

#include "session/link_parse.hpp"
#include "session/skill_use.hpp"
#include "session/text_fit.hpp"

#include "core/appearance.hpp"
#include "core/files.hpp"
#include "core/layout_check.hpp"
#include "core/profile.hpp"
#include "core/raven.hpp"

#include <algorithm>
#include <chrono>
#include <cctype>
#include <cmath>
#include <format>
#include <mutex>
#include <optional>
#include <system_error>

namespace ed::session {

namespace {

#ifdef __APPLE__
constexpr Ruint kMod = R_MOD_SUPER;
#else
constexpr Ruint kMod = R_MOD_CTRL;
#endif

struct Rgba {
	float r = 0, g = 0, b = 0, a = 0;
};
// the semantic colors of the theme in use (core/appearance), set at the start of each paint
Rgba kGreen{ 0.204f, 0.827f, 0.600f, 1.0f };
Rgba kRed{ 0.973f, 0.443f, 0.443f, 1.0f };
Rgba kAmber{ 0.984f, 0.749f, 0.141f, 1.0f };
Rgba kCyan{ 0.220f, 0.741f, 0.973f, 1.0f };
Rgba kViolet{ 0.741f, 0.761f, 1.0f, 1.0f };
bool g_dark = true;
Rgba fade(Rgba c, float a) { return { c.r, c.g, c.b, a }; }
// a veil of the text's side: white over a dark theme, black over a light one (light needs a bit more)
Rgba ink(float a) { return g_dark ? Rgba{ 1, 1, 1, a } : Rgba{ 0, 0, 0, std::min(1.0f, a * 1.25f) }; }
// a shadow / recess: black over a dark theme, a faint gray over a light one
Rgba shade(float a) { return g_dark ? Rgba{ 0, 0, 0, a } : Rgba{ 0, 0, 0, a * 0.16f }; }
void use_palette() {
	const auto p = ed::appearance::palette();
	auto c = [](ed::appearance::Rgba x) { return Rgba{ x.r, x.g, x.b, 1.0f }; };
	g_dark = p.dark;
	kGreen = c(p.green);
	kRed = c(p.red);
	kAmber = c(p.amber);
	kCyan = c(p.accent);
	kViolet = c(p.violet);
}

constexpr float kPadX = 22.0f;      // left and right margin of the conversation
constexpr float kAvatarSize = 32.0f; // a speaker's mascot
constexpr float kAvatarGutter = 44.0f; // its answers start right of it
constexpr float kGap = 12.0f;       // between blocks
constexpr float kCardPad = 10.0f;   // inside cards and bubbles
constexpr float kToolHeader = 28.0f;
constexpr float kButtonH = 26.0f;
constexpr float kThumbH = 72.0f; // a user message's pictures
constexpr float kFooterH = 20.0f; // a turn's footer: its steps, folded
constexpr float kLivePad = 8.0f;  // inside a live bubble

uint32_t decode(std::string_view s, size_t& i) {
	const unsigned char c = static_cast<unsigned char>(s[i++]);
	if (c < 0x80) return c;
	int extra = c >= 0xF0 ? 3 : c >= 0xE0 ? 2 : c >= 0xC0 ? 1 : 0;
	uint32_t cp = c & (0x3F >> extra);
	while (extra-- > 0 && i < s.size()) cp = (cp << 6) | (static_cast<unsigned char>(s[i++]) & 0x3F);
	return cp;
}

// the operators the code font draws as one sign (Fira Code: -> => != ...), longest first
constexpr std::string_view kSigns[] = { "<==>", "<=>", "===", "!==", "==>", "<==", "->", "=>", "<-", "!=", "<=", ">=", "|>", "::" };

size_t sign_at(std::string_view text, size_t i) {
	for (std::string_view sign : kSigns) {
		if (text.substr(i, sign.size()) == sign) return sign.size();
	}
	return 0;
}

// `code` and **strong** inside a line; the markers are dropped
template <class Fn>
void inline_runs(std::string_view line, Fn&& emit) {
	size_t i = 0, start = 0;
	auto flush = [&](size_t end) {
		if (end > start) emit(line.substr(start, end - start), 0);
	};
	while (i < line.size()) {
		if (line[i] == '`') {
			const size_t close = line.find('`', i + 1);
			if (close != std::string_view::npos && close > i + 1) {
				flush(i);
				emit(line.substr(i + 1, close - i - 1), 1);
				i = start = close + 1;
				continue;
			}
		} else if (line[i] == '*' && i + 1 < line.size() && line[i + 1] == '*') {
			// **strong**, ***strong italic*** (no italic face: strong)
			const bool triple = i + 2 < line.size() && line[i + 2] == '*';
			const std::string_view mark = triple ? "***" : "**";
			const size_t close = line.find(mark, i + mark.size());
			if (close != std::string_view::npos && close > i + mark.size()) {
				flush(i);
				emit(line.substr(i + mark.size(), close - i - mark.size()), 2);
				i = start = close + mark.size();
				continue;
			}
		} else if (line[i] == '~' && i + 1 < line.size() && line[i + 1] == '~') {
			// ~~struck~~: dim
			const size_t close = line.find("~~", i + 2);
			if (close != std::string_view::npos && close > i + 2) {
				flush(i);
				emit(line.substr(i + 2, close - i - 2), 3);
				i = start = close + 2;
				continue;
			}
		} else if ((line[i] == '*' || line[i] == '_') && i + 1 < line.size() && line[i + 1] != ' ' && line[i + 1] != line[i] &&
			(i == 0 || line[i - 1] == ' ' || line[i - 1] == '(')) {
			// *italic* / _italic_: no italic face; the markers go
			const size_t close = line.find(line[i], i + 1);
			if (close != std::string_view::npos && close > i + 1 && line[close - 1] != ' ' &&
				(close + 1 == line.size() || !std::isalnum(static_cast<unsigned char>(line[close + 1])))) {
				flush(i);
				emit(line.substr(i + 1, close - i - 1), 0);
				i = start = close + 1;
				continue;
			}
		} else if (line[i] == '[') {
			// [text](url): the text, as a link
			const size_t mid = line.find("](", i + 1);
			const size_t close = mid == std::string_view::npos ? mid : line.find(')', mid + 2);
			if (mid != std::string_view::npos && close != std::string_view::npos && mid > i + 1 &&
				line.substr(i + 1, mid - i - 1).find('[') == std::string_view::npos) {
				flush(i);
				emit(line.substr(i + 1, mid - i - 1), 4);
				i = start = close + 1;
				continue;
			}
		}
		++i;
	}
	flush(line.size());
}

std::string_view trim_left(std::string_view s) {
	while (!s.empty() && (s.front() == ' ' || s.front() == '\t')) s.remove_prefix(1);
	return s;
}

// what a step's card says: its label ("Locate summary line builders"), else its argument
const std::string& header_of(const Block& b) { return b.label.empty() ? b.tool_arg : b.label; }
// the raw argument (a command, a path) is shown expanded when the header says something else
bool raw_hidden(const Block& b) { return !b.label.empty() && !b.tool_arg.empty() && b.label != b.tool_arg; }

// the tool's name as a small tag at the right of its card ("Bash", "Read", "mark_for_review")
std::string short_tool_name(std::string_view name) {
	if (name.starts_with("mcp__")) return std::string(name.substr(name.rfind("__") + 2));
	return std::string(name);
}

const char* tool_glyph(Block::State state) {
	switch (state) {
	case Block::State::Running: return "●";
	case Block::State::Done: return "✓";
	case Block::State::Failed: return "✕";
	}
	return "●";
}

} // namespace

namespace {
std::vector<ChatView*>& chat_registry() {
	static std::vector<ChatView*> views;
	return views;
}
} // namespace

ChatView::ChatView(Rid ui_font, Rid code_font, float font_size)
	: ui_font_(ui_font != R_INVALID_ID ? ui_font : Rfont_get_default()),
	  code_font_(code_font != R_INVALID_ID ? code_font : Rfont_get_monospace()), font_size_(font_size) {
	widget_ = Rwidget_create(R_WIDGET_CUSTOM);
	chat_registry().push_back(this);
	Rwidget_set_focusable(widget_, R_TRUE);
	Rcustom_set_paint_callback(widget_, &ChatView::on_paint, this);
	Rwidget_set_event_callback(widget_, &ChatView::on_event, this);
	Rwidget_set_destroy_callback(widget_, &ChatView::on_destroy, this);
}

ChatView::~ChatView() {
	std::erase(chat_registry(), this);
	*alive_ = false; // link checks still running drop their result
	if (widget_ != R_INVALID_ID && Ris_initialized() && Rwidget_is_valid(widget_)) {
		Rcustom_set_paint_callback(widget_, nullptr, nullptr);
		if (fit_) Rcustom_set_measure_callback(widget_, nullptr, nullptr);
		Rwidget_set_event_callback(widget_, nullptr, nullptr);
		Rwidget_set_destroy_callback(widget_, nullptr, nullptr);
	}
}

void ChatView::fit_content() {
	fit_ = true;
	stick_bottom_ = false;
	if (widget_ != R_INVALID_ID) Rcustom_set_measure_callback(widget_, &ChatView::on_measure, this);
}

void ChatView::on_measure(Rid, float* width, float* height, void* user_data) {
	auto* self = static_cast<ChatView*>(user_data);
	// laid out at the width of the last paint (a first guess before it); a paint at another width measures again
	self->relayout(self->width_ > 0.0f ? self->width_ : 480.0f);
	self->fit_height_ = self->content_height();
	*width = 0.0f;
	*height = std::max(18.0f, self->fit_height_);
}

void ChatView::on_destroy(Rid, void* user_data) { static_cast<ChatView*>(user_data)->widget_ = R_INVALID_ID; }

void ChatView::set_conversation(Conversation* conversation) {
	conversation_ = conversation;
	layouts_.clear();
	offsets_.clear();
	structure_version_ = UINT64_MAX;
	selected_ = -1;
	stick_bottom_ = true;
	refresh();
}

void ChatView::replace_conversation(Conversation* conversation) {
	const bool bottom = stick_bottom_;
	const float from_bottom = content_height() - scroll_;
	// the same end, more before it: what was opened or selected moves down by what came before
	const size_t old_n = layouts_.size(), new_n = conversation ? conversation->size() : 0;
	if (new_n >= old_n) {
		const size_t shift = new_n - old_n;
		std::unordered_set<size_t> turns;
		for (size_t first : open_turns_) turns.insert(first + shift);
		open_turns_ = std::move(turns);
		if (anchor_ != caret_) {
			anchor_.block += shift;
			caret_.block += shift;
		}
	}
	set_conversation(conversation);
	if (!bottom) {
		stick_bottom_ = false;
		keep_from_bottom_ = std::max(0.0f, from_bottom);
	}
}

void ChatView::refresh() {
	if (widget_ != R_INVALID_ID) Rwidget_invalidate(widget_);
}

void ChatView::set_placeholder(std::string text) {
	placeholder_ = std::move(text);
	refresh();
}

void ChatView::scroll_to_bottom() {
	stick_bottom_ = true;
	refresh();
}

// ---------------------------------------------------------------------------
//  Measuring and wrapping
// ---------------------------------------------------------------------------

Rid ChatView::font_of(Style style) const {
	return style == Style::Code || style == Style::Mono || style == Style::Sign ? code_font_ : ui_font_;
}

float ChatView::size_of(Style style) const {
	switch (style) {
	case Style::Heading: return font_size_ + 3.0f;
	case Style::Code:
	case Style::Mono: return font_size_ - 1.0f;
	case Style::Dim: return font_size_ - 1.0f;
	default: return font_size_;
	}
}

// a line of text's own height in its font (ascent + descent): Segoe UI's is taller than San Francisco's
float ChatView::text_height(Style style) const {
	float w = 0.0f, h = 0.0f;
	Rfont_measure_text(font_of(style), size_of(style), "Ag", &w, &h);
	return h > 0.0f ? h : size_of(style) * 1.2f;
}

// 1.5 × the size, never less than the font's own line and a little air (at any scale, any font)
float ChatView::line_height(Style style) const {
	const float lh = std::max(std::ceil(size_of(style) * 1.5f), std::ceil(text_height(style)) + 2.0f);
	if (layout_check::enabled()) layout_check::text_fits("chat_view", font_of(style), size_of(style), lh);
	return lh;
}

float ChatView::advance(Rid font, float size, std::string_view text) const {
	const uint64_t key = (static_cast<uint64_t>(font) << 16) ^ static_cast<uint64_t>(size * 16.0f);
	Advances& table = advances_[key];
	auto measure = [&](uint32_t cp) {
		// the width of a glyph alone: "x?x" - "xx" (spaces measure as nothing by themselves)
		char buf[8] = { 'x' };
		size_t n = 1;
		if (cp < 0x80) buf[n++] = static_cast<char>(cp);
		else if (cp < 0x800) {
			buf[n++] = static_cast<char>(0xC0 | (cp >> 6));
			buf[n++] = static_cast<char>(0x80 | (cp & 0x3F));
		} else if (cp < 0x10000) {
			buf[n++] = static_cast<char>(0xE0 | (cp >> 12));
			buf[n++] = static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
			buf[n++] = static_cast<char>(0x80 | (cp & 0x3F));
		} else {
			buf[n++] = static_cast<char>(0xF0 | (cp >> 18));
			buf[n++] = static_cast<char>(0x80 | ((cp >> 12) & 0x3F));
			buf[n++] = static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
			buf[n++] = static_cast<char>(0x80 | (cp & 0x3F));
		}
		buf[n++] = 'x';
		buf[n] = 0;
		float with = 0.0f, without = 0.0f, h = 0.0f;
		Rfont_measure_text(font, size, buf, &with, &h);
		Rfont_measure_text(font, size, "xx", &without, &h);
		return std::max(0.0f, with - without);
	};
	float w = 0.0f;
	size_t i = 0;
	while (i < text.size()) {
		const uint32_t cp = decode(text, i);
		if (cp < 128) {
			float& a = table.ascii[cp];
			if (a <= 0.0f) a = cp < 32 ? 0.0001f : measure(cp);
			w += a;
		} else {
			auto it = table.other.find(cp);
			if (it == table.other.end()) it = table.other.emplace(cp, measure(cp)).first;
			w += it->second;
		}
	}
	return w;
}

// plain text in one style: words wrap at the width, a word longer than the line breaks anywhere
void ChatView::wrap_plain(std::string_view text, size_t base, Rid font, float size, float x0, float width, Style style, std::vector<Line>& out,
	float& y) const {
	const float lh = line_height(style);
	auto src_of = [&](const char* p) { return base == kNoSource ? kNoSource : base + static_cast<size_t>(p - text.data()); };
	size_t start = 0;
	while (start <= text.size()) {
		size_t end = text.find('\n', start);
		if (end == std::string_view::npos) end = text.size();
		std::string_view para = text.substr(start, end - start);
		Line line;
		line.y = y;
		line.h = lh;
		std::string current;
		size_t current_src = src_of(para.data());
		float x = 0.0f;
		size_t i = 0;
		auto append = [&](std::string_view piece) {
			if (current.empty()) current_src = src_of(piece.data());
			current.append(piece);
		};
		auto finish = [&] {
			line.runs.push_back({ std::move(current), style, x0, current_src });
			out.push_back(std::move(line));
			y += lh;
			line = Line{};
			line.y = y;
			line.h = lh;
			current.clear();
			current_src = src_of(para.data() + std::min(i, para.size()));
			x = 0.0f;
		};
		while (i < para.size()) {
			size_t j = i;
			while (j < para.size() && para[j] != ' ') ++j;
			while (j < para.size() && para[j] == ' ') ++j;
			std::string_view word = para.substr(i, j - i);
			const float w = advance(font, size, word);
			if (x + w > width && x > 0.0f) finish();
			if (w > width) {
				// break inside the word, after a '/' '-' '_' '.' where it can
				const Measure measure = [&](std::string_view piece) { return advance(font, size, piece); };
				std::string_view rest = word;
				while (!rest.empty()) {
					const size_t n = fit_prefix(rest, width - x, measure, x <= 0.0f);
					if (n == 0) {
						finish();
						continue;
					}
					append(rest.substr(0, n));
					x += measure(rest.substr(0, n));
					rest.remove_prefix(n);
					if (!rest.empty()) finish();
				}
			} else {
				append(word);
				x += w;
			}
			i = j;
		}
		finish();
		if (end == text.size()) break;
		start = end + 1;
	}
}

void ChatView::wrap_markdown(std::string_view text, float x0, float width, Style base, std::vector<Line>& out, float& y) const {
	bool in_code = false;
	size_t start = 0;
	bool previous_blank = true;
	while (start <= text.size()) {
		size_t end = text.find('\n', start);
		if (end == std::string_view::npos) end = text.size();
		std::string_view raw = text.substr(start, end - start);
		const bool last = end == text.size();
		start = end + 1;
		const std::string_view trimmed = trim_left(raw);
		if (trimmed.starts_with("```")) {
			in_code = !in_code;
			y += 4.0f;
			if (last) break;
			continue;
		}
		// a table: a row of cells and, under it, the separator
		if (!in_code && raw.find('|') != std::string_view::npos && start <= text.size()) {
			size_t next_end = text.find('\n', start);
			if (next_end == std::string_view::npos) next_end = text.size();
			const std::string_view next = start < text.size() ? text.substr(start, next_end - start) : std::string_view();
			if (md::table_start(raw, next)) {
				std::vector<std::string_view> rows = { raw, next };
				size_t at = next_end + 1;
				bool ended = next_end >= text.size();
				while (!ended && at <= text.size()) {
					size_t e = text.find('\n', at);
					if (e == std::string_view::npos) e = text.size();
					const std::string_view row = text.substr(at, e - at);
					if (trim_left(row).empty() || row.find('|') == std::string_view::npos) break;
					rows.push_back(row);
					at = e + 1;
					if (e >= text.size()) ended = true;
				}
				wrap_table(text, rows, x0, width, base, out, y);
				previous_blank = false;
				if (ended || at > text.size()) break;
				start = at;
				continue;
			}
		}
		// --- a horizontal rule
		if (!in_code && md::horizontal_rule(raw) && !trim_left(raw).starts_with("- ")) {
			Line rule;
			rule.y = y + 4.0f;
			rule.h = 9.0f;
			rule.rule = true;
			out.push_back(std::move(rule));
			y += 17.0f;
			previous_blank = true;
			if (last) break;
			continue;
		}
		if (in_code || (trimmed.starts_with("|") && trimmed.size() > 1)) {
			std::vector<Line> code;
			wrap_plain(raw, static_cast<size_t>(raw.data() - text.data()), code_font_, size_of(Style::Code), x0 + 10.0f, width - 20.0f,
				in_code ? Style::Code : Style::Mono, code, y);
			for (Line& l : code) {
				l.code = in_code;
				for (Run& r : l.runs) r.style = Style::Mono;
				out.push_back(std::move(l));
			}
			previous_blank = false;
			if (last) break;
			continue;
		}
		if (trimmed.empty()) {
			if (!previous_blank) y += 7.0f;
			previous_blank = true;
			if (last) break;
			continue;
		}
		previous_blank = false;

		// block kind: heading, bullet, numbered, quote, paragraph
		Style style = base;
		float indent = 0.0f;
		std::string prefix;
		std::string_view body = trimmed;
		bool quote = false;
		if (body.starts_with("#")) {
			size_t n = 0;
			while (n < body.size() && body[n] == '#') ++n;
			if (n < body.size() && body[n] == ' ') {
				body.remove_prefix(n + 1);
				style = Style::Heading;
				y += 4.0f;
			}
		} else if (body.starts_with("- ") || body.starts_with("* ") || body.starts_with("+ ")) {
			body.remove_prefix(2);
			prefix = "•";
			indent = 16.0f + static_cast<float>(raw.size() - trimmed.size()) * 4.0f;
			// - [ ] / - [x]: a task
			std::string_view rest;
			if (const int task = md::task_item(body, rest); task != 0) {
				body = rest;
				prefix = task == 2 ? "\xE2\x9C\x93" : "\xE2\x97\x8B"; // ✓ ○
				if (task == 2) style = Style::Dim;
			}
		} else if (body.size() > 2 && std::isdigit(static_cast<unsigned char>(body[0]))) {
			size_t n = 0;
			while (n < body.size() && std::isdigit(static_cast<unsigned char>(body[n]))) ++n;
			if (n + 1 < body.size() && (body[n] == '.' || body[n] == ')') && body[n + 1] == ' ') {
				prefix = std::string(body.substr(0, n + 1));
				body.remove_prefix(n + 2);
				indent = 22.0f + static_cast<float>(raw.size() - trimmed.size()) * 4.0f;
			}
		} else if (body.starts_with(">")) {
			body.remove_prefix(1);
			body = trim_left(body);
			quote = true;
			style = Style::Dim;
			indent = 12.0f;
		}

		// words with their style, wrapped over the width
		struct Word {
			std::string text;
			Style style;
			float w;
			size_t src;
		};
		std::vector<Word> words;
		inline_runs(body, [&](std::string_view part, int kind) {
			const Style s = kind == 1 ? Style::Code : kind == 2 ? Style::Strong : kind == 3 ? Style::Dim : kind == 4 ? Style::Accent : style;
			// plain prose: operators are pieces of their own in the code font (its ligatures)
			const bool signs = s == Style::Normal && code_font_ != ui_font_;
			auto push = [&](size_t from, size_t to, Style piece_style) {
				std::string w(part.substr(from, to - from));
				const float width_of = advance(font_of(piece_style), size_of(piece_style), w);
				words.push_back({ std::move(w), piece_style, width_of, static_cast<size_t>(part.data() + from - text.data()) });
			};
			size_t i = 0;
			while (i < part.size()) {
				size_t j = i;
				size_t sign = 0;
				while (j < part.size() && part[j] != ' ' && !(signs && (sign = sign_at(part, j)) > 0)) ++j;
				if (sign > 0) {
					if (j > i) push(i, j, s);
					// the spaces after it keep the prose font (a monospace space is wider)
					size_t k = j + sign;
					push(j, k, Style::Sign);
					while (k < part.size() && part[k] == ' ') ++k;
					if (k > j + sign) push(j + sign, k, s);
					i = k;
					continue;
				}
				while (j < part.size() && part[j] == ' ') ++j;
				push(i, j, s);
				i = j;
			}
		});
		const float lh = line_height(style);
		Line line;
		line.y = y;
		line.h = lh;
		line.quote = quote;
		if (!prefix.empty()) line.runs.push_back({ prefix, Style::Dim, x0 + indent - 14.0f });
		float x = 0.0f;
		const float avail = std::max(40.0f, width - indent);
		auto new_line = [&] {
			out.push_back(std::move(line));
			y += lh;
			line = Line{};
			line.y = y;
			line.h = lh;
			line.quote = quote;
			x = 0.0f;
		};
		// one run per style while the source is contiguous (a dropped ` or ** starts a new one)
		auto put = [&](std::string text_piece, Style s, size_t src, float w) {
			Run* last_run = line.runs.empty() ? nullptr : &line.runs.back();
			if (last_run && last_run->style == s && last_run->x >= x0 + indent && last_run->src != kNoSource && src != kNoSource &&
				last_run->src + last_run->text.size() == src) {
				last_run->text += text_piece;
			} else {
				line.runs.push_back({ std::move(text_piece), s, x0 + indent + x, src });
			}
			x += w;
		};
		for (Word& w : words) {
			if (x + w.w > avail && x > 0.0f) new_line();
			if (w.w <= avail) {
				put(std::move(w.text), w.style, w.src, w.w);
				continue;
			}
			// a word wider than the line (a long path, a URL): broken after a '/' '-' '_' '.' where it can
			const Rid f = font_of(w.style);
			const float fs = size_of(w.style);
			const Measure measure = [&](std::string_view piece) { return advance(f, fs, piece); };
			std::string_view rest = w.text;
			size_t offset = 0;
			while (!rest.empty()) {
				const size_t n = fit_prefix(rest, avail - x, measure, x <= 0.0f);
				if (n == 0) {
					new_line();
					continue;
				}
				const std::string_view piece = rest.substr(0, n);
				put(std::string(piece), w.style, w.src == kNoSource ? kNoSource : w.src + offset, measure(piece));
				rest.remove_prefix(n);
				offset += n;
				if (!rest.empty()) new_line();
			}
		}
		new_line();
		if (style == Style::Heading) y += 2.0f;
		if (last) break;
	}
}

// A GitHub-flavored table: the header in strong, the columns as wide as their content allows,
// shrunk in proportion to the room, each cell wrapped inside its column and aligned as the
// separator says. The painter draws the grid, the header band and the zebra rows.
void ChatView::wrap_table(std::string_view text, const std::vector<std::string_view>& rows, float x0, float width, Style base,
	std::vector<Line>& out, float& y) const {
	std::vector<md::Align> aligns;
	md::table_separator(rows[1], aligns);
	struct CellLayout {
		std::vector<std::vector<Run>> lines; // runs at x relative to the cell
		std::vector<float> widths;           // each line's width (alignment)
	};
	struct Word {
		std::string text;
		Style style;
		float w;
		size_t src;
	};
	// every row's cells (the separator is not one)
	std::vector<std::vector<md::Cell>> cells;
	std::vector<size_t> row_src;
	for (size_t r = 0; r < rows.size(); ++r) {
		if (r == 1) continue;
		cells.push_back(md::table_row(rows[r]));
		row_src.push_back(static_cast<size_t>(rows[r].data() - text.data()));
	}
	size_t columns = aligns.size();
	for (const auto& row : cells) columns = std::max(columns, row.size());
	if (columns == 0) return;
	aligns.resize(columns, md::Align::Left);
	auto words_of = [&](const md::Cell& cell, size_t base_src, Style style) {
		std::vector<Word> words;
		const std::string& t = cell.text;
		inline_runs(std::string_view(t), [&](std::string_view part, int kind) {
			const Style st = kind == 1 ? Style::Code : kind == 2 ? Style::Strong : kind == 3 ? Style::Dim : kind == 4 ? Style::Accent : style;
			size_t i = 0;
			while (i < part.size()) {
				size_t j = i;
				while (j < part.size() && part[j] != ' ') ++j;
				while (j < part.size() && part[j] == ' ') ++j;
				std::string w(part.substr(i, j - i));
				const float ww = advance(font_of(st), size_of(st), w);
				words.push_back({ std::move(w), st, ww, base_src + cell.offset + static_cast<size_t>(part.data() + i - t.data()) });
				i = j;
			}
		});
		return words;
	};
	// the natural width (one line) and the narrowest (its longest word) of each column
	constexpr float kPad = 8.0f, kMinCol = 36.0f, kMaxWord = 160.0f;
	std::vector<float> natural(columns, kMinCol), narrow(columns, kMinCol);
	for (size_t r = 0; r < cells.size(); ++r) {
		for (size_t c = 0; c < cells[r].size(); ++c) {
			float line = 0.0f, longest = 0.0f;
			for (const Word& w : words_of(cells[r][c], row_src[r], r == 0 ? Style::Strong : base)) {
				line += w.w;
				longest = std::max(longest, std::min(w.w, kMaxWord));
			}
			natural[c] = std::max(natural[c], line + 2.0f * kPad);
			narrow[c] = std::max(narrow[c], longest + 2.0f * kPad);
		}
	}
	const float room = std::max(80.0f, width - 2.0f);
	std::vector<float> col = natural;
	float total = 0.0f, total_narrow = 0.0f;
	for (size_t c = 0; c < columns; ++c) {
		total += natural[c];
		total_narrow += narrow[c];
	}
	if (total > room) {
		if (total_narrow >= room) {
			// not even the longest words fit: each column in proportion to them (words break)
			for (size_t c = 0; c < columns; ++c) col[c] = std::max(kMinCol, narrow[c] * room / total_narrow);
		} else {
			// the room above the narrowest widths, shared in proportion to what each column wants more
			const float extra = room - total_narrow, want = total - total_narrow;
			for (size_t c = 0; c < columns; ++c) col[c] = narrow[c] + (natural[c] - narrow[c]) * extra / want;
		}
	}
	// too narrow for the columns' longest words: each row as a record ("Header: value" lines)
	const bool records = total_narrow > room && columns > 2;
	auto edges = std::make_shared<std::vector<float>>();
	float x = x0;
	edges->push_back(x);
	for (size_t c = 0; c < columns; ++c) {
		x += col[c];
		edges->push_back(x);
	}
	// a cell wrapped inside its column
	auto wrap_cell = [&](const md::Cell& cell, size_t base_src, Style style, float avail) {
		CellLayout cl;
		cl.lines.emplace_back();
		cl.widths.push_back(0.0f);
		float cx = 0.0f;
		auto put = [&](std::string piece, Style st, size_t src, float w) {
			cl.lines.back().push_back({ std::move(piece), st, cx, src });
			cx += w;
			cl.widths.back() = cx;
		};
		auto next = [&] {
			cl.lines.emplace_back();
			cl.widths.push_back(0.0f);
			cx = 0.0f;
		};
		for (Word& w : words_of(cell, base_src, style)) {
			if (cx + w.w > avail && cx > 0.0f) next();
			if (w.w <= avail) {
				put(std::move(w.text), w.style, w.src, w.w);
				continue;
			}
			const Rid f = font_of(w.style);
			const float fs = size_of(w.style);
			const Measure measure = [&](std::string_view piece) { return advance(f, fs, piece); };
			std::string_view rest = w.text;
			size_t offset = 0;
			while (!rest.empty()) {
				const size_t n = fit_prefix(rest, avail - cx, measure, cx <= 0.0f);
				if (n == 0) {
					next();
					continue;
				}
				put(std::string(rest.substr(0, n)), w.style, w.src + offset, measure(rest.substr(0, n)));
				rest.remove_prefix(n);
				offset += n;
				if (!rest.empty()) next();
			}
		}
		return cl;
	};
	y += 4.0f;
	if (records) {
		auto box = std::make_shared<std::vector<float>>(std::vector<float>{ x0, x0 + room });
		const std::vector<md::Cell>& head = cells[0];
		for (size_t r = 1; r < cells.size(); ++r) {
			std::vector<Line> lines;
			for (size_t c = 0; c < cells[r].size(); ++c) {
				// the first cell names the record; the others under the header of their column
				const bool title = c == 0;
				const std::string label = title || c >= head.size() ? std::string() : head[c].text + ": ";
				const float label_w = label.empty() ? 0.0f : advance(font_of(Style::Strong), size_of(Style::Strong), label);
				const CellLayout cl = wrap_cell(cells[r][c], row_src[r], title ? Style::Strong : base, room - 2.0f * kPad - label_w);
				for (size_t li = 0; li < cl.lines.size(); ++li) {
					Line line;
					line.h = line_height(base);
					if (li == 0 && !label.empty()) line.runs.push_back({ label, Style::Dim, x0 + kPad, kNoSource });
					for (const Run& run : cl.lines[li]) {
						Run moved = run;
						moved.x += x0 + kPad + label_w;
						line.runs.push_back(std::move(moved));
					}
					lines.push_back(std::move(line));
				}
			}
			for (size_t li = 0; li < lines.size(); ++li) {
				Line& line = lines[li];
				line.y = y;
				line.table_cols = box;
				line.table_row = static_cast<int>(r);
				line.row_first = li == 0;
				line.row_last = li + 1 == lines.size();
				y += line.h;
				out.push_back(std::move(line));
			}
		}
		y += 6.0f;
		return;
	}
	for (size_t r = 0; r < cells.size(); ++r) {
		const Style style = r == 0 ? Style::Strong : base;
		const float lh = line_height(style);
		std::vector<CellLayout> laid(columns);
		size_t height = 1;
		for (size_t c = 0; c < columns; ++c) {
			if (c < cells[r].size()) laid[c] = wrap_cell(cells[r][c], row_src[r], style, col[c] - 2.0f * kPad);
			else laid[c].lines.emplace_back(), laid[c].widths.push_back(0.0f);
			height = std::max(height, laid[c].lines.size());
		}
		for (size_t li = 0; li < height; ++li) {
			Line line;
			line.y = y;
			line.h = lh;
			line.table_cols = edges;
			line.table_row = static_cast<int>(r);
			line.row_first = li == 0;
			line.row_last = li + 1 == height;
			for (size_t c = 0; c < columns; ++c) {
				if (li >= laid[c].lines.size()) continue;
				const float inner = col[c] - 2.0f * kPad;
				const float used = laid[c].widths[li];
				const float shift = aligns[c] == md::Align::Right ? inner - used : aligns[c] == md::Align::Center ? (inner - used) * 0.5f : 0.0f;
				for (Run& run : laid[c].lines[li]) {
					run.x += (*edges)[c] + kPad + std::max(0.0f, shift);
					line.runs.push_back(std::move(run));
				}
			}
			out.push_back(std::move(line));
			y += out.back().h;
		}
	}
	y += 6.0f;
}

float ChatView::tool_arg_room(const Block& b, float inner) const {
	const std::string name = b.tool_name.empty() ? std::string("Tool") : b.tool_name;
	return inner - 2.0f * kCardPad - 16.0f - 18.0f - advance(ui_font_, size_of(Style::Dim), short_tool_name(name)) - 16.0f;
}

struct ChatView::CardPaint {
	RPainter* painter;
	Rgba text, dim, tint;
};

// A pipeline at a glance: its state and buttons, its stages as chips, what runs now and the
// downstream pipelines (live), the failed job with its first errors.
float ChatView::paint_card(const ci::Card& c, float x, float y, float w, bool live, const CardPaint* p) {
	using ci::Status;
	const float pad = 8.0f;
	const float fs = size_of(Style::Dim);
	const float lh = line_height(Style::Dim) + 3.0f;
	const float head_h = line_height(Style::Normal) + 2.0f;
	const float inner = std::max(40.0f, w - 2.0f * pad);
	const bool failed = c.g.status == Status::Failed;
	const double now = std::chrono::duration<double>(std::chrono::system_clock::now().time_since_epoch()).count();
	const Measure small = [&](std::string_view piece) { return advance(ui_font_, fs, piece); };
	const Measure big = [&](std::string_view piece) { return advance(ui_font_, font_size_, piece); };
	const Measure mono = [&](std::string_view piece) { return advance(code_font_, size_of(Style::Mono), piece); };
	// the frame first (its height measured)
	if (p) {
		const float h = paint_card(c, 0.0f, 0.0f, w, live, nullptr);
		const Rgba edge = failed ? kRed : c.g.status == Status::Success ? kGreen : p->tint;
		// the card's surface: a recess on dark themes, white on light ones; tinted by its state
		if (g_dark) Rdraw_rect(p->painter, x, y, w, h, 10.0f, 0.0f, 0.0f, 0.0f, 0.22f);
		else Rdraw_rect(p->painter, x, y, w, h, 10.0f, 1.0f, 1.0f, 1.0f, 1.0f);
		Rdraw_rect(p->painter, x, y, w, h, 10.0f, edge.r, edge.g, edge.b, failed ? (g_dark ? 0.10f : 0.06f) : (g_dark ? 0.05f : 0.03f));
		Rdraw_rect_outline(p->painter, x, y, w, h, 10.0f, 1.0f, edge.r, edge.g, edge.b, failed ? 0.55f : 0.30f);
		Rdraw_rect(p->painter, x + 1.0f, y + 6.0f, 3.0f, h - 12.0f, 1.5f, edge.r, edge.g, edge.b, 0.85f);
	}
	auto color = [&](Status s) -> Rgba {
		if (!p) return {};
		switch (s) {
		case Status::Success: return kGreen;
		case Status::Failed: return kRed;
		case Status::Running: return kCyan;
		case Status::Manual:
		case Status::Scheduled: return kAmber;
		case Status::Canceled:
		case Status::Skipped: return fade(p->dim, 0.55f);
		default: return p->dim;
		}
	};
	auto text_at = [&](Rid font, float size, float tx, float ty, const std::string& s, Rgba col) {
		if (p && !s.empty()) Rdraw_text(p->painter, font, size, tx, ty, s.c_str(), col.r, col.g, col.b, col.a);
	};
	const float left = x + pad + 4.0f;
	float cy = y + pad;
	// the title: "◐ #123 · feat/x · mono · gitlab.acme.io"
	const std::string glyph = c.waiting ? "\xE2\x97\x8B" : ci::glyph(c.g.status);
	const float gw = advance(ui_font_, font_size_, glyph + " ");
	text_at(ui_font_, font_size_, left, cy, glyph, c.waiting ? (p ? p->dim : Rgba{}) : color(c.g.status));
	// at its top right: ⋯ (stop watching, mute the repository) and ✕ (dismiss the card)
	const float corner_w = 44.0f;
	text_at(ui_font_, font_size_, left + gw, cy, ellipsize_end(c.title(), inner - gw - 4.0f - corner_w, big), p ? fade(p->text, 0.95f) : Rgba{});
	if (p && conversation_ && !conversation_->blocks().empty()) {
		const char* const kCorner[] = { "\xE2\x8B\xAF", "\xE2\x9C\x95" }; // ⋯ ✕
		const char* const kWhat[] = { "menu", "dismiss" };
		for (int k = 0; k < 2; ++k) {
			const float bx = x + w - pad - 20.0f * static_cast<float>(2 - k) - 2.0f * static_cast<float>(1 - k);
			text_at(ui_font_, fs, bx + 5.0f, cy + 1.0f, kCorner[k], p->dim);
			card_actions_.push_back({ c.key, kWhat[k] });
			hits_.push_back({ bx, cy - 1.0f, 20.0f, head_h, conversation_->size() - 1, Action::Pipeline, static_cast<int>(card_actions_.size() - 1) });
		}
	}
	cy += head_h;
	// its state, and the buttons on its right
	{
		std::vector<std::pair<std::string, std::string>> buttons;
		if (c.g.id) buttons.push_back({ "Open", "open" });
		if (c.g.id && !c.g.log_path.empty()) buttons.push_back({ "Log", "log" });
		if (failed) buttons.push_back({ "To bot", "send" });
		float bx = x + w - pad;
		for (auto it = buttons.rbegin(); it != buttons.rend(); ++it) {
			const float bw = advance(ui_font_, fs, it->first) + 14.0f;
			bx -= bw;
			if (p) {
				const Rgba bc = it->second == "send" ? kRed : p->tint;
				Rdraw_rect(p->painter, bx, cy - 1.0f, bw, lh, 6.0f, bc.r, bc.g, bc.b, 0.16f);
				Rdraw_rect_outline(p->painter, bx, cy - 1.0f, bw, lh, 6.0f, 1.0f, bc.r, bc.g, bc.b, 0.40f);
				text_at(ui_font_, fs, bx + 7.0f, cy + 0.5f, it->first, bc);
				if (conversation_ && !conversation_->blocks().empty()) {
					card_actions_.push_back({ c.key, it->second });
					hits_.push_back({ bx, cy - 1.0f, bw, lh, conversation_->size() - 1, Action::Pipeline, static_cast<int>(card_actions_.size() - 1) });
				}
			}
			bx -= 6.0f;
		}
		std::string state = c.state(now);
		text_at(ui_font_, fs, left, cy + 0.5f, ellipsize_end(state, std::max(20.0f, bx - left - 4.0f), small), c.waiting ? (p ? p->dim : Rgba{}) : color(c.g.status));
		cy += lh + 3.0f;
	}
	// the stages: chips, wrapped
	if (!c.g.stages.empty()) {
		float cx = left;
		const float chip_h = lh;
		for (const ci::Glance::Item& st : c.g.stages) {
			const std::string label = std::string(ci::glyph(st.status)) + " " + st.name;
			const float cw = std::min(inner - 4.0f, advance(ui_font_, fs, label) + 12.0f);
			if (cx > left && cx + cw > x + w - pad) {
				cx = left;
				cy += chip_h + 4.0f;
			}
			if (p) {
				const Rgba sc = color(st.status);
				Rdraw_rect(p->painter, cx, cy, cw, chip_h, 6.0f, sc.r, sc.g, sc.b, st.status == Status::Skipped || st.status == Status::Created ? 0.06f : 0.14f);
				text_at(ui_font_, fs, cx + 6.0f, cy + 1.0f, ellipsize_end(label, cw - 10.0f, small), sc);
			}
			cx += cw + 4.0f;
		}
		cy += chip_h + 5.0f;
	}
	// what runs now (live only)
	if (live && !c.g.running.empty()) {
		std::string line;
		for (const ci::Glance::Item& j : c.g.running) {
			if (!line.empty()) line += "   ";
			line += "\xE2\x97\x90 " + j.name;
			const double d = j.started > 0.0 && now > j.started ? now - j.started : j.duration;
			if (const std::string t = ci::duration_text(d); !t.empty()) line += " " + t;
		}
		if (c.g.more_running) line += std::format("   +{} more", c.g.more_running);
		text_at(ui_font_, fs, left, cy, ellipsize_end(line, inner - 4.0f, small), kCyan);
		cy += lh;
	}
	// the downstream pipelines: one line each (live; the history keeps the failed ones)
	for (const ci::Glance::Item& d : c.g.downstream) {
		if (!live && d.status != Status::Failed) continue;
		const std::string count = d.total ? std::format("{}/{} jobs", d.done, d.total) : std::string();
		const float count_w = count.empty() ? 0.0f : advance(ui_font_, fs, count) + 8.0f;
		text_at(ui_font_, fs, left, cy, "\xE2\x86\xB3", p ? p->dim : Rgba{});
		text_at(ui_font_, fs, left + 14.0f, cy, ci::glyph(d.status), color(d.status));
		text_at(ui_font_, fs, left + 30.0f, cy, ellipsize_end(d.name, inner - 34.0f - count_w, small), p ? fade(p->text, 0.85f) : Rgba{});
		text_at(ui_font_, fs, x + w - pad - count_w + 8.0f, cy, count, p ? p->dim : Rgba{});
		cy += lh;
	}
	// what failed, and the first errors of its log
	if (failed && !c.g.failed.empty()) {
		std::string names;
		for (const ci::Glance::Item& f : c.g.failed) {
			if (names.size() > 200) break;
			names += (names.empty() ? "" : ", ") + f.name;
		}
		text_at(ui_font_, fs, left, cy, ellipsize_end("\xE2\x9C\x95 " + names, inner - 4.0f, small), kRed);
		cy += lh;
		for (const std::string& e : c.errors) {
			text_at(code_font_, size_of(Style::Mono), left + 12.0f, cy, ellipsize_end(e, inner - 16.0f, mono), p ? fade(p->text, 0.80f) : Rgba{});
			cy += line_height(Style::Mono) + 2.0f;
		}
	}
	return cy - y + pad - 2.0f;
}

float ChatView::column_x() const { return speaker ? kPadX + kAvatarGutter : kPadX; }

void ChatView::layout_block(size_t index, float width) {
	const Block& b = conversation_->blocks()[index];
	Layout& l = layouts_[index];
	l.revision = b.revision;
	l.width = width;
	l.collapsed = b.collapsed;
	l.lines.clear();
	l.choices.clear();
	l.avatar = false;
	l.bubble_y = 0.0f;
	l.box_x = l.box_w = 0.0f;
	const float inner = std::max(80.0f, width - 2.0f * kPadX);
	// the speaker's column: its messages, steps and questions start right of its mascot
	// inside a live bubble (a delegated teammate's prompt): in from its edges
	l.indent = indent_of(index);
	const float col = column_x() + l.indent;
	const float colw = std::max(80.0f, width - kPadX - col - l.indent);
	// a message bubble: at most three quarters of the pane (never narrower than a short paragraph)
	const float bmax = std::min(colw, std::max(320.0f, inner * 0.75f));
	const int64_t now = static_cast<int64_t>(std::time(nullptr));
	float y = 0.0f;
	// a header over a message: "Maestro  15:27" (left) or "You  15:27" (right)
	auto header = [&](const std::string& name, Style name_style, bool right) {
		Line head;
		head.y = y;
		head.h = line_height(Style::Dim) + 2.0f;
		const std::string time = chat_time(b.when, now);
		const float nw = advance(font_of(name_style), size_of(name_style), name);
		const float tw = time.empty() ? 0.0f : advance(ui_font_, size_of(Style::Dim), "  " + time);
		const float x0 = right ? width - kPadX - nw - tw : col;
		head.runs.push_back({ name, name_style, x0, kNoSource });
		if (!time.empty()) head.runs.push_back({ "  " + time, Style::Dim, x0 + nw, kNoSource });
		l.lines.push_back(std::move(head));
		y += line_height(Style::Dim) + 6.0f;
	};
	// lines wrapped inside a bubble that starts at x: the bubble as wide as its widest line
	auto bubble = [&](float x, float max_w, auto&& wrap) {
		l.bubble_y = y;
		std::vector<Line> lines;
		float yy = y + kCardPad;
		wrap(x + kCardPad, max_w - 2.0f * kCardPad, lines, yy);
		float widest = 0.0f;
		bool code = false;
		for (const Line& line : lines) {
			code = code || line.code;
			for (const Run& r : line.runs) widest = std::max(widest, r.x - x - kCardPad + advance(font_of(r.style), size_of(r.style), r.text));
			if (line.table_cols && !line.table_cols->empty()) widest = std::max(widest, line.table_cols->back() - x - kCardPad);
			if (line.rule) widest = max_w; // a rule spans the bubble
		}
		l.box_x = x;
		l.box_w = code ? max_w : std::min(max_w, widest + 2.0f * kCardPad + 2.0f);
		for (Line& line : lines) l.lines.push_back(std::move(line));
		y = yy + kCardPad;
	};
	switch (b.kind) {
	case Block::Kind::User: {
		const float max_w = std::min(inner * 0.75f, 720.0f);
		header("You", Style::Strong, true);
		l.thumbs_h = b.images.empty() ? 0.0f : kThumbH + 8.0f;
		y += l.thumbs_h;
		if (b.text.empty()) {
			l.bubble_y = y;
			l.box_x = width - kPadX;
			y -= l.thumbs_h > 0.0f ? 8.0f : 0.0f;
			break;
		}
		bubble(0.0f, max_w, [&](float x, float w, std::vector<Line>& out, float& yy) { wrap_markdown(b.text, x, w, Style::Normal, out, yy); });
		// right aligned: moved to the right edge
		const float shift = width - kPadX - l.box_w;
		l.box_x += shift;
		for (Line& line : l.lines) {
			if (line.y < l.bubble_y) continue; // the header is placed already
			for (Run& r : line.runs) r.x += shift;
		}
		break;
	}
	case Block::Kind::Text: {
		if (document) {
			// Markdown across the pane, a little space between the blocks
			// (fit to its text in a card: no margins of its own)
			y = fit_ ? 0.0f : 4.0f;
			wrap_markdown(b.text, fit_ ? 0.0f : kPadX, fit_ ? std::max(80.0f, width - 6.0f) : inner, Style::Normal, l.lines, y);
			y += fit_ ? 2.0f : 10.0f;
			break;
		}
		// messenger style: the speaker's mascot, its name and the time over the turn's first answer;
		// its further messages stack under it
		// a teammate's report speaks as that teammate; the session's speaker otherwise
		l.own_who = !b.agent.empty() && agent_speaker;
		if (l.own_who) l.who = agent_speaker(b.agent, b.agent_task);
		const Speaker& who = l.own_who ? l.who : who_;
		const bool has_who = l.own_who || speaker;
		bool first = true;
		for (size_t k = index; k-- > 0;) {
			const Block& before = conversation_->blocks()[k];
			if (before.kind == Block::Kind::User || before.kind == Block::Kind::Result) break; // a new turn: its own header
			if (before.kind == Block::Kind::Text) {
				first = before.agent != b.agent; // another speaker before it: a header of its own
				break;
			}
		}
		if (first) {
			l.avatar = has_who && who.texture != R_INVALID_ID;
			header(has_who ? who.name : std::string("Agent"), Style::Name, false);
			if (has_who && !who.via.empty() && !l.lines.empty()) {
				Line& head = l.lines.back();
				const Run& last = head.runs.back();
				head.runs.push_back({ "  \xC2\xB7 " + who.via, Style::Dim, last.x + advance(font_of(last.style), size_of(last.style), last.text), kNoSource });
			}
			// a teammate's report: the status it ends with, as a colored word in its header
			if (l.own_who && report_status && !l.lines.empty()) {
				const auto [kind, word] = report_status(b.raw_report.empty() ? b.text : b.raw_report);
				if (kind > 0 && !word.empty()) {
					Line& head = l.lines.back();
					const Run& last = head.runs.back();
					const Style st = kind == 1 ? Style::StatusOk : kind == 2 ? Style::StatusWarn : Style::Error;
					head.runs.push_back({ "  \xE2\x97\x8F " + word, st, last.x + advance(font_of(last.style), size_of(last.style), last.text), kNoSource });
				}
			}
		}
		// a bot's report: its answer, its details open under "▾ details"
		const std::string& shown = !b.collapsed && !b.expanded.empty() ? b.expanded : b.text;
		const std::string_view text = shown.empty() ? std::string_view("\xE2\x80\xA6") : std::string_view(shown);
		bubble(col, bmax, [&](float x, float w, std::vector<Line>& out, float& yy) { wrap_markdown(text, x, w, Style::Normal, out, yy); });
		if (b.text.empty()) {
			for (Line& line : l.lines) {
				for (Run& r : line.runs) r.src = kNoSource;
			}
		}
		break;
	}
	case Block::Kind::Thinking:
		y = 22.0f;
		if (!b.collapsed) wrap_plain(b.text, 0, ui_font_, size_of(Style::Dim), col + 14.0f, colw - 14.0f, Style::Dim, l.lines, y);
		break;
	case Block::Kind::Tool:
		l.box_x = col;
		l.box_w = colw;
		y = kToolHeader;
		// expanded: the whole argument (a long command, a deep path), wrapped, above the result
		if (!b.collapsed && !b.tool_arg.empty() && (raw_hidden(b) || advance(ui_font_, font_size_, header_of(b)) > tool_arg_room(b, colw))) {
			y += 4.0f;
			wrap_plain(b.tool_arg, kNoSource, code_font_, size_of(Style::Mono), col + kCardPad, colw - 2.0f * kCardPad, Style::Mono, l.lines, y);
			y += 2.0f;
		}
		if (!b.collapsed && !b.result.empty()) {
			y += 4.0f;
			wrap_plain(b.result, 0, code_font_, size_of(Style::Mono), col + kCardPad, colw - 2.0f * kCardPad, Style::Mono, l.lines, y);
			y += 8.0f;
		}
		break;
	case Block::Kind::Skill: {
		// a compact card in the speaker's column (a subagent's: in its own color): "🧩 Using skill
		// name [scope]", its description, its arguments; the body only when opened (find opens it)
		l.own_who = !b.agent.empty() && agent_speaker != nullptr;
		if (l.own_who) l.who = agent_speaker(b.agent, b.agent_task);
		const SkillCard card = skill_card ? skill_card(b) : SkillCard{ skill_scope(b.tool_arg, b.skill_dir, {}, {}).label(), std::string() };
		l.skill_scope = card.scope;
		l.skill_desc = card.description;
		l.box_x = col;
		l.box_w = std::min(colw, std::max(std::min(bmax, 600.0f), std::min(colw, 380.0f)));
		y = kCardPad + line_height(Style::Normal);
		if (!l.skill_desc.empty() || (b.state == Block::State::Failed && !b.result.empty())) y += line_height(Style::Dim);
		if (!b.skill_args.empty()) y += line_height(Style::Mono);
		y += kCardPad - 2.0f;
		l.head_h = y;
		if (!b.collapsed && !b.text.empty()) {
			y += 8.0f;
			wrap_markdown(b.text, col + kCardPad + 4.0f, l.box_w - 2.0f * kCardPad - 4.0f, Style::Normal, l.lines, y);
			y += kCardPad;
		}
		break;
	}
	case Block::Kind::Approval: {
		// a bubble of the speaker: what it asks, the answers as buttons in it
		const float w = std::min(colw, std::max(bmax, 440.0f));
		l.box_x = col;
		l.box_w = w;
		l.bubble_y = 0.0f;
		y = kCardPad;
		const float x = col + kCardPad, tw = w - 2.0f * kCardPad;
		// who asks: a subagent / background agent / teammate speaks as itself
		std::string name = speaker ? who_.name : std::string("Agent");
		l.own_who = false;
		if (!b.agent.empty()) {
			l.own_who = agent_speaker != nullptr;
			if (l.own_who) l.who = agent_speaker(b.agent, b.agent_task); // a delegated teammate: "via Maestro · on Antigravity · gemini-…"
			// "Backend (via Maestro)"; an agent that is no teammate: "Maestro (general-purpose)"
			name = l.own_who && !l.who.name.empty() ? l.who.name + (l.who.via.empty() ? std::string() : " (" + l.who.via + ")") : b.agent;
			// a delegated teammate's prompt (another session's): its mascot beside it, as its bubble has
			l.avatar = !b.forward_key.empty() && l.own_who && l.who.texture != R_INVALID_ID && l.indent == 0.0f;
			// inside its bubble: the bubble says who and where; the card only what it asks
			if (l.indent > 0.0f && l.own_who && !l.who.name.empty()) name = l.who.name;
		}
		auto head_line = [&](const std::string& rest) {
			Line head;
			head.y = y;
			head.h = line_height(Style::Normal);
			head.runs.push_back({ name, Style::Name, x });
			head.runs.push_back({ rest, Style::Normal, x + advance(ui_font_, font_size_, name) });
			l.lines.push_back(std::move(head));
			y += line_height(Style::Normal) + 4.0f;
		};
		if (b.tool_name == kAskTool) {
			head_line(" is asking you");
			const std::vector<AskQuestion> questions = ask_questions(b.input_json);
			const bool pending = b.answer == Block::Answer::Pending;
			const auto picked_it = picked_.find(b.request_id);
			for (size_t qi = 0; qi < questions.size(); ++qi) {
				const AskQuestion& q = questions[qi];
				const std::string line = q.header.empty() ? q.question : "[" + q.header + "]  " + q.question;
				wrap_plain(line, kNoSource, ui_font_, font_size_, x, tw, Style::Strong, l.lines, y);
				y += 4.0f;
				if (!pending) continue;
				// the options: one row each (its label, its description under it)
				for (size_t oi = 0; oi < q.options.size(); ++oi) {
					const float h = q.options[oi].description.empty() ? kButtonH + 2.0f : kButtonH + 16.0f;
					l.choices.push_back({ x, y, tw, h, static_cast<int>(qi), static_cast<int>(oi) });
					y += h + 4.0f;
				}
				// the preview of the option picked (a sketch, a code shape), when it has one
				if (picked_it != picked_.end() && qi < picked_it->second.size()) {
					for (size_t oi = 0; oi < q.options.size() && oi < picked_it->second[qi].size(); ++oi) {
						if (!picked_it->second[qi][oi] || q.options[oi].preview.empty()) continue;
						y += 2.0f;
						wrap_plain(q.options[oi].preview, kNoSource, code_font_, size_of(Style::Mono), x + 8.0f, tw - 16.0f, Style::Mono, l.lines, y);
						y += 6.0f;
						break;
					}
				}
				y += 4.0f;
			}
			if (pending) {
				// Send (when one click cannot answer: several questions or several choices), Other..., Skip
				const bool needs_send = questions.size() > 1 || std::any_of(questions.begin(), questions.end(), [](const AskQuestion& q) { return q.multi; });
				float bx = x;
				if (needs_send) {
					const float sw = advance(ui_font_, font_size_, "Send") + 24.0f;
					l.choices.push_back({ bx, y, sw, kButtonH, 0, -1 });
					bx += sw + 8.0f;
				}
				const float ow = advance(ui_font_, font_size_, "Other answer\xE2\x80\xA6") + 24.0f;
				l.choices.push_back({ bx, y, ow, kButtonH, 0, -2 });
				y += kButtonH + kCardPad;
			} else {
				if (!b.result.empty()) wrap_plain(b.result, kNoSource, ui_font_, size_of(Style::Dim), x, tw, Style::Dim, l.lines, y);
				y += 8.0f + kButtonH + kCardPad;
			}
			break;
		}
		if (b.request_kind == "elicitation") {
			head_line(" asks for your input: ");
			l.lines.back().runs.push_back({ b.tool_name, Style::Strong, x + advance(ui_font_, font_size_, name) + advance(ui_font_, font_size_, " asks for your input: ") });
			if (!b.tool_arg.empty()) wrap_plain(b.tool_arg, 0, ui_font_, font_size_, x, tw, Style::Normal, l.lines, y);
			if (!b.text.empty()) wrap_plain(b.text, b.tool_arg.size() + 1, ui_font_, size_of(Style::Dim), x, tw, Style::Dim, l.lines, y);
			y += 8.0f + kButtonH + kCardPad;
			break;
		}
		const bool run = b.tool_name == "Bash";
		head_line(run ? " wants to run" : " wants to use ");
		if (!run) l.lines.back().runs.push_back({ b.tool_name.empty() ? std::string("a tool") : b.tool_name, Style::Strong,
			x + advance(ui_font_, font_size_, name) + advance(ui_font_, font_size_, " wants to use ") });
		if (!b.tool_arg.empty()) wrap_plain(b.tool_arg, 0, code_font_, size_of(Style::Mono), x, tw, Style::Mono, l.lines, y);
		// what an edit changes, before it is allowed: its lines out and in (a few)
		if (const std::string diff = approval_diff(b.tool_name, b.input_json); !diff.empty()) {
			y += 4.0f;
			wrap_plain(diff, kNoSource, code_font_, size_of(Style::Mono), x + 8.0f, tw - 8.0f, Style::Mono, l.lines, y);
		}
		if (!b.text.empty() && b.text != b.tool_arg) wrap_plain(b.text, b.tool_arg.size() + 1, ui_font_, size_of(Style::Dim), x, tw, Style::Dim, l.lines, y);
		y += 8.0f + kButtonH + kCardPad;
		break;
	}
	case Block::Kind::Result:
	case Block::Kind::Notice:
		wrap_plain(b.text, 0, ui_font_, size_of(Style::Dim), col, colw, Style::Dim, l.lines, y);
		break;
	case Block::Kind::Error:
		wrap_plain(b.text, 0, ui_font_, font_size_, col + kCardPad, colw - 2.0f * kCardPad, Style::Error, l.lines, y);
		l.box_x = col;
		l.box_w = colw;
		y += 6.0f;
		break;
	}
	if (l.avatar) y = std::max(y, kAvatarSize + 4.0f);
	l.height = std::ceil(y);
}

void ChatView::relayout(float width) {
	if (!conversation_) {
		layouts_.clear();
		offsets_.clear();
		return;
	}
	const size_t n = conversation_->size();
	if (layouts_.size() > n) layouts_.clear(); // the conversation was replaced
	// who speaks (its name, color, mascot): a change lays every block out again
	{
		Speaker now = speaker ? speaker() : Speaker{};
		if (now.texture != who_.texture || now.name != who_.name || now.via != who_.via || now.r != who_.r || now.g != who_.g || now.b != who_.b) {
			who_ = std::move(now);
			for (Layout& l : layouts_) l.revision = UINT32_MAX;
		}
	}
	layouts_.resize(n);
	// a block laid out (its lines measured) before the rest: what find / scroll_to_block go to
	if (must_layout_ < n) {
		if (stale(must_layout_, width)) layout_block(must_layout_, width);
		must_layout_ = kNoSource;
	}
	// a document as tall as its text (fit_content) measures every block; a conversation only the
	// ones near the view (below)
	if (fit_) {
		for (size_t i = 0; i < n; ++i) {
			if (stale(i, width)) layout_block(i, width);
		}
	}
	// steps in a row: one line for the group, its steps only when it is open; the turns: their
	// steps folded under one footer. Both depend on the blocks only: computed again when one changed.
	const auto& all = conversation_->blocks();
	if (const uint64_t version = find_version() ^ (fold_steps ? 1u : 0u); version != structure_version_) {
		structure_version_ = version;
		groups_ = fold_steps ? group_tools(all) : std::vector<ToolGroup>{}; // unfolded: every step its own card
		group_at_.assign(n, -1);
		for (size_t g = 0; g < groups_.size(); ++g) {
			for (size_t i = groups_[g].first; i < groups_[g].end; ++i) group_at_[i] = static_cast<int>(g);
		}
		turns_ = turns_of(all);
		turn_at_.assign(n, -1);
		turn_folds_.assign(turns_.size(), 0);
		for (size_t t = 0; t < turns_.size(); ++t) {
			const TurnInfo& turn = turns_[t];
			for (size_t i = turn.first; i < turn.end && i < n; ++i) turn_at_[i] = static_cast<int>(t);
			// a footer only when it has something to tell (steps, thoughts, hand-offs, a turn's time and cost)
			turn_folds_[t] = turn.steps || turn.skills || turn.thoughts || turn.handoffs || turn.background ||
				(turn.result != TurnInfo::kNone && !turn_footer(turn, all).empty());
		}
		waits_.clear(); // the tool calls a pipeline may wait on
		for (size_t i = 0; i < n; ++i) {
			const Block& b = all[i];
			if (b.kind == Block::Kind::Tool && !b.tool_id.empty() && (b.tool_name == "Bash" || b.tool_name == "Task" || b.tool_name == "Agent"))
				waits_.push_back(i);
		}
	}
	row_top_.assign(n, -1.0f);
	footer_at_.assign(n, -1);
	footer_top_.assign(n, -1.0f);
	// none under the turn being worked on: its live bubble says what happens
	live_ = live ? live() : std::vector<LiveRow>{};
	// a delegated teammate's prompts still waiting: inside its bubble (answered ones stay in the history)
	embed_row_.clear();
	for (size_t k = 0; k < live_.size(); ++k) {
		if (live_[k].prompt_keys.empty()) continue;
		for (size_t i = 0; i < n; ++i) {
			const Block& b = all[i];
			if (b.kind != Block::Kind::Approval || b.forward_key.empty() || b.answer != Block::Answer::Pending || b.agent_id.empty()) continue;
			const auto& keys = live_[k].prompt_keys;
			if (std::find(keys.begin(), keys.end(), b.agent_id) != keys.end() && !embed_row_.count(i)) embed_row_[i] = k;
		}
	}
	for (size_t t = 0; t < turns_.size(); ++t) {
		const TurnInfo& turn = turns_[t];
		const bool working = t + 1 == turns_.size() && !live_.empty() && !turn.finished();
		if (!fold_steps || !turn_folds_[t] || working || turn.end == 0) continue;
		footer_at_[turn.answer != TurnInfo::kNone ? turn.answer : turn.end - 1] = static_cast<int>(t);
	}
	// the pipelines the turns' tool calls waited on: a card after the turn they ended in (the
	// newest call of a pipeline only; one still waited on is in a live bubble)
	cards_at_.clear();
	card_tops_.clear();
	if (pipeline_card) {
		std::unordered_map<std::string, std::pair<size_t, ci::Card>> last;
		std::vector<std::string> order;
		for (const size_t i : waits_) {
			const Block& b = all[i];
			const std::string key = b.tool_id.starts_with("task-") ? b.tool_id.substr(5) : b.tool_id;
			std::optional<ci::Card> c = pipeline_card(key);
			if (!c || (b.state == Block::State::Running && !c->done)) continue;
			const std::string id = c->g.id ? std::format("{}#{}", c->repo, c->g.id) : c->key;
			if (!last.count(id)) order.push_back(id);
			last[id] = { i, std::move(*c) };
		}
		for (const std::string& id : order) {
			auto& [i, c] = last[id];
			size_t anchor = i;
			if (turn_at_[i] >= 0) anchor = std::min(n, turns_[static_cast<size_t>(turn_at_[i])].end) - 1;
			cards_at_[anchor].push_back(std::move(c));
		}
	}
	// what is folded away, once per layout (asked per block by placing and painting)
	hidden_.resize(n);
	for (size_t i = 0; i < n; ++i) hidden_[i] = folded_away(i) || embed_row_.count(i);
	if (fit_) {
		place(width);
		return;
	}
	// Virtualized: only the blocks near the view are laid out; the others count with an estimate of
	// their height (from their text) until they come near. The view is found from the estimates,
	// what is in it measured, and the tops placed again (a few rounds: measuring moves the view
	// when it sits at the bottom). Blocks measured above the view move it by what they grew, so
	// what is on screen stays put.
	for (size_t i = 0; i < n; ++i) {
		if (!hidden(i) && stale(i, width)) estimate(i, width);
	}
	place(width);
	for (int round = 0; round < 4; ++round) {
		// where the view is
		if (stick_bottom_) scroll_ = max_scroll();
		else if (pin_block_ < n) scroll_ = offsets_[pin_block_] + pin_dy_;
		else if (keep_from_bottom_ >= 0.0f) scroll_ = content_height() - keep_from_bottom_;
		clamp_scroll();
		const float view_h = height_ > 0.0f ? height_ : 600.0f;
		const float margin = view_h * 0.75f;
		const float from = scroll_ - margin, to = scroll_ + view_h + margin;
		size_t first = static_cast<size_t>(std::upper_bound(offsets_.begin(), offsets_.end() - 1, from) - offsets_.begin());
		first = first > 0 ? first - 1 : 0;
		size_t anchor = static_cast<size_t>(std::upper_bound(offsets_.begin(), offsets_.end() - 1, scroll_) - offsets_.begin());
		anchor = anchor > 0 ? anchor - 1 : 0;
		float grew = 0.0f; // the blocks measured above the view: how much taller than estimated
		bool measured = false;
		for (size_t i = first; i < n && offsets_[i] <= to; ++i) {
			if (hidden(i) || !stale(i, width)) continue;
			const float before = layouts_[i].height;
			layout_block(i, width);
			if (i < anchor) grew += layouts_[i].height - before;
			measured = true;
		}
		if (!measured) break;
		place(width);
		if (!stick_bottom_ && pin_block_ >= n && keep_from_bottom_ < 0.0f) scroll_ += grew;
	}
	pin_block_ = kNoSource;
	keep_from_bottom_ = -1.0f;
}

bool ChatView::stale(size_t index, float width) const {
	const Block& b = conversation_->blocks()[index];
	const Layout& l = layouts_[index];
	return l.revision != b.revision || l.width != width || l.collapsed != b.collapsed || l.indent != indent_of(index);
}

float ChatView::indent_of(size_t block) const { return embed_row_.count(block) ? kLivePad : 0.0f; }

void ChatView::estimate(size_t index, float width) {
	const Block& b = conversation_->blocks()[index];
	Layout& l = layouts_[index];
	if (l.revision == UINT32_MAX && l.est_revision == b.revision && l.est_width == width && l.est_collapsed == b.collapsed) return; // estimated already
	l.est_width = width;
	l.est_collapsed = b.collapsed;
	if (l.est_revision != b.revision) {
		// what the text holds, counted once per revision (the width only scales it)
		const std::string& text = b.kind == Block::Kind::Tool ? b.result : b.text;
		l.est_chars = static_cast<uint32_t>(std::min<size_t>(text.size(), UINT32_MAX));
		l.est_lines = static_cast<uint32_t>(std::count(text.begin(), text.end(), '\n')) + 1;
		l.est_revision = b.revision;
	}
	const float line = line_height(Style::Normal);
	switch (b.kind) {
	case Block::Kind::Text:
	case Block::Kind::User: {
		// a bubble at most three quarters of the pane, its header (name, time) above
		const float w = std::max(120.0f, (width - column_x() - kPadX) * (b.kind == Block::Kind::User ? 0.75f : 1.0f) - 2.0f * kCardPad);
		const float per_line = std::max(8.0f, w / (font_size_ * 0.52f));
		const float lines = static_cast<float>(l.est_lines) + static_cast<float>(l.est_chars) / per_line * 0.6f;
		l.height = lines * line + 2.0f * kCardPad + line_height(Style::Dim) + 6.0f;
		break;
	}
	case Block::Kind::Thinking:
	case Block::Kind::Tool:
		l.height = b.collapsed ? kToolHeader : kToolHeader + std::min(static_cast<float>(l.est_lines), 40.0f) * line;
		break;
	case Block::Kind::Skill:
		l.height = 2.0f * kCardPad + 2.0f * line + (b.collapsed ? 0.0f : static_cast<float>(l.est_lines) * line);
		break;
	default:
		l.height = line + 2.0f * kCardPad;
		break;
	}
	l.lines.clear();
	l.revision = UINT32_MAX; // still to lay out
}

void ChatView::place(float width) {
	const size_t n = conversation_->size();
	const auto& all = conversation_->blocks();
	const float history_card_w = std::min(560.0f, std::max(160.0f, width - column_x() - kPadX));
	offsets_.resize(n + 1);
	float y = fit_ ? 0.0f : 16.0f;
	int prev_visible = -1;
	for (size_t i = 0; i < n; ++i) {
		const bool open_turn = turn_at_[i] < 0 || turn_open(turn_at_[i]);
		if (open_turn && group_at_[i] >= 0 && groups_[static_cast<size_t>(group_at_[i])].first == i) {
			row_top_[i] = y;
			y += kToolHeader + kGap;
		}
		// a further message of the same speaker sits close under the one before (its folded steps between)
		const bool stacked = all[i].kind == Block::Kind::Text && prev_visible >= 0 && all[static_cast<size_t>(prev_visible)].kind == Block::Kind::Text &&
			all[static_cast<size_t>(prev_visible)].agent == all[i].agent &&
			turn_at_[static_cast<size_t>(prev_visible)] == turn_at_[i] && !hidden(i);
		if (stacked) y -= kGap - 4.0f;
		layouts_[i].stacked = stacked;
		offsets_[i] = y;
		if (!hidden(i)) {
			y += layouts_[i].height + kGap;
			prev_visible = static_cast<int>(i);
		}
		if (footer_at_[i] >= 0) {
			// close under the answer, as a line of it
			footer_top_[i] = hidden(i) ? y : y - kGap + 2.0f;
			y = footer_top_[i] + kFooterH + kGap;
			prev_visible = -1;
		}
		if (const auto it = cards_at_.find(i); it != cards_at_.end()) {
			for (const ci::Card& c : it->second) {
				card_tops_.push_back({ y, c });
				y += paint_card(c, 0.0f, 0.0f, history_card_w, false, nullptr) + kGap;
			}
			prev_visible = -1;
		}
	}
	// the live bubbles, after everything
	live_top_ = y;
	live_heights_.clear();
	embed_y_.clear();
	const float plan_line = line_height(Style::Dim) + 2.0f;
	for (const LiveRow& r : live_) {
		// the answer being written shows itself: its bubble needs no second one
		const bool writing_shown = r.main && r.state == LiveRow::State::Writing && prev_visible >= 0 &&
			all[static_cast<size_t>(prev_visible)].kind == Block::Kind::Text && r.plan.empty();
		float h = 0.0f;
		if (!writing_shown) {
			h = std::max(kAvatarSize, line_height(Style::Normal) + 2.0f * kLivePad);
			if (!r.subs.empty()) h += plan_line * static_cast<float>(r.subs.size()) + 4.0f;
			if (!r.notice.empty()) h += plan_line + 6.0f;
			if (!r.plan.empty()) h += plan_line * static_cast<float>(r.plan.size() + (r.plan_title.empty() ? 0 : 1)) + 4.0f;
			// its prompts waiting for you: their cards inside it (above its pipeline cards)
			for (size_t i = 0; i < n && !embed_row_.empty(); ++i) {
				const auto it = embed_row_.find(i);
				if (it == embed_row_.end() || it->second != static_cast<size_t>(&r - live_.data())) continue;
				if (stale(i, width)) layout_block(i, width);
				embed_y_[i] = h;
				h += layouts_[i].height + kLivePad * 0.5f;
			}
			if (!r.cards.empty()) {
				const float cw = std::min(560.0f, std::max(120.0f, width - kPadX - column_x() - 8.0f)) - 2.0f * kLivePad;
				for (const ci::Card& c : r.cards) h += paint_card(c, 0.0f, 0.0f, cw, true, nullptr) + 6.0f;
				h += 2.0f;
			}
		}
		live_heights_.push_back(h);
		if (h > 0.0f) y += h + 6.0f;
	}
	offsets_[n] = fit_ ? std::max(0.0f, y - kGap) : y + 8.0f;
}

bool ChatView::turn_open(int turn) const {
	return turn >= 0 && static_cast<size_t>(turn) < turns_.size() && open_turns_.count(turns_[static_cast<size_t>(turn)].first) > 0;
}

bool ChatView::hidden(size_t block) const { return block < hidden_.size() ? hidden_[block] != 0 : folded_away(block); }

bool ChatView::folded_away(size_t block) const {
	// a step of a turn: under its footer, shown when the turn is opened
	if (fold_steps && block < turn_at_.size() && turn_at_[block] >= 0 && conversation_ && block < conversation_->size() &&
		folded_step(conversation_->blocks()[block]) && !turn_open(turn_at_[block]))
		return true;
	if (block >= group_at_.size() || group_at_[block] < 0) return false;
	const ToolGroup& g = groups_[static_cast<size_t>(group_at_[block])];
	return !open_groups_.count(conversation_->blocks()[g.first].tool_id);
}

float ChatView::max_scroll() const { return std::max(0.0f, content_height() - height_); }

void ChatView::clamp_scroll() { scroll_ = std::clamp(scroll_, 0.0f, max_scroll()); }

// ---------------------------------------------------------------------------
//  Painting
// ---------------------------------------------------------------------------

void ChatView::on_paint(Rid, RPainter* painter, float width, float height, void* user_data) {
	static_cast<ChatView*>(user_data)->paint(painter, width, height);
}

void ChatView::paint(RPainter* painter, float width, float height) {
	std::optional<profile::Scope> timed;
	if (profile_next_paint) {
		profile_next_paint = false;
		profile::mark("chat first paint");
		timed.emplace("chat.first paint");
	}
	use_palette();
	width_ = width;
	height_ = height;
	const bool was_bottom = stick_bottom_;
	// nothing is painted outside the conversation's own rect (the header above it stays clean)
	Rdraw_push_clip_rect(painter, 0.0f, 0.0f, width, height);
	struct PopClip {
		RPainter* p;
		~PopClip() { Rdraw_pop_clip_rect(p); }
	} pop_clip{ painter };
	relayout(width);
	if (fit_ && std::fabs(content_height() - fit_height_) > 0.5f) {
		fit_height_ = content_height();
		Rwidget_invalidate(widget_); // measured again at this width (the next frame)
	}
	if (was_bottom && !fit_) scroll_ = max_scroll();
	clamp_scroll();
	hits_.clear();
	live_keys_.clear();
	notice_ids_.clear();

	Rgba text, dim, bg, accent, panel;
	Rwidget_get_color(widget_, R_COLOR_TEXT, &text.r, &text.g, &text.b, &text.a);
	Rwidget_get_color(widget_, R_COLOR_TEXT_PLACEHOLDER, &dim.r, &dim.g, &dim.b, &dim.a);
	Rwidget_get_color(widget_, R_COLOR_INPUT, &bg.r, &bg.g, &bg.b, &bg.a);
	Rwidget_get_color(widget_, R_COLOR_ACCENT, &accent.r, &accent.g, &accent.b, &accent.a);
	Rwidget_get_color(widget_, R_COLOR_PANEL, &panel.r, &panel.g, &panel.b, &panel.a);
	// the speaker's own color (its bubbles, its name); a very dark or very light one is moved
	// toward the middle so the name stays readable on the dark conversation
	auto readable = [](Rgba c) {
		const float lum = 0.2126f * c.r + 0.7152f * c.g + 0.0722f * c.b;
		// on a light theme, a light color goes darker instead (the name on white)
		if (!g_dark) {
			if (lum > 0.55f) {
				const float k = (lum - 0.55f) / std::max(0.01f, lum);
				c = Rgba{ c.r * (1.0f - k), c.g * (1.0f - k), c.b * (1.0f - k), 1.0f };
			}
			return c;
		}
		if (lum < 0.30f) {
			const float k = (0.30f - lum) / std::max(0.01f, 1.0f - lum);
			c = Rgba{ c.r + (1.0f - c.r) * k, c.g + (1.0f - c.g) * k, c.b + (1.0f - c.b) * k, 1.0f };
		}
		return c;
	};
	Rgba tint = readable(who_.r >= 0.0f ? Rgba{ who_.r, who_.g, who_.b, 1.0f } : Rgba{ accent.r, accent.g, accent.b, 1.0f });
	// a bubble of the speaker: its color faint behind the text (text contrast kept), a border of it
	auto rect = [&](float x, float y, float w, float h, float radius, Rgba c) {
		if (c.a > 0.0f) Rdraw_rect(painter, x, y, w, h, radius, c.r, c.g, c.b, c.a);
	};
	auto outline = [&](float x, float y, float w, float h, float radius, Rgba c) {
		Rdraw_rect_outline(painter, x, y, w, h, radius, 1.0f, c.r, c.g, c.b, c.a);
	};
	auto draw = [&](Rid font, float size, float x, float y, const std::string& s, Rgba c) {
		if (!s.empty()) Rdraw_text(painter, font, size, x, y, s.c_str(), c.r, c.g, c.b, c.a);
	};
	auto color_of = [&](Style s) {
		switch (s) {
		case Style::Strong: return ink(0.98f);
		case Style::Code: return kCyan;
		case Style::Dim: return dim;
		case Style::Heading: return ink(1);
		case Style::Accent: return accent;
		case Style::Error: return kRed;
		case Style::StatusOk: return kGreen;
		case Style::StatusWarn: return kAmber;
		case Style::Mono: return fade(text, 0.86f);
		case Style::Name: return tint;
		default: return text;
		}
	};
	Rgba selection;
	Rwidget_get_color(widget_, R_COLOR_SELECTION, &selection.r, &selection.g, &selection.b, &selection.a);
	const Pos sel_from = std::min(anchor_, caret_), sel_to = std::max(anchor_, caret_);
	const bool any_selection = anchor_ != caret_;
	// the lines of a block: the selection behind, the text, the file links underlined
	auto draw_lines = [&](const Layout& l, float top, size_t index) {
		size_t from = 0, to = 0;
		const bool selected_here = any_selection && index >= sel_from.block && index <= sel_to.block;
		const auto marks_it = marks_.find(index);
		const std::vector<Mark>* marks_here = marks_it == marks_.end() ? nullptr : &marks_it->second;
		if (selected_here) {
			from = index == sel_from.block ? sel_from.offset : 0;
			to = index == sel_to.block ? sel_to.offset : kNoSource;
		}
		for (const Line& line : l.lines) {
			const float y = top + line.y;
			if (y + line.h < 0.0f || y > height) continue;
			if (line.code) {
				// inside a bubble: its width; else the pane's (neutral, whoever speaks)
				if (l.box_w > 0.0f) rect(l.box_x + 6.0f, y, l.box_w - 12.0f, line.h, 0.0f, shade(0.28f));
				else rect(kPadX, y, l.width - 2.0f * kPadX, line.h, 0.0f, ink(0.04f));
			}
			if (line.quote) rect((l.box_w > 0.0f ? l.box_x + kCardPad : kPadX) + 2.0f, y + 2.0f, 2.5f, line.h - 4.0f, 1.0f, fade(dim, 0.6f));
			if (line.rule) {
				const float rx = l.box_w > 0.0f ? l.box_x + kCardPad : kPadX;
				const float rw = l.box_w > 0.0f ? l.box_w - 2.0f * kCardPad : l.width - 2.0f * kPadX;
				rect(rx, y + line.h * 0.5f, rw, 1.0f, 0.0f, fade(dim, 0.45f));
			}
			if (line.table_cols && line.table_cols->size() >= 2) {
				// the table: the header band, zebra rows, the grid
				const auto& cols = *line.table_cols;
				const float tx = cols.front(), tw = cols.back() - cols.front();
				if (line.table_row == 0) rect(tx, y, tw, line.h, 0.0f, fade(accent, 0.14f));
				else if (line.table_row % 2 == 0) rect(tx, y, tw, line.h, 0.0f, ink(0.035f));
				const Rgba grid = fade(dim, 0.35f);
				for (float cx : cols) rect(cx, y, 1.0f, line.h, 0.0f, grid);
				if (line.row_first && (line.table_row == 0 || cols.size() == 2)) rect(tx, y, tw, 1.0f, 0.0f, grid);
				if (line.row_last) rect(tx, y + line.h - 1.0f, tw + 1.0f, 1.0f, 0.0f, line.table_row == 0 ? fade(dim, 0.6f) : grid);
			}
			for (const Run& r : line.runs) {
				if (r.src == kNoSource) continue;
				const size_t end = r.src + r.text.size();
				// a selected empty line shows a sliver, as editors do
				if (selected_here && r.text.empty() && r.src >= from && r.src < to) {
					rect(r.x, y, 5.0f, line.h, 0.0f, selection);
					continue;
				}
				if (!selected_here || end <= from || r.src >= to) continue;
				const size_t a = std::max(from, r.src) - r.src, b = std::min(to, end) - r.src;
				const Rid font = font_of(r.style);
				const float size = size_of(r.style);
				const float x0 = r.x + advance(font, size, std::string_view(r.text).substr(0, a));
				const float x1 = x0 + advance(font, size, std::string_view(r.text).substr(a, b - a));
				rect(x0, y, std::max(2.0f, x1 - x0), line.h, 2.0f, selection);
			}
			// the find widget's matches: all tinted, the current one stronger
			if (marks_here) {
				for (const Run& r : line.runs) {
					if (r.src == kNoSource || r.text.empty()) continue;
					const size_t end = r.src + r.text.size();
					for (const Mark& m : *marks_here) {
						if (m.to <= r.src || m.from >= end) continue;
						const size_t a = std::max(m.from, r.src) - r.src, b = std::min(m.to, end) - r.src;
						const Rid font = font_of(r.style);
						const float size = size_of(r.style);
						const float x0 = r.x + advance(font, size, std::string_view(r.text).substr(0, a));
						const float x1 = x0 + advance(font, size, std::string_view(r.text).substr(a, b - a));
						rect(x0, y, std::max(2.0f, x1 - x0), line.h, 2.0f, fade(kAmber, m.current ? 0.62f : 0.28f));
					}
				}
			}
			for (const Run& r : line.runs) {
				const float size = size_of(r.style);
				const float dy = std::floor((line.h - text_height(r.style)) * 0.5f);
				draw(font_of(r.style), size, r.x, y + dy, r.text, color_of(r.style));
			}
			if (l.links.empty()) continue;
			for (const Run& r : line.runs) {
				if (r.src == kNoSource || r.text.empty()) continue;
				const size_t end = r.src + r.text.size();
				for (size_t k = 0; k < l.links.size(); ++k) {
					const Layout::Link& link = l.links[k];
					if (link.to <= r.src || link.from >= end) continue;
					const size_t a = std::max(link.from, r.src) - r.src, b = std::min(link.to, end) - r.src;
					const Rid font = font_of(r.style);
					const float size = size_of(r.style);
					const float x0 = r.x + advance(font, size, std::string_view(r.text).substr(0, a));
					float x1 = x0 + advance(font, size, std::string_view(r.text).substr(a, b - a));
					// no underline under the trailing space of a word
					if (b > a && r.text[b - 1] == ' ') x1 -= advance(font, size, " ");
					const bool hot = hover_link_block_ == static_cast<int>(index) && hover_link_ == static_cast<int>(k);
					const float uy = y + std::floor((line.h + text_height(r.style)) * 0.5f) - 1.0f;
					Rdraw_line(painter, x0, uy, x1, uy, hot ? 1.5f : 1.0f, kCyan.r, kCyan.g, kCyan.b, hot ? 0.95f : 0.45f);
					hits_.push_back({ x0, y, std::max(4.0f, x1 - x0), line.h, index, Action::OpenLink, static_cast<int>(k) });
				}
			}
		}
	};

	if (!fit_) rect(0, 0, width, height, 0.0f, bg); // (fit in a card: the card is the background)
	if (!conversation_ || conversation_->size() == 0) {
		const std::string& hint = placeholder_.empty() ? std::string("Ask the agent to change something.") : placeholder_;
		const float w = advance(ui_font_, font_size_ + 1.0f, hint);
		draw(ui_font_, font_size_ + 1.0f, std::max(kPadX, (width - w) * 0.5f), height * 0.42f, hint, dim);
		return;
	}

	// a group of steps: "✓ 3 steps · Locate summary line builders · Read both summary builders · …"
	auto paint_group_row = [&](size_t index, float top) {
		if (top > height || top + kToolHeader < 0.0f) return;
		const ToolGroup& g = groups_[index];
		const auto& all = conversation_->blocks();
		const bool open = open_groups_.count(all[g.first].tool_id) > 0;
		const float x0 = column_x(), w = std::max(80.0f, width - kPadX - x0);
		const bool hot = hover_group_ == static_cast<int>(g.first);
		rect(x0, top, w, kToolHeader, 8.0f, ink(hot ? 0.055f : 0.03f));
		outline(x0, top, w, kToolHeader, 8.0f, ink(0.07f));
		const float ty = top + std::floor((kToolHeader - text_height(Style::Normal)) * 0.5f);
		float x = x0 + kCardPad;
		const Block::State st = g.running ? Block::State::Running : g.failed ? Block::State::Failed : Block::State::Done;
		const Rgba state = g.running ? kAmber : g.failed ? kRed : kGreen;
		draw(ui_font_, font_size_, x, ty, tool_glyph(st), state);
		x += 18.0f;
		const std::string count = std::format("{} steps", g.steps);
		draw(ui_font_, font_size_, x, ty, count, ink(0.95f));
		x += advance(ui_font_, font_size_, count);
		// the running / failed step first, then the others in order
		// the step it names first (running: amber, failed: red), then the others, dim
		const std::string lead = " \xC2\xB7 " + header_of(all[g.shown]);
		std::string words;
		for (size_t k = g.first; k < g.end && words.size() < 400; ++k) {
			if (k == g.shown || all[k].kind != Block::Kind::Tool || header_of(all[k]).empty()) continue;
			words += " \xC2\xB7 " + header_of(all[k]);
		}
		const float right = x0 + w - kCardPad - 16.0f;
		if (right > x) {
			const Measure measure = [&](std::string_view piece) { return advance(ui_font_, font_size_, piece); };
			Rdraw_push_clip_rect(painter, x, top, right - x, kToolHeader);
			const std::string first = ellipsize_end(lead, right - x, measure);
			draw(ui_font_, font_size_, x, ty, first, g.running ? kAmber : g.failed ? kRed : dim);
			const float after = x + measure(first);
			if (first == lead && right > after + 20.0f && !words.empty())
				draw(ui_font_, font_size_, after, ty, ellipsize_end(words, right - after, measure), fade(dim, 0.8f));
			Rdraw_pop_clip_rect(painter);
		}
		draw(ui_font_, font_size_, x0 + w - kCardPad - 10.0f, ty, open ? "\xE2\x96\xBE" : "\xE2\x96\xB8", dim);
		hits_.push_back({ x0, top, w, kToolHeader, g.first, Action::ToggleGroup });
	};

	// a turn's footer, under its answer: "🛠 9 steps · 💭 thought · 16.5 s ▸" (red when a step failed)
	auto paint_footer = [&](size_t i) {
		if (i >= footer_at_.size() || footer_at_[i] < 0) return;
		const float ftop = footer_top_[i] - scroll_;
		if (ftop > height || ftop + kFooterH < 0.0f) return;
		const size_t t = static_cast<size_t>(footer_at_[i]);
		const TurnInfo& turn = turns_[t];
		const bool open = turn_open(static_cast<int>(t));
		std::string label = turn_footer(turn, conversation_->blocks());
		if (label.empty()) label = "details";
		label += open ? "  \xE2\x96\xBE" : "  \xE2\x96\xB8";
		const float fs = size_of(Style::Dim);
		const float x = column_x() + 4.0f;
		const float w = advance(ui_font_, fs, label);
		draw(ui_font_, fs, x, ftop + 2.0f, label, turn.failed ? kRed : fade(dim, 0.9f));
		hits_.push_back({ x - 4.0f, ftop, w + 8.0f, kFooterH, turn.first < conversation_->size() ? turn.first : i, Action::ToggleTurn, static_cast<int>(t) });
	};

	// the first block on screen (binary search over the tops)
	const auto& blocks = conversation_->blocks();
	size_t first = static_cast<size_t>(std::upper_bound(offsets_.begin(), offsets_.end() - 1, scroll_) - offsets_.begin());
	first = first > 0 ? first - 1 : 0;
	// one block at `top` (the conversation's flow, or inside a live bubble: a delegated teammate's prompt)
	auto paint_block = [&](size_t i, float top) {
		const Block& b = blocks[i];
		if (!b.streamed && layouts_[i].links_revision != b.revision &&
			(b.kind == Block::Kind::Text || b.kind == Block::Kind::User || b.kind == Block::Kind::Tool))
			find_links(i); // on screen and complete: which names are files
		const Layout& l = layouts_[i];
		const bool selected = static_cast<int>(i) == selected_;
		switch (b.kind) {
		case Block::Kind::User: {
			// the pictures, right aligned like the bubble (under "You  15:27"); a click shows one whole
			float right = width - kPadX;
			const float thumbs_top = top + l.bubble_y - l.thumbs_h;
			for (size_t k = b.images.size(); k-- > 0;) {
				int iw = 0, ih = 0;
				bool failed = false;
				const Rid texture = Thumbnails::get().texture(b.images[k], [this] { refresh(); }, &iw, &ih, &failed);
				const float tw = thumbnail_width(iw, ih, kThumbH);
				const float x = right - tw;
				rect(x, thumbs_top, tw, kThumbH, 8.0f, ink(0.04f));
				if (texture != R_INVALID_ID) {
					// cover: the middle of a picture longer or taller than the box
					Rdraw_push_clip_rect(painter, x, thumbs_top, tw, kThumbH);
					const float scale = std::max(tw / static_cast<float>(std::max(1, iw)), kThumbH / static_cast<float>(std::max(1, ih)));
					const float dw = static_cast<float>(iw) * scale, dh = static_cast<float>(ih) * scale;
					Rdraw_image(painter, texture, x + (tw - dw) * 0.5f, thumbs_top + (kThumbH - dh) * 0.5f, dw, dh, 1, 1, 1, 1);
					Rdraw_pop_clip_rect(painter);
				} else {
					const char* label = failed ? "IMG" : "\xE2\x80\xA6";
					const float lw = advance(ui_font_, size_of(Style::Dim), label);
					draw(ui_font_, size_of(Style::Dim), x + (tw - lw) * 0.5f, thumbs_top + kThumbH * 0.5f - 8.0f, label, kViolet);
				}
				outline(x, thumbs_top, tw, kThumbH, 8.0f, fade(accent, 0.30f));
				hits_.push_back({ x, thumbs_top, tw, kThumbH, i, Action::OpenImage, static_cast<int>(k) });
				right = x - 8.0f;
			}
			if (l.box_w <= 0.0f) {
				draw_lines(l, top, i); // "You  15:27" over the pictures
				break;
			}
			const float bubble_top = top + l.bubble_y, bubble_h = l.height - l.bubble_y;
			// the user's bubble: the accent, as a sent message
			rect(l.box_x, bubble_top, l.box_w, bubble_h, 14.0f, fade(accent, selected && !any_selection ? (g_dark ? 0.26f : 0.22f) : (g_dark ? 0.18f : 0.13f)));
			outline(l.box_x, bubble_top, l.box_w, bubble_h, 14.0f, fade(accent, g_dark ? 0.32f : 0.24f));
			draw_lines(l, top, i);
			hits_.push_back({ l.box_x, bubble_top, l.box_w, bubble_h, i, Action::Select });
			break;
		}
		case Block::Kind::Text: {
			// the speaker's bubble, in its color; its mascot at the left of the first one (a teammate's
			// report: that teammate's; a failed one in red)
			const float bubble_top = top + l.bubble_y, bubble_h = l.height - l.bubble_y;
			const Speaker& who = l.own_who ? l.who : who_;
			const Rgba keep = tint;
			if (b.state == Block::State::Failed && !b.agent.empty()) tint = kRed;
			else if (l.own_who) tint = readable(who.r >= 0.0f ? Rgba{ who.r, who.g, who.b, 1.0f } : Rgba{ accent.r, accent.g, accent.b, 1.0f });
			if (l.avatar && who.texture != R_INVALID_ID) Rdraw_image(painter, who.texture, kPadX, top, kAvatarSize, kAvatarSize, 1, 1, 1, 1);
			if (l.box_w > 0.0f) {
				// a message card (macOS: a white card, a hairline, a soft shadow; the speaker's color in a
				// stripe at its left and faint in its fill)
				const bool sel = selected && !any_selection;
				if (!g_dark) {
					rect(l.box_x, bubble_top + 1.0f, l.box_w, bubble_h + 1.0f, 12.0f, Rgba{ 0, 0, 0, 0.035f });
					rect(l.box_x, bubble_top, l.box_w, bubble_h, 12.0f, Rgba{ 1, 1, 1, 1 });
					rect(l.box_x, bubble_top, l.box_w, bubble_h, 12.0f, fade(tint, sel ? 0.10f : 0.035f));
					outline(l.box_x, bubble_top, l.box_w, bubble_h, 12.0f, fade(tint, 0.28f));
				} else {
					rect(l.box_x, bubble_top, l.box_w, bubble_h, 12.0f, fade(tint, sel ? 0.16f : 0.09f));
					outline(l.box_x, bubble_top, l.box_w, bubble_h, 12.0f, fade(tint, 0.30f));
				}
				rect(l.box_x + 1.0f, bubble_top + 10.0f, 2.5f, std::max(0.0f, bubble_h - 20.0f), 1.25f, fade(tint, 0.85f));
			}
			draw_lines(l, top, i);
			tint = keep;
			hits_.push_back({ l.box_x, bubble_top, std::max(l.box_w, 40.0f), bubble_h, i, Action::Select });
			// the mouse on it: a pin that keeps it in the session's clips
			if (hover_text_ == static_cast<int>(i) && on_save_clip && l.box_w > 0.0f) {
				const float pw = 26.0f, ph = 22.0f, px = l.box_x + l.box_w - pw - 6.0f, py = bubble_top + 6.0f;
				rect(px, py, pw, ph, 6.0f, shade(0.45f));
				draw(ui_font_, size_of(Style::Dim), px + 5.0f, py + 3.0f, "\xF0\x9F\x93\x8C", ink(0.9f));
				hits_.push_back({ px, py, pw, ph, i, Action::SaveClip });
			}
			break;
		}
		case Block::Kind::Thinking: {
			const std::string head = std::string(b.collapsed ? "▸ " : "▾ ") + (b.streamed ? "Thinking…" : "Thought");
			const float cx = column_x();
			draw(ui_font_, size_of(Style::Dim), cx, top + 3.0f, "✻", fade(tint, 0.9f));
			draw(ui_font_, size_of(Style::Dim), cx + 16.0f, top + 3.0f, head, dim);
			hits_.push_back({ cx, top, 160.0f, 22.0f, i, Action::Toggle });
			if (!b.collapsed) draw_lines(l, top, i);
			break;
		}
		case Block::Kind::Tool: {
			const Rgba state = b.state == Block::State::Running ? kAmber : b.state == Block::State::Done ? kGreen : kRed;
			rect(l.box_x, top, l.box_w, l.height, 8.0f, ink(hover_ == static_cast<int>(i) ? 0.055f : 0.035f));
			outline(l.box_x, top, l.box_w, l.height, 8.0f, ink(0.08f));
			const float ty = top + std::floor((kToolHeader - text_height(Style::Normal)) * 0.5f);
			float x = l.box_x + kCardPad;
			draw(ui_font_, font_size_, x, ty, tool_glyph(b.state), state);
			x += 18.0f;
			// what it does, in words; the tool's name small and dim at the right
			const std::string tag = short_tool_name(b.tool_name.empty() ? std::string("Tool") : b.tool_name);
			const float tag_w = advance(ui_font_, size_of(Style::Dim), tag);
			const bool expandable = !b.result.empty() || raw_hidden(b);
			const float tag_x = l.box_x + l.box_w - kCardPad - (expandable ? 18.0f : 0.0f) - tag_w;
			draw(ui_font_, size_of(Style::Dim), tag_x, ty + 1.0f, tag, fade(dim, 0.8f));
			const float right = tag_x - 12.0f;
			const std::string& header = header_of(b);
			if (!header.empty() && right > x) {
				const bool file = is_edit_tool(b.tool_name) || b.tool_name == "Read";
				const bool words = !b.label.empty();
				// words in the UI font; a bare argument (no label) in the code font as before
				const Rid font = words ? ui_font_ : code_font_;
				const float size = words ? font_size_ : size_of(Style::Mono);
				const Measure measure = [&](std::string_view piece) { return advance(font, size, piece); };
				const bool path_like = !words && (file || b.tool_name == "Glob" || b.tool_name == "Grep");
				const std::string shown = path_like ? ellipsize_middle(header, right - x, measure) : ellipsize_end(header, right - x, measure);
				Rdraw_push_clip_rect(painter, x, top, right - x, kToolHeader);
				draw(font, size, x, ty + (words ? 0.0f : 1.0f), shown, file ? kCyan : ink(0.9f));
				Rdraw_pop_clip_rect(painter);
				if (file) hits_.push_back({ x, top, std::min(right - x, measure(header)), kToolHeader, i, Action::OpenPath });
			}
			if (expandable) draw(ui_font_, font_size_, l.box_x + l.box_w - kCardPad - 10.0f, ty, b.collapsed ? "▸" : "▾", dim);
			hits_.push_back({ l.box_x, top, l.box_w, kToolHeader, i, Action::Toggle });
			if (!b.collapsed && !l.lines.empty()) {
				rect(l.box_x + 1.0f, top + kToolHeader, l.box_w - 2.0f, 1.0f, 0.0f, ink(0.06f));
				Rdraw_push_clip_rect(painter, l.box_x, top, l.box_w, l.height);
				draw_lines(l, top, i);
				Rdraw_pop_clip_rect(painter);
			}
			break;
		}
		case Block::Kind::Skill: {
			// a compact card of the speaker (a subagent's: its own color): 🧩, who, "Using skill
			// name", its scope as a badge, its state at the right; its description and arguments
			const Rgba keep_tint = tint;
			if (l.own_who) tint = readable(l.who.r >= 0.0f ? Rgba{ l.who.r, l.who.g, l.who.b, 1.0f } : Rgba{ accent.r, accent.g, accent.b, 1.0f });
			const bool hot = hover_ == static_cast<int>(i);
			const float bx = l.box_x, bw = l.box_w, bh = l.height;
			if (!g_dark) {
				rect(bx, top + 1.0f, bw, bh + 1.0f, 10.0f, Rgba{ 0, 0, 0, 0.035f });
				rect(bx, top, bw, bh, 10.0f, Rgba{ 1, 1, 1, 1 });
				rect(bx, top, bw, bh, 10.0f, fade(tint, hot ? 0.07f : 0.03f));
				outline(bx, top, bw, bh, 10.0f, fade(tint, 0.26f));
			} else {
				rect(bx, top, bw, bh, 10.0f, fade(tint, hot ? 0.12f : 0.07f));
				outline(bx, top, bw, bh, 10.0f, fade(tint, 0.28f));
			}
			rect(bx + 1.0f, top + 8.0f, 2.5f, std::max(0.0f, std::min(bh, l.head_h) - 16.0f), 1.25f, fade(tint, 0.85f));
			const float fs = font_size_, ds = size_of(Style::Dim);
			const float lh = line_height(Style::Normal);
			float x = bx + kCardPad + 4.0f;
			float y = top + kCardPad;
			const float ty = y + std::floor((lh - text_height(Style::Normal)) * 0.5f);
			// the state, at the right: loading (amber), loaded (green), failed (red); the chevron when it has a body
			const bool has_body = !b.text.empty();
			const float chevron_w = has_body ? 18.0f : 0.0f;
			const char* state_word = b.state == Block::State::Running ? "loading\xE2\x80\xA6" : b.state == Block::State::Failed ? "failed" : "loaded";
			const Rgba state_color = b.state == Block::State::Running ? kAmber : b.state == Block::State::Failed ? kRed : kGreen;
			const std::string state_text = std::string(tool_glyph(b.state)) + " " + state_word;
			const float state_w = advance(ui_font_, ds, state_text);
			const float right = bx + bw - kCardPad - chevron_w;
			draw(ui_font_, ds, right - state_w, ty + 1.0f, state_text, state_color);
			if (has_body) draw(ui_font_, fs, bx + bw - kCardPad - 10.0f, ty, b.collapsed ? "\xE2\x96\xB8" : "\xE2\x96\xBE", dim);
			const float title_right = right - state_w - 10.0f;
			Rdraw_push_clip_rect(painter, x, top, std::max(0.0f, title_right - x), l.head_h);
			draw(ui_font_, fs, x, ty, "\xF0\x9F\xA7\xA9", ink(0.95f)); // 🧩
			x += advance(ui_font_, fs, "\xF0\x9F\xA7\xA9") + 7.0f;
			// who: the teammate it is, else its subagent_type (an agent outside the team)
			const std::string who_name = l.own_who ? (l.who.via.starts_with("via ") && !l.who.name.empty() ? l.who.name : b.agent) : std::string();
			if (!who_name.empty()) {
				draw(ui_font_, fs, x, ty, who_name, tint);
				x += advance(ui_font_, fs, who_name);
				draw(ui_font_, fs, x, ty, " \xC2\xB7 ", dim);
				x += advance(ui_font_, fs, " \xC2\xB7 ");
			}
			const std::string verb = b.state == Block::State::Running ? "Loading skill " : "Using skill ";
			draw(ui_font_, fs, x, ty, verb, fade(text, 0.85f));
			x += advance(ui_font_, fs, verb);
			const std::string name = (b.skill_slash ? "/" : "") + (b.tool_arg.empty() ? std::string("skill") : b.tool_arg);
			// the name, a touch bolder (drawn twice, a hair apart: the UI font has one weight)
			draw(ui_font_, fs, x, ty, name, ink(0.98f));
			draw(ui_font_, fs, x + 0.45f, ty, name, ink(0.98f));
			x += advance(ui_font_, fs, name) + 8.0f;
			if (!l.skill_scope.empty()) {
				const float pw = advance(ui_font_, ds - 1.0f, l.skill_scope) + 12.0f, ph = ds + 6.0f;
				const float py = y + std::floor((lh - ph) * 0.5f);
				rect(x, py, pw, ph, ph * 0.5f, fade(tint, g_dark ? 0.20f : 0.12f));
				draw(ui_font_, ds - 1.0f, x + 6.0f, py + std::floor((ph - (ds - 1.0f) * 1.2f) * 0.5f), l.skill_scope, g_dark ? fade(tint, 0.95f) : fade(text, 0.75f));
			}
			Rdraw_pop_clip_rect(painter);
			y += lh;
			const Measure dim_measure = [&](std::string_view piece) { return advance(ui_font_, ds, piece); };
			const float tx = bx + kCardPad + 4.0f, tw = bw - 2.0f * kCardPad - 4.0f;
			if (b.state == Block::State::Failed && !b.result.empty()) {
				draw(ui_font_, ds, tx, y + 1.0f, ellipsize_end(b.result.substr(0, b.result.find('\n')), tw, dim_measure), kRed);
				y += line_height(Style::Dim);
			} else if (!l.skill_desc.empty()) {
				draw(ui_font_, ds, tx, y + 1.0f, ellipsize_end(l.skill_desc, tw, dim_measure), dim);
				y += line_height(Style::Dim);
			}
			if (!b.skill_args.empty()) {
				const float ms = size_of(Style::Mono);
				draw(ui_font_, ds, tx, y + 1.0f, "args", fade(dim, 0.8f));
				const float ax = tx + advance(ui_font_, ds, "args") + 8.0f;
				const Measure mono = [&](std::string_view piece) { return advance(code_font_, ms, piece); };
				std::string one = b.skill_args;
				std::replace(one.begin(), one.end(), '\n', ' ');
				draw(code_font_, ms, ax, y + 1.0f, ellipsize_end(one, tx + tw - ax, mono), fade(text, 0.80f));
			}
			// a click: its sheet; the chevron opens the body in place
			hits_.push_back({ bx, top, bw, l.head_h, i, on_open_skill ? Action::OpenSkill : Action::Toggle });
			if (has_body) hits_.push_back({ bx + bw - kCardPad - 22.0f, top, kCardPad + 22.0f, l.head_h, i, Action::Toggle });
			if (!b.collapsed && !l.lines.empty()) {
				rect(bx + 1.0f, top + l.head_h, bw - 2.0f, 1.0f, 0.0f, ink(0.06f));
				Rdraw_push_clip_rect(painter, bx, top, bw, l.height);
				draw_lines(l, top, i);
				Rdraw_pop_clip_rect(painter);
				hits_.push_back({ bx, top + l.head_h, bw, l.height - l.head_h, i, Action::Select });
			}
			tint = keep_tint;
			break;
		}
		case Block::Kind::Approval: {
			// a bubble of the speaker who asks, in its color (a subagent's: its own); the answers as buttons in it
			const bool pending = b.answer == Block::Answer::Pending;
			const Rgba keep_tint = tint;
			struct Restore {
				Rgba& t;
				Rgba v;
				~Restore() { t = v; }
			} restore{ tint, keep_tint };
			if (l.own_who && l.who.r >= 0.0f) tint = readable(Rgba{ l.who.r, l.who.g, l.who.b, 1.0f });
			if (l.avatar && l.who.texture != R_INVALID_ID) Rdraw_image(painter, l.who.texture, kPadX, top, kAvatarSize, kAvatarSize, 1, 1, 1, 1);
			rect(l.box_x, top, l.box_w, l.height, 14.0f, pending ? fade(tint, 0.13f) : fade(tint, 0.05f));
			outline(l.box_x, top, l.box_w, l.height, 14.0f, pending ? fade(tint, 0.50f) : fade(tint, 0.20f));
			draw_lines(l, top, i);
			const bool ask = b.tool_name == kAskTool;
			auto button = [&](float bx, float by, float w, const char* label, bool primary) {
				rect(bx, by, w, kButtonH, 7.0f, primary ? fade(tint, 0.85f) : ink(0.07f));
				if (!primary) outline(bx, by, w, kButtonH, 7.0f, ink(0.14f));
				draw(ui_font_, font_size_, bx + 12.0f, by + std::floor((kButtonH - text_height(Style::Normal)) * 0.5f), label,
					primary ? (g_dark ? Rgba{ 0.03f, 0.05f, 0.08f, 1.0f } : Rgba{ 1, 1, 1, 1 }) : text);
			};
			if (ask && pending) {
				// the options of each question (a click picks; one question with one choice: sent at once)
				const std::vector<AskQuestion> questions = ask_questions(b.input_json);
				const auto picked_it = picked_.find(b.request_id);
				auto is_picked = [&](int q, int o) {
					return picked_it != picked_.end() && static_cast<size_t>(q) < picked_it->second.size() &&
						static_cast<size_t>(o) < picked_it->second[static_cast<size_t>(q)].size() && picked_it->second[static_cast<size_t>(q)][static_cast<size_t>(o)];
				};
				for (const Layout::Choice& c : l.choices) {
					const float cy = top + c.y;
					if (c.option == -1) {
						button(c.x, cy, c.w, "Send", true);
						hits_.push_back({ c.x, cy, c.w, c.h, i, Action::Send });
						continue;
					}
					if (c.option == -2) {
						button(c.x, cy, c.w, "Other answer\xE2\x80\xA6", false);
						hits_.push_back({ c.x, cy, c.w, c.h, i, Action::Other });
						// Skip, at the right of the row
						const float sw = advance(ui_font_, font_size_, "Skip") + 24.0f;
						button(l.box_x + l.box_w - kCardPad - sw, cy, sw, "Skip", false);
						hits_.push_back({ l.box_x + l.box_w - kCardPad - sw, cy, sw, kButtonH, i, Action::Deny });
						continue;
					}
					if (static_cast<size_t>(c.question) >= questions.size()) continue;
					const AskQuestion& q = questions[static_cast<size_t>(c.question)];
					if (static_cast<size_t>(c.option) >= q.options.size()) continue;
					const AskOption& o = q.options[static_cast<size_t>(c.option)];
					const bool on = is_picked(c.question, c.option);
					const bool hot = hover_ == static_cast<int>(i);
					rect(c.x, cy, c.w, c.h, 8.0f, on ? fade(tint, 0.32f) : ink(hot ? 0.06f : 0.04f));
					outline(c.x, cy, c.w, c.h, 8.0f, on ? fade(tint, 0.85f) : o.recommended ? fade(tint, 0.55f) : ink(0.10f));
					// a box for several choices, a dot for one
					const float mx = c.x + 10.0f, my = cy + 8.0f;
					if (q.multi) {
						outline(mx, my, 12.0f, 12.0f, 3.0f, on ? tint : fade(text, 0.5f));
						if (on) rect(mx + 3.0f, my + 3.0f, 6.0f, 6.0f, 1.5f, tint);
					} else {
						outline(mx, my, 12.0f, 12.0f, 6.0f, on ? tint : fade(text, 0.5f));
						if (on) rect(mx + 3.0f, my + 3.0f, 6.0f, 6.0f, 3.0f, tint);
					}
					const float lx = mx + 20.0f;
					draw(ui_font_, font_size_, lx, cy + 4.0f, o.label, ink(0.95f));
					if (o.recommended) {
						const float rx = lx + advance(ui_font_, font_size_, o.label) + 8.0f;
						draw(ui_font_, size_of(Style::Dim), rx, cy + 5.0f, "recommended", tint);
					}
					if (!o.description.empty()) {
						const Measure measure = [&](std::string_view piece) { return advance(ui_font_, size_of(Style::Dim), piece); };
						draw(ui_font_, size_of(Style::Dim), lx, cy + kButtonH - 6.0f, ellipsize_end(o.description, c.w - (lx - c.x) - 8.0f, measure), dim);
					}
					hits_.push_back({ c.x, cy, c.w, c.h, i, Action::Pick, c.question * 256 + c.option });
				}
				break;
			}
			const float by = top + l.height - kCardPad - kButtonH;
			float bx = l.box_x + kCardPad;
			if (pending) {
				struct Choice {
					const char* label;
					Action action;
					bool primary;
				};
				const bool elicit = b.request_kind == "elicitation";
				for (const Choice& c : { Choice{ elicit ? "Accept" : "Allow once", Action::Allow, true }, Choice{ "Always allow...", Action::Always, false },
						 Choice{ elicit ? "Decline" : "Deny", Action::Deny, false } }) {
					if (elicit && c.action == Action::Always) continue; // nothing to keep as a rule
					const float w = advance(ui_font_, font_size_, c.label) + 24.0f;
					button(bx, by, w, c.label, c.primary);
					hits_.push_back({ bx, by, w, kButtonH, i, c.action });
					bx += w + 8.0f;
				}
			} else {
				const char* said = ask && b.answer == Block::Answer::Allowed ? "✓ Answered"
					: ask && b.answer == Block::Answer::Denied ? "· Skipped"
					: b.answer == Block::Answer::Allowed ? "✓ Allowed once"
					: b.answer == Block::Answer::AlwaysAllowed ? "✓ Always allowed"
					: b.answer == Block::Answer::Denied ? "✕ Denied" : "· Expired";
				const Rgba c = ask && b.answer == Block::Answer::Denied ? dim : b.answer == Block::Answer::Denied ? kRed : b.answer == Block::Answer::Expired ? dim : kGreen;
				// answered by one of the editor's rules: which one
				const std::string shown = !ask && !b.result.empty() ? std::string(b.answer == Block::Answer::Denied ? "✕ Denied" : "✓ Allowed") + " by " + b.result : std::string(said);
				draw(ui_font_, font_size_, bx, by + 4.0f, shown.c_str(), c);
			}
			break;
		}
		case Block::Kind::Result:
			rect(column_x(), top - kGap * 0.5f, width - kPadX - column_x(), 1.0f, 0.0f, ink(0.06f));
			draw_lines(l, top, i);
			break;
		case Block::Kind::Notice:
			draw_lines(l, top, i);
			break;
		case Block::Kind::Error:
			rect(l.box_x, top - 4.0f, l.box_w, l.height + 4.0f, 8.0f, fade(kRed, 0.08f));
			outline(l.box_x, top - 4.0f, l.box_w, l.height + 4.0f, 8.0f, fade(kRed, 0.35f));
			draw_lines(l, top, i);
			break;
		}
	};
	for (size_t i = first; i < blocks.size(); ++i) {
		const float top = offsets_[i] - scroll_;
		if (top > height) break;
		if (row_top_[i] >= 0.0f) paint_group_row(static_cast<size_t>(group_at_[i]), row_top_[i] - scroll_);
		if (hidden(i)) {
			paint_footer(i);
			continue;
		}
		paint_block(i, top);
		paint_footer(i);
	}

	// the pipelines waited on, under their turns
	card_actions_.clear();
	const CardPaint card_paint{ painter, text, dim, tint };
	{
		const float cw = std::min(560.0f, std::max(160.0f, width - column_x() - kPadX));
		for (const auto& [top, c] : card_tops_) {
			const float cy = top - scroll_;
			if (cy > height || cy + 400.0f < 0.0f) continue;
			paint_card(c, column_x(), cy, cw, false, &card_paint);
		}
	}

	// the live bubbles: who thinks, works, writes or waits now (each in its own color)
	{
		float y = live_top_ - scroll_;
		const float fs = size_of(Style::Dim);
		const float plan_line = line_height(Style::Dim) + 2.0f;
		for (size_t k = 0; k < live_.size() && k < live_heights_.size(); ++k) {
			const LiveRow& r = live_[k];
			const float h = live_heights_[k];
			if (h <= 0.0f) continue;
			if (y > height) break;
			if (y + h >= 0.0f) {
				Rgba c = r.r >= 0.0f ? Rgba{ r.r, r.g, r.b, 1.0f } : tint;
				const float lum = 0.2126f * c.r + 0.7152f * c.g + 0.0722f * c.b;
				if (lum < 0.30f) {
					const float q = (0.30f - lum) / std::max(0.01f, 1.0f - lum);
					c = Rgba{ c.r + (1.0f - c.r) * q, c.g + (1.0f - c.g) * q, c.b + (1.0f - c.b) * q, 1.0f };
				}
				if (r.texture != R_INVALID_ID) Rdraw_image(painter, r.texture, kPadX, y - r.bob + (r.plan.empty() ? 0.0f : 2.0f), kAvatarSize, kAvatarSize, 1, 1, 1, 1);
				const Rgba line_color = r.state == LiveRow::State::WaitingYou ? kAmber : r.state == LiveRow::State::Failed ? kRed
					: r.state == LiveRow::State::Done ? kGreen : fade(text, 0.92f);
				const std::string head = r.name + "  ";
				float w = advance(ui_font_, fs, head) + advance(ui_font_, font_size_, r.line) + 2.0f * kLivePad + 4.0f;
				for (const LiveRow::Step& st : r.plan) w = std::max(w, advance(ui_font_, fs, "\xE2\x97\x8B  " + st.text) + 2.0f * kLivePad + 8.0f);
				for (const LiveRow::Sub& sb : r.subs) w = std::max(w, advance(ui_font_, fs, "\xE2\x97\x8B  " + sb.text) + 2.0f * kLivePad + 24.0f);
				// the notice's buttons: its own, else a stall's Resume / Stop
				std::vector<LiveRow::NoticeAction> buttons = r.actions;
				if (buttons.empty()) buttons = { { "resume", "Resume", false, false }, { "stop", "Stop", true, false } };
				const std::string notice_text = (r.notice_icon.empty() ? std::string("\xE2\x9A\xA0") : r.notice_icon) + "  " + r.notice;
				if (!r.notice.empty()) {
					float bw = 0.0f;
					for (const auto& b : buttons) bw += advance(ui_font_, fs, b.label) + 14.0f + 6.0f;
					w = std::max(w, advance(ui_font_, fs, notice_text) + bw + 2.0f * kLivePad + 16.0f);
				}
				const float room_w = std::max(120.0f, width - kPadX - column_x() - 8.0f);
				// a pipeline card inside: the width it was measured at
				if (!r.cards.empty()) w = std::max(w, std::min(560.0f, room_w));
				for (const auto& [block, row] : embed_row_) {
					if (row == k && block < layouts_.size()) w = std::max(w, layouts_[block].box_w + 2.0f * kLivePad);
				}
				w = std::min(w, room_w);
				const float x = column_x();
				const Rgba fill = r.state == LiveRow::State::WaitingYou ? fade(kAmber, 0.12f) : fade(c, 0.12f);
				const Rgba border = r.state == LiveRow::State::WaitingYou ? fade(kAmber, 0.45f) : fade(c, 0.40f);
				rect(x, y, w, h, 14.0f, fill);
				outline(x, y, w, h, 14.0f, border);
				const float ty = y + kLivePad + 1.0f;
				draw(ui_font_, fs, x + kLivePad + 2.0f, ty + 1.0f, head, c);
				{
					// the line fitted to the bubble: long paths and commands never run past it
					const float room = w - 2.0f * kLivePad - 4.0f - advance(ui_font_, fs, head);
					const Measure measure = [&](std::string_view piece) { return advance(ui_font_, font_size_, piece); };
					draw(ui_font_, font_size_, x + kLivePad + 2.0f + advance(ui_font_, fs, head), ty - 1.0f, ellipsize_end(r.line, room, measure), line_color);
				}
				// a click on the line of a one-task bubble opens that task
				if (!r.line_key.empty() && !conversation_->blocks().empty()) {
					live_keys_.push_back(r.line_key);
					const int key_index = static_cast<int>(live_keys_.size() - 1);
					hits_.push_back({ x, y, w, line_height(Style::Normal) + 2.0f * kLivePad, conversation_->size() - 1, Action::OpenTask, key_index });
					// a bubble that is one task: its ✕ at the top right
					if (r.line_stoppable) {
						const float bh = line_height(Style::Normal);
						if (r.line_stopping) {
							const float sw = advance(ui_font_, fs, "stopping\xE2\x80\xA6");
							draw(ui_font_, fs, x + w - kLivePad - sw, ty, "stopping\xE2\x80\xA6", kAmber);
						} else {
							const float sx = x + w - kLivePad - 20.0f;
							rect(sx, ty - 1.0f, 20.0f, bh, 5.0f, fade(kRed, 0.10f));
							outline(sx, ty - 1.0f, 20.0f, bh, 5.0f, fade(kRed, 0.40f));
							draw(ui_font_, fs - 1.0f, sx + 6.0f, ty + 1.0f, "\xE2\x9C\x95", kRed);
							hits_.push_back({ sx, ty - 1.0f, 20.0f, bh, conversation_->size() - 1, Action::StopTask, key_index });
						}
					}
				}
				float sy = ty + line_height(Style::Normal) + 2.0f;
				if (!r.notice.empty()) {
					// stalled (or asleep): what it seems, and what to do about it
					const float ny = sy + 2.0f;
					float bx = x + w - kLivePad;
					for (size_t i = buttons.size(); i-- > 0;) {
						const auto& b = buttons[i];
						const float bw = advance(ui_font_, fs, b.label) + 14.0f;
						bx -= bw;
						const Rgba bc = b.danger ? kRed : kAmber;
						Rdraw_rect(painter, bx, ny - 1.0f, bw, plan_line, 6.0f, bc.r, bc.g, bc.b, b.primary ? 0.85f : 0.16f);
						Rdraw_rect_outline(painter, bx, ny - 1.0f, bw, plan_line, 6.0f, 1.0f, bc.r, bc.g, bc.b, 0.45f);
						draw(ui_font_, fs, bx + 7.0f, ny, b.label, b.primary ? Rgba{ 1.0f, 1.0f, 1.0f, 1.0f } : bc);
						if (!conversation_->blocks().empty()) {
							notice_ids_.push_back(b.id);
							hits_.push_back({ bx, ny - 1.0f, bw, plan_line, conversation_->size() - 1, Action::Stall, static_cast<int>(notice_ids_.size() - 1) });
						}
						bx -= 6.0f;
					}
					const Measure measure = [&](std::string_view piece) { return advance(ui_font_, fs, piece); };
					draw(ui_font_, fs, x + kLivePad + 2.0f, ny, ellipsize_end(notice_text, bx - x - kLivePad - 6.0f, measure), kAmber);
					sy += plan_line + 6.0f;
				}
				static const char* const kSpin[] = { "\xE2\x97\x90", "\xE2\x97\x93", "\xE2\x97\x91", "\xE2\x97\x92" }; // ◐◓◑◒
				for (const LiveRow::Sub& sb : r.subs) {
					const char* glyph = sb.status == 2 ? "\xE2\x9C\x93" : sb.status == 3 ? "\xE2\x9C\x95" : sb.status == 4 ? "\xE2\x97\x86" : kSpin[r.frame % 4];
					const Rgba gc = sb.status == 2 ? kGreen : sb.status == 3 ? kRed : sb.status == 4 ? kAmber : c;
					draw(ui_font_, fs, x + kLivePad + 10.0f, sy, glyph, gc);
					// a running task can be stopped alone: a small ✕ at the right of its line ("stopping…" once asked)
					const bool can_stop = sb.stoppable && (sb.status == 1 || sb.status == 4) && !sb.key.empty() && !conversation_->blocks().empty();
					const float stop_w = can_stop ? (sb.stopping ? advance(ui_font_, fs, "stopping\xE2\x80\xA6") + 12.0f : 22.0f) : 0.0f;
					const float maxw = w - 2.0f * kLivePad - 30.0f - stop_w;
					const Measure measure = [&](std::string_view piece) { return advance(ui_font_, fs, piece); };
					draw(ui_font_, fs, x + kLivePad + 28.0f, sy, ellipsize_end(sb.text, maxw, measure), sb.status == 2 ? dim : fade(text, 0.88f));
					if (!sb.key.empty() && !conversation_->blocks().empty()) {
						live_keys_.push_back(sb.key);
						const int key_index = static_cast<int>(live_keys_.size() - 1);
						hits_.push_back({ x, sy, w - stop_w, plan_line, conversation_->size() - 1, Action::OpenTask, key_index });
						if (can_stop) {
							const float sx = x + w - kLivePad - stop_w;
							if (sb.stopping) {
								draw(ui_font_, fs, sx + 6.0f, sy, "stopping\xE2\x80\xA6", kAmber);
							} else {
								rect(sx, sy - 1.0f, 20.0f, plan_line - 2.0f, 5.0f, fade(kRed, 0.10f));
								outline(sx, sy - 1.0f, 20.0f, plan_line - 2.0f, 5.0f, fade(kRed, 0.40f));
								draw(ui_font_, fs - 1.0f, sx + 6.0f, sy, "\xE2\x9C\x95", kRed);
								hits_.push_back({ sx, sy - 1.0f, 20.0f, plan_line - 2.0f, conversation_->size() - 1, Action::StopTask, key_index });
							}
						}
					}
					sy += plan_line;
				}
				if (!r.plan.empty()) {
					float py = sy + 2.0f;
					if (!r.plan_title.empty()) draw(ui_font_, fs, x + kLivePad + 2.0f, py, r.plan_title, dim);
					else py -= plan_line;
					for (const LiveRow::Step& st : r.plan) {
						py += plan_line;
						const char* glyph = st.status == 2 ? "\xE2\x9C\x93" : st.status == 1 ? "\xE2\x97\x90" : "\xE2\x97\x8B";
						const Rgba gc = st.status == 2 ? kGreen : st.status == 1 ? kCyan : dim;
						draw(ui_font_, fs, x + kLivePad + 2.0f, py, glyph, gc);
						const Measure measure = [&](std::string_view piece) { return advance(ui_font_, fs, piece); };
						draw(ui_font_, fs, x + kLivePad + 20.0f, py, ellipsize_end(st.text, w - 2.0f * kLivePad - 22.0f, measure),
							st.status == 1 ? kCyan : st.status == 2 ? dim : fade(text, 0.85f));
					}
				}
				// its prompts waiting for you: their cards inside it, where the layout put them
				for (const auto& [block, top_in] : embed_y_) {
					const auto row = embed_row_.find(block);
					if (row != embed_row_.end() && row->second == k && block < blocks.size()) paint_block(block, y + top_in);
				}
				if (!r.cards.empty()) {
					// the cards at the bottom of the bubble (measured as in the layout)
					const float cw = std::min(560.0f, room_w) - 2.0f * kLivePad;
					float cards_h = 2.0f;
					for (const ci::Card& cd : r.cards) cards_h += paint_card(cd, 0.0f, 0.0f, cw, true, nullptr) + 6.0f;
					float cy = y + h - cards_h;
					const CardPaint tinted{ painter, text, dim, c };
					for (const ci::Card& cd : r.cards) cy += paint_card(cd, x + kLivePad, cy, cw, true, &tinted) + 6.0f;
				}
			}
			y += h + 6.0f;
		}
	}

	// scroll bar
	const float max = max_scroll();
	if (max > 0.0f) {
		const float content = content_height();
		const float thumb_h = std::max(28.0f, height * height / content);
		const float thumb_y = scroll_ / max * (height - thumb_h);
		Rdraw_rect(painter, width - 8.0f, thumb_y + 2.0f, 5.0f, thumb_h - 4.0f, 2.5f, text.r, text.g, text.b, dragging_thumb_ ? 0.45f : 0.2f);
	}
}

// ---------------------------------------------------------------------------
//  Input
// ---------------------------------------------------------------------------

int ChatView::on_event(Rid, const REvent* event, void* user_data) {
	return static_cast<ChatView*>(user_data)->handle(*event) ? R_TRUE : R_FALSE;
}

bool ChatView::handle(const REvent& event) {
	if (!conversation_) return false;
	auto hit_at = [&](float x, float y) -> const Hit* {
		// the most specific region (buttons and links come after the block's own region)
		const Hit* found = nullptr;
		for (const Hit& h : hits_) {
			if (x >= h.x && x < h.x + h.w && y >= h.y && y < h.y + h.h) {
				if (!found || h.action != Action::Select || found->action == Action::Select) found = &h;
			}
		}
		return found;
	};
	const bool mod = (event.modifiers & kMod) != 0;
	switch (event.type) {
	case R_EVENT_MOUSE_DOWN: {
		if (on_press) on_press();
		if (event.button == R_MOUSE_RIGHT) {
			Rwidget_focus(widget_);
			open_context_menu(event);
			return true;
		}
		if (event.button != R_MOUSE_LEFT) return false;
		Rwidget_focus(widget_);
		const float max = max_scroll();
		if (max > 0.0f && event.local_x > width_ - 12.0f) {
			dragging_thumb_ = true;
			const float thumb_h = std::max(28.0f, height_ * height_ / content_height());
			const float thumb_y = scroll_ / max * (height_ - thumb_h);
			thumb_grab_ = event.local_y - thumb_y;
			if (thumb_grab_ < 0.0f || thumb_grab_ > thumb_h) thumb_grab_ = thumb_h * 0.5f;
			return true;
		}
		const Hit* h = hit_at(event.local_x, event.local_y);
		pending_open_ = false;
		if (h && h->action != Action::Select && h->action != Action::OpenPath && h->action != Action::OpenLink) {
			// buttons: act at once, no selection
			Block& b = conversation_->block(h->block);
			switch (h->action) {
			case Action::SaveClip:
				if (on_save_clip) on_save_clip(h->block, source_of(b));
				break;
			case Action::Pipeline: {
				if (h->index >= 0 && static_cast<size_t>(h->index) < card_actions_.size() && on_pipeline) {
					const auto [key, what] = card_actions_[static_cast<size_t>(h->index)];
					on_pipeline(key, what);
				}
				break;
			}
			case Action::Stall:
				if (on_stall && h->index >= 0 && static_cast<size_t>(h->index) < notice_ids_.size()) on_stall(notice_ids_[static_cast<size_t>(h->index)]);
				break;
			case Action::StopTask: {
				if (h->index >= 0 && static_cast<size_t>(h->index) < live_keys_.size() && on_stop_task) {
					const std::string key = live_keys_[static_cast<size_t>(h->index)];
					on_stop_task(key);
				}
				break;
			}
			case Action::OpenTask: {
				if (h->index >= 0 && static_cast<size_t>(h->index) < live_keys_.size()) {
					const std::string key = live_keys_[static_cast<size_t>(h->index)];
					if (on_task_menu) on_task_menu(key);
					else if (on_open_task) on_open_task(key);
				}
				break;
			}
			case Action::ToggleTurn: {
				// its steps and thoughts, opened under the answer (kept while the view lives)
				if (h->index >= 0 && static_cast<size_t>(h->index) < turns_.size()) {
					const size_t key = turns_[static_cast<size_t>(h->index)].first;
					if (!open_turns_.erase(key)) open_turns_.insert(key);
				}
				stick_bottom_ = false;
				break;
			}
			case Action::ToggleGroup: {
				// open / closed, kept while the view lives (by the first step's id: it stays when steps are added)
				const std::string& key = b.tool_id;
				if (!open_groups_.erase(key)) open_groups_.insert(key);
				stick_bottom_ = false;
				break;
			}
			case Action::OpenSkill:
				if (on_open_skill) on_open_skill(h->block);
				break;
			case Action::Toggle:
				if (!(b.kind == Block::Kind::Tool && b.result.empty() && !raw_hidden(b))) {
					b.collapsed = !b.collapsed;
					if (b.kind == Block::Kind::Text) ++b.revision; // a bot's report raw / friendly: its source changed
					stick_bottom_ = false;
				}
				break;
			case Action::Allow:
				// a question is answered in its dialog, not allowed as is (Claude would get no answer)
				if (b.tool_name == kAskTool) {
					if (on_ask) on_ask(h->block);
				} else if (on_answer) {
					on_answer(h->block, Block::Answer::Allowed);
				}
				break;
			case Action::Always:
				if (on_answer) on_answer(h->block, Block::Answer::AlwaysAllowed);
				break;
			case Action::Pick: {
				// a question's option: picked (one choice: the others unpicked); one question with
				// one choice is answered at once
				const std::vector<AskQuestion> questions = ask_questions(b.input_json);
				const int q = h->index / 256, o = h->index % 256;
				if (static_cast<size_t>(q) >= questions.size() || static_cast<size_t>(o) >= questions[static_cast<size_t>(q)].options.size()) break;
				auto& picks = picked_[b.request_id];
				picks.resize(questions.size());
				for (size_t k = 0; k < questions.size(); ++k) picks[k].resize(questions[k].options.size(), false);
				auto& row = picks[static_cast<size_t>(q)];
				if (questions[static_cast<size_t>(q)].multi) row[static_cast<size_t>(o)] = !row[static_cast<size_t>(o)];
				else {
					std::fill(row.begin(), row.end(), false);
					row[static_cast<size_t>(o)] = true;
				}
				layouts_[h->block].revision = UINT32_MAX; // a preview may show
				if (questions.size() == 1 && !questions[0].multi && on_answer_questions)
					on_answer_questions(h->block, { { questions[0].question, ask_answer(questions[0], { static_cast<size_t>(o) }, "") } });
				break;
			}
			case Action::Send: {
				const std::vector<AskQuestion> questions = ask_questions(b.input_json);
				const auto it = picked_.find(b.request_id);
				std::vector<std::pair<std::string, std::string>> answers;
				for (size_t k = 0; k < questions.size(); ++k) {
					std::vector<size_t> chosen;
					if (it != picked_.end() && k < it->second.size()) {
						for (size_t o = 0; o < it->second[k].size(); ++o) {
							if (it->second[k][o]) chosen.push_back(o);
						}
					}
					if (!chosen.empty()) answers.emplace_back(questions[k].question, ask_answer(questions[k], chosen, ""));
				}
				if (!answers.empty() && on_answer_questions) on_answer_questions(h->block, std::move(answers));
				break;
			}
			case Action::Other:
				if (on_ask) on_ask(h->block); // a typed answer: the dialog
				break;
			case Action::Deny:
				if (on_answer) on_answer(h->block, Block::Answer::Denied);
				break;
			case Action::OpenImage:
				if (on_open_image && h->block < conversation_->size()) {
					const auto& images = conversation_->blocks()[h->block].images;
					if (h->index >= 0 && static_cast<size_t>(h->index) < images.size()) on_open_image(images[static_cast<size_t>(h->index)]);
				}
				break;
			default: break;
			}
			refresh();
			return true;
		}
		if (h && (h->action == Action::OpenPath || h->action == Action::OpenLink)) {
			// opened on release, unless the mouse drags (then it selects)
			pending_ = *h;
			pending_open_ = true;
			pending_other_pane_ = mod; // Mod held when pressed: the other pane
		}
		const Pos at = pos_at(event.local_x, event.local_y);
		selected_ = h ? static_cast<int>(h->block) : static_cast<int>(at.block);
		if (event.modifiers & R_MOD_SHIFT) {
			caret_ = at;
		} else if (event.clicks >= 3) {
			select_line(at);
		} else if (event.clicks == 2) {
			select_word(at);
		} else {
			anchor_ = caret_ = at;
		}
		selecting_ = true;
		dragged_ = false;
		press_x_ = event.local_x;
		press_y_ = event.local_y;
		refresh();
		return true;
	}
	case R_EVENT_MOUSE_MOVE: {
		if (dragging_thumb_) {
			const float max = max_scroll();
			const float thumb_h = std::max(28.0f, height_ * height_ / std::max(1.0f, content_height()));
			const float track = std::max(1.0f, height_ - thumb_h);
			scroll_ = std::clamp((event.local_y - thumb_grab_) / track * max, 0.0f, max);
			stick_bottom_ = scroll_ >= max - 2.0f;
			refresh();
			return true;
		}
		if (selecting_) {
			if (!dragged_ && std::abs(event.local_x - press_x_) + std::abs(event.local_y - press_y_) > 4.0f) dragged_ = true;
			if (dragged_) {
				pending_open_ = false;
				// past the top or bottom edge: the view follows
				if (event.local_y < 0.0f) scroll_ += event.local_y * 0.5f;
				else if (event.local_y > height_) scroll_ += (event.local_y - height_) * 0.5f;
				clamp_scroll();
				stick_bottom_ = scroll_ >= max_scroll() - 2.0f;
				const Pos at = pos_at(event.local_x, std::clamp(event.local_y, 0.0f, height_ - 1.0f));
				if (at != caret_) {
					caret_ = at;
					refresh();
				}
			}
			return true;
		}
		const Hit* h = hit_at(event.local_x, event.local_y);
		const bool clickable = h && h->action != Action::Select;
		Rwidget_set_cursor(widget_, clickable ? R_CURSOR_HAND : (h ? R_CURSOR_IBEAM : R_CURSOR_ARROW));
		const int group = h && h->action == Action::ToggleGroup ? static_cast<int>(h->block) : -1;
		const int over = h && group < 0 && (conversation_->blocks()[h->block].kind == Block::Kind::Tool || conversation_->blocks()[h->block].kind == Block::Kind::Skill)
			? static_cast<int>(h->block) : -1;
		if (group != hover_group_) {
			hover_group_ = group;
			refresh();
		}
		{
			const int text_over = h && h->block < conversation_->size() && conversation_->blocks()[h->block].kind == Block::Kind::Text
				? static_cast<int>(h->block) : -1;
			if (text_over != hover_text_) {
				hover_text_ = text_over;
				refresh();
			}
		}
		const int link_block = h && h->action == Action::OpenLink ? static_cast<int>(h->block) : -1;
		const int link = h && h->action == Action::OpenLink ? h->index : -1;
		if (over != hover_ || link_block != hover_link_block_ || link != hover_link_) {
			hover_ = over;
			hover_link_block_ = link_block;
			hover_link_ = link;
			refresh();
		}
		return false;
	}
	case R_EVENT_MOUSE_UP:
		if (dragging_thumb_) {
			dragging_thumb_ = false;
			refresh();
			return true;
		}
		if (selecting_) {
			selecting_ = false;
			if (pending_open_ && !dragged_) {
				pending_open_ = false;
				anchor_ = caret_; // a click on a link is not a selection
				const Hit h = pending_;
				if (h.block < conversation_->size()) {
					const Block& b = conversation_->blocks()[h.block];
					if (h.action == Action::OpenPath) {
						if (on_open_path) on_open_path(b.tool_arg);
					} else if (h.block < layouts_.size() && h.index >= 0 && static_cast<size_t>(h.index) < layouts_[h.block].links.size()) {
						const Layout::Link& link = layouts_[h.block].links[static_cast<size_t>(h.index)];
						// a web link: the embedded browser or the system's (src/browser/links: the setting, Mod+click the other)
						if (link.url.starts_with("odin-details:")) toggle_details(h.block);
						else if (link.url.starts_with("odin-diff:")) {
							if (on_open_diff) on_open_diff(link.url.substr(10));
						} else if (!link.url.empty() && !browser::open_link(link.url, (event.modifiers & (R_MOD_CTRL | R_MOD_SUPER)) != 0))
							Ropen_url(link.url.c_str());
						else if (on_open_location) on_open_location(link.path, link.line, link.column, link.end_line, pending_other_pane_);
					}
				}
				refresh();
			}
			return true;
		}
		return false;
	case R_EVENT_MOUSE_WHEEL: {
		if (fit_) return false; // the list around it scrolls
		const float unit = event.wheel_precise ? 48.0f : line_height(Style::Normal) * 3.0f;
		scroll_ -= event.wheel_y * unit;
		clamp_scroll();
		stick_bottom_ = scroll_ >= max_scroll() - 2.0f;
		refresh();
		return true;
	}
	case R_EVENT_KEY_DOWN: {
		const float page = std::max(40.0f, height_ - 60.0f);
		switch (event.key) {
		case R_KEY_PAGE_UP: scroll_ -= page; break;
		case R_KEY_PAGE_DOWN: scroll_ += page; break;
		case R_KEY_UP: scroll_ -= 40.0f; break;
		case R_KEY_DOWN: scroll_ += 40.0f; break;
		case R_KEY_HOME: scroll_ = 0.0f; break;
		case R_KEY_END: scroll_ = max_scroll(); break;
		case R_KEY_A:
			if (!mod) return false;
			select_all();
			return true;
		case R_KEY_C:
			if (!mod) return false;
			if (has_selection()) {
				copy_selection();
				return true;
			}
			if (selected_ >= 0 && static_cast<size_t>(selected_) < conversation_->size()) {
				const Block& b = conversation_->blocks()[static_cast<size_t>(selected_)];
				const std::string copy = b.kind == Block::Kind::Tool ? b.tool_arg + "\n" + b.result : source_of(b);
				Rclipboard_set_text(copy.c_str());
				return true;
			}
			return false;
		case R_KEY_ENTER:
		case R_KEY_SPACE: {
			// a bot's report: its details open / fold (the selected one, else the newest)
			if (mod) return false;
			size_t pick = SIZE_MAX;
			if (selected_ >= 0 && static_cast<size_t>(selected_) < conversation_->size() && !conversation_->blocks()[static_cast<size_t>(selected_)].expanded.empty())
				pick = static_cast<size_t>(selected_);
			for (size_t k = conversation_->size(); pick == SIZE_MAX && k-- > 0;) {
				if (!conversation_->blocks()[k].expanded.empty()) pick = k;
			}
			if (pick == SIZE_MAX) return false;
			toggle_details(pick);
			return true;
		}
		case R_KEY_ESCAPE:
			if (!has_selection()) return false;
			anchor_ = caret_;
			refresh();
			return true;
		default: return false;
		}
		clamp_scroll();
		stick_bottom_ = scroll_ >= max_scroll() - 2.0f;
		refresh();
		return true;
	}
	default: return false;
	}
}

// ---------------------------------------------------------------------------
//  Selection
// ---------------------------------------------------------------------------

void ChatView::toggle_details(size_t index) {
	if (!conversation_ || index >= conversation_->size()) return;
	Block& b = conversation_->block(index);
	if (b.expanded.empty()) return;
	b.collapsed = !b.collapsed;
	++b.revision; // its source changed: laid out again (only it grows / shrinks; what is above stays)
	if (anchor_.block == index || caret_.block == index) anchor_ = caret_ = {}; // offsets of the other text
	selected_ = static_cast<int>(index);
	stick_bottom_ = false;
	if (on_details) on_details(index, !b.collapsed);
	refresh();
}

std::string ChatView::source_of(const Block& block) {
	switch (block.kind) {
	case Block::Kind::Tool: return block.result;
	case Block::Kind::Approval: return block.tool_arg + "\n" + block.text;
	case Block::Kind::Text: return !block.collapsed && !block.expanded.empty() ? block.expanded : block.text; // a bot's report, its details open
	default: return block.text;
	}
}

// the source byte under a point of the widget (the nearest one)
ChatView::Pos ChatView::pos_at(float x, float y) const {
	Pos pos;
	if (!conversation_ || layouts_.empty() || offsets_.size() < 2) return pos;
	const float cy = y + scroll_;
	const size_t n = layouts_.size();
	size_t i = static_cast<size_t>(std::upper_bound(offsets_.begin(), offsets_.end() - 1, cy) - offsets_.begin());
	i = i > 0 ? i - 1 : 0;
	i = std::min(i, n - 1);
	pos.block = i;
	const Layout& l = layouts_[i];
	const float ly = cy - offsets_[i];
	// selectable lines only
	const Line* first = nullptr;
	const Line* last = nullptr;
	const Line* hit = nullptr;
	for (const Line& line : l.lines) {
		const bool selectable = std::any_of(line.runs.begin(), line.runs.end(), [](const Run& r) { return r.src != kNoSource; });
		if (!selectable) continue;
		if (!first) first = &line;
		last = &line;
		if (!hit && ly < line.y + line.h) hit = &line;
	}
	if (!first) return pos; // nothing to select in this block: its start
	if (!hit) {
		// below the text: its end
		for (auto r = last->runs.rbegin(); r != last->runs.rend(); ++r) {
			if (r->src != kNoSource) {
				pos.offset = r->src + r->text.size();
				break;
			}
		}
		return pos;
	}
	const Run* previous = nullptr;
	for (const Run& r : hit->runs) {
		if (r.src == kNoSource) continue;
		if (x < r.x) {
			pos.offset = previous ? previous->src + previous->text.size() : r.src;
			if (!previous) return pos;
			return pos;
		}
		const Rid font = font_of(r.style);
		const float size = size_of(r.style);
		float cx = r.x;
		size_t k = 0;
		const std::string_view text(r.text);
		while (k < text.size()) {
			size_t next = k;
			decode(text, next);
			const float w = advance(font, size, text.substr(k, next - k));
			if (x < cx + w * 0.5f) {
				pos.offset = r.src + k;
				return pos;
			}
			cx += w;
			k = next;
		}
		previous = &r;
	}
	if (previous) {
		// past the end of the line: before its trailing space, so the next line starts a new one
		size_t end = previous->src + previous->text.size();
		if (!previous->text.empty() && previous->text.back() == ' ') --end;
		pos.offset = end;
	}
	return pos;
}

namespace {
bool word_byte(unsigned char c) { return std::isalnum(c) || c == '_' || c >= 0x80; }
} // namespace

void ChatView::select_word(Pos at) {
	const std::string source = source_of(conversation_->blocks()[at.block]);
	size_t from = std::min(at.offset, source.size()), to = from;
	while (from > 0 && word_byte(static_cast<unsigned char>(source[from - 1]))) --from;
	while (to < source.size() && word_byte(static_cast<unsigned char>(source[to]))) ++to;
	anchor_ = { at.block, from };
	caret_ = { at.block, to };
}

void ChatView::select_line(Pos at) {
	const std::string source = source_of(conversation_->blocks()[at.block]);
	const size_t offset = std::min(at.offset, source.size());
	const size_t from = offset == 0 ? 0 : (source.rfind('\n', offset - 1) == std::string::npos ? 0 : source.rfind('\n', offset - 1) + 1);
	size_t to = source.find('\n', offset);
	if (to == std::string::npos) to = source.size();
	anchor_ = { at.block, from };
	caret_ = { at.block, to };
}

void ChatView::select_all() {
	if (!conversation_ || conversation_->size() == 0) return;
	const size_t last = conversation_->size() - 1;
	anchor_ = { 0, 0 };
	caret_ = { last, source_of(conversation_->blocks()[last]).size() };
	refresh();
}

std::string ChatView::selected_text() const {
	if (!conversation_ || !has_selection()) return {};
	const Pos from = std::min(anchor_, caret_), to = std::max(anchor_, caret_);
	std::string out;
	for (size_t i = from.block; i <= to.block && i < conversation_->size(); ++i) {
		const Block& b = conversation_->blocks()[i];
		const std::string source = source_of(b);
		const size_t a = i == from.block ? std::min(from.offset, source.size()) : 0;
		const size_t z = i == to.block ? std::min(to.offset, source.size()) : source.size();
		std::string piece;
		// a whole tool card says what ran
		if (b.kind == Block::Kind::Tool && a == 0 && i != to.block) piece = b.tool_name + (b.tool_arg.empty() ? "" : " " + b.tool_arg) + (z > a ? "\n" : "");
		if (z > a) piece += source.substr(a, z - a);
		if (piece.empty()) continue;
		if (!out.empty()) out += "\n\n";
		out += piece;
	}
	return out;
}

void ChatView::copy_selection() const {
	const std::string text = selected_text();
	if (!text.empty()) Rclipboard_set_text(text.c_str());
}

namespace {
enum MenuItem : uintptr_t { kMenuCopy = 1, kMenuCopyMessage, kMenuCopyCode, kMenuSelectAll, kMenuClipSelection, kMenuClipMessage, kMenuClipCode, kMenuStopTask,
	kMenuRawReport, kMenuCopyRawReport };

// the fenced code block around a source offset: its content, without the ``` lines
bool code_block_at(std::string_view text, size_t offset, std::string& out) {
	size_t start = 0, open_content = std::string_view::npos;
	while (start <= text.size()) {
		size_t end = text.find('\n', start);
		if (end == std::string_view::npos) end = text.size();
		const std::string_view line = trim_left(text.substr(start, end - start));
		if (line.starts_with("```")) {
			if (open_content == std::string_view::npos) {
				open_content = end + 1;
			} else {
				if (offset >= open_content && offset <= start) {
					out = std::string(text.substr(open_content, start > open_content ? start - open_content - 1 : 0));
					return true;
				}
				open_content = std::string_view::npos;
			}
		}
		if (end == text.size()) break;
		start = end + 1;
	}
	return false;
}
} // namespace

void ChatView::open_context_menu(const REvent& event) {
	menu_at_ = pos_at(event.local_x, event.local_y);
	if (menu_ != R_INVALID_ID && Rwidget_is_valid(menu_)) Rwidget_destroy(menu_);
	menu_ = Rwidget_create(R_WIDGET_MENU);
	auto add = [this](const char* text, MenuItem id, bool enabled) {
		const Rid item = Rmenu_add_item(menu_, text);
		Rmenu_item_set_clicked_callback(item, &ChatView::on_menu_item, this);
		Rwidget_set_user_handle(item, reinterpret_cast<void*>(static_cast<uintptr_t>(id)));
		Rwidget_set_enabled(item, enabled ? R_TRUE : R_FALSE);
	};
	std::string code;
	const bool in_code = menu_at_.block < conversation_->size() && conversation_->blocks()[menu_at_.block].kind == Block::Kind::Text &&
		code_block_at(conversation_->blocks()[menu_at_.block].text, menu_at_.offset, code);
	add("Copy", kMenuCopy, has_selection());
	add("Copy Message", kMenuCopyMessage, menu_at_.block < conversation_->size());
	add("Copy Code Block", kMenuCopyCode, in_code);
	// a bot's report: as it came (its sections, its STATUS line)
	if (menu_at_.block < conversation_->size() && !conversation_->blocks()[menu_at_.block].raw_report.empty()) {
		Rmenu_add_separator(menu_);
		const Block& rb = conversation_->blocks()[menu_at_.block];
		if (!rb.expanded.empty()) add(rb.collapsed ? "\xE2\x96\xB8 Show Details" : "\xE2\x96\xBE Hide Details", kMenuRawReport, true);
		add("Copy Raw Report", kMenuCopyRawReport, true);
	}
	if (on_save_clip) {
		Rmenu_add_separator(menu_);
		add("\xF0\x9F\x93\x8C Save Selection to Clips", kMenuClipSelection, has_selection());
		add("\xF0\x9F\x93\x8C Save Message to Clips", kMenuClipMessage, menu_at_.block < conversation_->size());
		add("\xF0\x9F\x93\x8C Save Code Block to Clips", kMenuClipCode, in_code);
	}
	// on a running background task's line: stop that one
	menu_task_.clear();
	for (const Hit& h : hits_) {
		if (h.action == Action::StopTask && event.local_y >= h.y && event.local_y < h.y + h.h && h.index >= 0 &&
			static_cast<size_t>(h.index) < live_keys_.size())
			menu_task_ = live_keys_[static_cast<size_t>(h.index)];
	}
	if (!menu_task_.empty() && on_stop_task) {
		Rmenu_add_separator(menu_);
		add("\xE2\x8F\xB9 Stop this task", kMenuStopTask, true);
	}
	Rmenu_add_separator(menu_);
	add("Select All", kMenuSelectAll, true);
	Rmenu_open(menu_, event.window, event.x, event.y);
}

void ChatView::on_menu_item(Rid item, void* user_data) {
	auto* self = static_cast<ChatView*>(user_data);
	if (!self->conversation_) return;
	const auto id = reinterpret_cast<uintptr_t>(Rwidget_get_user_handle(item));
	const Pos at = self->menu_at_;
	switch (id) {
	case kMenuCopy: self->copy_selection(); break;
	case kMenuStopTask:
		if (!self->menu_task_.empty() && self->on_stop_task) self->on_stop_task(self->menu_task_);
		break;
	case kMenuCopyMessage:
		if (at.block < self->conversation_->size()) {
			const Block& b = self->conversation_->blocks()[at.block];
			const std::string text = b.kind == Block::Kind::Tool ? b.tool_name + " " + b.tool_arg + "\n" + b.result : source_of(b);
			Rclipboard_set_text(text.c_str());
		}
		break;
	case kMenuCopyCode:
		if (at.block < self->conversation_->size()) {
			std::string code;
			if (code_block_at(self->conversation_->blocks()[at.block].text, at.offset, code)) Rclipboard_set_text(code.c_str());
		}
		break;
	case kMenuSelectAll: self->select_all(); break;
	case kMenuRawReport: self->toggle_details(at.block); break;
	case kMenuCopyRawReport:
		if (at.block < self->conversation_->size()) Rclipboard_set_text(self->conversation_->blocks()[at.block].raw_report.c_str());
		break;
	case kMenuClipSelection:
		if (self->on_save_clip && self->has_selection()) self->on_save_clip(std::min(self->anchor_, self->caret_).block, self->selected_text());
		break;
	case kMenuClipMessage:
		if (self->on_save_clip && at.block < self->conversation_->size()) self->on_save_clip(at.block, self->block_text(at.block));
		break;
	case kMenuClipCode:
		if (self->on_save_clip && at.block < self->conversation_->size()) {
			std::string code;
			if (code_block_at(self->conversation_->blocks()[at.block].text, at.offset, code)) self->on_save_clip(at.block, code);
		}
		break;
	default: break;
	}
}

std::string ChatView::block_text(size_t block) const {
	if (!conversation_ || block >= conversation_->size()) return {};
	const Block& b = conversation_->blocks()[block];
	if (b.kind == Block::Kind::Skill) return "Skill " + b.tool_arg + (b.skill_args.empty() ? "" : " " + b.skill_args) + (b.text.empty() ? "" : "\n\n" + b.text);
	return b.kind == Block::Kind::Tool ? b.tool_name + " " + b.tool_arg + "\n" + b.result : source_of(b);
}

void ChatView::scroll_to_top() {
	scroll_ = 0.0f;
	stick_bottom_ = false;
	refresh();
}

bool ChatView::scroll_to_block(size_t block) {
	if (!conversation_ || block >= conversation_->size() || block >= offsets_.size()) return false;
	if (embed_row_.count(block)) {
		// inside a live bubble (a delegated teammate's prompt): the bubbles are at the end
		stick_bottom_ = true;
		scroll_ = max_scroll();
		refresh();
		return true;
	}
	scroll_ = offsets_[block] - 16.0f;
	clamp_scroll();
	stick_bottom_ = scroll_ >= max_scroll() - 2.0f;
	// the blocks above it may be estimates: the next layout puts it there once they are measured
	if (!stick_bottom_) {
		pin_block_ = block;
		pin_dy_ = -16.0f;
	}
	refresh();
	return true;
}

// ---------------------------------------------------------------------------
//  File links
// ---------------------------------------------------------------------------

namespace {

bool is_file(const fs::path& p) {
	std::error_code error;
	return fs::is_regular_file(p, error);
}

// a bare name ("CommitGraph.tsx") somewhere under a folder: a bounded walk, cached per name
struct NameIndex {
	std::mutex mutex;
	std::unordered_map<std::string, fs::path> found; // name -> path ("" = looked, absent)
};

fs::path find_by_name(const fs::path& root, const std::string& name, NameIndex& cache) {
	{
		std::lock_guard lock(cache.mutex);
		if (const auto it = cache.found.find(root.string() + "|" + name); it != cache.found.end()) return it->second;
	}
	fs::path best;
	std::error_code error;
	size_t seen = 0;
	for (auto it = fs::recursive_directory_iterator(root, fs::directory_options::skip_permission_denied, error);
		 !error && it != fs::recursive_directory_iterator() && seen < 60000; it.increment(error), ++seen) {
		const fs::path& p = it->path();
		const std::string file = p.filename().string();
		if (it->is_directory(error)) {
			if (file == ".git" || file == "node_modules" || file == "target" || file == "build" || file == "dist" || file == ".venv" || file.starts_with(".cache"))
				it.disable_recursion_pending();
			continue;
		}
		if (file == name && (best.empty() || p.string().size() < best.string().size())) best = p;
	}
	std::lock_guard lock(cache.mutex);
	// bounded: names seen over a long session do not pile up (and old misses get looked at again)
	if (cache.found.size() >= 4096) cache.found.clear();
	cache.found[root.string() + "|" + name] = best;
	return best;
}

NameIndex& name_index() {
	static NameIndex index;
	return index;
}

} // namespace

void ChatView::find_links(size_t index) {
	Layout& l = layouts_[index];
	const Block& b = conversation_->blocks()[index];
	l.links_revision = b.revision;
	l.links.clear();
	const std::string source = source_of(b);
	// web links: [text](https://...) (its text is the link) and bare https:// URLs
	for (size_t at = source.find("http"); at != std::string::npos; at = source.find("http", at + 1)) {
		if (source.compare(at, 7, "http://") != 0 && source.compare(at, 8, "https://") != 0) continue;
		size_t end = at;
		while (end < source.size() && !std::isspace(static_cast<unsigned char>(source[end])) && source[end] != ')' && source[end] != '>' && source[end] != '`' &&
			source[end] != '"' && source[end] != ']')
			++end;
		const std::string url = source.substr(at, end - at);
		if (at >= 2 && source[at - 1] == '(' && source[at - 2] == ']') {
			const size_t open = source.rfind('[', at - 2);
			if (open != std::string::npos && source.find('\n', open) > at) {
				l.links.push_back({ open + 1, at - 2, {}, 0, 0, 0, url });
				at = end;
				continue;
			}
		}
		l.links.push_back({ at, end, {}, 0, 0, 0, url });
		at = end;
	}
	// a bot's report: [diff](odin-diff:<path>) shows that file's changes, [▸ details](odin-details:) opens its details
	for (size_t at = source.find("](odin-"); at != std::string::npos; at = source.find("](odin-", at + 1)) {
		const size_t open = source.rfind('[', at);
		const size_t close = source.find(')', at + 2);
		if (open == std::string::npos || close == std::string::npos || source.find('\n', open) < close) continue;
		l.links.push_back({ open + 1, at, {}, 0, 0, 0, source.substr(at + 2, close - at - 2) });
	}
	std::vector<LinkCandidate> found = find_link_candidates(source);
	if (found.empty() || link_roots_.empty()) return;
	auto roots = link_roots_;
	const uint32_t revision = b.revision;
	const Conversation* conversation = conversation_;
	const fs::path home = files::home();
	run_async([this, alive = alive_, index, revision, conversation, home, roots = std::move(roots), found = std::move(found)]() mutable {
		auto links = std::make_shared<std::vector<Layout::Link>>();
		for (LinkCandidate& c : found) {
			std::string written = c.path;
#ifdef _WIN32
			std::replace(written.begin(), written.end(), '\\', '/');
#endif
			fs::path p(written);
			if (written.starts_with("~/") || written.starts_with("~\\")) p = home / fs::path(written.substr(2));
			fs::path hit;
			if (p.is_absolute()) {
				// a file under the home folder that does not exist yet (a log about to be written):
				// a link too, opened once it exists
				const std::string rel = files::relative_to(p, home);
				if (is_file(p) || (!rel.empty() && !rel.starts_with("..") && p.has_extension())) hit = p;
			} else {
				for (const fs::path& root : roots) {
					if (!root.empty() && is_file(root / p)) {
						hit = root / p;
						break;
					}
				}
				// a bare name: look for it under the session's folder
				if (hit.empty() && c.path.find_first_of("/\\") == std::string::npos && !roots.empty() && !roots.front().empty())
					hit = find_by_name(roots.front(), c.path, name_index());
			}
			if (hit.empty()) continue;
			links->push_back({ c.from, c.to, hit.lexically_normal(), c.line, c.column, c.end_line });
		}
		if (links->empty()) return;
		post_ui([this, alive, index, revision, conversation, links] {
			if (!*alive || conversation != conversation_ || index >= layouts_.size() || index >= conversation_->size()) return;
			if (conversation_->blocks()[index].revision != revision) return;
			// the web links found at once stay
			for (Layout::Link& k : layouts_[index].links) {
				if (!k.url.empty()) links->push_back(std::move(k));
			}
			layouts_[index].links = std::move(*links);
			refresh();
		});
	});
}

} // namespace ed::session

namespace ed::session {

// ---------------------------------------------------------------------------
//  Find (Mod+F): the conversation as lines of its blocks' sources
// ---------------------------------------------------------------------------

ChatView* ChatView::focused() {
	for (ChatView* view : chat_registry()) {
		if (view->widget_ != R_INVALID_ID && Rwidget_is_valid(view->widget_) && Rwidget_is_focused(view->widget_)) return view;
	}
	return nullptr;
}

ChatView* ChatView::inside(Rid ancestor) {
	if (ancestor == R_INVALID_ID) return nullptr;
	for (ChatView* view : chat_registry()) {
		if (view->widget_ == R_INVALID_ID || !Rwidget_is_valid(view->widget_)) continue;
		for (Rid w = view->widget_; w != R_INVALID_ID; w = Rwidget_get_parent(w)) {
			if (w == ancestor) return view;
		}
	}
	return nullptr;
}

bool ChatView::alive(const FindTarget* target) {
	const auto& views = chat_registry();
	return std::any_of(views.begin(), views.end(), [&](const ChatView* v) { return static_cast<const FindTarget*>(v) == target; });
}

uint64_t ChatView::find_version() const {
	if (!conversation_) return 0;
	uint64_t h = 1469598103934665603ull ^ conversation_->size();
	for (const Block& b : conversation_->blocks()) h = (h ^ b.revision) * 1099511628211ull;
	return h;
}

void ChatView::build_search_lines() const {
	const uint64_t version = find_version();
	if (version == search_version_) return;
	search_version_ = version;
	search_lines_ = conversation_ ? search_lines(conversation_->blocks()) : std::vector<SearchLine>{};
}

int ChatView::find_line_count() const {
	build_search_lines();
	return static_cast<int>(search_lines_.size());
}

std::string_view ChatView::find_line(int index) const {
	build_search_lines();
	if (index < 0 || static_cast<size_t>(index) >= search_lines_.size()) return {};
	return search_lines_[static_cast<size_t>(index)].text;
}

ChatView::Pos ChatView::pos_of(TextPos at) const {
	build_search_lines();
	Pos pos;
	search_to_source(search_lines_, at.line, at.column, pos.block, pos.offset);
	return pos;
}

TextPos ChatView::text_pos_of(Pos at) const {
	build_search_lines();
	TextPos pos;
	source_to_search(search_lines_, at.block, at.offset, pos.line, pos.column);
	return pos;
}

bool ChatView::find_selection(TextRange& range) const {
	if (!has_selection()) return false;
	range.from = text_pos_of(std::min(anchor_, caret_));
	range.to = text_pos_of(std::max(anchor_, caret_));
	return true;
}

TextPos ChatView::find_cursor() const { return text_pos_of(caret_); }

void ChatView::reveal(size_t block) {
	if (!conversation_ || block >= conversation_->size()) return;
	// a folded turn: open it; a group of steps: open it; a collapsed card: expand it
	if (block < turn_at_.size() && turn_at_[block] >= 0 && static_cast<size_t>(turn_at_[block]) < turns_.size())
		open_turns_.insert(turns_[static_cast<size_t>(turn_at_[block])].first);
	if (block < group_at_.size() && group_at_[block] >= 0)
		open_groups_.insert(conversation_->blocks()[groups_[static_cast<size_t>(group_at_[block])].first].tool_id);
	Block& b = conversation_->block(block);
	if (b.collapsed) b.collapsed = false;
	if (block < layouts_.size()) layouts_[block].revision = UINT32_MAX; // laid out again, open
}

void ChatView::find_select(TextPos from, TextPos to) {
	if (!conversation_) return;
	const Pos a = pos_of(from), b = pos_of(to);
	reveal(a.block);
	anchor_ = a;
	caret_ = b;
	must_layout_ = a.block; // its lines, to find the match's
	if (width_ > 0.0f) relayout(width_);
	// the match in the middle of the view
	float y = a.block < offsets_.size() ? offsets_[a.block] : 0.0f;
	if (a.block < layouts_.size()) {
		for (const Line& line : layouts_[a.block].lines) {
			bool here = false;
			for (const Run& r : line.runs) {
				if (r.src != kNoSource && a.offset >= r.src && a.offset <= r.src + r.text.size()) here = true;
			}
			if (here) {
				y += line.y;
				break;
			}
		}
	}
	scroll_ = y - height_ * 0.5f;
	clamp_scroll();
	stick_bottom_ = scroll_ >= max_scroll() - 2.0f;
	if (!stick_bottom_ && a.block < offsets_.size()) {
		pin_block_ = a.block; // kept there while what is above it gets measured
		pin_dy_ = scroll_ - offsets_[a.block];
	}
	refresh();
}

void ChatView::set_find_highlights(const std::vector<FindMatch>& matches) {
	marks_.clear();
	const Pos sel_from = std::min(anchor_, caret_);
	for (const FindMatch& m : matches) {
		const Pos p = pos_of({ m.line, m.column });
		Mark mark;
		mark.from = p.offset;
		mark.to = p.offset + static_cast<size_t>(m.length);
		mark.current = has_selection() && p == sel_from;
		marks_[p.block].push_back(mark);
	}
	refresh();
}

void ChatView::find_focus() {
	if (widget_ != R_INVALID_ID) Rwidget_focus(widget_);
}

} // namespace ed::session
