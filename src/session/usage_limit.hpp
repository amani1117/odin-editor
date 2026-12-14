// A usage limit stopped the work: when it resets, and when to go on (the pure part: no widget,
// no process, no clock of its own; the session tab, the background service and the tests use it).
//
// What Claude Code says when it hits a limit (checked against the CLI, 2.1.x):
//   {"type":"rate_limit_event","rate_limit_info":{"status":"rejected","resetsAt":1764544800,
//      "rateLimitType":"five_hour",...}}                    the reset as a Unix time (preferred)
//   {"type":"assistant","error":"rate_limit","message":{"model":"<synthetic>","content":[{"type":
//      "text","text":"You've hit your 5-hour limit · resets 8:40pm (America/Sao_Paulo)"}]}}
//   {"type":"result","is_error":true,"result":"You've hit your 5-hour limit · resets 8:40pm (...)"}
//   {"type":"system","subtype":"api_retry","error":"rate_limit",...}  Claude Code retries by itself
// Older versions said "Claude AI usage limit reached|1764544800". Other engines (ACP) only give
// text: "rate limit exceeded, try again in 2h 15m", "429 Too Many Requests", "overloaded"...
#pragma once

#include "core/json.hpp"

#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace ed::session {

struct UsageLimit {
	int64_t resets_at = 0; // Unix seconds; 0 unknown
	std::string kind;      // "five_hour", "seven_day", "seven_day_opus", "rate_limit", "overloaded", "usage"
	std::string text;      // what the engine said ("You've hit your 5-hour limit · resets 8:40pm (...)")
	bool exact = false;    // resets_at came from a structured field, not from the text
};

// Seconds east of UTC of a time zone ("" the computer's own; "America/Sao_Paulo") at Unix time t;
// nullopt when the zone is unknown (the computer's own is used then)
using ZoneOffset = std::function<std::optional<int>(std::string_view zone, int64_t t)>;
ZoneOffset system_zone_offset();

// The reset time a text gives, as a Unix time: "resets 8:40pm (America/Sao_Paulo)", "resets Dec 3,
// 9am", "resets 20:40", "try again in 2h 15m", "retry after 30 seconds", "...|1764544800", an ISO
// time. A clock time without a date is the next one after `now`. nullopt: no time in it.
std::optional<int64_t> parse_reset_time(std::string_view text, int64_t now, const ZoneOffset& offset);
// the text says a usage / rate limit (or an overloaded API) stopped the work; not a context or
// output-length limit
bool is_limit_text(std::string_view text);
// a limit, with its reset when the text gives one
std::optional<UsageLimit> limit_from_text(std::string_view text, int64_t now, const ZoneOffset& offset);
// "5-hour limit", "weekly limit", "rate limit", "API overloaded", "usage limit"
std::string describe_kind(std::string_view kind);

// One session's stream, line by line: says when a turn ended because of a limit (the limit
// event, the synthetic error message and the result of the same turn merged into one).
class LimitWatch {
public:
	// a stream-json line (Claude Code's, or an engine's mapped onto it)
	std::optional<UsageLimit> line(const Json& line, int64_t now, const ZoneOffset& offset);
	// an error notice of an engine without stream-json (ACP): kept until its turn's result
	void notice(std::string_view text, int64_t now, const ZoneOffset& offset);
	// the process ended without a result: the limit seen in its last turn, if any
	std::optional<UsageLimit> exited();
	// a rejected limit event seen and not settled by a result yet
	const std::optional<UsageLimit>& pending() const { return event_; }
	void reset() {
		event_.reset();
		error_.reset();
	}

private:
	std::optional<UsageLimit> event_; // rate_limit_event "rejected": the exact reset
	std::optional<UsageLimit> error_; // the synthetic error message / an error notice
};

// When to resume: the reset plus a margin and some jitter (no thundering herd of sessions);
// a limit without a known reset waits a backoff that doubles with each attempt
struct ResumePolicy {
	int margin = 75;           // seconds after the reset
	int jitter = 30;           // up to that many more
	int unknown_first = 300;   // no reset known: 5 min, 10, 20... (overloaded: a minute, 2, 4...)
	int unknown_max = 3600;
	int overloaded_first = 60;
	int overloaded_max = 900;
};
int64_t resume_time(const UsageLimit& limit, int64_t now, int attempt, uint32_t seed, const ResumePolicy& policy = {});
// ODIN_LIMIT_RESUME_SECONDS (tests): resume that many seconds after the limit instead
std::optional<int> resume_override();

// What is sent when the work resumes: the user's text (default: kResumeMessage), then what was in
// progress (the background tasks the limit interrupted, the last request) so a restarted
// process knows it too
inline constexpr const char* kResumeMessage =
	"The usage limit has reset. Continue exactly where you stopped; check the state of any background work first.";
std::string resume_message(std::string_view base, const std::vector<std::string>& interrupted, std::string_view last_request);

// "20:40" today, "tomorrow 09:00", "Wed 09:00" within a week, "3 Dec 09:00" (local time)
std::string clock_label(int64_t when, int64_t now);
// "45s", "12m", "1h 12m", "2d 3h"
std::string until_label(int64_t seconds);

// --- calendar helpers (tests) ---------------------------------------------------------------
int64_t days_from_civil(int64_t y, unsigned m, unsigned d);
// a wall-clock time of `zone` -> Unix time
int64_t zone_time_to_unix(int y, int m, int d, int hour, int minute, std::string_view zone, const ZoneOffset& offset);

} // namespace ed::session
