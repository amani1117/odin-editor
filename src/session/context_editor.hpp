// "Edit Context…" (the session header's context menu, the palette's "AI: Edit Context of This Session…"):
// a dismissible modal over the session tab where the user curates what the model carries. The
// conversation item by item, grouped by turn (session/context_edit: the pure model), a checkbox to keep
// or drop each item / turn, "Rewind to here" on a message, the quick actions (drop the large tool
// results, the failed attempts), the pinned notes ("Facts the model must keep", kept per session) and
// a summary (prefilled from what is kept), the footer "Keeps ~42k of ~214k tokens". Apply restarts the
// SAME engine in the same tab with a handoff of only what is kept (AgentView::apply_context_edit);
// never while a turn runs. Cancel, Esc, Mod+W: nothing changes. Every engine.
#pragma once

#include "session/context_edit.hpp"

#include <Raven.h>

#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace ed {

class EditorApp;
class ModalPanel;

namespace session {

class AgentView;

class ContextEditor {
public:
	ContextEditor(EditorApp& app, AgentView& view);
	~ContextEditor();
	ContextEditor(const ContextEditor&) = delete;
	ContextEditor& operator=(const ContextEditor&) = delete;

	// a fresh look at the conversation (what was chosen before is forgotten: Cancel changes nothing)
	void open();
	bool is_open() const;
	void close();
	// the session's state changed: Apply follows (disabled while a turn runs); a conversation that grew
	// while it was open is read again, the choices made kept
	void sync();
	// tests (EDITOR_RUN ctx-edit:<what>): drop:<n> keep:<n> (items 1-based), drop-turn:<n>, rewind:<n>,
	// rewind-edit:<n>, drop-large, drop-failed, keep-all, note:<text> (a line added), summary:<text>,
	// apply, cancel, dump (on stderr)
	void test(const std::string& what);

private:
	struct Hit {
		ContextEditor* self = nullptr;
		std::function<void()> fn;
		bool checkbox = false;
	};
	bool build();
	void rebuild_model(bool carry);
	void render();
	void refresh(); // the checkboxes, the dimmed rows, the counts, the footer, the summary when untouched
	void sync_busy();
	void apply();
	std::string notes_text() const;
	std::string summary_text() const;
	std::string generated_summary() const;
	void on_click(Rid button, std::function<void()> fn, bool fixed = false);
	void on_check(Rid checkbox, std::function<void()> fn);
	static void on_hit(Rid button, void* user_data);
	static void on_checked(Rid checkbox, int checked, void* user_data);

	EditorApp& app_;
	AgentView& view_;
	std::unique_ptr<ModalPanel> modal_;
	Rid root_ = R_INVALID_ID, list_ = R_INVALID_ID, head_ = R_INVALID_ID, footer_ = R_INVALID_ID, why_ = R_INVALID_ID;
	Rid apply_ = R_INVALID_ID, notes_ = R_INVALID_ID, summary_ = R_INVALID_ID, composer_note_ = R_INVALID_ID;
	ContextEdit model_;
	std::vector<Rid> item_checks_, item_titles_, turn_checks_, turn_counts_;
	std::string summary_auto_; // the summary as last generated: replaced while the user has not edited it
	bool syncing_ = false;
	std::vector<std::unique_ptr<Hit>> hits_, row_hits_;
	std::shared_ptr<bool> alive_ = std::make_shared<bool>(true);
};

} // namespace session
} // namespace ed
