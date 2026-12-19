#include "session/approvals.hpp"
#include "assistant/assistant_model.hpp"

#include "app/editor_app.hpp"
#include "core/config.hpp"
#include "core/files.hpp"
#include "core/raven.hpp"
#include "engine/engine.hpp"
#include "session/agent_session.hpp"
#include "session/session_model.hpp"
#include "session/sessions.hpp"
#include "team/team.hpp"

#include <chrono>
#include <format>

namespace ed::session {

namespace {

std::string escape_xml(std::string_view s) {
	std::string out;
	for (char c : s) {
		if (c == '&') out += "&amp;";
		else if (c == '<') out += "&lt;";
		else if (c == '>') out += "&gt;";
		else if (c == '"') out += "&quot;";
		else out += c;
	}
	return out;
}

bool edits_files(const std::string& tool) { return tool == "Edit" || tool == "Write" || tool == "MultiEdit" || tool == "NotebookEdit"; }

int64_t now_seconds() {
	return std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count();
}

// where a rule is kept (the editor's combo, in order)
enum Where { kEditorProject = 0, kEditorEverywhere = 1, kClaudeProject = 2 };

Approvals* g_open = nullptr; // the one whose editor is open (test_close)

std::optional<AgentSession::AutoAnswer> decide_session_prompt(
	EditorApp& app, const std::vector<ApprovalRule>& rules, const std::set<std::string>& drafts, const AgentSession& session, const Block& b) {
	if (b.tool_name == "AskUserQuestion" || b.tool_name == "ExitPlanMode") return std::nullopt;
	const bool is_assistant = assistant::is_assistant_key(session.key());
	// the Odin Assistant (src/assistant): Odin's tools that only read or show something run without a card
	if (is_assistant && assistant::auto_allowed(b.tool_name))
		return AgentSession::AutoAnswer{ Block::Answer::Allowed,
			assistant::asks_itself(b.tool_name) ? "Odin Assistant: it asks you with the diff below" : "Odin Assistant: reads / shows only" };
	// the workspace's search scope ([ai] enforce_scope): a file tool reaching into an excluded folder is denied,
	// whatever the rules and the bypass mode say (tools an engine runs without asking never get here: the
	// session's folders and its workspace map are what keeps those inside, workspace/scope_reach)
	if (!is_assistant) {
		const Json input = Json::parse(b.input_json).value_or(Json::object());
		if (std::optional<std::string> why = app.sessions().scope_denial(session.key(), b.tool_name, input, session.cwd()))
			return AgentSession::AutoAnswer{ Block::Answer::Denied, std::move(*why) };
		// Odin's own index search reads only what is in scope
		const std::string odin = assistant::odin_tool(b.tool_name);
		if (odin == "search" || odin == "find_files")
			return AgentSession::AutoAnswer{ Block::Answer::Allowed, "Odin's index search: reads the workspace's in-scope files only" };
	}
	if (drafts.count(session.key()) && edits_files(b.tool_name))
		return AgentSession::AutoAnswer{ Block::Answer::Denied, "the routine's draft mode (it proposes, the user applies)" };
	ApprovalAsk ask;
	ask.tool = b.tool_name;
	ask.input = Json::parse(b.input_json).value_or(Json::object());
	ask.cwd = session.cwd();
	ask.teammate = session.agent();
	const ApprovalRule* allow = nullptr;
	for (const ApprovalRule& r : rules) {
		if (!rule_matches(r, ask)) continue;
		// a Deny anywhere in the list wins
		if (r.decision == ApprovalRule::Decision::Deny) return AgentSession::AutoAnswer{ Block::Answer::Denied, "rule " + r.text() };
		if (!allow) allow = &r;
	}
	if (allow) return AgentSession::AutoAnswer{ Block::Answer::Allowed, "rule " + allow->text() };
	const bool bypass = session.permission_mode() == "bypassPermissions" ||
		(app.config().ai_bypass_permissions && !is_assistant && !app.sessions().is_background(session.key()) &&
			session.permission_mode() != "manual" && session.permission_mode() != "plan");
	if (bypass && bypass_allows(ask)) return AgentSession::AutoAnswer{ Block::Answer::Allowed, "bypass permissions" };
	return std::nullopt;
}

} // namespace

Approvals::Approvals(EditorApp& app) : app_(app) {
	load();
	AgentSession::set_approver([this](const AgentSession& session, const Block& b) -> std::optional<AgentSession::AutoAnswer> {
		return decide_session_prompt(app_, rules_, drafts_, session, b);
	});
}

void Approvals::resolve_pending(AgentSession& session) {
	for (size_t i = 0; i < session.conversation().size(); ++i) {
		const Block& b = session.conversation().blocks()[i];
		if (b.kind != Block::Kind::Approval || b.answer != Block::Answer::Pending || !b.request_kind.empty()) continue;
		if (const auto auto_answer = decide_session_prompt(app_, rules_, drafts_, session, b)) {
			session.conversation().block(i).result = auto_answer->why;
			session.answer(i, auto_answer->answer);
		}
	}
}

Approvals::~Approvals() {
	AgentSession::set_approver({});
	if (g_open == this) g_open = nullptr;
}

fs::path Approvals::file() const { return files::config_dir() / "approval-rules.json"; }

void Approvals::load() { rules_ = load_rules(file()); }

void Approvals::save() {
	save_rules(file(), rules_);
	if (on_changed) on_changed();
}

void Approvals::add(ApprovalRule rule) {
	if (rule.created == 0) rule.created = now_seconds();
	if (rule.id.empty()) rule.id = std::format("r{}-{}", rule.created, rules_.size() + 1);
	// the same rule again: replaced
	std::erase_if(rules_, [&](const ApprovalRule& r) { return r.text() == rule.text() && r.project == rule.project && r.teammate == rule.teammate; });
	rules_.push_back(std::move(rule));
	save();
}

void Approvals::remove(const std::string& id) {
	std::erase_if(rules_, [&](const ApprovalRule& r) { return r.id == id; });
	save();
}

void Approvals::set_draft(const std::string& session_key, bool draft) {
	if (draft) drafts_.insert(session_key);
	else drafts_.erase(session_key);
}

void Approvals::open_editor(AgentSession& session, size_t block, std::function<void(bool)> answer) {
	const Conversation& conv = session.conversation();
	if (block >= conv.size() || dialog_ != R_INVALID_ID) return;
	const Block& b = conv.blocks()[block];
	editing_tool_ = b.tool_name;
	editing_input_ = b.input_json;
	editing_cwd_ = session.cwd();
	editing_project_ = find_repo_root(session.cwd());
	if (editing_project_.empty()) editing_project_ = session.cwd();
	editing_teammate_ = session.agent();
	answer_ = std::move(answer);
	const Json input = Json::parse(b.input_json).value_or(Json::object());
	const std::string suggestion = suggest_rule(b.tool_name, input, editing_project_);
	const team::Teammate* who = editing_teammate_.empty() ? nullptr : app_.team().find(editing_teammate_);
	const std::string who_name = who ? who->name : editing_teammate_;
	const std::string project_name = editing_project_.filename().string();
	const std::string xml = std::format(
		R"(<Border Class="overlay" Padding="16" MinWidth="520" MaxWidth="700">
			<VBox Spacing="10">
				<Label Class="section">ALWAYS ALLOW…</Label>
				<Label Class="muted" Wrap="true">{}</Label>
				<Label Class="muted" FontSize="12">Rule (Tool or Tool(spec): Bash(go test:*) a prefix, Edit(src/**) a glob, WebFetch(domain:x))</Label>
				<TextInput Name="rule.text"/>
				<Label Name="rule.warn" Class="t-amber" Wrap="true" FontSize="12"/>
				<HBox Spacing="8">
					<Label Slot.VAlign="Center" Width="90">Kept</Label>
					<ComboBox Name="rule.where" Slot.Fill="1"/>
				</HBox>
				<HBox Spacing="8">
					<Label Slot.VAlign="Center" Width="90">Decision</Label>
					<ComboBox Name="rule.decision" Width="160"/>
				</HBox>
				<Checkbox Name="rule.only">{}</Checkbox>
				<HBox Spacing="8">
					<Label Class="dim" FontSize="11" Slot.Fill="1" Slot.VAlign="Center" Wrap="true">Never for git reset --hard, push --force and the like: those always ask.</Label>
					<Button Name="rule.cancel" Style="Flat">Cancel</Button>
					<Button Name="rule.save" Style="Primary">Save rule</Button>
				</HBox>
			</VBox>
		</Border>)",
		escape_xml(std::format("{} wants to use {}{}", who_name.empty() ? std::string("The agent") : who_name, b.tool_name,
			b.tool_arg.empty() ? std::string() : ": " + (b.tool_arg.size() > 160 ? b.tool_arg.substr(0, 160) + "\xE2\x80\xA6" : b.tool_arg))),
		escape_xml(who_name.empty() ? std::string("Only for this bot") : "Only when " + who_name + " asks"));
	dialog_ = Rwidget_create_from_xml(xml.c_str(), xml.size());
	if (dialog_ == R_INVALID_ID) return;
	rule_input_ = Rwidget_find(dialog_, "rule.text");
	where_ = Rwidget_find(dialog_, "rule.where");
	decision_ = Rwidget_find(dialog_, "rule.decision");
	only_ = Rwidget_find(dialog_, "rule.only");
	warn_ = Rwidget_find(dialog_, "rule.warn");
	Rtext_input_set_text(rule_input_, suggestion.c_str());
	Rcombo_box_add_item(where_, std::format("Editor rule \xC2\xB7 only in {}", project_name).c_str());
	Rcombo_box_add_item(where_, "Editor rule \xC2\xB7 every project");
	// Claude Code's own settings file: offered for its sessions only (the session's engine, a record: "" is Claude Code's)
	if (engine::record_engine(session.engine_id()) == "claude")
		Rcombo_box_add_item(where_, std::format("Claude Code \xC2\xB7 {}/.claude/settings.local.json", project_name).c_str());
	Rcombo_box_set_selected(where_, kEditorProject);
	Rcombo_box_add_item(decision_, "Allow");
	Rcombo_box_add_item(decision_, "Deny");
	Rcombo_box_set_selected(decision_, 0);
	Rcombo_box_set_changed_callback(where_, &Approvals::on_where, this);
	Rtext_input_set_changed_callback(rule_input_, &Approvals::on_rule_changed, this);
	if (editing_teammate_.empty()) Rwidget_set_enabled(only_, R_FALSE);
	Rwidget_set_user_handle(Rwidget_find(dialog_, "rule.save"), reinterpret_cast<void*>(static_cast<uintptr_t>(1)));
	Rbutton_set_clicked_callback(Rwidget_find(dialog_, "rule.save"), &Approvals::on_button, this);
	Rwidget_set_user_handle(Rwidget_find(dialog_, "rule.cancel"), nullptr);
	Rbutton_set_clicked_callback(Rwidget_find(dialog_, "rule.cancel"), &Approvals::on_button, this);
	update_warning();
	g_open = this;
	Rdialog_open(app_.window(), dialog_, &Approvals::on_closed, this);
	Rwidget_focus(rule_input_);
}

void Approvals::update_warning() {
	if (warn_ == R_INVALID_ID) return;
	const char* raw = Rtext_input_get_text(rule_input_);
	std::string tool, spec;
	std::string warn;
	if (!parse_rule(raw ? raw : "", tool, spec)) warn = "Not a rule: Tool or Tool(spec).";
	else if (tool != editing_tool_ && !(tool.ends_with("*"))) warn = std::format("This prompt is for {}: the rule names {}.", editing_tool_, tool);
	else if (tool == "Bash" && (spec.empty() || spec == "*" || spec == ":*")) warn = "Any command: every Bash call of the project would run without asking.";
	else if (Rcombo_box_get_selected(where_) == kClaudeProject && Rcombo_box_get_selected(decision_) == 1)
		warn = "Claude Code's file takes allow rules here; a deny stays an editor rule.";
	set_text(warn_, warn);
}

void Approvals::on_where(Rid, int, void* user_data) { static_cast<Approvals*>(user_data)->update_warning(); }
void Approvals::on_rule_changed(Rid, const char*, void* user_data) { static_cast<Approvals*>(user_data)->update_warning(); }

void Approvals::on_button(Rid button, void*) {
	Rdialog_close(button, static_cast<int>(reinterpret_cast<uintptr_t>(Rwidget_get_user_handle(button))));
}

void Approvals::test_close(bool save) {
	if (g_open && g_open->dialog_ != R_INVALID_ID) Rdialog_close(g_open->dialog_, save ? 1 : 0);
}

void Approvals::on_closed(Rid, int result, void* user_data) {
	auto* self = static_cast<Approvals*>(user_data);
	const char* raw = self->rule_input_ != R_INVALID_ID ? Rtext_input_get_text(self->rule_input_) : nullptr;
	const std::string text = raw ? raw : "";
	const int where = Rcombo_box_get_selected(self->where_);
	const bool deny = Rcombo_box_get_selected(self->decision_) == 1;
	const bool only = self->only_ != R_INVALID_ID && Rcheckbox_is_checked(self->only_);
	self->dialog_ = self->rule_input_ = self->where_ = self->decision_ = self->only_ = self->warn_ = R_INVALID_ID;
	if (g_open == self) g_open = nullptr;
	auto answer = std::move(self->answer_);
	self->answer_ = nullptr;
	if (result != 1) return; // cancelled: the prompt still waits
	ApprovalRule rule;
	if (!parse_rule(text, rule.tool, rule.spec)) {
		self->app_.status("Not a rule: Tool or Tool(spec).");
		return;
	}
	rule.decision = deny ? ApprovalRule::Decision::Deny : ApprovalRule::Decision::Allow;
	if (only) rule.teammate = self->editing_teammate_;
	if (where == kClaudeProject && !deny) {
		std::string error;
		if (!add_local_allow(self->editing_project_, rule.text(), error)) {
			self->app_.status("Rule not saved: {}", error);
			return;
		}
		// Claude Code reads it for the next prompts; the editor answers this one and the ones of
		// sessions that started before (the same rule, kept by the editor too)
		rule.project = files::generic(self->editing_project_);
		self->add(rule);
		self->app_.status("Rule {} added to {}/.claude/settings.local.json", rule.text(), self->editing_project_.filename().string());
	} else {
		if (where != kEditorEverywhere) rule.project = files::generic(self->editing_project_);
		self->add(rule);
		self->app_.status("Rule saved: {} {}{}", deny ? "deny" : "allow", rule.text(), rule.project.empty() ? std::string(" (every project)") : " in " + self->editing_project_.filename().string());
	}
	if (answer) answer(!deny);
}

} // namespace ed::session
