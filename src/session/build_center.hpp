// "Builds…": the builds and tests Claude runs in every open session (its subagents'
// too), in a modal (session/builds.hpp has the detection and the parsing).
//
// The sessions' Conversations keep the builds; this view lists them newest first
// (a session's, or all), shows the selected one's errors (opened at the line) and
// output, puts "2 builds running" / the last failure in the status bar and a toast
// on a failure. While background work runs it reads, on a timer that only runs
// then: the output files of background commands (Claude Code streams no output of
// a command while it runs) and the transcripts of background subagents (their
// commands are not in the main stream).
#pragma once

#include "core/raven.hpp"
#include "run/docker_model.hpp"

#include <Raven.h>

#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <vector>

namespace ed {

class EditorApp;
class ModalPanel;

namespace session {

class Conversation;
struct Build;
struct BuildError;

class BuildCenter {
public:
	struct Source {
		std::string key, title;
		Conversation* conversation = nullptr;
		std::filesystem::path subagents; // <transcript>/subagents ("" none yet)
		std::string cwd;
	};
	using Sources = std::function<std::vector<Source>()>;

	BuildCenter(EditorApp& app, Sources sources);
	~BuildCenter();
	BuildCenter(const BuildCenter&) = delete;
	BuildCenter& operator=(const BuildCenter&) = delete;

	// the modal: `session` first ("" every session)
	void open(const std::string& session);
	// a session's builds may have changed (coalesced to one update per frame)
	void changed();
	size_t running() const { return running_; }

private:
	struct Row {
		std::string key, tool_use_id;
	};
	bool build();
	void update();
	void refresh_list();
	void show_selected();
	void update_status();
	void tail();
	const Build* find(const Row& row, Source* source = nullptr);
	// a docker build's progress, read again only when its output grew (nullptr: no docker build)
	const run::BuildProgress* docker_progress(const Build& b);
	// what a session's Bash started in docker: the Containers view shows them as started by it
	void surface_launches(Source& s, double now);
	// what a session's Bash pushed / started on CI: the Pipelines view watches it
	void surface_triggers(Source& s, double now);
	void open_error(size_t index);
	static void on_selected(Rid list, int index, void* user_data);
	static void on_error_activated(Rid list, int index, void* user_data);
	static void on_button(Rid button, void* user_data);

	EditorApp& app_;
	Sources sources_;
	std::unique_ptr<ModalPanel> modal_;
	Rid root_ = R_INVALID_ID, list_ = R_INVALID_ID, errors_ = R_INVALID_ID, output_ = R_INVALID_ID;
	Rid scope_ = R_INVALID_ID, all_ = R_INVALID_ID, title_ = R_INVALID_ID, count_ = R_INVALID_ID, copy_ = R_INVALID_ID,
		stop_ = R_INVALID_ID; // a running background command: stop that one
	Rid status_ = R_INVALID_ID;
	std::string session_;  // the modal's session ("" all)
	bool show_all_ = false;
	std::vector<Row> rows_;
	Row selected_;
	std::string shown_output_; // what the output editor holds
	std::vector<BuildError> errors_shown_;
	std::string selected_cwd_;
	size_t running_ = 0;
	bool pending_ = false;
	std::set<std::string> told_;         // failures a toast was shown for
	std::set<std::string> final_read_;   // background outputs read after they ended
	std::map<std::string, uintmax_t> sub_offsets_; // subagent transcript -> bytes read
	std::set<std::string> reading_;      // files being read
	std::set<std::string> launched_;     // container launches handed to the Containers view
	std::set<std::string> triggered_;    // pipeline triggers handed to the Pipelines view
	struct Progress {
		size_t size = 0;
		run::BuildProgress progress;
	};
	std::map<std::string, Progress> progress_; // docker builds, by tool_use_id
	Timer tail_timer_;
	std::shared_ptr<bool> alive_ = std::make_shared<bool>(true);
};

} // namespace session
} // namespace ed
