// The Team window (team.show): the roster as cards (edit, duplicate, enable, remove),
// who works now in the session in front, the decisions its teammates wrote, and the
// team's good practices. And the bot form (team.new / Edit… / a card): name, role, what
// it is for, its mascot in any color, tone, engine, model, persona, tools, where it is kept, instructions, with a
// lint of the definition and "Draft with AI".
#pragma once

#include "team/model_choices.hpp"
#include "team/teammate.hpp"
#include "team/workflow.hpp"

#include <Raven.h>

#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <vector>

namespace ed {

class EditorApp;
class ModalPanel;
class Team;

class TeamWindow {
public:
	TeamWindow(EditorApp& app, Team& team);
	~TeamWindow();
	void open();
	// a new one (from scratch, or a copy of `from`)
	void edit_new(const team::Teammate* from = nullptr);
	void edit(const std::string& id);
	// tests and screenshots (EDITOR_RUN "team:..."): open, new, edit:<id>, engine:<id>, model:<value>,
	// modelpopup, card:<id>, persona:<v>, personapopup, save, profile, dump
	void test(const std::string& command);

private:
	void build_roster();
	void fill_roster();
	void build_form();
	void fill_form(const team::Teammate& t);
	team::Teammate read_form() const;
	void update_preview();
	void save_form();
	void draft_with_ai();

	struct Binding {
		TeamWindow* self;
		int action;
		std::string value;
	};
	static void on_click(Rid button, void* user_data);
	static void on_text(Rid, const char*, void* user_data);

	EditorApp& app_;
	Team& team_;
	Rid overlay_ = R_INVALID_ID;
	std::unique_ptr<ModalPanel> roster_modal_, form_modal_;
	Rid starter_ = R_INVALID_ID, filter_ = R_INVALID_ID;
	std::string filter_text_; // lower case
	Rid roster_ = R_INVALID_ID, cards_ = R_INVALID_ID, now_ = R_INVALID_ID, decisions_ = R_INVALID_ID;
	std::deque<Binding> bindings_, form_bindings_;
	// Maestro's workflow profile as JSON (Developer: Show Maestro's workflow profile), read-only
	void show_profile();

	// the engine and model: the models of an engine as the popups list them
	std::vector<team::ModelEntry> model_entries_of(const std::string& engine);
	// "Claude Code · Opus 5.5", "Session's engine · default model"
	std::string run_badge(const team::Teammate& t);
	// the form's Model popup filled for its engine (from the cache; the engine asked again once per form)
	void fill_model_popup();
	void select_engine(const std::string& engine);
	void select_model(int index);
	// the form's Persona popup for its engine: Auto, Carry, then the engine's own agents (team/persona.hpp)
	void fill_persona_popup();
	void select_persona(int index);
	// an agent the editor did not make (the user's, a project's, a plugin's): its definition read-only
	void set_form_readonly(bool readonly);
	std::vector<std::string> f_persona_values_; // the Persona popup's items ("" auto, "carry", "native:<name>")
	Rid f_persona_ = R_INVALID_ID, f_persona_note_ = R_INVALID_ID, f_ro_ = R_INVALID_ID, f_ro_note_ = R_INVALID_ID;
	bool f_readonly_ = false;
	std::vector<std::string> f_engine_ids_;       // the Engine popup's items ("" the session's)
	std::vector<team::ModelEntry> f_model_entries_; // the Model popup's items ("Other…" after them)
	bool f_model_other_ = false;                     // "Other…": the custom field holds the id
	std::set<std::string> asked_engines_;            // asked for their models since the form opened
	bool models_listening_ = false;

	// the form
	Rid form_ = R_INVALID_ID, f_name_ = R_INVALID_ID, f_role_ = R_INVALID_ID, f_description_ = R_INVALID_ID, f_color_ = R_INVALID_ID;
	Rid f_instructions_ = R_INVALID_ID, f_preview_ = R_INVALID_ID, f_lint_ = R_INVALID_ID, f_title_ = R_INVALID_ID, f_status_ = R_INVALID_ID;
	Rid f_all_tools_ = R_INVALID_ID, f_engine_ = R_INVALID_ID, f_model_ = R_INVALID_ID, f_model_custom_ = R_INVALID_ID, f_model_state_ = R_INVALID_ID;
	Rid f_engine_note_ = R_INVALID_ID, menu_ = R_INVALID_ID, f_skills_ = R_INVALID_ID, f_skills_note_ = R_INVALID_ID;
	std::vector<std::string> menu_values_;
	// the popups: a teammate's engine · model (its card, its Workflow row), a stage's, the agents a stage adds
	Rid menu_begin(std::function<void(const std::string&)> pick);
	Rid menu_add(Rid parent, const std::string& label, const std::string& value, bool checkable, bool checked);
	void menu_engines(Rid parent, const std::string& engine, const std::string& model, bool session, bool other);
	void menu_open(Rid anchor);
	void card_menu(const std::string& id, Rid anchor = R_INVALID_ID);
	std::function<void(const std::string&)> menu_pick_;
	// short "Codex · astra" of an engine and model ("" engine: the session's)
	std::string short_badge(const std::string& engine, const std::string& model);
	std::map<std::string, Rid> card_runs_; // a card's engine · model button (the popup opens under it)
	std::vector<std::pair<std::string, Rid>> f_tools_;     // tool, checkbox
	std::vector<std::pair<std::string, Rid>> f_tone_btns_, f_scope_btns_, f_mascot_btns_;
	team::Teammate editing_;
	bool editing_existing_ = false;

	std::shared_ptr<bool> alive_ = std::make_shared<bool>(true);
};

} // namespace ed
