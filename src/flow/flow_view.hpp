// The execution graph of a session, drawn (the Agents Board's Flow tab): flow_model's layered
// layout left to right, a card per node (the teammate's mascot, its engine / model badge, a state
// stripe and color, the elapsed time and cost, the STATUS it ended with, "×2" for a loop's rounds),
// edges as curves with their labels, loops as arcs under the cards with a round counter. Drag to
// pan, Mod+wheel (or pinch) to zoom, a click selects a node, a double click opens its session.
// It paints only when asked: a new graph revision, a pan / zoom, the selection; the elapsed times
// tick once a second only while a node runs and the view is shown (zero idle CPU).
// A card's title is what the node does (the task, the session's name), the small line under it who
// does it ("general-purpose · background bot", "Revi · Antigravity · gemini-low").
// The team strip on top: every bot of the team (Maestro first), dimmed when it has no node in the
// graph, lit when it has one, with an accent ring and a dot while one of its nodes works. A click
// finds its nodes in the graph (again: the next one), a double click opens its form; it folds
// into one line (the fold is the caller's to keep).
#pragma once

#include "flow/flow_model.hpp"

#include <Raven.h>

#include <functional>
#include <string>
#include <vector>

namespace ed {

class FlowGraphView {
public:
	// a node's face: its mascot texture and color, its display name, the engine's short name
	struct Face {
		Rid texture = R_INVALID_ID;
		float r = 0.6f, g = 0.5f, b = 0.9f;
		std::string name;
		bool bot = false;          // a bot of the team (its name, engine and model under the title)
		std::string session_title; // the session node: the session's current name
	};
	// a bot of the strip: its mascot, its name, its "Codex · gpt-5" badge
	struct StripBot {
		std::string id, name, badge;
		Rid texture = R_INVALID_ID;
		float r = 0.6f, g = 0.5f, b = 0.9f;
		bool orchestrator = false, enabled = true;
	};
	FlowGraphView();
	~FlowGraphView();
	FlowGraphView(const FlowGraphView&) = delete;
	FlowGraphView& operator=(const FlowGraphView&) = delete;

	Rid widget() const { return widget_; }
	// the graph to draw (copied); the selection kept when its node is still there
	void set_graph(const flow::Graph& graph);
	const flow::Graph& graph() const { return graph_; }
	void set_empty_text(std::string text);
	const std::string& selected() const { return selected_; }
	void select(const std::string& id, bool notify);
	// everything in view (zoom to fit, centered); all false: not below a readable zoom (a tall graph
	// starts at its top)
	void fit(bool all = true);
	// "now" for elapsed times (epoch seconds); a repaint
	void tick(int64_t now);
	// the team for the strip (its order: flow::team_strip's)
	void set_team(std::vector<StripBot> bots);
	void set_strip_collapsed(bool collapsed);
	bool strip_collapsed() const { return strip_collapsed_; }
	// what the strip shows now (tests): "maestro:present revi:working fixo:absent"
	std::string strip_text() const;
	// a click on a bot of the strip (tests: as the user's)
	void click_bot(const std::string& id);

	std::function<Face(const flow::Node& node)> face_of;
	std::function<std::string(const std::string& engine)> engine_name; // "": the engine in use
	std::function<void(const std::string& id)> on_select;
	std::function<void(const std::string& id)> on_open;
	std::function<void(const std::string& id)> on_bot_open;  // a double click on a bot of the strip
	std::function<void(bool collapsed)> on_strip_collapsed;  // folded / unfolded by the user

private:
	static void paint(Rid widget, RPainter* painter, float width, float height, void* user_data);
	static int event(Rid widget, const REvent* event, void* user_data);
	void paint_card(RPainter* painter, const flow::Node& node, float x, float y) const;
	void paint_strip(RPainter* painter, float width);
	std::string hit(float local_x, float local_y) const;
	flow::CardText card_text(const flow::Node& node, const Face& face) const;
	// the card's height and the strip's, from the font's metrics
	void measure();
	float strip_height() const;
	void restrip();
	// the strip's chip under the point: its index in strip_, -1 none; -2 the fold button
	int strip_hit(float local_x, float local_y) const;
	void find_bot(size_t index);
	std::string tip_at(float local_x, float local_y) const;

	Rid widget_ = R_INVALID_ID;
	flow::Graph graph_;
	flow::Layout layout_;
	std::string selected_, hovered_, empty_text_ = "No delegations or flows in this session yet \xE2\x80\x94 ask Maestro to delegate, type /flow <name> <task> in the chat, or use Run a flow\xE2\x80\xA6";
	float card_w_ = 236.0f, card_h_ = 74.0f, title_h_ = 16.0f;
	// the team strip
	std::vector<StripBot> team_;
	std::vector<flow::StripEntry> strip_;
	struct Chip {
		float x = 0, w = 0;
	};
	std::vector<Chip> chips_;       // where each chip of strip_ was drawn (strip_scroll_ included)
	float strip_scroll_ = 0.0f, strip_content_w_ = 0.0f, fold_w_ = 0.0f;
	bool strip_collapsed_ = false;
	std::string found_bot_;         // the bot whose nodes are lit (a click on it)
	size_t found_next_ = 0;         // the next of its nodes a click goes to
	int hint_chip_ = -1;            // "not used in this session yet" under that chip (until the pointer leaves it)
	int hover_chip_ = -1;
	std::string tip_;
	float mouse_x_ = -1.0f, mouse_y_ = -1.0f;
	bool fit_all_ = false;          // the next fit shows everything, however small (Fit, 0)
	float zoom_ = 1.0f, pan_x_ = 24.0f, pan_y_ = 24.0f;
	float view_w_ = 0.0f, view_h_ = 0.0f;
	bool dragging_ = false, moved_ = false, fitted_ = false, user_moved_ = false;
	float drag_x_ = 0.0f, drag_y_ = 0.0f;
	int64_t now_ = 0;
};

} // namespace ed
