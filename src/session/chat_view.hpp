// The conversation of an agent session, painted by hand (a Raven Custom
// widget): user bubbles, assistant text with light Markdown (headings, lists,
// quotes, fenced code, `inline code`, **strong**), collapsible thinking and
// tool cards, approval cards with their buttons, the result line of each turn.
//
// Every block keeps its layout (wrapped lines) until its text or the width
// changes, and only the blocks near the view are laid out at all: the others
// count with a height estimated from their text until they scroll near (what
// is on screen stays put when they are measured). A frame lays out the block
// that is streaming and paints the blocks on screen: a session of thousands
// of messages opens and scrolls as fast as a short one.
#pragma once

#include "session/agent_protocol.hpp"
#include "session/chat_search.hpp"
#include "ci/ci_model.hpp"
#include "features/find_target.hpp"

#include <Raven.h>

#include <array>
#include <compare>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace ed::session {

class ChatView : public FindTarget {
public:
	ChatView(Rid ui_font, Rid code_font, float font_size);
	~ChatView() override;

	// Mod+F in the conversation: every block's source is searched line by line
	Rid find_id() const override { return widget_; }
	uint64_t find_version() const override;
	int find_line_count() const override;
	std::string_view find_line(int index) const override;
	bool find_selection(TextRange& range) const override;
	TextPos find_cursor() const override;
	std::string find_selected_text() const override { return selected_text(); }
	void find_select(TextPos from, TextPos to) override;
	void set_find_highlights(const std::vector<FindMatch>& matches) override;
	void find_focus() override;
	bool find_read_only() const override { return true; }
	// the chat with the keyboard, else nullptr
	static ChatView* focused();
	// the first chat inside a widget (a session tab), else nullptr
	static ChatView* inside(Rid ancestor);
	// still there (the find widget keeps a pointer to the last target it painted)
	static bool alive(const FindTarget* target);
	bool has_find_marks() const { return !marks_.empty(); }
	ChatView(const ChatView&) = delete;
	ChatView& operator=(const ChatView&) = delete;

	Rid widget() const { return widget_; }
	void set_conversation(Conversation* conversation);
	// the same conversation, now whole (its newest part was shown first): the view keeps its
	// distance from the bottom (at the bottom it stays there)
	void replace_conversation(Conversation* conversation);
	// the blocks changed (streaming): lays out what changed, keeps the bottom in view when it was
	void refresh();
	void set_placeholder(std::string text);
	void scroll_to_bottom();
	void scroll_to_top();

