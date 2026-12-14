#include "session/subagent_viewer.hpp"

#include "app/editor_app.hpp"
#include "session/chat_view.hpp"
#include "core/config.hpp"
#include "core/files.hpp"
#include "core/modal_panel.hpp"
#include "editor/document_manager.hpp"
#include "team/team.hpp"
#include "team/workflow.hpp"

#include <algorithm>
#include <chrono>
#include <format>

namespace ed::session {

// subagents/agent-<id>.jsonl, or the one whose .meta.json names the tool call
fs::path find_transcript(const fs::path& dir, const std::string& agent_id, const std::string& tool_use_id) {
	std::error_code error;
	if (files::is_remote(dir)) {
		// a remote session's subagents (docs/remote.md): listed by that host's server (worker threads)
		std::vector<files::RemoteEntry> entries;
		if (!files::remote_entries(dir, entries)) return {};
		for (const files::RemoteEntry& e : entries) {
			if (!agent_id.empty() && e.name == "agent-" + agent_id + ".jsonl") return dir / e.name;
		}
		if (tool_use_id.empty()) return {};
		for (const files::RemoteEntry& e : entries) {
			if (!e.name.ends_with(".meta.json")) continue;
			std::string text;
			if (!files::read(dir / e.name, text) || text.find(tool_use_id) == std::string::npos) continue;
			const auto meta = Json::parse(text);
			if (!meta || (*meta)["toolUseId"].as_string() != tool_use_id) continue;
			return dir / (e.name.substr(0, e.name.size() - std::string_view(".meta.json").size()) + ".jsonl");
		}
		return {};
	}
	if (!agent_id.empty()) {
		const fs::path p = dir / ("agent-" + agent_id + ".jsonl");
		if (fs::exists(p, error)) return p;
	}
	if (tool_use_id.empty()) return {};
	for (fs::directory_iterator it(dir, error), end; !error && it != end; it.increment(error)) {
		const fs::path p = it->path();
		const std::string name = p.filename().string();
		if (!name.ends_with(".meta.json")) continue;
		std::string text;
		if (!files::read(p, text) || text.find(tool_use_id) == std::string::npos) continue;
		const auto meta = Json::parse(text);
		if (!meta || (*meta)["toolUseId"].as_string() != tool_use_id) continue;
		return dir / (name.substr(0, name.size() - std::string_view(".meta.json").size()) + ".jsonl");
	}
	return {};
}

namespace {

std::string first_line(std::string_view text) {
	while (!text.empty() && (text.front() == '\n' || text.front() == ' ')) text.remove_prefix(1);
	return std::string(text.substr(0, text.find('\n')));
}

std::string xml_escape(std::string_view text) {
	std::string out;
	out.reserve(text.size());
	for (char c : text) {
		switch (c) {
		case '&': out += "&amp;"; break;
		case '<': out += "&lt;"; break;
		case '>': out += "&gt;"; break;
		case '"': out += "&quot;"; break;
		default: out += c;
		}
	}
	return out;
}

int64_t now_seconds() {
	return std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count();
}

std::string elapsed(int64_t seconds) {
	if (seconds < 60) return std::format("{}s", seconds);
	if (seconds < 3600) return std::format("{}m {}s", seconds / 60, seconds % 60);
	return std::format("{}h {}m", seconds / 3600, (seconds % 3600) / 60);
}

} // namespace

SubagentViewer::SubagentViewer(EditorApp& app) : app_(app) {}

SubagentViewer::~SubagentViewer() {
	*alive_ = false;
	reload_.cancel();
}

bool SubagentViewer::visible() const { return panel_ && panel_->visible(); }

bool SubagentViewer::build() {
	if (panel_) return true;
	const Rid find = app_.widget("findwidget");
	const Rid overlay = find != R_INVALID_ID ? Rwidget_get_parent(find) : R_INVALID_ID;
	if (overlay == R_INVALID_ID) return false;
	panel_ = std::make_unique<ModalPanel>(overlay, files::generic(app_.ui_dir()), "Agent", "sparkle", "claude.subagent");
	panel_->set_drawer(true); // an agent's work read beside its parent's chat
	panel_->set_size_policy("drawer.agent", 0.42f, 1.0f);
	// who it is and what it did so far; the task it was given (folded); the files it changed;
	// then its conversation with every step in the flow
	const std::string xml = R"x(<VBox Spacing="4" Slot.Fill="1">
		<HBox Spacing="10" Slot.Padding="14,8,14,2">
			<Image Name="sub.avatar" Width="40" Height="40" Slot.VAlign="Top"/>
			<VBox Spacing="1" Slot.Fill="1">
				<HBox Spacing="8"><Label Name="sub.title" TextSize="14" Wrap="false" Slot.Fill="1"/><Label Name="sub.status" FontSize="11" Visibility="Collapsed"/></HBox>
				<Label Name="sub.state" Class="dim" Wrap="false"/>
				<Label Name="sub.counts" FontSize="12" Wrap="false"/>
				<Label Name="sub.build" FontSize="12" Wrap="false" Visibility="Collapsed"/>
				<Label Name="sub.now" Class="t-cyan" FontSize="12" Wrap="false" Visibility="Collapsed"/>
			</VBox>
		</HBox>
		<VBox Name="sub.task" Spacing="2" Slot.Padding="14,0,14,0" Visibility="Collapsed">
			<Button Name="sub.task.head" Style="Flat" Tooltip="The task it was given (click: show / hide)"><Label Name="sub.task.label" FontSize="12" Wrap="false"/></Button>
			<Label Name="sub.task.text" Class="dim" FontSize="12" Wrap="true" Visibility="Collapsed" Slot.Padding="8,0,0,4"/>
		</VBox>
		<VBox Name="sub.files.box" Spacing="0" Slot.Padding="14,0,14,2" Visibility="Collapsed">
			<Label Name="sub.files.head" Class="section" FontSize="11"/>
			<ScrollBox MaxHeight="120"><VBox Name="sub.files" Spacing="0"/></ScrollBox>
		</VBox>
		<Separator/>
		<VBox Name="sub.chat" Slot.Fill="1"/>
	</VBox>)x";
	const Rid page = Rwidget_create_from_xml(xml.c_str(), xml.size());
	if (page == R_INVALID_ID) return false;
	Rwidget_add_child(panel_->content(), page);
	Rslot_set_fill(page, 1.0f);
	title_ = find_widget(page, "sub.title");
	state_ = find_widget(page, "sub.state");
	chat_box_ = find_widget(page, "sub.chat");
	avatar_ = find_widget(page, "sub.avatar");
	status_ = find_widget(page, "sub.status");
	counts_ = find_widget(page, "sub.counts");
	build_ = find_widget(page, "sub.build");
	now_ = find_widget(page, "sub.now");
	task_box_ = find_widget(page, "sub.task");
	task_head_ = find_widget(page, "sub.task.label");
	task_text_ = find_widget(page, "sub.task.text");
	files_box_ = find_widget(page, "sub.files.box");
	files_ = find_widget(page, "sub.files");
	if (const Rid head = find_widget(page, "sub.task.head"); head != R_INVALID_ID)
		Rbutton_set_clicked_callback(head, [](Rid, void* user_data) {
			auto* self = static_cast<SubagentViewer*>(user_data);
			self->set_task_open(!self->task_open_);
		}, this);
	chat_ = std::make_unique<ChatView>(Rfont_get_default(), app_.code_font(), app_.config().font_size);
	Rwidget_add_child(chat_box_, chat_->widget());
	Rslot_set_fill(chat_->widget(), 1.0f);
	chat_->set_conversation(&conversation_);
	chat_->set_placeholder("Reading the agent's transcript\xE2\x80\xA6");
	chat_->fold_steps = false; // opened to see its work: every step in the flow
	// it speaks with its teammate's face (the agent's own name when it is no teammate)
	chat_->speaker = [this] {
		Team& team = app_.team();
		const team::Teammate* who = team.find(target_.agent_type);
		const team::Teammate& t = who ? *who : team.who("");
		ChatView::Speaker sp{ team.texture(t.mascot, t.color), who ? t.name : (target_.agent_type.empty() ? t.name : target_.agent_type), t.role };
		if (const auto c = team::parse_hex(t.color)) {
			sp.r = c->r;
			sp.g = c->g;
			sp.b = c->b;
		}
		return sp;
	};
	chat_->report_status = [this](std::string_view report) -> std::pair<int, std::string> {
		const team::WorkflowProfile* p = app_.team().workflow();
		const team::StatusMark m = team::status_of(report, p ? p->vocab : team::default_vocab());
		return { static_cast<int>(m.kind), m.word };
	};
	chat_->on_open_path = [this](const std::string& path) { app_.docs().open(fs::path(path)); };
	chat_->on_open_location = [this](const fs::path& path, int line, int column, int, bool) {
		app_.docs().open_at(path, { std::max(0, line - 1), std::max(0, column - 1) });
	};
	panel_->on_close = [this] { reload_.cancel(); };
	return true;
}

