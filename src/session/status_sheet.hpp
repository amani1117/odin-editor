// A sheet of Markdown over the editor (the chat's renderer, document mode): the session's status
// (/status, /cost, /context: model, context window, cost, MCP servers), what the engine's
// interactive commands would have shown in its terminal UI. Esc or a click outside closes it.
#pragma once

#include <Raven.h>

#include <functional>
#include <memory>
#include <string>

namespace ed {

class EditorApp;
class ModalPanel;

namespace session {

class ChatView;
class Conversation;

class StatusSheet {
public:
	explicit StatusSheet(EditorApp& app);
	~StatusSheet();
	StatusSheet(const StatusSheet&) = delete;
	StatusSheet& operator=(const StatusSheet&) = delete;

	// opens it (or changes what it shows when open)
	void show(const std::string& title, const std::string& markdown);
	bool is_open() const;
	void close();
	// tests: what it shows
	const std::string& text() const { return markdown_; }

private:
	bool build();
	EditorApp& app_;
	std::unique_ptr<ModalPanel> modal_;
	std::unique_ptr<Conversation> conv_;
	std::unique_ptr<ChatView> view_;
	std::string markdown_;
	uint32_t revision_ = 0;
};

} // namespace session
} // namespace ed