	// the user answered an approval card
	std::function<void(size_t block, Block::Answer answer)> on_answer;
	// an AskUserQuestion card's Answer… button: its dialog
	std::function<void(size_t block)> on_ask;
	// a question answered in the chat itself (its options as buttons): question -> answer
	std::function<void(size_t block, std::vector<std::pair<std::string, std::string>> answers)> on_answer_questions;
	// a file path in a tool card was clicked
	std::function<void(const std::string& path)> on_open_path;
	// a bot's report: a file's [diff](odin-diff:<path>) clicked (the path still %-encoded)
	std::function<void(const std::string& path)> on_open_diff;
	// a bot's report: its details opened (true) / folded (its "▸ details" link, Enter / Space, the menu)
	std::function<void(size_t block, bool open)> on_details;
	// opens / folds the details of a bot's report (Block::expanded)
	void toggle_details(size_t block);
	// a skill's card (Block::Kind::Skill): where it comes from (its badge: "user", "plugin x"...)
	// and its one-line description; unset: the badge from its name and folder only
	struct SkillCard {
		std::string scope, description;
	};
	std::function<SkillCard(const Block& block)> skill_card;
	// a skill's card clicked: its sheet (unset: the card opens in place)
	std::function<void(size_t block)> on_open_skill;
	// a picture of a user message clicked: shown whole
	std::function<void(const BlockImageRef& image)> on_open_image;
	// a file named in the text was clicked (absolute path, 1-based line / column, 0 = none;
	// end_line: the last line of a range ":32-36", 0 = none; other_pane: Mod+click)
	std::function<void(const std::filesystem::path& path, int line, int column, int end_line, bool other_pane)> on_open_location;
	// who answers (messenger style): its mascot texture and name; "via" under it
	struct Speaker {
		Rid texture = R_INVALID_ID;
		std::string name, via;
		float r = -1.0f, g = 0.0f, b = 0.0f; // its color (r < 0: none, the accent)
	};
	std::function<Speaker()> speaker;
	// a turn's steps fold under a footer (the session's chat); false: every step in the flow (an
	// agent's own conversation, opened to see its work)
	bool fold_steps = true;
	// a document, not a conversation (a merge request's text, its threads): text blocks as plain
	// Markdown across the pane, no speaker, no bubble
	bool document = false;
	// as tall as its text, no scrolling of its own (a note in a list of cards; the list scrolls):
	// the wheel goes to the parent
	void fit_content();
	// a teammate's report: who wrote it (its subagent_type) and the task it was given
	std::function<Speaker(const std::string& agent, const std::string& task)> agent_speaker;
	// the status a teammate's report ends with ("## STATUS: READY"...): 0 none, 1 ok, 2 warn, 3 error, and its word
	std::function<std::pair<int, std::string>(std::string_view report)> report_status;
	// who works now, at the end of the conversation: one live bubble per teammate (the main one
	// first), with what it does and, for the main one, the plan it follows
	struct LiveRow {
		enum class State : uint8_t { Thinking, Working, Writing, WaitingYou, Done, Failed };
		Rid texture = R_INVALID_ID;
		std::string name, line; // "Maestro", "running cmake --build · 12s"
		float r = -1.0f, g = 0.0f, b = 0.0f;
		State state = State::Working;
		bool main = false;
		float bob = 0.0f; // the avatar's offset (its animation)
		int frame = 0;    // the spinner's frame of running lines
		struct Step {
			std::string text;
			int status = 0; // 0 to do, 1 in progress, 2 done
		};
		// its background tasks: one line each (status 1 running, 2 done, 3 failed, 4 needs you);
		// key: the task, opened on a click
		struct Sub {
			std::string text, key;
			int status = 1;
			bool stoppable = false; // a ✕ at its right: on_stop_task(key)
			bool stopping = false;  // asked to stop, its end not seen yet
		};
		std::vector<Sub> subs;
		std::string line_key; // a bubble that is one task: that task
		bool line_stoppable = false, line_stopping = false; // its ✕ (on_stop_task(line_key)), "stopping…"
		std::vector<Step> plan; // the main one: its checklist ("plan 2/4")
		std::string plan_title;
		// the pipelines its tasks wait on (ci::Card): stages, what runs, the downstream pipelines
		std::vector<ci::Card> cards;
		// its tasks' ids ("dlg-d1", a tool_use id): a delegated teammate's prompts (approval blocks of the
		// conversation shown for another session, Block::forward_key, with one of these agent_ids) are
		// painted INSIDE this bubble, under its lines, instead of as cards of their own
		std::vector<std::string> prompt_keys;
		// an amber line under its words ("no activity for 12m · may be stalled") with Resume / Stop
		std::string notice;
		// the notice's buttons, left to right (empty: Resume / Stop, a stall's); its sign ("" ⚠)
		struct NoticeAction {
			std::string id, label;
			bool danger = false;  // red
			bool primary = false; // filled
		};
		std::vector<NoticeAction> actions;
		std::string notice_icon;
	};
	std::function<std::vector<LiveRow>()> live;
	// a live bubble's notice button: "resume", "stop" (a stall), or the id of one of its `actions`
	std::function<void(const std::string& what)> on_stall;
	// a background task's line clicked: its conversation
	std::function<void(const std::string& key)> on_open_task;
	// a background task's ✕ (or "Stop this task" in its menu): stop that one task
	std::function<void(const std::string& key)> on_stop_task;
	// any press on the conversation (a drawer over it closes)
	std::function<void()> on_press;
	// a click on a background task's line: its menu (Open / Stop this task / Copy id); unset: on_open_task
	std::function<void(const std::string& key)> on_task_menu;
	// the pipeline a tool call (Bash, Agent, a task's card) waited on: its card under the turn
	// it ended in (the ones still waited on are in the live bubbles)
	std::function<std::optional<ci::Card>(const std::string& tool_id)> pipeline_card;
	// a pipeline card's button: "open", "log", "send"
	std::function<void(const std::string& key, const std::string& what)> on_pipeline;
	// "Save to clips": the text, the block it came from (its pin button, the menu)
	std::function<void(size_t block, const std::string& text)> on_save_clip;
	// scrolls to a block (its top near the top of the view); false when it is not there
	bool scroll_to_block(size_t block);
	// the text of a block as it would be copied
	std::string block_text(size_t block) const;
	// where relative paths in the text are looked for, in order (session folder, repository, workspace)
	void set_link_roots(std::vector<std::filesystem::path> roots) {
		if (roots == link_roots_) return;
		link_roots_ = std::move(roots);
		for (Layout& l : layouts_) l.links_revision = UINT32_MAX; // looked for again where the roots changed
	}

