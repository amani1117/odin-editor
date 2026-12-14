// "Waiting for you" (Mod+Alt+W, the toolbar's 📥 badge): everything that waits for the user in one
// modal, each answered or dismissed in one click.
//   - a prompt of any session (a tool to allow: Allow / Deny here; a question: its chat)
//   - files a session asked to review (mark_for_review), a session that said it waits (set_status)
//   - a stalled session (Resume / Stop), conflicts in a session's place (Resolve)
//   - a watched pipeline that failed (Open / Send to agent)
//   - what routines produced: a draft (an MR reply: Post reply / Edit / Discard; anything else:
//     Send to agent / Open session / Discard) or a result
//   - an approval asked by a tool (MCP request_approval): its buttons answer the tool call
// Drafts, results and failed pipelines are kept across restarts (<config>/inbox.json); the rest
// is read from the sessions when they change (coalesced, nothing polls). A new item that needs
// the user comes with the teammate's face (a toast; a desktop notification when the editor is
// not in front).
#pragma once

#include "app/module.hpp"
#include "core/ipc.hpp"
#include "core/raven.hpp"
#include "inbox/inbox_model.hpp"

#include <Raven.h>

#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <vector>

namespace ed {

class ModalPanel;
class RichList;
namespace session {
class ChatView;
class Conversation;
} // namespace session

class Inbox : public Module {
public:
	explicit Inbox(EditorApp& app);
	~Inbox() override;
	void init() override;
	void shutdown() override;

	void open();
	// kept (a routine's draft / result, a failed pipeline): added (the same id replaces), the badge follows
	void add(inbox::Item item, bool notify = true);
	// how many wait (the badge)
	size_t count() const { return count_; }
	// what is shown (tests)
	const std::vector<inbox::Item>& items() const { return items_; }
	// a kept item gone (the background service answered or dropped it)
	void remove_kept(const std::string& id);
	// the modal on one item (a notification of the background service was clicked)
	void open_item(const std::string& id);

	// MCP request_approval: a card that waits for the user's choice; `reply` gets the chosen action
	struct Approval {
		std::string id, session, title, body;
		std::vector<std::string> actions;
		int timeout_s = 3600;
		ipc::Server::Reply reply;
		int64_t time = 0;
	};
	void request_approval(Approval approval);

	// tests: an item's action ("approve:<label>", "dismiss", "post"...); the selected item when id is ""
	void test_action(const std::string& id, const std::string& action);

private:
	void schedule_refresh();
	void refresh();          // the items again (kept + read from the sessions), the badge, the list
	void update_badge();
	bool build_modal();
	void fill_list();
	void show_selected();
	void act(const std::string& id, const std::string& action);
	void finish_approval(const std::string& id, const std::string& choice);
	void notify(const inbox::Item& item);
	void save();
	const inbox::Item* item(const std::string& id) const;
	std::vector<std::pair<std::string, std::string>> actions_of(const inbox::Item& item) const; // action, label

	inbox::Store store_;
	std::vector<inbox::Item> items_; // what is shown: kept + read, sorted
	std::deque<Approval> approvals_;
	size_t count_ = 0;
	Timer refresh_timer_;
	std::map<std::string, std::unique_ptr<Timer>> approval_timers_;
	std::string editing_id_; // the draft in the editor
	int signal_id_ = 0;
	std::shared_ptr<bool> alive_ = std::make_shared<bool>(true);

	std::unique_ptr<ModalPanel> modal_;
	std::unique_ptr<RichList> list_;
	std::unique_ptr<session::Conversation> conv_;
	std::unique_ptr<session::ChatView> view_;
	Rid root_ = R_INVALID_ID, title_ = R_INVALID_ID, meta_ = R_INVALID_ID, body_box_ = R_INVALID_ID, editor_ = R_INVALID_ID,
		empty_ = R_INVALID_ID, count_label_ = R_INVALID_ID;
	Rid buttons_[5] = { R_INVALID_ID, R_INVALID_ID, R_INVALID_ID, R_INVALID_ID, R_INVALID_ID };
	std::vector<std::string> button_actions_;
	std::string selected_;
	uint32_t revision_ = 0;
	static void on_button(Rid button, void* user_data);
};

} // namespace ed
