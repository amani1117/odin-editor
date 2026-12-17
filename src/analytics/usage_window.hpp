// "AI: Token Usage…" (command ai.usage): what the AI sessions spent, on every engine, as a dismissible
// modal. The numbers come from usage_model (the turn log every session writes, the Claude Code
// transcripts for the history before it) read on a worker; the range (Today / 7 / 30 days), the scope
// (all projects / this one) and the engine pick what is shown. Sections: the summary tiles, the tokens
// per day, workflow health and workflow efficiency (the insights, each with its numbers and what it
// could save), the breakdowns (engine, model, origin, bot, project, the largest sessions: a click opens
// one). "Get Feedback" sends the aggregated numbers (no conversation, no file names) to the engine in
// use through its one-shot mode and shows its recommendations, kept in <config>/usage/feedback.md.
#pragma once

#include "analytics/usage_model.hpp"
#include "app/module.hpp"

#include <Raven.h>

#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace ed {

class ModalPanel;

namespace session {
class ChatView;
class Conversation;
} // namespace session

class UsageWindow : public Module {
public:
	explicit UsageWindow(EditorApp& app);
	~UsageWindow() override;
	void init() override;
	void open();
	// the session header's context menu: this project, on `engine` ("" every engine)
	void open_for_project(const std::string& engine);
	// tests (EDITOR_RUN usage:<what>): open, demo (the fixture month, in memory), range:today|week|month,
	// scope:all|project, engine:<id>|all, feedback-demo (a canned answer), scroll:<y>, dump (on stderr)
	void test(const std::string& what);

private:
	struct Hit {
		std::function<void()> fn;
	};
	bool build();
	void reload();
	void recompute();
	void render();
	void render_feedback();
	void load_feedback();
	void get_feedback();
	void open_session(const std::string& key, const std::string& engine, const std::string& cwd, const std::string& title);
	analytics::Query query() const;
	std::vector<std::pair<std::string, std::string>> names() const;
	void on_click(Rid button, std::function<void()> fn, bool dynamic);
	static void on_hit(Rid button, void* user_data);
	void sync_segments();

	std::unique_ptr<ModalPanel> modal_;
	Rid root_ = R_INVALID_ID, body_ = R_INVALID_ID, engines_ = R_INVALID_ID, status_ = R_INVALID_ID, source_ = R_INVALID_ID;
	Rid fb_by_ = R_INVALID_ID, fb_button_ = R_INVALID_ID, fb_box_ = R_INVALID_ID;
	Rid range_buttons_[3] = { R_INVALID_ID, R_INVALID_ID, R_INVALID_ID };
	Rid scope_all_ = R_INVALID_ID, scope_project_ = R_INVALID_ID;
	std::unique_ptr<session::Conversation> conv_;
	std::unique_ptr<session::ChatView> fb_view_;
	uint32_t revision_ = 0;

	analytics::Range range_ = analytics::Range::Week;
	bool only_project_ = false;
	std::string engine_; // "" all
	bool demo_ = false;

	std::shared_ptr<const std::vector<analytics::Turn>> turns_;
	size_t log_turns_ = 0, estimated_turns_ = 0;
	analytics::Report report_;
	bool have_report_ = false;
	unsigned long long generation_ = 0;

	analytics::Feedback feedback_;
	bool asking_ = false;
	std::string fb_status_;

	std::vector<std::unique_ptr<Hit>> hits_, dynamic_hits_;
	std::shared_ptr<bool> alive_ = std::make_shared<bool>(true);
};

} // namespace ed