	// EDITOR_PROFILE: the next paint is timed and marked ("chat painted")
	bool profile_next_paint = false;

	// text selection (drag, double / triple click, Shift+click, Mod+A); copied as markdown source
	bool has_selection() const { return anchor_ != caret_; }
	std::string selected_text() const;
	void select_all();

private:
	// Sign: an operator in prose (-> => != ...) drawn with the code font, so its ligature shows
	enum class Style : uint8_t { Normal, Strong, Code, Dim, Heading, Accent, Error, Mono, Sign, Name, StatusOk, StatusWarn };
	static constexpr size_t kNoSource = static_cast<size_t>(-1);
	struct Run {
		std::string text;
		Style style = Style::Normal;
		float x = 0.0f;
		size_t src = kNoSource; // byte offset of text in the block's source (kNoSource: decoration)
	};
	struct Line {
		std::vector<Run> runs;
		float y = 0.0f, h = 0.0f;
		bool code = false;  // a line of a fenced block: tinted background
		bool quote = false; // a bar at the left
		bool rule = false;  // a horizontal rule (---)
		// a line of a table row: the column edges (absolute x, first and last are the table's sides)
		std::shared_ptr<const std::vector<float>> table_cols;
		int table_row = -1;    // 0 the header
		bool row_first = false, row_last = false;
	};
	struct Layout {
		uint32_t revision = UINT32_MAX;
		float width = -1.0f;
		bool collapsed = false;
		float height = 0.0f;
		float box_x = 0.0f, box_w = 0.0f; // the card or bubble around the lines
		float thumbs_h = 0.0f;            // a user message's pictures, above its bubble
		float bubble_y = 0.0f;            // the top of the bubble (under the name and time)
		bool stacked = false;             // a further message of the same speaker: close under the one before
		float indent = 0.0f;              // laid out inside a live bubble (a delegated teammate's prompt)
		// a question's options, drawn as buttons in its bubble
		struct Choice {
			float x = 0, y = 0, w = 0, h = 0;
			int question = 0, option = -1; // option -1: Send; -2: Other... (the dialog)
		};
		std::vector<Choice> choices;
		bool avatar = false;              // the first answer of a turn: the speaker's mascot and name
		bool own_who = false;             // a teammate's report: its own speaker below
		std::string skill_scope, skill_desc; // a skill's card: its badge and description
		float head_h = 0.0f;                 // a skill's card: its header (the body opens under it)
		Speaker who;
		std::vector<Line> lines;
		// file references found in the source (kept across re-layouts of the same revision)
		struct Link {
			size_t from = 0, to = 0; // source bytes
			std::filesystem::path path;
			int line = 0, column = 0;
			int end_line = 0;
			std::string url; // a web link ([text](https://...), a bare URL): opened in the browser
		};
		std::vector<Link> links;
		uint32_t links_revision = UINT32_MAX; // the revision they were asked for
		// not laid out yet (away from the view): its height is an estimate from its text's size
		uint32_t est_revision = UINT32_MAX, est_chars = 0, est_lines = 0;
		float est_width = -1.0f;
		bool est_collapsed = false;
	};
	enum class Action : uint8_t { Toggle, Allow, Always, Deny, Select, OpenPath, OpenLink, OpenImage, ToggleGroup, Pick, Send, Other, ToggleTurn, OpenTask, SaveClip, Pipeline, Stall, StopTask, OpenSkill };
	struct Hit {
		float x, y, w, h;
		size_t block;
		Action action;
		int index = -1; // OpenLink: the link
	};
	// a place in the conversation: a block and a byte of its source
	struct Pos {
		size_t block = 0, offset = 0;
		auto operator<=>(const Pos&) const = default;
	};