void SubagentViewer::open(Target target) {
	if (!build()) return;
	const bool same = target.tool_use_id == target_.tool_use_id && target.agent_id == target_.agent_id && !target.tool_use_id.empty();
	target_ = std::move(target);
	set_text(title_, target_.title.empty() ? std::string("Agent") : target_.title);
	set_text(state_, target_.state);
	if (!same) {
		conversation_.clear();
		loaded_size_ = 0;
		task_.clear();
		task_open_ = false;
		files_signature_.clear();
		chat_->set_conversation(&conversation_);
	}
	if (avatar_ != R_INVALID_ID) {
		Team& team = app_.team();
		const team::Teammate* who = team.find(target_.agent_type);
		const team::Teammate& t = who ? *who : team.who("");
		Rimage_set_texture(avatar_, team.texture(t.mascot, t.color));
	}
	update_summary();
	panel_->open();
	load();
	if (target_.live) {
		// while it runs: read again when the file grew (a stat on a worker, one per second)
		reload_.start(1.0, true, [this] {
			load();
			update_summary(); // the step's time moves
		});
	} else {
		reload_.cancel();
	}
}

void SubagentViewer::update_state(const std::string& tool_use_id, const std::string& state, bool live) {
	if (!visible() || tool_use_id != target_.tool_use_id) return;
	set_text(state_, state);
	if (!live && target_.live) {
		target_.live = false;
		reload_.cancel();
		load(); // its last lines
	}
}

