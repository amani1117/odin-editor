#include "session/build_center.hpp"
#include "session/agent_view.hpp"
#include "session/sessions.hpp"

#include "ci/ci_center.hpp"

#include "app/editor_app.hpp"
#include "session/activity.hpp"
#include "session/agent_protocol.hpp"
#include "session/builds.hpp"
#include "session/subagent_viewer.hpp"
#include "core/files.hpp"
#include "engine/engine.hpp"
#include "core/modal_panel.hpp"
#include "core/signals.hpp"
#include "core/toast.hpp"
#include "remote/routing.hpp"
#include "editor/document.hpp"
#include "editor/document_manager.hpp"
#include "run/containers_center.hpp"
#include "team/team.hpp"
#include "workspace/workspace.hpp"

#include <algorithm>
#include <format>
#include <fstream>
#include <optional>

namespace ed::session {

namespace {

constexpr double kTailSeconds = 1.5;

const char* glyph(Build::State state) {
	switch (state) {
	case Build::State::Running: return "\xE2\x97\x8F";  // ●
	case Build::State::Passed: return "\xE2\x9C\x93";   // ✓
	case Build::State::Failed: return "\xE2\x9C\x97";   // ✗
	case Build::State::Stopped: return "\xE2\x97\xBC";  // ◼
	}
	return "";
}

const char* state_word(Build::State state) {
	switch (state) {
	case Build::State::Running: return "running";
	case Build::State::Passed: return "passed";
	case Build::State::Failed: return "failed";
	case Build::State::Stopped: return "stopped";
	}
	return "";
}

std::string duration(const Build& b, double now) {
	if (b.started <= 0.0) return {};
	const double end = b.state == Build::State::Running ? now : (b.ended > 0.0 ? b.ended : b.started);
	return Activity::elapsed(std::max(0.0, end - b.started));
}

std::string folder_name(const std::string& path) {
	std::string p = path;
	while (!p.empty() && (p.back() == '/' || p.back() == '\\')) p.pop_back();
	const size_t slash = p.find_last_of("/\\");
	return slash == std::string::npos ? p : p.substr(slash + 1);
}

// the agent that ran it: "main", else the subagent's description
std::string agent_of(const Build& b, const Conversation& c) {
	if (b.parent.empty()) return "main";
	for (const SideTask& t : c.activity().tasks()) {
		if (t.tool_use_id == b.parent) return t.description.empty() ? (t.agent_type.empty() ? "agent" : t.agent_type) : t.description;
	}
	return "agent";
}

// the subagent type of the agent that ran it ("" the main agent: Maestro's face)
std::string agent_type_of(const std::string& parent, const Conversation& c) {
	if (parent.empty()) return {};
	for (const SideTask& t : c.activity().tasks()) {
		if (t.tool_use_id == parent) return t.agent_type;
	}
	return {};
}

bool is_docker_build(const Build& b) { return run::docker_command_kind(b.label) == run::DockerCommand::Build; }

// the end of a file (a background command's output), at most `max` bytes
// a remote file's size (worker threads; nullopt: not there / not connected)
std::optional<uintmax_t> remote_size(const fs::path& path) {
	const auto st = remote::stat_blocking(path);
	if (!st || !st->exists) return std::nullopt;
	return st->size;
}

bool read_tail(const fs::path& path, std::string& out, size_t max) {
	if (files::is_remote(path)) { // a remote session's background output: its end, read there
		const auto size = remote_size(path);
		if (!size) return false;
		const uintmax_t from = *size > max ? *size - max : 0;
		out.clear();
		return *size == 0 || files::remote_read_range(path, from, static_cast<size_t>(*size - from), out);
	}
	std::ifstream in(path, std::ios::binary);
	if (!in) return false;
	in.seekg(0, std::ios::end);
	const std::streamoff size = in.tellg();
	if (size < 0) return false;
	const std::streamoff from = size > static_cast<std::streamoff>(max) ? size - static_cast<std::streamoff>(max) : 0;
	in.seekg(from);
	out.resize(static_cast<size_t>(size - from));
	in.read(out.data(), static_cast<std::streamsize>(out.size()));
	out.resize(static_cast<size_t>(in.gcount()));
	return true;
}

// a file's bytes after `offset` up to its last full line; `offset` moves past them
bool read_new_lines(const fs::path& path, uintmax_t& offset, std::string& out) {
	if (files::is_remote(path)) {
		const auto size = remote_size(path);
		if (!size || *size <= offset) return false;
		if (!files::remote_read_range(path, offset, static_cast<size_t>(std::min<uintmax_t>(*size - offset, 1u << 20)), out)) return false;
		const size_t last = out.rfind('\n');
		if (last == std::string::npos) {
			out.clear();
			return false;
		}
		out.resize(last + 1);
		offset += out.size();
		return true;
	}
	std::ifstream in(path, std::ios::binary);
	if (!in) return false;
	in.seekg(0, std::ios::end);
	const std::streamoff size = in.tellg();
	if (size < 0 || static_cast<uintmax_t>(size) <= offset) return false;
	in.seekg(static_cast<std::streamoff>(offset));
	out.resize(static_cast<size_t>(static_cast<uintmax_t>(size) - offset));
	in.read(out.data(), static_cast<std::streamsize>(out.size()));
	out.resize(static_cast<size_t>(in.gcount()));
	const size_t last = out.rfind('\n');
	if (last == std::string::npos) {
		out.clear();
		return false;
	}
	out.resize(last + 1);
	offset += out.size();
	return true;
}

} // namespace

BuildCenter::BuildCenter(EditorApp& app, Sources sources) : app_(app), sources_(std::move(sources)) {}

BuildCenter::~BuildCenter() {
	*alive_ = false;
	tail_timer_.cancel();
}

bool BuildCenter::build() {
	if (modal_) return root_ != R_INVALID_ID;
	const Rid find = app_.widget("findwidget");
	const Rid overlay = find != R_INVALID_ID ? Rwidget_get_parent(find) : R_INVALID_ID;
	if (overlay == R_INVALID_ID) return false;
	modal_ = std::make_unique<ModalPanel>(overlay, files::generic(app_.ui_dir()), "Builds", "bug", "builds.content");
	modal_->set_drawer(true); // a glance at the builds beside the work: a drawer
	modal_->set_size_policy("drawer.builds", 0.38f, 1.0f);
	const std::string path = files::generic(app_.ui_dir() / "panels" / "builds.xml");
	root_ = Rwidget_create_from_xml_file(path.c_str());
	if (root_ == R_INVALID_ID) return false;
	Rwidget_add_child(modal_->content(), root_);
	Rslot_set_fill(root_, 1.0f);
	list_ = find_widget(root_, "builds.list");
	errors_ = find_widget(root_, "builds.errors");
	scope_ = find_widget(root_, "builds.scope");
	all_ = find_widget(root_, "builds.all");
	title_ = find_widget(root_, "builds.title");
	count_ = find_widget(root_, "builds.count");
	copy_ = find_widget(root_, "builds.copy");
	stop_ = find_widget(root_, "builds.stop");
	Rbutton_set_clicked_callback(stop_, &BuildCenter::on_button, this);
	output_ = Rtext_editor_create(nullptr);
	Rtext_editor_set_read_only(output_, R_TRUE);
	Rtext_editor_set_line_numbers(output_, R_TRUE);
	Rtext_editor_set_completion(output_, R_FALSE);
	if (app_.code_font() != R_INVALID_ID) Rtext_editor_set_font(output_, app_.code_font(), std::max(10.0f, app_.config().font_size - 1.0f));
	const Rid box = find_widget(root_, "builds.output.box");
	Rwidget_add_child(box, output_);
	Rslot_set_fill(output_, 1.0f);
	Rlist_view_set_selection_changed_callback(list_, &BuildCenter::on_selected, this);
	Rlist_view_set_activated_callback(errors_, &BuildCenter::on_error_activated, this);
	Rbutton_set_clicked_callback(all_, &BuildCenter::on_button, this);
	Rbutton_set_clicked_callback(copy_, &BuildCenter::on_button, this);
	modal_->on_open = [this] { Rwidget_focus(list_); };
	return true;
}

void BuildCenter::open(const std::string& session) {
	if (!build()) return;
	session_ = session;
	show_all_ = session.empty();
	selected_ = {};
	refresh_list();
	modal_->open();
	tail(); // the outputs of what runs now, right away
}

void BuildCenter::changed() {
	if (pending_) return;
	pending_ = true;
	std::weak_ptr<bool> alive = alive_;
	post_ui([this, alive] {
		const auto a = alive.lock();
		if (!a || !*a) return;
		pending_ = false;
		update();
	});
}

void BuildCenter::update() {
	const double now = Activity::now();
	size_t running = 0;
	bool background = false;
	for (Source& s : sources_()) {
		if (!s.conversation) continue;
		for (const Build& b : s.conversation->builds().builds()) {
			if (b.state == Build::State::Running) {
				++running;
				if (b.background) background = true;
			}
			// a background build that ended: its output, once more, for its verdict and errors
			if (b.background && b.state != Build::State::Running && !b.output_file.empty() && !final_read_.count(b.tool_use_id)) background = true;
			// a docker build that ended while the editor watched: a toast with the face of who ran it
			// (a background one once its output was read to the end: the failing step is in it)
			if (b.state != Build::State::Running && b.state != Build::State::Stopped && is_docker_build(b) && !told_.count(b.tool_use_id) &&
				(!b.background || b.output_file.empty() || final_read_.count(b.tool_use_id))) {
				told_.insert(b.tool_use_id);
				if (b.ended > 0.0 && now - b.ended < 30.0) {
					const team::Teammate& who = app_.team().who(agent_type_of(b.parent, *s.conversation));
					const run::BuildProgress* p = docker_progress(b);
					std::string text;
					if (b.state == Build::State::Passed) {
						text = std::format("{} \xF0\x9F\x90\xB3 built: {}", who.emoji, short_command(b.label, 48));
						if (p && p->total > 0) text += std::format(" \xC2\xB7 {} steps", p->total);
						if (p && p->cached > 0) text += std::format(", {} cached", p->cached);
						if (const std::string d = duration(b, now); !d.empty()) text += " \xC2\xB7 " + d;
					} else {
						text = std::format("{} \xF0\x9F\x90\xB3 docker build failed", who.emoji);
						if (p && !p->failed_step.empty()) text += ": " + short_command(p->failed_step, 44);
						if (p && !p->error.empty()) {
							std::string first = p->error.substr(0, p->error.find('\n'));
							text += " \xE2\x80\x94 " + short_command(first, 56);
						}
					}
					const std::string key = s.key;
					const std::string id = b.tool_use_id;
					app_.toast().show_as(app_.team().texture(who.mascot, who.color), b.state == Build::State::Passed ? Toast::Kind::Info : Toast::Kind::Error, text,
						"Open", [this, key, id] {
							open(key);
							selected_ = { key, id };
							refresh_list();
						}, b.state == Build::State::Passed ? 6.0 : 10.0);
				}
			}
			if (b.state == Build::State::Failed && !is_docker_build(b) && !told_.count(b.tool_use_id)) {
				told_.insert(b.tool_use_id);
				// only what failed while the editor watched (not a resumed session's history)
				if (b.ended > 0.0 && now - b.ended < 30.0) {
					const std::string key = s.key;
					const std::string id = b.tool_use_id;
					if (signals::wanted()) {
						signals::Signal sig;
						sig.kind = "build_failed";
						sig.dir = b.cwd.empty() ? s.cwd : b.cwd;
						const std::string tail = b.output.size() > 3000 ? b.output.substr(b.output.size() - 3000) : b.output;
						sig.vars = { { "build.command", b.command }, { "build.label", b.label }, { "build.exit_code", std::to_string(b.exit_code) },
							{ "build.output", tail }, { "session.title", s.title }, { "session.key", s.key } };
						signals::emit(sig);
					}
					app_.toast().show(Toast::Kind::Error, std::format("Build failed: {} ({})", short_command(b.label, 48), s.title), "Open",
						[this, key, id] {
							open(key);
							selected_ = { key, id };
							refresh_list();
						}, 8.0);
				}
			}
		}
		surface_launches(s, now);
		surface_triggers(s, now);
		// background subagents: their commands are read from their transcripts
		for (const SideTask& t : s.conversation->activity().tasks()) {
			if (t.kind == SideTask::Kind::Agent && t.background && t.state == SideTask::State::Running) background = true;
		}
	}
	running_ = running;
	update_status();
	if (modal_ && modal_->visible()) refresh_list();
	// the timer runs only while background work runs, or the modal shows a running build
	const bool want = background || (running > 0 && modal_ && modal_->visible());
	if (want && !tail_timer_.active()) {
		tail_timer_.start(kTailSeconds, true, [this] {
			tail();
			update();
		});
	} else if (!want && tail_timer_.active()) {
		tail_timer_.cancel();
	}
}

void BuildCenter::surface_launches(Source& s, double now) {
	for (const ContainerLaunch& l : s.conversation->builds().launches()) {
		if (!launched_.insert(l.tool_use_id).second) continue;
		// only what started while the editor watched (not a resumed session's history)
		if (l.started <= 0.0 || now - l.started > 60.0) continue;
		const team::Teammate& who = app_.team().who(agent_type_of(l.parent, *s.conversation));
		app_.containers().surface(l.command, l.cwd, who.name, who.emoji, app_.team().texture(who.mascot, who.color));
	}
}

void BuildCenter::surface_triggers(Source& s, double now) {
	for (const PipelineTrigger& t : s.conversation->builds().pipeline_triggers()) {
		if (!triggered_.insert(t.tool_use_id).second) continue;
		if (t.started <= 0.0 || now - t.started > 60.0) continue;
		const team::Teammate& who = app_.team().who(agent_type_of(t.parent, *s.conversation));
		if (t.starts) app_.ci().watch_command(t.command, t.cwd, who.name, who.emoji, app_.team().texture(who.mascot, who.color), app_.team().mascot_png(who));
		app_.ci().link(t.tool_use_id, t.parent, t.command, t.description, t.cwd, who.name, who.emoji, app_.team().texture(who.mascot, who.color), app_.team().mascot_png(who));
	}
}

const run::BuildProgress* BuildCenter::docker_progress(const Build& b) {
	if (!is_docker_build(b)) return nullptr;
	if (progress_.size() > 300 && !progress_.count(b.tool_use_id)) progress_.erase(progress_.begin());
	Progress& p = progress_[b.tool_use_id];
	if (p.size != b.output.size() || b.output.empty()) {
		p.size = b.output.size();
		p.progress = run::parse_build_progress(b.output);
	}
	return &p.progress;
}

void BuildCenter::update_status() {
	if (status_ == R_INVALID_ID) status_ = app_.widget("status.builds");
	if (status_ == R_INVALID_ID) return;
	std::string text;
	bool failed = false;
	if (running_ > 0) text = running_ == 1 ? "\xE2\x97\x8F 1 build running" : std::format("\xE2\x97\x8F {} builds running", running_);
	else {
		// the newest ended build failed: it stays in the status bar until another one passes
		const Build* newest = nullptr;
		for (Source& s : sources_()) {
			if (!s.conversation) continue;
			for (const Build& b : s.conversation->builds().builds()) {
				if (b.state == Build::State::Running) continue;
				if (!newest || b.ended > newest->ended) newest = &b;
			}
		}
		if (newest && newest->state == Build::State::Failed) {
			text = "\xE2\x9C\x97 build failed: " + short_command(newest->label, 32);
			failed = true;
		}
	}
	Rbutton_set_text(status_, text.c_str());
	set_class(status_, "t-red", failed);
	set_class(status_, "t-cyan", !failed);
	set_visible(status_, !text.empty());
}

const Build* BuildCenter::find(const Row& row, Source* source) {
	for (Source& s : sources_()) {
		if (s.key != row.key || !s.conversation) continue;
		for (const Build& b : s.conversation->builds().builds()) {
			if (b.tool_use_id == row.tool_use_id) {
				if (source) *source = s;
				return &b;
			}
		}
	}
	return nullptr;
}

void BuildCenter::refresh_list() {
	if (root_ == R_INVALID_ID) return;
	const double now = Activity::now();
	struct Item {
		Row row;
		double started;
		std::string text;
	};
	std::vector<Item> items;
	std::string session_title;
	size_t running = 0, failed = 0;
	for (Source& s : sources_()) {
		if (!s.conversation) continue;
		if (s.key == session_) session_title = s.title;
		if (!show_all_ && s.key != session_) continue;
		for (const Build& b : s.conversation->builds().builds()) {
			if (b.state == Build::State::Running) ++running;
			if (b.state == Build::State::Failed) ++failed;
			std::string text = std::format("{}  {}   \xC2\xB7 {}", glyph(b.state), short_command(b.label, 64), agent_of(b, *s.conversation));
			if (const run::BuildProgress* p = docker_progress(b); p && p->docker) {
				if (b.state == Build::State::Running) text += " \xC2\xB7 " + p->summary();
				else if (b.state == Build::State::Failed && !p->failed_step.empty()) text += " \xC2\xB7 at " + short_command(p->failed_step, 48);
			}
			if (show_all_) text += " \xC2\xB7 " + s.title;
			if (const std::string f = folder_name(b.cwd); !f.empty()) text += " \xC2\xB7 " + f;
			if (const std::string d = duration(b, now); !d.empty()) text += " \xC2\xB7 " + d;
			if (b.background) text += " \xC2\xB7 background";
			items.push_back({ { s.key, b.tool_use_id }, b.started, std::move(text) });
		}
	}
	std::stable_sort(items.begin(), items.end(), [](const Item& a, const Item& b) { return a.started > b.started; });
	// the same rows (only times changed): texts updated in place, the selection and scroll stay
	bool same = items.size() == rows_.size();
	for (size_t i = 0; same && i < items.size(); ++i) same = items[i].row.key == rows_[i].key && items[i].row.tool_use_id == rows_[i].tool_use_id;
	if (same) {
		for (size_t i = 0; i < items.size(); ++i) {
			const char* old = Rlist_view_get_item_text(list_, static_cast<int>(i));
			if (!old || items[i].text != old) Rlist_view_set_item_text(list_, static_cast<int>(i), items[i].text.c_str());
		}
	} else {
		rows_.clear();
		Rlist_view_clear_items(list_);
		for (Item& it : items) {
			rows_.push_back(it.row);
			Rlist_view_add_item(list_, it.text.c_str());
		}
		int select = rows_.empty() ? -1 : 0;
		for (size_t i = 0; i < rows_.size(); ++i) {
			if (rows_[i].key == selected_.key && rows_[i].tool_use_id == selected_.tool_use_id) select = static_cast<int>(i);
		}
		Rlist_view_set_selected(list_, select);
		if (select >= 0) Rlist_view_scroll_to_item(list_, select);
	}
	const std::string scope = show_all_ ? std::string("All sessions") : (session_title.empty() ? std::string("This session") : session_title);
	set_text(scope_, scope);
	Rbutton_set_text(all_, show_all_ ? "This session" : "All sessions");
	set_visible(all_, !session_.empty());
	std::string count = rows_.empty() ? std::string("No build or test yet: the agent's go build / test, mvn, gradle, javac, make… show up here")
									  : std::format("{} build{}", rows_.size(), rows_.size() == 1 ? "" : "s");
	if (running > 0) count += std::format(" \xC2\xB7 {} running", running);
	if (failed > 0) count += std::format(" \xC2\xB7 {} failed", failed);
	set_text(count_, count);
	show_selected();
}

void BuildCenter::show_selected() {
	const int index = Rlist_view_get_selected(list_);
	Source source;
	const Build* b = nullptr;
	if (index >= 0 && static_cast<size_t>(index) < rows_.size()) {
		selected_ = rows_[static_cast<size_t>(index)];
		b = find(selected_, &source);
	}
	set_visible(Rwidget_get_parent(output_), b != nullptr);
	set_visible(copy_, b != nullptr);
	set_visible(stop_, b && b->background && b->state == Build::State::Running);
	if (!b) {
		set_text(title_, "");
		set_visible(errors_, false);
		if (!shown_output_.empty()) Rtext_editor_set_text(output_, "");
		shown_output_.clear();
		errors_shown_.clear();
		return;
	}
	std::string title = std::format("{} \xC2\xB7 {}", state_word(b->state), short_command(b->command, 90));
	if (b->exit_code > 0) title += std::format(" \xC2\xB7 exit {}", b->exit_code);
	const run::BuildProgress* docker = docker_progress(*b);
	if (docker && docker->docker) {
		if (b->state == Build::State::Running) {
			title += " \xC2\xB7 " + docker->summary();
			if (const std::string d = duration(*b, Activity::now()); !d.empty()) title += " \xC2\xB7 " + d;
			if (!docker->current.empty()) title += " \xC2\xB7 " + short_command(docker->current, 60);
		} else if (docker->failed && !docker->failed_step.empty()) {
			title += " \xC2\xB7 failed at " + short_command(docker->failed_step, 60);
		}
	}
	set_text(title_, title);
	set_class(title_, "t-red", b->state == Build::State::Failed);
	selected_cwd_ = b->cwd;
	std::string output = b->output;
	if (output.empty()) {
		// the session's engine sends it (a session without an engine id is Claude Code's)
		std::string engine_name = "The engine";
		if (AgentView* v = app_.sessions().session_view(selected_.key))
			engine_name = engine::Registry::get().short_name(engine::record_engine(v->session().engine_id()));
		output = b->state == Build::State::Running
			? (b->background ? std::string("Running in the background: its output shows here as it comes.\n")
							 : std::format("Running: {} sends a command's output when it ends.\n", engine_name))
			: std::string("No output.\n");
	}
	if (output == shown_output_) return; // the same: the scroll and the error list stay
	const bool first = shown_output_.empty() || errors_shown_.empty();
	shown_output_ = output;
	errors_shown_ = parse_build_errors(b->output);
	// a docker build's failure first: the Dockerfile's line, the step's own error
	if (docker && docker->failed) {
		std::vector<BuildError> docker_errors;
		std::string inner = docker->error;
		std::string head = inner.substr(0, inner.find('\n'));
		if (!docker->dockerfile.empty()) {
			BuildError e;
			e.path = docker->dockerfile;
			e.line = docker->dockerfile_line;
			e.message = docker->failed_step.empty() ? head : docker->failed_step;
			docker_errors.push_back(std::move(e));
		}
		size_t start = 0;
		while (start < inner.size() && docker_errors.size() < 8) {
			size_t end = inner.find('\n', start);
			if (end == std::string::npos) end = inner.size();
			if (end > start) {
				BuildError e;
				e.message = inner.substr(start, end - start);
				docker_errors.push_back(std::move(e));
			}
			start = end + 1;
		}
		errors_shown_.insert(errors_shown_.begin(), docker_errors.begin(), docker_errors.end());
	}
	Rlist_view_clear_items(errors_);
	for (const BuildError& e : errors_shown_) {
		std::string where = e.path.empty() ? std::string() : folder_name(e.path);
		if (e.line > 0) where += std::format(":{}", e.line);
		if (e.column > 0) where += std::format(":{}", e.column);
		const std::string text = std::format("{}{}{}{}", e.warning ? "\xE2\x9A\xA0 " : "\xE2\x9C\x97 ", where, where.empty() ? "" : "   ", e.message);
		Rlist_view_add_item(errors_, text.c_str());
	}
	set_visible(errors_, !errors_shown_.empty());
	Rtext_editor_set_text(output_, output.c_str());
	// the first error in the output, else its end
	int line = -1;
	if (!errors_shown_.empty() && first) {
		const BuildError& e = errors_shown_.front();
		// "Dockerfile:8" as written, else the path, else the message
		const std::string exact = e.line > 0 ? std::format("{}:{}", e.path, e.line) : std::string();
		const std::string needle = e.path.empty() ? e.message : (!exact.empty() && output.find(exact) != std::string::npos ? exact : e.path);
		if (const size_t at = output.find(needle); at != std::string::npos) line = static_cast<int>(std::count(output.begin(), output.begin() + static_cast<std::ptrdiff_t>(at), '\n'));
	}
	if (line < 0) line = std::max(0, static_cast<int>(std::count(output.begin(), output.end(), '\n')) - 1);
	Rtext_editor_set_cursor(output_, line, 0);
	Rtext_editor_scroll_to_line(output_, line);
	if (!errors_shown_.empty()) {
		Rlist_view_set_selected(errors_, 0);
		Rlist_view_scroll_to_item(errors_, 0);
	}
}

void BuildCenter::open_error(size_t index) {
	if (index >= errors_shown_.size()) return;
	const BuildError& e = errors_shown_[index];
	if (e.path.empty()) {
		app_.status("{}", e.message);
		return;
	}
	fs::path path = fs::path(resolve_build_path(e.path, selected_cwd_));
	std::error_code error;
	const std::string remote_base = files::remote_base(selected_cwd_);
	if (!remote_base.empty() && e.path.starts_with("/")) {
		path = fs::path(remote_base + e.path); // a build on a remote: an absolute path is that host's
	} else if (!remote_base.empty() || !fs::exists(path, error)) {
		// "parse_test.go" of go test (relative to its package), a path of another folder: the
		// workspace's file that ends with it, the one under the build's folder first
		std::string tail = e.path;
		std::replace(tail.begin(), tail.end(), '\\', '/');
		while (tail.starts_with("./")) tail.erase(0, 2);
		const Workspace& ws = app_.workspace();
		const std::string cwd = files::generic(fs::path(selected_cwd_));
		fs::path best;
		for (const IndexEntry& entry : ws.entries()) {
			if (entry.is_dir) continue;
			const std::string& p = entry.path;
			if (p.size() < tail.size() || p.compare(p.size() - tail.size(), tail.size(), tail) != 0) continue;
			if (p.size() > tail.size() && p[p.size() - tail.size() - 1] != '/') continue;
			const fs::path abs = ws.absolute(p);
			if (best.empty() || files::generic(abs).starts_with(cwd)) best = abs;
			if (files::generic(abs).starts_with(cwd)) break;
		}
		if (best.empty() && remote_base.empty()) {
			app_.status("Not found: {}", e.path);
			return;
		}
		if (!best.empty()) path = best; // a remote one not in the index: as the build's folder gives it
	}
	TextPos pos;
	pos.line = std::max(0, e.line - 1);
	pos.column = std::max(0, e.column - 1);
	app_.docs().open_at(path, pos);
	if (modal_ && !modal_->pinned()) modal_->close();
}

void BuildCenter::tail() {
	std::weak_ptr<bool> alive = alive_;
	for (Source& s : sources_()) {
		if (!s.conversation) continue;
		const std::string key = s.key;
		// background commands: their output files
		for (const Build& b : s.conversation->builds().builds()) {
			if (!b.background || b.output_file.empty()) continue;
			const bool ended = b.state != Build::State::Running;
			if (ended && final_read_.count(b.tool_use_id)) continue;
			if (reading_.count(b.output_file)) continue;
			reading_.insert(b.output_file);
			const std::string id = b.tool_use_id;
			// a session on a remote: the file is that host's
			std::string file = b.output_file;
			if (const std::string base = files::remote_base(s.cwd); !base.empty() && !files::is_remote(fs::path(file)) && file.starts_with("/")) file = base + file;
			run_async([this, alive, key, id, file, ended] {
				std::string text;
				const bool ok = read_tail(fs::path(file), text, BuildLog::kMaxOutput);
				post_ui([this, alive, key, id, file, ended, ok, text = std::move(text)]() mutable {
					const auto a = alive.lock();
					if (!a || !*a) return;
					reading_.erase(file);
					if (ended) final_read_.insert(id);
					if (!ok) return;
					for (Source& src : sources_()) {
						if (src.key == key && src.conversation && src.conversation->builds().set_output(id, std::move(text), ended)) changed();
					}
				});
			});
		}
		// background subagents: the commands in their transcripts (not in the main stream)
		if (s.subagents.empty()) continue;
		for (const SideTask& t : s.conversation->activity().tasks()) {
			if (t.kind != SideTask::Kind::Agent || !t.background) continue;
			const std::string state_key = s.key + "\n" + t.tool_use_id;
			const bool running = t.state == SideTask::State::Running;
			if (!running && sub_offsets_.count(state_key + "\nend")) continue;
			if (reading_.count(state_key)) continue;
			reading_.insert(state_key);
			const fs::path dir = s.subagents;
			const std::string agent_id = t.agent_id, parent = t.tool_use_id, cwd = s.cwd;
			uintmax_t offset = sub_offsets_[state_key];
			run_async([this, alive, key, state_key, dir, agent_id, parent, cwd, offset, running]() mutable {
				const fs::path path = find_transcript(dir, agent_id, parent);
				std::string text;
				const bool got = !path.empty() && read_new_lines(path, offset, text);
				post_ui([this, alive, key, state_key, parent, cwd, offset, running, got, text = std::move(text)] {
					const auto a = alive.lock();
					if (!a || !*a) return;
					reading_.erase(state_key);
					sub_offsets_[state_key] = offset;
					if (!running) sub_offsets_[state_key + "\nend"] = 1;
					if (!got) return;
					for (Source& src : sources_()) {
						if (src.key != key || !src.conversation) continue;
						bool any = false;
						size_t start = 0;
						while (start < text.size()) {
							size_t end = text.find('\n', start);
							if (end == std::string::npos) end = text.size();
							const auto line = Json::parse(std::string_view(text).substr(start, end - start));
							start = end + 1;
							if (!line || !line->is_object()) continue;
							const std::string& line_cwd = (*line)["cwd"].as_string();
							any = src.conversation->builds().apply_sub(*line, parent, line_cwd.empty() ? cwd : line_cwd) || any;
						}
						if (any) changed();
					}
				});
			});
		}
	}
}

void BuildCenter::on_selected(Rid, int, void* user_data) {
	auto* self = static_cast<BuildCenter*>(user_data);
	self->show_selected();
}

void BuildCenter::on_error_activated(Rid, int index, void* user_data) {
	auto* self = static_cast<BuildCenter*>(user_data);
	if (index < 0) return;
	const size_t i = static_cast<size_t>(index);
	post_ui([self, i] { self->open_error(i); });
}

void BuildCenter::on_button(Rid button, void* user_data) {
	auto* self = static_cast<BuildCenter*>(user_data);
	if (button == self->all_) {
		self->show_all_ = !self->show_all_;
		post_ui([self] { self->refresh_list(); });
	} else if (button == self->stop_) {
		if (AgentView* v = self->app_.sessions().session_view(self->selected_.key)) v->stop_task(self->selected_.tool_use_id);
	} else if (button == self->copy_) {
		Source source;
		if (const Build* b = self->find(self->selected_, &source)) {
			Rclipboard_set_text(b->output.c_str());
			self->app_.status("Build output copied.");
		}
	}
}

} // namespace ed::session