	static void on_paint(Rid widget, RPainter* painter, float width, float height, void* user_data);
	static int on_event(Rid widget, const REvent* event, void* user_data);
	static void on_destroy(Rid widget, void* user_data);
	void paint(RPainter* painter, float width, float height);
	bool handle(const REvent& event);

	// layout
	void relayout(float width);
	void layout_block(size_t index, float width);
	// the block's layout is not the one of its text, width and state (to lay out again)
	bool stale(size_t index, float width) const;
	// a height for a block not laid out (from its text's size)
	void estimate(size_t index, float width);
	// the blocks' tops (offsets_), the cards and the live bubbles after them
	void place(float width);
	size_t must_layout_ = static_cast<size_t>(-1); // laid out at the next relayout whatever its place
	// where the next relayout puts the view: a block's top + dy (scroll_to_block, find), or a
	// distance from the bottom (the conversation replaced by a longer one with the same end)
	size_t pin_block_ = static_cast<size_t>(-1);
	float pin_dy_ = 0.0f;
	float keep_from_bottom_ = -1.0f;
	void wrap_table(std::string_view text, const std::vector<std::string_view>& rows, float x0, float width, Style base, std::vector<Line>& out,
		float& y) const;
	void wrap_markdown(std::string_view text, float x0, float width, Style base, std::vector<Line>& out, float& y) const;
	// base: the source offset of text[0] (kNoSource: not selectable)
	void wrap_plain(std::string_view text, size_t base, Rid font, float size, float x0, float width, Style style, std::vector<Line>& out, float& y) const;
	float advance(Rid font, float size, std::string_view text) const;
	// the width left for a tool card's argument on its header line
	float tool_arg_room(const Block& block, float inner) const;
	float line_height(Style style) const;
	Rid font_of(Style style) const;
	float text_height(Style style) const;
	float size_of(Style style) const;
	float content_height() const { return offsets_.empty() ? 0.0f : offsets_.back(); }
	void clamp_scroll();
	float max_scroll() const;

	// selection
	static std::string source_of(const Block& block);
	Pos pos_at(float x, float y) const;
	void select_word(Pos at);
	void select_line(Pos at);
	void copy_selection() const;
	void open_context_menu(const REvent& event);
	static void on_menu_item(Rid item, void* user_data);
	// links: candidates of a block's source checked on a worker, the result kept per revision
	void find_links(size_t block);