void SubagentViewer::set_task_open(bool open) {
	task_open_ = open;
	set_visible(task_text_, task_open_);
	set_text(task_head_, std::format("\xF0\x9F\x93\x8B Task: {} {}", first_line(task_).substr(0, 110), task_open_ ? "\xE2\x96\xBE" : "\xE2\x96\xB8"));
}

// the block at the top: who, how far, what it does now; the files it changed
void SubagentViewer::update_summary() {
	if (!panel_) return;
	const AgentSummary sum = summarize_agent(conversation_);
	set_text(counts_, std::format("\xF0\x9F\x93\x96 read {} file{} \xC2\xB7 \xE2\x9C\x8F\xEF\xB8\x8F edited {} (+{} \xE2\x88\x92{}) \xC2\xB7 \xE2\x96\xB6 {} command{}", sum.reads,
		sum.reads == 1 ? "" : "s", sum.files.size(), sum.added, sum.removed, sum.commands, sum.commands == 1 ? "" : "s"));
	set_visible(build_, sum.build_state != 0);
	if (sum.build_state != 0) {
		const char* mark = sum.build_state == 1 ? "\xE2\x97\x90 running" : sum.build_state == 2 ? "\xE2\x9C\x93" : "\xE2\x9C\x95";
		set_text(build_, std::format("\xF0\x9F\xA7\xAA last build / test: {} {}", sum.build.substr(0, 90), mark));
		set_class(build_, "t-emerald", sum.build_state == 2);
		set_class(build_, "t-red", sum.build_state == 3);
	}
	const bool working = target_.live && !sum.now.empty();
	set_visible(now_, working);
	if (working)
		set_text(now_, sum.now_since > 0 ? std::format("Now: {} \xC2\xB7 {}", sum.now.substr(0, 100), elapsed(std::max<int64_t>(0, now_seconds() - sum.now_since)))
										   : "Now: " + sum.now.substr(0, 100));
	// the status its report ends with, once it ended
	const team::WorkflowProfile* p = app_.team().workflow();
	const team::StatusMark m = target_.live || sum.report.empty() ? team::StatusMark{} : team::status_of(sum.report, p ? p->vocab : team::default_vocab());
	set_visible(status_, !m.word.empty());
	if (!m.word.empty()) {
		set_text(status_, "\xE2\x97\x8F " + m.word);
		set_class(status_, "t-emerald", static_cast<int>(m.kind) == 1);
		set_class(status_, "t-amber", static_cast<int>(m.kind) == 2);
		set_class(status_, "t-red", static_cast<int>(m.kind) == 3);
	}
	// the task, folded
	set_visible(task_box_, !task_.empty());
	if (!task_.empty()) {
		set_text(task_text_, task_.size() > 6000 ? task_.substr(0, 6000) + "\xE2\x80\xA6" : task_);
		set_task_open(task_open_);
	}
	// the files it changed: rebuilt when the list changes
	std::string signature;
	for (const auto& f : sum.files) signature += std::format("{}|{}|{};", f.path, f.added, f.removed);
	set_visible(files_box_, !sum.files.empty());
	if (signature != files_signature_ && files_ != R_INVALID_ID) {
		files_signature_ = signature;
		Rwidget_clear_children(files_);
		file_paths_.clear();
		if (const Rid head = Rwidget_find(files_box_, "sub.files.head"); head != R_INVALID_ID)
			set_text(head, std::format("FILES CHANGED ({})", sum.files.size()));
		for (const auto& f : sum.files) {
			const std::string name = fs::path(f.path).filename().string();
			const std::string dir = fs::path(f.path).parent_path().filename().string();
			const std::string xml = std::format(
				R"x(<Button Style="Flat" Tooltip="{}"><HBox Spacing="8" Slot.Padding="4,1,4,1"><Label FontSize="12" Wrap="false">{}</Label><Label Class="dim" FontSize="11" Wrap="false" Slot.Fill="1">{}</Label><Label Class="t-emerald" FontSize="11">{}</Label><Label Class="t-red" FontSize="11">{}</Label></HBox></Button>)x",
				xml_escape(f.path + "\nclick: open the file"), xml_escape(name), xml_escape(dir), f.added ? std::format("+{}", f.added) : std::string(),
				f.removed ? std::format("\xE2\x88\x92{}", f.removed) : std::string());
			const Rid row = Rwidget_create_from_xml(xml.c_str(), xml.size());
			if (row == R_INVALID_ID) continue;
			Rwidget_add_child(files_, row);
			file_paths_.push_back(f.path);
			Rbutton_set_clicked_callback(row, [](Rid button, void* user_data) {
				auto* self = static_cast<SubagentViewer*>(user_data);
				const Rid parent = Rwidget_get_parent(button);
				const int count = Rwidget_get_child_count(parent);
				for (int i = 0; i < count; ++i) {
					if (Rwidget_get_child(parent, i) == button && static_cast<size_t>(i) < self->file_paths_.size()) {
						const fs::path path = self->file_paths_[static_cast<size_t>(i)];
						post_ui([self, path] { self->app_.docs().open(path); });
					}
				}
			}, this);
		}
	}
}

