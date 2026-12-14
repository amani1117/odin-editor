// A skill a session used, as a sheet (a click on its card in the chat): its name, where it comes
// from and its folder (opened in a tab), its description, the SKILL.md rendered as Markdown (the
// chat's renderer, document mode), the files beside it (a click opens one), the tools it allows;
// Copy name, Open in Skills browser (the Claude hub), Open SKILL.md. A skill that is not on this
// machine (a remote session's, one gone since) shows what the stream said of it.
#pragma once

#include "session/skill_use.hpp"

#include <Raven.h>

#include <memory>
#include <string>
#include <vector>

namespace ed {

class EditorApp;
class ModalPanel;
class RichList;

namespace session {

class ChatView;
class Conversation;

class SkillSheet {
public:
	explicit SkillSheet(EditorApp& app);
	~SkillSheet();
	SkillSheet(const SkillSheet&) = delete;
	SkillSheet& operator=(const SkillSheet&) = delete;

	void open(SkillDetails details);
	bool is_open() const;
	// tests: what it shows, as text
	std::string test_dump() const;

private:
	bool build();
	void act(int what);
	static void on_button(Rid button, void* user_data);

	EditorApp& app_;
	std::unique_ptr<ModalPanel> modal_;
	std::unique_ptr<Conversation> doc_conv_;
	std::unique_ptr<ChatView> doc_view_;
	std::unique_ptr<RichList> files_;
	SkillDetails shown_;
	uint32_t revision_ = 0;
	Rid root_ = R_INVALID_ID, name_ = R_INVALID_ID, scope_ = R_INVALID_ID, scope_box_ = R_INVALID_ID, state_ = R_INVALID_ID,
		state_box_ = R_INVALID_ID, desc_ = R_INVALID_ID, path_ = R_INVALID_ID, meta_ = R_INVALID_ID, tools_ = R_INVALID_ID,
		tools_caption_ = R_INVALID_ID, files_caption_ = R_INVALID_ID, note_ = R_INVALID_ID, open_ = R_INVALID_ID, hub_ = R_INVALID_ID,
		copy_ = R_INVALID_ID;
};

} // namespace session
} // namespace ed
