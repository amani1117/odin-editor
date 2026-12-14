// Routines: a teammate runs by itself when something happens (a pipeline failed, a new comment on
// my MR, a container became unhealthy, a build failed, a file was saved) or at a time ("mon
// 09:00", "every 30m"). The logic, without a window: the files, the schedule, the templates, the
// limits. routines/routine_center.hpp runs them.
//
// Kept as [[routine]] tables: the user's in <config>/routines.toml, a project's (shared with the
// team through git) in <root>/.odin/routines.toml (project_file: the older
// <root>/.claude/editor-routines.toml is still read while the new one does not exist):
//
//   [[routine]]
//   name = "Pipeline doctor"
//   teammate = "fixo"                 # the agent that runs it (default maestro)
//   trigger = "pipeline_failed"       # schedule, pipeline_failed, pipeline_passed, mr_comment,
//                                     # review_requested, container_unhealthy, container_exited,
//                                     # build_failed, file_saved
//   when = "mon 09:00"                # schedule only: "daily 09:00", "weekdays 18:30", "every 30m"
//   filter = "feature/*"              # optional: a glob of the branch / container / file / repository
//   prompt = "Pipeline {{pipeline.url}} failed in {{failed.job}}: ..."
//   scope = "~/dev/api"               # where it runs ("" the event's repository, else the workspace)
//   mode = "draft"                    # draft: proposes, the result waits in the inbox; run: works
//   max_per_hour = 4
//   cooldown_min = 10
//   dedupe = "{{pipeline.id}}"        # the same key runs once
//   catch_up = true                   # a schedule missed today (the editor was closed) runs once
//   enabled = true
#pragma once

#include <cstdint>
#include <filesystem>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace ed::routines {

struct Routine {
	std::string name;
	std::string teammate = "maestro";
	std::string trigger = "schedule";
	std::string when;
	std::string filter;
	std::string prompt;
	std::string scope;
	std::string mode = "draft";
	int max_per_hour = 4;
	int cooldown_min = 10;
	std::string dedupe;
	bool catch_up = true;
	bool enabled = false;
	// where it is kept: the file, and whether it is a project's (shared) one
	std::string source;
	bool project = false;
	// "<source>#<name>": the same routine across reloads
	std::string key() const { return source + "#" + name; }
};

// the triggers, in the order the editor offers them, with a line about each
struct TriggerInfo {
	const char* id;
	const char* label;
	const char* vars; // the variables its prompt can use
};
const std::vector<TriggerInfo>& triggers();
bool known_trigger(std::string_view id);

std::vector<Routine> parse(std::string_view toml, const std::string& source, bool project);

// ---- a project's file ----
// <root>/.odin/routines.toml: where a project's routines are kept (created there)
std::filesystem::path project_file_new(const std::filesystem::path& root);
// <root>/.claude/editor-routines.toml: where they were kept before (read, written back, never deleted)
std::filesystem::path project_file_legacy(const std::filesystem::path& root);
// the one to read (and save back to): the new one when it exists, else the old one when it exists,
// else the new one
std::filesystem::path project_file(const std::filesystem::path& root);
std::string serialize(const std::vector<Routine>& routines);

// ---- the schedule ----
struct Schedule {
	enum class Kind : uint8_t { Every, At } kind = Kind::At;
	int every_minutes = 0;
	int days = 0x7f; // bit 0 Sunday .. bit 6 Saturday
	int hour = 9, minute = 0;
};
std::optional<Schedule> parse_schedule(std::string_view text);
// the next time it is due strictly after `after` (Unix seconds; days and hours in local time)
int64_t next_due(const Schedule& s, int64_t after);
// the latest time it was due at or before `now` (0: none in the last 8 days); an Every: 0
int64_t last_due(const Schedule& s, int64_t now);

// {{name}} replaced by vars[name] ("" when unknown); {{name|fallback}} with a fallback
std::string expand(std::string_view text, const std::map<std::string, std::string>& vars);
// '*' any run of characters, '?' one; an empty pattern matches anything
bool glob_match(std::string_view pattern, std::string_view text);
// the routine wants this event: its trigger, and its filter against the event's subject
// (the branch of a pipeline, a container's name, a saved file's path, the repository...)
bool wants(const Routine& r, const std::string& kind, const std::map<std::string, std::string>& vars);

// ---- limits ----
class RunLog {
public:
	// "" it may run now; else why not ("cooldown", "4 runs in the last hour", "already ran for 1234", "running")
	std::string check(const Routine& r, const std::string& dedupe_key, int64_t now, bool running) const;
	void started(const Routine& r, const std::string& dedupe_key, int64_t now);
	int64_t last_run(const std::string& routine_key) const;

private:
	std::map<std::string, std::vector<int64_t>> runs_;     // routine key -> start times (the last day)
	std::map<std::string, int64_t> dedupe_;                // routine key + '\x1f' + dedupe key -> time
};

// ready-made ones (disabled until the user turns them on)
std::vector<Routine> templates();

} // namespace ed::routines
