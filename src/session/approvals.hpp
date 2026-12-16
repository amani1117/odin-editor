// The editor's side of permission prompts: its approval rules (session/approval_rules) answer
// the prompts they match before they are shown; "Always allow…" on a prompt's card opens a small
// rule editor (the rule, where it is kept, allow or deny, only for this teammate) instead of a
// blind "always"; Settings › Claude lists the rules (remove).
//
// Routine sessions started in "draft" mode (routines/) never get to edit files: their Edit / Write
// prompts are denied here, whatever the rules say.
#pragma once

#include "session/approval_rules.hpp"

#include <Raven.h>

#include <functional>
#include <set>
#include <string>
#include <vector>

namespace ed {

class EditorApp;

namespace session {

class AgentSession;
struct Block;

class Approvals {
public:
	explicit Approvals(EditorApp& app);
	~Approvals();
	Approvals(const Approvals&) = delete;
	Approvals& operator=(const Approvals&) = delete;

	const std::vector<ApprovalRule>& rules() const { return rules_; }
	void add(ApprovalRule rule);
	void remove(const std::string& id);
	// told when the list changed (Settings repaints)
	std::function<void()> on_changed;

	// a session of a routine in draft mode: it may read and propose, never edit
	void set_draft(const std::string& session_key, bool draft);
	// re-checks pending prompts of `session` (called when bypass permissions turns on)
	void resolve_pending(AgentSession& session);

	// "Always allow…" on the prompt `block` of `session`: the rule editor; saved, the prompt is
	// allowed once (the rule answers the next ones). `answer` answers the prompt.
	void open_editor(AgentSession& session, size_t block, std::function<void(bool allowed)> answer);
	// tests (EDITOR_RUN rule:save / rule:cancel): the rule editor's buttons
	static void test_close(bool save);

	fs::path file() const;
	// the file changed by someone else (a Team Workspace pull): read again, Settings told
	void reload() {
		load();
		if (on_changed) on_changed();
	}

private:
	void load();
	void save();
	static void on_closed(Rid content, int result, void* user_data);
	static void on_button(Rid button, void* user_data);
	static void on_where(Rid combo, int index, void* user_data);
	static void on_rule_changed(Rid input, const char* text, void* user_data);
	void update_warning();

	EditorApp& app_;
	std::vector<ApprovalRule> rules_;
	std::set<std::string> drafts_;
	// the rule editor
	Rid dialog_ = R_INVALID_ID, rule_input_ = R_INVALID_ID, where_ = R_INVALID_ID, decision_ = R_INVALID_ID, only_ = R_INVALID_ID,
		warn_ = R_INVALID_ID;
	std::string editing_tool_, editing_teammate_, editing_input_;
	fs::path editing_project_, editing_cwd_;
	std::function<void(bool)> answer_;
};

} // namespace session
} // namespace ed
