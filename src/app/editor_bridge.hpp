// The running editor's side of Claude's MCP tools: a local IPC server
// (core/ipc.hpp) that `odin-editor --mcp` (src/mcp) forwards tool calls to.
// Requests arrive on IPC threads and are handled on the UI thread; ask_user
// answers when the user does (a dialog), the others at once.
//
// The endpoint goes to <config>/ipc/current.json (the newest instance) and to the
// environment of every Claude the editor starts (ODIN_IPC, with the
// session's key in ODIN_SESSION), so the tools reach this window and
// know which session calls.
#pragma once

#include "app/module.hpp"
#include "core/ipc.hpp"
#include "core/raven.hpp"

#include <deque>
#include <memory>
#include <string>

namespace ed {

namespace assistant {
class TeamStore;
}

class EditorBridge : public Module {
public:
	explicit EditorBridge(EditorApp& app);
	~EditorBridge() override;
	void init() override;
	void shutdown() override;

	// the endpoint this editor listens on ("" when the server could not start)
	const std::string& endpoint() const { return endpoint_; }
	// the environment a Claude started by the editor gets (empty when no server)
	std::vector<std::string> claude_env(const std::string& session_key) const;
	// headless tests: answers / declines the question shown
	void answer_question(const std::string& text, bool decline = false);

private:
	void dispatch(const std::string& method, const Json& params, ipc::Server::Reply reply);
	Json editor_state(const Json& params);
	Json open_file(const Json& params);
	Json show_diff(const Json& params);
	Json mark_for_review(const Json& params);
	Json add_place(const Json& params);
	Json set_status(const Json& params);
	Json run_targets();
	// the Odin Assistant's tools (src/assistant): the search scope, the palette's commands, git's and the app's views
	Json search_scope_get();
	// search / find_files: the index of the calling session's workspace, in scope (features/index_search)
	void index_tool(const std::string& method, const Json& params, ipc::Server::Reply reply);
	Json search_scope_set(const Json& params);
	Json editor_commands(const Json& params);
	void run_editor_command(const Json& params, ipc::Server::Reply reply);
	Json open_git(const Json& params);
	Json open_view(const Json& params);
	Json open_workspace(const Json& params);
	// switches to the workspace `folder` (a folder or a workspace file); false when it did not
	// (unsaved files the user kept, not a folder)
	bool switch_workspace(const std::filesystem::path& folder);
	Json run_action(const std::string& method, const Json& params);
	// the team and the workflow (assistant/team_tools): team_list, engines_list, workflow_get read;
	// teammate_set, teammate_create, workflow_set ask the user with the diff first, then apply (Undo after)
	bool team_tool(const std::string& method, const Json& params, ipc::Server::Reply& reply);
	// each engine's own setup (engine/engine_setup): engine_setup_get reads; engine_mcp_add /
	// engine_mcp_remove ask the user first (a card, else the inbox), then run the engine's CLI
	bool engine_tool(const std::string& method, const Json& params, ipc::Server::Reply& reply);
	std::unique_ptr<assistant::TeamStore> team_store_;

	// ask_user: one dialog at a time, the others wait their turn
	struct Question {
		std::string session, question;
		std::vector<std::string> options;
		int timeout_s = 600;
		ipc::Server::Reply reply;
	};
	void ask(Question question);
	void show_next_question();
	void finish_question(Json answer);
	static void on_question_closed(Rid content, int result, void* user_data);
	static void on_option_clicked(Rid button, void* user_data);

	ipc::Server server_;
	std::string endpoint_;
	std::deque<Question> questions_;
	bool asking_ = false;
	Rid dialog_ = R_INVALID_ID, answer_input_ = R_INVALID_ID;
	std::vector<std::string> shown_options_;
	Timer question_timer_;
	std::shared_ptr<bool> alive_ = std::make_shared<bool>(true);
};

} // namespace ed