	Rid widget_ = R_INVALID_ID;
	Rid ui_font_ = R_INVALID_ID, code_font_ = R_INVALID_ID;
	float font_size_ = 13.0f;
	Conversation* conversation_ = nullptr;
	std::vector<Layout> layouts_;
	std::vector<float> offsets_; // top of each block, plus the end
	// consecutive tool steps shown as one row (session::group_tools): recomputed with the offsets
	std::vector<ToolGroup> groups_;
	std::vector<int> group_at_;   // per block: the group it is in, -1 none
	std::vector<float> row_top_;  // per block: the top of its group's row when it starts one, else -1
	std::unordered_set<std::string> open_groups_; // groups expanded, by their first step's id
	// turns: their steps folded under the last answer as one footer line, opened on a click
	std::vector<TurnInfo> turns_;
	std::vector<int> turn_at_;          // per block: its turn, -1 none (before the first message)
	std::vector<int> footer_at_;        // per block: the turn whose footer follows it, -1 none
	std::vector<float> footer_top_;     // per block: the footer's top
	std::unordered_set<size_t> open_turns_; // by the turn's first block
	bool turn_open(int turn) const;
	// groups_, turns_ and what depends on the blocks only: of this find_version()
	uint64_t structure_version_ = UINT64_MAX;
	std::vector<char> turn_folds_;  // per turn: it has a footer (something to fold)
	std::vector<size_t> waits_;     // the Bash / Task / Agent calls (a pipeline card may follow them)
	std::vector<LiveRow> live_;          // asked at each layout
	float live_top_ = 0.0f;
	std::vector<float> live_heights_;
	// a delegated teammate's prompts painted inside its live bubble: block -> the bubble (live_ index),
	// and the block's top inside it (from the bubble's top)
	std::unordered_map<size_t, size_t> embed_row_;
	std::unordered_map<size_t, float> embed_y_;
	float indent_of(size_t block) const;
	std::vector<std::string> live_keys_; // the tasks the live lines open (Hit::index)
	std::vector<std::string> notice_ids_; // the notice buttons painted (Hit::index of Action::Stall)
	// pipeline cards: the ones of the history after their block (by block), their tops this layout
	std::unordered_map<size_t, std::vector<ci::Card>> cards_at_;
	std::vector<std::pair<float, ci::Card>> card_tops_;
	std::vector<std::pair<std::string, std::string>> card_actions_; // (card key, button) of Hit::index
	struct CardPaint;
	// a pipeline card at x, y of width w: its height (`p` null: measured only)
	float paint_card(const ci::Card& card, float x, float y, float w, bool live, const CardPaint* p);
	// the options picked so far in a question bubble: by request id, per question
	std::unordered_map<std::string, std::vector<std::vector<bool>>> picked_;
	Speaker who_; // the speaker, asked once per relayout
	float column_x() const; // where the speaker's messages and steps start
	int hover_group_ = -1;
	bool hidden(size_t block) const;
	bool folded_away(size_t block) const;
	std::vector<char> hidden_; // per block: hidden(), as of the last layout
	std::vector<Hit> hits_;
	std::string placeholder_;
	float width_ = 0.0f, height_ = 0.0f;
	bool fit_ = false;
	float fit_height_ = -1.0f;
	static void on_measure(Rid widget, float* width, float* height, void* user_data);
	float scroll_ = 0.0f;
	bool stick_bottom_ = true;
	bool dragging_thumb_ = false;
	float thumb_grab_ = 0.0f;
	int selected_ = -1;
	int hover_ = -1;
	int hover_text_ = -1; // the message under the mouse: its pin button
	int hover_link_block_ = -1, hover_link_ = -1;
	Pos anchor_, caret_;
	bool selecting_ = false, dragged_ = false;
	float press_x_ = 0.0f, press_y_ = 0.0f;
	Hit pending_{}; // a link or path pressed: opened on release when the mouse did not drag
	bool pending_open_ = false, pending_other_pane_ = false;
	Pos menu_at_;
	std::string menu_task_; // the background task under the menu (its "Stop this task")
	Rid menu_ = R_INVALID_ID;
	std::vector<std::filesystem::path> link_roots_;
	std::shared_ptr<bool> alive_ = std::make_shared<bool>(true);
	// find: the source of every block cut in lines (rebuilt when the conversation changes)
	mutable std::vector<SearchLine> search_lines_;
	mutable uint64_t search_version_ = UINT64_MAX;
	void build_search_lines() const;
	Pos pos_of(TextPos at) const;
	TextPos text_pos_of(Pos at) const;
	// opens what hides a block (a folded turn, a group of steps, a collapsed card)
	void reveal(size_t block);
	struct Mark {
		size_t from = 0, to = 0;
		bool current = false;
	};
	std::unordered_map<size_t, std::vector<Mark>> marks_; // by block
	// glyph advances per (font, size): ASCII in an array, the rest in a map
	struct Advances {
		std::array<float, 128> ascii{};
		std::unordered_map<uint32_t, float> other;
	};
	mutable std::unordered_map<uint64_t, Advances> advances_;
};

} // namespace ed::session
