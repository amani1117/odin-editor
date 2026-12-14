// A subagent's own conversation, read-only, in a modal over the editor: what
// an agent the session started (Agent / Task tool) is doing or did, from
// Claude Code's subagents/agent-<id>.jsonl next to the session's transcript.
// While the agent runs, the file is read again when it grows.
#pragma once

#include "session/agent_protocol.hpp"
#include "session/agent_summary.hpp"
#include "core/raven.hpp"

#include <Raven.h>

#include <filesystem>
#include <memory>
#include <string>
#include <vector>

namespace ed {

class EditorApp;
class ModalPanel;

namespace session {

class ChatView;

// a subagent's transcript in <session>/subagents: agent-<id>.jsonl, else the one whose
// .meta.json names the Agent tool call; empty when none
fs::path find_transcript(const fs::path& dir, const std::string& agent_id, const std::string& tool_use_id);

class SubagentViewer {
public:
	explicit SubagentViewer(EditorApp& app);
	~SubagentViewer();
	SubagentViewer(const SubagentViewer&) = delete;
	SubagentViewer& operator=(const SubagentViewer&) = delete;

	struct Target {
		std::string title;    // its description
		std::string state;    // "running · Bash: npm test · 41s"
		fs::path dir;         // <session>/subagents
		std::string agent_id; // agent-<id>.jsonl; empty: found by tool_use_id in the .meta.json files
		std::string tool_use_id;
		bool live = false;    // still running: read again as it grows
		std::string agent_type; // its subagent_type: whose face it speaks with
	};
	void open(Target target);
	// the state line of the agent shown, while it runs
	void update_state(const std::string& tool_use_id, const std::string& state, bool live);
	bool visible() const;

private:
	bool build();
	void load();
	void update_summary();
	void set_task_open(bool open);

	EditorApp& app_;
	std::unique_ptr<ModalPanel> panel_;
	std::unique_ptr<ChatView> chat_;
	Conversation conversation_;
	Target target_;
	Rid title_ = R_INVALID_ID, state_ = R_INVALID_ID, chat_box_ = R_INVALID_ID;
	Rid avatar_ = R_INVALID_ID, counts_ = R_INVALID_ID, build_ = R_INVALID_ID, now_ = R_INVALID_ID, status_ = R_INVALID_ID;
	Rid task_box_ = R_INVALID_ID, task_head_ = R_INVALID_ID, task_text_ = R_INVALID_ID, files_box_ = R_INVALID_ID, files_ = R_INVALID_ID;
	std::string task_;              // the prompt it was given
	bool task_open_ = false;
	std::string files_signature_;
	std::vector<std::string> file_paths_; // the rows of files_ (their click)
	Timer reload_;
	uintmax_t loaded_size_ = 0;
	int generation_ = 0;
	bool loading_ = false;
	std::shared_ptr<bool> alive_ = std::make_shared<bool>(true);
};

} // namespace session
} // namespace ed
