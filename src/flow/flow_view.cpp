#include "flow/flow_view.hpp"

#include "core/appearance.hpp"

#include <algorithm>
#include <cmath>
#include <format>

namespace ed {

namespace {

constexpr float kGapX = 46.0f, kGapY = 20.0f;
// a card: its mascot, the title's and the small line's sizes (at zoom 1)
constexpr float kMascot = 30.0f, kTitleFs = 12.5f, kSecondFs = 10.0f;
// the strip: a chip's mascot, its name's and badge's sizes
constexpr float kChipMascot = 26.0f, kChipNameFs = 11.5f, kChipBadgeFs = 9.5f;
constexpr float kFoldedH = 26.0f;

float line_h(float size) {
	float w = 0.0f, h = 0.0f;
	Rfont_measure_text(R_INVALID_ID, size, "Ag", &w, &h);
	return h;
}

struct Col {
	float r, g, b;
};
Col rgb(const appearance::Rgba& c) { return { c.r, c.g, c.b }; }

struct Ink {
	bool dark = true;
	Col text, dim, muted, accent, card, border, canvas, green, red, amber, violet, cyan;
};
Ink g_ink;

void use_palette(Rid widget) {
	const auto p = appearance::palette(widget);
	g_ink.dark = p.dark;
	g_ink.text = rgb(p.strong);
	g_ink.dim = rgb(p.dim);
	g_ink.muted = rgb(p.muted);
	g_ink.accent = rgb(p.accent);
	g_ink.card = rgb(p.card);
	g_ink.border = rgb(p.border);
	g_ink.canvas = rgb(p.input);
	g_ink.green = rgb(p.green);
	g_ink.red = rgb(p.red);
	g_ink.amber = rgb(p.amber);
	g_ink.violet = rgb(p.violet);
	g_ink.cyan = rgb(p.cyan);
}

Col state_color(flow::NodeState s) {
	switch (s) {
	case flow::NodeState::Running: return g_ink.accent;
	case flow::NodeState::Waiting:
	case flow::NodeState::Stalled: return g_ink.amber;
	case flow::NodeState::Done: return g_ink.green;
	case flow::NodeState::Failed: return g_ink.red;
	default: return g_ink.dim;
	}
}

float text_w(float size, const std::string& t) {
	float w = 0, h = 0;
	Rfont_measure_text(Rfont_get_default(), size, t.c_str(), &w, &h);
	return w;
}

// `t` cut with an ellipsis to fit `max` (UTF-8 safe)
std::string fit_text(const std::string& t, float size, float max) {
	if (text_w(size, t) <= max) return t;
	std::string s = t;
	while (!s.empty() && text_w(size, s + "\xE2\x80\xA6") > max) {
		s.pop_back();
		while (!s.empty() && (static_cast<unsigned char>(s.back()) & 0xC0) == 0x80) s.pop_back();
		if (!s.empty() && (static_cast<unsigned char>(s.back()) & 0xC0) == 0xC0) s.pop_back();
	}
	return s + "\xE2\x80\xA6";
}

} // namespace

FlowGraphView::FlowGraphView() {
	widget_ = Rwidget_create(R_WIDGET_CUSTOM);
	Rwidget_set_focusable(widget_, R_TRUE);
	Rcustom_set_paint_callback(widget_, &FlowGraphView::paint, this);
	Rwidget_set_event_callback(widget_, &FlowGraphView::event, this);
	measure();
}

void FlowGraphView::measure() {
	// the title and the small line beside the mascot, then the state row: from the font as it draws
	// (Segoe UI's lines are taller than San Francisco's)
	title_h_ = line_h(kTitleFs);
	const float head = std::max(10.0f + kMascot, 9.0f + title_h_ + line_h(kSecondFs));
	card_h_ = std::ceil(head + 8.0f + 24.0f);
}

float FlowGraphView::strip_height() const {
	if (team_.empty()) return 0.0f;
	if (strip_collapsed_) return kFoldedH;
	const float chip = std::max(kChipMascot, line_h(kChipNameFs) + line_h(kChipBadgeFs)) + 10.0f;
	return std::ceil(chip + 14.0f);
}

void FlowGraphView::restrip() {
	std::vector<flow::TeamBot> bots;
	bots.reserve(team_.size());
	for (const auto& b : team_) bots.push_back({ b.id, b.orchestrator, b.enabled });
	strip_ = flow::team_strip(graph_, bots);
	if (!found_bot_.empty()) {
		const auto it = std::find_if(strip_.begin(), strip_.end(), [&](const flow::StripEntry& e) { return team_[e.bot].id == found_bot_; });
		if (it == strip_.end() || it->nodes.empty()) found_bot_.clear();
	}
	if (hint_chip_ >= static_cast<int>(strip_.size())) hint_chip_ = -1;
	if (hover_chip_ >= static_cast<int>(strip_.size())) hover_chip_ = -1;
}

void FlowGraphView::set_team(std::vector<StripBot> bots) {
	const float before = strip_height();
	team_ = std::move(bots);
	restrip();
	if (strip_height() != before && !user_moved_) fitted_ = false;
	Rwidget_invalidate(widget_);
}

void FlowGraphView::set_strip_collapsed(bool collapsed) {
	if (collapsed == strip_collapsed_) return;
	strip_collapsed_ = collapsed;
	hint_chip_ = hover_chip_ = -1;
	if (!user_moved_) fitted_ = false;
	Rwidget_invalidate(widget_);
}

std::string FlowGraphView::strip_text() const {
	std::string out;
	for (const auto& e : strip_) {
		if (!out.empty()) out += ' ';
		out += team_[e.bot].id + ':' + (e.presence == flow::Presence::Working ? "working" : e.presence == flow::Presence::Present ? "present" : "absent");
	}
	return out;
}

void FlowGraphView::click_bot(const std::string& id) {
	for (size_t i = 0; i < strip_.size(); ++i)
		if (team_[strip_[i].bot].id == id) find_bot(i);
}

void FlowGraphView::find_bot(size_t k) {
	if (k >= strip_.size()) return;
	const flow::StripEntry& e = strip_[k];
	if (e.nodes.empty()) {
		// nothing to find: said under its chip
		found_bot_.clear();
		hint_chip_ = static_cast<int>(k);
		Rwidget_invalidate(widget_);
		return;
	}
	hint_chip_ = -1;
	const std::string& id = team_[e.bot].id;
	if (found_bot_ != id) {
		found_bot_ = id;
		found_next_ = 0;
	}
	const std::string node = e.nodes[found_next_ % e.nodes.size()];
	++found_next_;
	// its card in view (centered when it is not)
	for (size_t i = 0; i < layout_.nodes.size(); ++i) {
		if (graph_.nodes[i].id != node) continue;
		const float top = strip_height();
		const float x = pan_x_ + layout_.nodes[i].x * zoom_, y = pan_y_ + layout_.nodes[i].y * zoom_;
		const float w = card_w_ * zoom_, h = card_h_ * zoom_;
		if (x < 8 || y < top + 8 || x + w > view_w_ - 8 || y + h > view_h_ - 8) {
			pan_x_ = view_w_ * 0.5f - (layout_.nodes[i].x + card_w_ * 0.5f) * zoom_;
			pan_y_ = top + (view_h_ - top) * 0.5f - (layout_.nodes[i].y + card_h_ * 0.5f) * zoom_;
			user_moved_ = true;
			fitted_ = true;
		}
		break;
	}
	select(node, true);
}

// the widget belongs to the window, which outlives the view's use (as the commit graph's)
FlowGraphView::~FlowGraphView() = default;

void FlowGraphView::set_graph(const flow::Graph& graph) {
	const bool other = graph.session != graph_.session;
	const size_t before = graph_.nodes.size();
	graph_ = graph;
	measure();
	layout_ = flow::layout(graph_, card_w_, card_h_, kGapX, kGapY);
	restrip();
	if (!graph_.node(selected_)) selected_.clear();
	if (other || before == 0 || graph_.nodes.size() != before) {
		fitted_ = false;
		user_moved_ = false;
	}
	Rwidget_invalidate(widget_);
}

void FlowGraphView::set_empty_text(std::string text) {
	empty_text_ = std::move(text);
	Rwidget_invalidate(widget_);
}

void FlowGraphView::select(const std::string& id, bool notify) {
	selected_ = id;
	Rwidget_invalidate(widget_);
	if (notify && on_select) on_select(id);
}

void FlowGraphView::fit(bool all) {
	fitted_ = false;
	fit_all_ = all;
	user_moved_ = false;
	Rwidget_invalidate(widget_);
}

void FlowGraphView::tick(int64_t now) {
	now_ = now;
	Rwidget_invalidate(widget_);
}

void FlowGraphView::paint(Rid widget, RPainter* p, float width, float height, void* user_data) {
	auto* self = static_cast<FlowGraphView*>(user_data);
	// a new size while the user has not moved the view: fitted again
	if (!self->user_moved_ && (std::abs(width - self->view_w_) > 1.0f || std::abs(height - self->view_h_) > 1.0f)) self->fitted_ = false;
	self->view_w_ = width;
	self->view_h_ = height;
	use_palette(widget);
	const float top = self->strip_height();
	Rdraw_push_clip_rect(p, 0, 0, width, height);
	// a dotted canvas
	const float dot = g_ink.dark ? 1.0f : 0.0f;
	for (float y = 12; y < height; y += 22)
		for (float x = 12; x < width; x += 22) Rdraw_circle(p, x, y, 0.8f, dot, dot, dot, g_ink.dark ? 0.06f : 0.08f);
	if (self->graph_.nodes.empty()) {
		// in the middle of the canvas, its parts on their own lines (" — " splits the title from the hint)
		const std::string& t = self->empty_text_;
		const size_t dash = t.find(" \xE2\x80\x94 ");
		const std::string title = dash == std::string::npos ? t : t.substr(0, dash);
		const std::string hint = dash == std::string::npos ? std::string() : t.substr(dash + 5);
		float tw = 0.0f, th = 0.0f, hw = 0.0f, hh = 0.0f;
		Rfont_measure_text(R_INVALID_ID, 14.0f, title.c_str(), &tw, &th);
		if (!hint.empty()) Rfont_measure_text(R_INVALID_ID, 12.0f, hint.c_str(), &hw, &hh);
		const float ty = std::max(top + 12.0f, top + (height - top - th - (hint.empty() ? 0.0f : hh + 6.0f)) * 0.5f);
		Rdraw_text(p, R_INVALID_ID, 14.0f, std::max(12.0f, (width - tw) * 0.5f), ty, title.c_str(), g_ink.muted.r, g_ink.muted.g, g_ink.muted.b, 1.0f);
		if (!hint.empty()) {
			// the hint's first letter up: it reads as a sentence of its own
			std::string h = hint;
			if (!h.empty() && h[0] >= 'a' && h[0] <= 'z') h[0] = static_cast<char>(h[0] - 'a' + 'A');
			Rfont_measure_text(R_INVALID_ID, 12.0f, h.c_str(), &hw, &hh);
			Rdraw_text(p, R_INVALID_ID, 12.0f, std::max(12.0f, (width - hw) * 0.5f), ty + th + 6.0f, h.c_str(), g_ink.dim.r, g_ink.dim.g, g_ink.dim.b, 1.0f);
		}
		self->paint_strip(p, width);
		Rdraw_pop_clip_rect(p);
		return;
	}
	if (!self->fitted_ && width > 10 && height > 10) {
		self->fitted_ = true;
		// the loops' arcs and pills hang under the cards: room for them in the fit
		float loops = 0.0f;
		for (const auto& e : self->layout_.edges)
			if (e.back) loops = std::max(loops, 46.0f + 10.0f * std::abs(static_cast<float>(self->layout_.nodes[e.from].layer - self->layout_.nodes[e.to].layer)));
		const float w = std::max(1.0f, self->layout_.width), h = std::max(1.0f, self->layout_.height + loops);
		// under the team strip
		const float room = std::max(10.0f, height - top);
		// on its own (a new graph, a new size) never so small the cards cannot be read: a tall fan-out
		// (a dozen background bots) starts at the top and scrolls; Fit (the button, 0) shows it all
		const float least = self->fit_all_ ? 0.3f : 0.7f;
		self->fit_all_ = false;
		self->zoom_ = std::clamp(std::min((width - 48.0f) / w, (room - 48.0f) / h), least, 1.25f);
		self->pan_x_ = std::max(24.0f, (width - w * self->zoom_) * 0.5f);
		self->pan_y_ = top + std::max(24.0f, (room - h * self->zoom_) * 0.5f);
	}
	const float z = self->zoom_;
	auto X = [&](float x) { return self->pan_x_ + x * z; };
	auto Y = [&](float y) { return self->pan_y_ + y * z; };
	const auto& L = self->layout_;
	// edges first
	for (const auto& e : L.edges) {
		const auto& a = L.nodes[e.from];
		const auto& b = L.nodes[e.to];
		const flow::Node& to = self->graph_.nodes[e.to];
		const Col c = e.kind == "review-of" ? g_ink.amber : (to.state == flow::NodeState::Queued || to.state == flow::NodeState::Skipped) ? g_ink.dim : g_ink.muted;
		const float alpha = e.kind == "review-of" ? 0.95f : 0.7f;
		if (!e.back) {
			const float x0 = X(a.x + self->card_w_), y0 = Y(a.y + self->card_h_ * 0.5f), x1 = X(b.x), y1 = Y(b.y + self->card_h_ * 0.5f);
			const float mx = (x0 + x1) * 0.5f;
			Rdraw_curve(p, x0, y0, mx, y0, mx, y1, x1, y1, 1.6f * std::max(0.7f, z), c.r, c.g, c.b, alpha);
			// the arrow head
			const float s = 5.0f * z;
			Rdraw_triangle(p, x1, y1, x1 - s * 1.4f, y1 - s, x1 - s * 1.4f, y1 + s, c.r, c.g, c.b, alpha);
			if (!e.label.empty() || e.count > 1) {
				const std::string label = e.label.empty() ? std::format("\xC3\x97{}", e.count) : e.label;
				const float fs = 10.0f * z, tw = text_w(fs, label);
				const float lx = mx - tw * 0.5f, ly = (y0 + y1) * 0.5f - 8.0f * z;
				Rdraw_rect(p, lx - 5 * z, ly - 1 * z, tw + 10 * z, 15 * z, 7 * z, g_ink.canvas.r, g_ink.canvas.g, g_ink.canvas.b, 0.95f);
				Rdraw_text(p, R_INVALID_ID, fs, lx, ly, label.c_str(), g_ink.muted.r, g_ink.muted.g, g_ink.muted.b, 1.0f);
			}
		} else {
			// a loop: an arc under the cards, from the reviewer back to what it sends back to
			const float x0 = X(a.x + self->card_w_ * 0.5f), y0 = Y(a.y + self->card_h_), x1 = X(b.x + self->card_w_ * 0.5f), y1 = Y(b.y + self->card_h_);
			const float drop = (28.0f + 10.0f * std::abs(static_cast<float>(a.layer - b.layer))) * z;
			// under every card of the layers it spans: a lower card there (a fan-out's second branch)
			// would sit on the arc and its "↻ review ×2" pill
			float bottom = std::max(y0, y1);
			for (const auto& n : L.nodes)
				if (n.layer >= std::min(a.layer, b.layer) && n.layer <= std::max(a.layer, b.layer)) bottom = std::max(bottom, Y(n.y + self->card_h_));
			const float low = bottom + drop;
			Rdraw_curve(p, x0, y0, x0, low, x1, low, x1, y1, 1.8f * std::max(0.7f, z), c.r, c.g, c.b, alpha);
			const float s = 5.0f * z;
			Rdraw_triangle(p, x1, y1, x1 - s, y1 + s * 1.4f, x1 + s, y1 + s * 1.4f, c.r, c.g, c.b, alpha);
			// the round counter: "review ×2" in a rounded pill
			const std::string label = e.label.empty() ? std::format("\xE2\x86\xBB \xC3\x97{}", e.count + 1) : "\xE2\x86\xBB " + e.label;
			const float fs = 10.5f * z, tw = text_w(fs, label);
			const float cx = (x0 + x1) * 0.5f, cy = low - 5.0f * z;
			Rdraw_rect(p, cx - tw * 0.5f - 7 * z, cy - 8 * z, tw + 14 * z, 17 * z, 8.5f * z, c.r, c.g, c.b, 0.18f);
			Rdraw_rect_outline(p, cx - tw * 0.5f - 7 * z, cy - 8 * z, tw + 14 * z, 17 * z, 8.5f * z, 1.0f, c.r, c.g, c.b, 0.7f);
			float mw = 0.0f, th = 0.0f;
			Rfont_measure_text(R_INVALID_ID, fs, label.c_str(), &mw, &th);
			Rdraw_text(p, R_INVALID_ID, fs, cx - tw * 0.5f, cy + 0.5f * z - th * 0.5f, label.c_str(), g_ink.text.r, g_ink.text.g, g_ink.text.b, 1.0f);
		}
	}
	for (size_t i = 0; i < L.nodes.size(); ++i) self->paint_card(p, self->graph_.nodes[i], X(L.nodes[i].x), Y(L.nodes[i].y));
	self->paint_strip(p, width);
	// the zoom, small, bottom right
	const std::string zl = std::format("{}%", static_cast<int>(std::round(z * 100)));
	Rdraw_text(p, R_INVALID_ID, 10.0f, width - text_w(10.0f, zl) - 10, height - 18, zl.c_str(), g_ink.dim.r, g_ink.dim.g, g_ink.dim.b, 0.8f);
	Rdraw_pop_clip_rect(p);
}

flow::CardText FlowGraphView::card_text(const flow::Node& n, const Face& face) const {
	flow::CardWho who;
	who.name = face.name;
	who.bot = face.bot;
	// a node without an engine is a choice ("the engine in use"): while it is still to run or running, the
	// engine in use names it (it follows a switch at the next paint); once ended, it is left unnamed
	if (!n.engine.empty()) who.engine = engine_name ? engine_name(n.engine) : n.engine;
	else if (engine_name && !flow::finished(n.state)) who.engine = engine_name({});
	who.session_title = face.session_title;
	return flow::card_text(n, who);
}

void FlowGraphView::paint_card(RPainter* p, const flow::Node& n, float x, float y) const {
	const float z = zoom_;
	const float w = card_w_ * z, h = card_h_ * z, r = 10.0f * z;
	const Col sc = state_color(n.state);
	const bool selected = n.id == selected_, hovered = n.id == hovered_;
	const bool faded = n.state == flow::NodeState::Queued || n.state == flow::NodeState::Skipped;
	// a bot found from the strip: its cards ringed
	bool found = false;
	if (!found_bot_.empty()) {
		for (const auto& e : strip_)
			if (team_[e.bot].id == found_bot_) found = std::find(e.nodes.begin(), e.nodes.end(), n.id) != e.nodes.end();
	}
	// shadow, surface, border
	Rdraw_rect(p, x + 1 * z, y + 2 * z, w, h, r, 0, 0, 0, g_ink.dark ? 0.35f : 0.08f);
	if (found) Rdraw_rect(p, x - 5 * z, y - 5 * z, w + 10 * z, h + 10 * z, r + 5 * z, g_ink.accent.r, g_ink.accent.g, g_ink.accent.b, 0.16f);
	Rdraw_rect(p, x, y, w, h, r, g_ink.card.r, g_ink.card.g, g_ink.card.b, 1.0f);
	if (selected) Rdraw_rect_outline(p, x - 2 * z, y - 2 * z, w + 4 * z, h + 4 * z, r + 2 * z, 2.0f, g_ink.accent.r, g_ink.accent.g, g_ink.accent.b, 1.0f);
	else if (found) Rdraw_rect_outline(p, x - 2 * z, y - 2 * z, w + 4 * z, h + 4 * z, r + 2 * z, 1.5f, g_ink.accent.r, g_ink.accent.g, g_ink.accent.b, 0.7f);
	else Rdraw_rect_outline(p, x, y, w, h, r, 1.0f, g_ink.border.r, g_ink.border.g, g_ink.border.b, hovered ? 1.0f : 0.8f);
	// the state stripe on the left
	Rdraw_rect(p, x + 1.5f * z, y + 8 * z, 3.5f * z, h - 16 * z, 1.75f * z, sc.r, sc.g, sc.b, faded ? 0.45f : 1.0f);
	const Face face = face_of ? face_of(n) : Face{};
	const float a = faded ? 0.55f : 1.0f;
	// the mascot
	const float m = kMascot * z;
	if (face.texture != R_INVALID_ID) Rdraw_image(p, face.texture, x + 12 * z, y + 10 * z, m, m, 1, 1, 1, a);
	else Rdraw_circle(p, x + 12 * z + m * 0.5f, y + 10 * z + m * 0.5f, m * 0.45f, face.r, face.g, face.b, a);
	// what it does, and who under it (under the title's line as the font draws it)
	const flow::CardText ct = card_text(n, face);
	const float tx = x + 12 * z + m + 9 * z, right = x + w - 10 * z;
	const float nfs = kTitleFs * z;
	const std::string title = fit_text(ct.title, nfs, right - tx);
	Rdraw_text(p, R_INVALID_ID, nfs, tx, y + 9 * z, title.c_str(), g_ink.text.r, g_ink.text.g, g_ink.text.b, a);
	const float second_y = y + 9 * z + line_h(nfs) - 1.0f * z;
	const std::string second = fit_text(ct.secondary, kSecondFs * z, right - tx);
	Rdraw_text(p, R_INVALID_ID, kSecondFs * z, tx, second_y, second.c_str(), g_ink.dim.r, g_ink.dim.g, g_ink.dim.b, a);
	// state · elapsed · cost, and the STATUS word as a chip
	std::string meta = flow::state_key(n.state);
	if (!n.wait.empty() && (n.state == flow::NodeState::Waiting || n.state == flow::NodeState::Stalled)) meta = n.wait;
	const int64_t end = n.end > 0 ? n.end : now_;
	if (n.start > 0 && end >= n.start && n.kind != "session" && !faded) meta += " \xC2\xB7 " + flow::elapsed_text(end - n.start);
	if (n.cost_usd > 0) meta += " \xC2\xB7 " + flow::cost_text(n.cost_usd);
	const float mfs = 10.0f * z;
	float chip_left = x + w - 10 * z;
	if (!n.status_word.empty()) {
		const float cw = text_w(9.5f * z, n.status_word) + 12 * z;
		chip_left = x + w - 10 * z - cw;
		const std::string k = flow::status_kind(n.status_word, {});
		const Col cc = k == "ok" ? g_ink.green : k == "warn" ? g_ink.amber : k == "error" ? g_ink.red : g_ink.muted;
		Rdraw_rect(p, chip_left, y + h - 24 * z, cw, 16 * z, 8 * z, cc.r, cc.g, cc.b, 0.2f);
		Rdraw_text(p, R_INVALID_ID, 9.5f * z, chip_left + 6 * z, y + h - 22.5f * z, n.status_word.c_str(), cc.r, cc.g, cc.b, 1.0f);
	}
	const std::string mt = fit_text(meta, mfs, chip_left - x - 22 * z);
	Rdraw_circle(p, x + 15 * z, y + h - 16 * z, 3.2f * z, sc.r, sc.g, sc.b, faded ? 0.5f : 1.0f);
	Rdraw_text(p, R_INVALID_ID, mfs, x + 22 * z, y + h - 23 * z, mt.c_str(), g_ink.dim.r, g_ink.dim.g, g_ink.dim.b, 1.0f);
	// a loop's step: its rounds as a round counter on the corner
	if (n.rounds > 1) {
		const std::string rc = std::format("\xC3\x97{}", n.rounds);
		const float rw = std::max(20 * z, text_w(10 * z, rc) + 10 * z);
		Rdraw_rect(p, x + w - rw * 0.6f, y - 8 * z, rw, 18 * z, 9 * z, g_ink.amber.r, g_ink.amber.g, g_ink.amber.b, 1.0f);
		Rdraw_text(p, R_INVALID_ID, 10 * z, x + w - rw * 0.6f + (rw - text_w(10 * z, rc)) * 0.5f, y - 6.5f * z, rc.c_str(), 0.1f, 0.1f, 0.1f, 1.0f);
	}
}

void FlowGraphView::paint_strip(RPainter* p, float width) {
	chips_.clear();
	const float sh = strip_height();
	if (sh <= 0.0f) return;
	// over the canvas (the graph pans under it), a line under it
	Rdraw_rect(p, 0, 0, width, sh, 0, g_ink.card.r, g_ink.card.g, g_ink.card.b, 0.97f);
	Rdraw_rect(p, 0, sh - 1, width, 1, 0, g_ink.border.r, g_ink.border.g, g_ink.border.b, 0.9f);
	size_t present = 0, working = 0;
	for (const auto& e : strip_) {
		present += e.presence != flow::Presence::Absent;
		working += e.presence == flow::Presence::Working;
	}
	const float lfs = 10.0f;
	if (strip_collapsed_) {
		// one line: the fold, who is in the session
		std::string line = std::format("\xE2\x96\xB8  TEAM \xC2\xB7 {} of {} in this session", present, strip_.size());
		if (working) line += std::format(" \xC2\xB7 {} working", working);
		Rdraw_text(p, R_INVALID_ID, lfs, 12, (sh - line_h(lfs)) * 0.5f, line.c_str(), g_ink.dim.r, g_ink.dim.g, g_ink.dim.b, 1.0f);
		fold_w_ = width;
		return;
	}
	// the fold button: "▾ TEAM", on the left (it does not scroll)
	const std::string fold = "\xE2\x96\xBE  TEAM";
	fold_w_ = 12.0f + text_w(lfs, fold) + 12.0f;
	const float chip_h = sh - 14.0f, cy = 7.0f;
	const float nh = line_h(kChipNameFs), bh = line_h(kChipBadgeFs);
	// the chips' widths first (the scroll's range)
	std::vector<float> widths;
	float content = 0.0f;
	for (const auto& e : strip_) {
		const StripBot& b = team_[e.bot];
		const float cw = 7.0f + kChipMascot + 7.0f + std::max(text_w(kChipNameFs, b.name), text_w(kChipBadgeFs, b.badge)) + 11.0f;
		widths.push_back(cw);
		content += cw + 6.0f;
	}
	strip_content_w_ = content;
	strip_scroll_ = std::clamp(strip_scroll_, 0.0f, std::max(0.0f, content - (width - fold_w_ - 8.0f)));
	Rdraw_push_clip_rect(p, fold_w_, 0, width - fold_w_, sh);
	float cx = fold_w_ - strip_scroll_;
	for (size_t i = 0; i < strip_.size(); ++i) {
		const flow::StripEntry& e = strip_[i];
		const StripBot& b = team_[e.bot];
		const float cw = widths[i];
		chips_.push_back({ cx, cw });
		const bool absent = e.presence == flow::Presence::Absent, works = e.presence == flow::Presence::Working;
		const bool found = !found_bot_.empty() && b.id == found_bot_, hover = static_cast<int>(i) == hover_chip_;
		const float a = absent ? 0.38f : 1.0f;
		// the chip: a ring in the accent while it works / is found, a plain one when it is in the graph
		if (works || found) Rdraw_rect(p, cx, cy, cw, chip_h, chip_h * 0.5f, g_ink.accent.r, g_ink.accent.g, g_ink.accent.b, found ? 0.2f : 0.1f);
		else if (hover) Rdraw_rect(p, cx, cy, cw, chip_h, chip_h * 0.5f, g_ink.text.r, g_ink.text.g, g_ink.text.b, 0.06f);
		if (works) Rdraw_rect_outline(p, cx, cy, cw, chip_h, chip_h * 0.5f, 1.5f, g_ink.accent.r, g_ink.accent.g, g_ink.accent.b, 1.0f);
		else if (!absent || found) Rdraw_rect_outline(p, cx, cy, cw, chip_h, chip_h * 0.5f, 1.0f, found ? g_ink.accent.r : g_ink.border.r, found ? g_ink.accent.g : g_ink.border.g,
			found ? g_ink.accent.b : g_ink.border.b, 0.9f);
		const float mx = cx + 7.0f, my = cy + (chip_h - kChipMascot) * 0.5f;
		if (b.texture != R_INVALID_ID) Rdraw_image(p, b.texture, mx, my, kChipMascot, kChipMascot, 1, 1, 1, a);
		else Rdraw_circle(p, mx + kChipMascot * 0.5f, my + kChipMascot * 0.5f, kChipMascot * 0.45f, b.r, b.g, b.b, a);
		if (works) {
			// the working dot, on the mascot's shoulder
			Rdraw_circle(p, mx + kChipMascot - 2.0f, my + 3.0f, 4.6f, g_ink.card.r, g_ink.card.g, g_ink.card.b, 1.0f);
			Rdraw_circle(p, mx + kChipMascot - 2.0f, my + 3.0f, 3.2f, g_ink.accent.r, g_ink.accent.g, g_ink.accent.b, 1.0f);
		}
		const float tx = mx + kChipMascot + 7.0f, ty = cy + (chip_h - nh - bh) * 0.5f;
		Rdraw_text(p, R_INVALID_ID, kChipNameFs, tx, ty, b.name.c_str(), g_ink.text.r, g_ink.text.g, g_ink.text.b, a);
		Rdraw_text(p, R_INVALID_ID, kChipBadgeFs, tx, ty + nh, b.badge.c_str(), g_ink.dim.r, g_ink.dim.g, g_ink.dim.b, absent ? 0.6f : 1.0f);
		cx += cw + 6.0f;
	}
	Rdraw_pop_clip_rect(p);
	// the fold, over what scrolled under it
	Rdraw_rect(p, 0, 0, fold_w_, sh - 1, 0, g_ink.card.r, g_ink.card.g, g_ink.card.b, 1.0f);
	Rdraw_text(p, R_INVALID_ID, lfs, 12, (sh - line_h(lfs)) * 0.5f, fold.c_str(), g_ink.dim.r, g_ink.dim.g, g_ink.dim.b, 1.0f);
	// "not used in this session yet", under the chip clicked
	if (hint_chip_ >= 0 && static_cast<size_t>(hint_chip_) < chips_.size()) {
		const std::string t = team_[strip_[static_cast<size_t>(hint_chip_)].bot].name + " is not used in this session yet";
		const float tw = text_w(11.0f, t), th = line_h(11.0f);
		const float bx = std::clamp(chips_[static_cast<size_t>(hint_chip_)].x, 6.0f, std::max(6.0f, width - tw - 26.0f)), by = sh + 6.0f;
		Rdraw_rect(p, bx + 1, by + 2, tw + 20, th + 12, 7, 0, 0, 0, g_ink.dark ? 0.35f : 0.1f);
		Rdraw_rect(p, bx, by, tw + 20, th + 12, 7, g_ink.card.r, g_ink.card.g, g_ink.card.b, 1.0f);
		Rdraw_rect_outline(p, bx, by, tw + 20, th + 12, 7, 1.0f, g_ink.border.r, g_ink.border.g, g_ink.border.b, 1.0f);
		Rdraw_text(p, R_INVALID_ID, 11.0f, bx + 10, by + 6, t.c_str(), g_ink.muted.r, g_ink.muted.g, g_ink.muted.b, 1.0f);
	}
}

int FlowGraphView::strip_hit(float lx, float ly) const {
	const float sh = strip_height();
	if (sh <= 0.0f || ly < 0 || ly >= sh) return -1;
	if (strip_collapsed_ || lx < fold_w_) return -2;
	for (size_t i = 0; i < chips_.size(); ++i)
		if (lx >= chips_[i].x && lx <= chips_[i].x + chips_[i].w) return static_cast<int>(i);
	return -1;
}

std::string FlowGraphView::tip_at(float lx, float ly) const {
	if (ly < strip_height()) {
		const int k = strip_hit(lx, ly);
		if (k == -2) return strip_collapsed_ ? "Show the team" : "Hide the team";
		if (k < 0 || static_cast<size_t>(k) >= strip_.size()) return {};
		const flow::StripEntry& e = strip_[static_cast<size_t>(k)];
		const std::string& name = team_[e.bot].name;
		if (e.nodes.empty()) return name + " is not used in this session yet \xC2\xB7 double-click to edit";
		return std::format("{} \xC2\xB7 {} node{} in this graph{} \xC2\xB7 click to find, double-click to edit", name, e.nodes.size(), e.nodes.size() == 1 ? "" : "s",
			e.presence == flow::Presence::Working ? ", working" : "");
	}
	// a card whose title did not fit: the whole of it
	const std::string id = hit(lx, ly);
	const flow::Node* n = id.empty() ? nullptr : graph_.node(id);
	if (!n) return {};
	const flow::CardText ct = card_text(*n, face_of ? face_of(*n) : Face{});
	const float room = (card_w_ - 12 - kMascot - 9 - 10) * zoom_;
	if (text_w(kTitleFs * zoom_, ct.title) <= room) return {};
	return ct.title + "\n" + ct.secondary;
}

std::string FlowGraphView::hit(float lx, float ly) const {
	if (ly < strip_height()) return {};
	for (size_t i = 0; i < layout_.nodes.size(); ++i) {
		const auto& n = layout_.nodes[i];
		const float x = pan_x_ + n.x * zoom_, y = pan_y_ + n.y * zoom_;
		if (lx >= x && lx <= x + card_w_ * zoom_ && ly >= y && ly <= y + card_h_ * zoom_) return graph_.nodes[i].id;
	}
	return {};
}

int FlowGraphView::event(Rid widget, const REvent* e, void* user_data) {
	auto* self = static_cast<FlowGraphView*>(user_data);
	switch (e->type) {
	case R_EVENT_MOUSE_WHEEL: {
		if (e->local_y < self->strip_height()) {
			// the strip scrolls sideways
			const float step = e->wheel_precise ? 24.0f : 48.0f;
			const float d = std::abs(e->wheel_x) > std::abs(e->wheel_y) ? e->wheel_x : e->wheel_y;
			self->strip_scroll_ -= d * step;
			Rwidget_invalidate(widget);
			return R_TRUE;
		}
		self->user_moved_ = true;
		const bool zoom = (e->modifiers & (R_MOD_CTRL | R_MOD_SUPER)) != 0;
		if (zoom) {
			const float before = self->zoom_;
			self->zoom_ = std::clamp(self->zoom_ * (1.0f + e->wheel_y * (e->wheel_precise ? 0.02f : 0.12f)), 0.3f, 2.5f);
			// around the pointer
			const float k = self->zoom_ / before;
			self->pan_x_ = e->local_x - (e->local_x - self->pan_x_) * k;
			self->pan_y_ = e->local_y - (e->local_y - self->pan_y_) * k;
		} else {
			const float step = e->wheel_precise ? 48.0f : 60.0f;
			self->pan_x_ += e->wheel_x * step;
			self->pan_y_ += e->wheel_y * step;
		}
		Rwidget_invalidate(widget);
		return R_TRUE;
	}
	case R_EVENT_MOUSE_DOWN: {
		Rwidget_focus(widget);
		if (e->local_y < self->strip_height()) {
			const int k = self->strip_hit(e->local_x, e->local_y);
			if (k == -2) {
				self->set_strip_collapsed(!self->strip_collapsed_);
				if (self->on_strip_collapsed) self->on_strip_collapsed(self->strip_collapsed_);
			} else if (k >= 0) {
				if (e->clicks >= 2) {
					self->hint_chip_ = -1;
					Rwidget_invalidate(widget);
					if (self->on_bot_open) self->on_bot_open(self->team_[self->strip_[static_cast<size_t>(k)].bot].id);
				} else {
					self->find_bot(static_cast<size_t>(k));
				}
			}
			return R_TRUE;
		}
		self->dragging_ = true;
		self->moved_ = false;
		self->drag_x_ = e->local_x;
		self->drag_y_ = e->local_y;
		const std::string id = self->hit(e->local_x, e->local_y);
		if (!id.empty()) {
			self->select(id, true);
			if (e->clicks >= 2 && self->on_open) self->on_open(id);
		}
		return R_TRUE;
	}
	case R_EVENT_MOUSE_MOVE: {
		if (self->dragging_) {
			const float dx = e->local_x - self->drag_x_, dy = e->local_y - self->drag_y_;
			if (std::abs(dx) + std::abs(dy) > 2.0f) self->moved_ = true;
			if (self->moved_) {
				self->user_moved_ = true;
				self->pan_x_ += dx;
				self->pan_y_ += dy;
				self->drag_x_ = e->local_x;
				self->drag_y_ = e->local_y;
				Rwidget_invalidate(widget);
			}
			return R_TRUE;
		}
		// a move to where the pointer already was (a repaint's) changes nothing
		if (e->local_x == self->mouse_x_ && e->local_y == self->mouse_y_) return R_FALSE;
		self->mouse_x_ = e->local_x;
		self->mouse_y_ = e->local_y;
		const std::string tip = self->tip_at(e->local_x, e->local_y);
		if (tip != self->tip_) {
			self->tip_ = tip;
			Rwidget_set_tooltip(widget, tip.empty() ? nullptr : tip.c_str());
		}
		const int chip = self->strip_hit(e->local_x, e->local_y);
		const int hover = chip >= 0 ? chip : -1;
		bool repaint = false;
		if (hover != self->hover_chip_) {
			self->hover_chip_ = hover;
			repaint = true;
		}
		// the "not used yet" hint goes when the pointer leaves its chip
		if (self->hint_chip_ >= 0 && hover != self->hint_chip_) {
			self->hint_chip_ = -1;
			repaint = true;
		}
		const std::string id = self->hit(e->local_x, e->local_y);
		if (id != self->hovered_) {
			self->hovered_ = id;
			repaint = true;
		}
		if (repaint) Rwidget_invalidate(widget);
		return R_FALSE;
	}
	case R_EVENT_MOUSE_UP:
		// a click on the canvas itself (not a drag): the found bot's cards back to normal
		if (self->dragging_ && !self->moved_ && !self->found_bot_.empty() && self->hit(e->local_x, e->local_y).empty()) {
			self->found_bot_.clear();
			Rwidget_invalidate(widget);
		}
		self->dragging_ = false;
		return R_TRUE;
	case R_EVENT_MOUSE_LEAVE:
		self->dragging_ = false;
		if (!self->hovered_.empty() || self->hover_chip_ >= 0 || self->hint_chip_ >= 0) {
			self->hovered_.clear();
			self->hover_chip_ = self->hint_chip_ = -1;
			Rwidget_invalidate(widget);
		}
		return R_FALSE;
	case R_EVENT_KEY_DOWN:
		if (e->key == R_KEY_ENTER && !self->selected_.empty() && self->on_open) {
			self->on_open(self->selected_);
			return R_TRUE;
		}
		if (e->codepoint == '0' || e->key == R_KEY_HOME) {
			self->fit();
			return R_TRUE;
		}
		return R_FALSE;
	default: return R_FALSE;
	}
}

} // namespace ed
