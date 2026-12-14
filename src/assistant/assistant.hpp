// The Odin Assistant (docs/features.md "Odin Assistant"): a chat about the APP itself, in a drawer
// opened by the sparkle beside the Settings gear (palette "Ask Odin…", Mod+Alt+A).
//
// It runs one session of its own on the user's default engine (Settings › AI), in the workspace's
// root, with a system prompt about Odin's capabilities (assistant_model) that tells it to act
// through Odin's MCP tools: search_scope_set, open_git, open_view, run_editor_command... Its
// permission mode is the default one: what changes something shows an approval card in its chat,
// what only reads or shows is allowed by rule. It is not one of the AI SESSIONS (never listed
// there, never restored with the workspace's sessions).
//
// What its tools did shows under the chat as compact cards ("✓ Search scope: only 3 folders
// matching 'apuracao' · Undo"); a palette command that quits / deletes / resets asks there first.
#pragma once

#include "app/module.hpp"
#include "core/raven.hpp"
#include "workspace/search_scope.hpp"

#include <Raven.h>

#include <deque>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace ed {

class ModalPanel;
namespace session {
class AgentSession;
class ChatView;
} // namespace session

class Assistant : public Module {
public:
	explicit Assistant(EditorApp& app);
	~Assistant() override;
	void init() override;
	void shutdown() override;

	void open();
	void toggle();
	bool is_open() const;
	// a new conversation (the old one's process stops)
	void reset();
	// the session the drawer talks to ("" none yet)
	const std::string& session_key() const { return key_; }
	bool is_session(const std::string& key) const { return !key.empty() && key == key_; }
	// sends `text` as the user (tests: EDITOR_RUN "assistant:<text>")
	void ask(const std::string& text);

	// An action one of its tools took (the bridge tells it): a card under the chat; `undo`: the
	// search scope before, for its Undo button. Another session's actions: nothing.
	void record(const std::string& session, std::string text, std::optional<scope::SearchScope> undo = std::nullopt, bool ok = true);
	// A change it made that Undo takes back (the team, the workflow): `detail` its diff, under the line
	void record_change(const std::string& session, std::string text, std::function<void()> undo, std::vector<std::string> detail = {});
	// A command that needs the user's word (run_editor_command): a card with Run / Cancel in the
	// drawer; false when `session` is not the assistant's (the caller asks elsewhere). `detail`: lines
	// under the question (the diff of a change); `yes`: its button ("Apply" turns the card into the
	// result's card when the change is applied)
	bool confirm(const std::string& session, const std::string& what, std::function<void(bool)> done, std::vector<std::string> detail = {},
		std::string yes = "Run");
	// tests (EDITOR_RUN "ascard:<apply|cancel|undo|dump>"): the newest card's button, or the cards on stderr
	void test(const std::string& command);
	// the self-check's last verdict: Odin's tools as the session reported them ("" not reported yet,
	// "ok", else the warning's line)
	const std::string& tool_check() const { return tool_check_; }

private:
	bool build();
	void ensure_session();
	void send();
	void update_header();
	void fill_actions();
	// the self-check (on every report of the session's MCP servers): a warning card with Reconnect
	// when Odin's tools are missing
	void check_tools();
	void reconnect();
	std::string prompt() const;
	static int on_composer_event(Rid editor, const REvent* event, void* user_data);
	static void on_card_button(Rid button, void* user_data);

	struct Action {
		int id = 0;
		std::string text;
		bool ok = true;
		std::optional<scope::SearchScope> undo;
		std::function<void()> undo_change; // a change of the team / the workflow taken back
		std::vector<std::string> detail;   // lines under it (a change's diff)
		bool undone = false;
		std::function<void(bool)> confirm; // a pending confirmation (Run / Cancel)
		std::string yes = "Run";
		bool warning = false;              // the self-check's card (Reconnect)
	};
	std::deque<Action> actions_;
	// a card's button: 0 Undo, 1 Run / Apply, 2 Cancel
	void press(Action& a, int what);
	void self_scope_undo(const scope::SearchScope& before);
	int next_action_ = 1;
	struct CardButton {
		Assistant* self;
		int id;
		int what; // 0 undo, 1 run, 2 cancel, 3 reconnect
	};
	std::deque<CardButton> card_buttons_;

	std::unique_ptr<ModalPanel> modal_;
	Rid root_ = R_INVALID_ID, composer_ = R_INVALID_ID, actions_box_ = R_INVALID_ID;
	std::unique_ptr<session::ChatView> chat_;
	std::unique_ptr<session::AgentSession> session_;
	std::string key_;
	std::string tool_check_;
	int serial_ = 0;
	std::shared_ptr<bool> alive_ = std::make_shared<bool>(true);
};

} // namespace ed