void SubagentViewer::load() {
	if (loading_) return;
	loading_ = true;
	const int generation = ++generation_;
	const Target target = target_;
	const uintmax_t known = loaded_size_;
	std::weak_ptr<bool> alive = alive_;
	run_async([this, alive, generation, target, known] {
		const fs::path path = find_transcript(target.dir, target.agent_id, target.tool_use_id);
		std::error_code error;
		const uintmax_t size = path.empty() ? 0 : fs::file_size(path, error);
		std::shared_ptr<Conversation> parsed;
		std::shared_ptr<std::string> prompt;
		if (!path.empty() && !error && size != known) {
			std::string text;
			if (files::read(path, text)) {
				parsed = std::make_shared<Conversation>();
				prompt = std::make_shared<std::string>();
				size_t start = 0;
				while (start < text.size()) {
					size_t end = text.find('\n', start);
					if (end == std::string::npos) end = text.size();
					const std::string_view line = std::string_view(text).substr(start, end - start);
					// the task it was given: in its card, not as a message
					if (prompt->empty()) {
						if (std::string p = prompt_of_line(line); !p.empty()) {
							*prompt = std::move(p);
							start = end + 1;
							continue;
						}
					}
					parsed->apply_line(line);
					start = end + 1;
				}
			}
		}
		const bool missing = path.empty();
		post_ui([this, alive, generation, parsed, prompt, size, missing] {
			const auto a = alive.lock();
			if (!a || !*a) return;
			loading_ = false;
			if (generation != generation_ || !chat_) return;
			if (missing && conversation_.size() == 0) {
				chat_->set_placeholder("No transcript of this agent on disk (yet).");
				chat_->refresh();
				return;
			}
			if (!parsed) return;
			loaded_size_ = size;
			const bool first = conversation_.size() == 0;
			conversation_ = std::move(*parsed);
			if (prompt && !prompt->empty()) task_ = *prompt;
			// the same lines parse the same: the blocks already laid out stay, the scroll stays
			if (first) chat_->set_conversation(&conversation_);
			else chat_->refresh();
			update_summary();
		});
	});
}

} // namespace ed::session
