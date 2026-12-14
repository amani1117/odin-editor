// session/usage_limit: a usage limit read from what Claude Code (or another engine) says, when to
// resume, what to send; and a fake `claude` that hits the limit, driven the way a session tab
// drives it (the process alive: a message on stdin; the process gone: --resume, then the message).
#include "session/usage_limit.hpp"
#include "core/json.hpp"
#include "core/process.hpp"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <format>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <sstream>
#include <thread>

namespace {

int g_failures = 0;
int g_checks = 0;

#define CHECK(condition)                                                    \
	do {                                                                    \
		++g_checks;                                                         \
		if (!(condition)) {                                                 \
			++g_failures;                                                   \
			std::printf("FAILED %s:%d: %s\n", __FILE__, __LINE__, #condition); \
		}                                                                   \
	} while (0)

#define CHECK_EQ(a, b)                                                                                                     \
	do {                                                                                                                   \
		++g_checks;                                                                                                        \
		const auto va = (a);                                                                                               \
		const auto vb = (b);                                                                                               \
		if (!(va == vb)) {                                                                                                 \
			++g_failures;                                                                                                  \
			std::printf("FAILED %s:%d: %s == %s (%lld vs %lld)\n", __FILE__, __LINE__, #a, #b, static_cast<long long>(va), \
				static_cast<long long>(vb));                                                                               \
		}                                                                                                                  \
	} while (0)

using namespace ed;
using namespace ed::session;

// the computer in São Paulo (UTC-3, no DST); a few zones known by name
ZoneOffset fake_zones() {
	return [](std::string_view zone, int64_t) -> std::optional<int> {
		if (zone.empty() || zone == "America/Sao_Paulo") return -3 * 3600;
		if (zone == "Europe/Paris") return 3600;
		if (zone == "America/Los_Angeles") return -8 * 3600;
		if (zone == "Asia/Kolkata") return 5 * 3600 + 1800;
		return std::nullopt;
	};
}

int64_t utc(int y, int m, int d, int h, int mi, int s = 0) { return days_from_civil(y, static_cast<unsigned>(m), static_cast<unsigned>(d)) * 86400 + h * 3600 + mi * 60 + s; }

// 2026-11-30 18:32 in São Paulo
const int64_t kNow = utc(2026, 11, 30, 21, 32);

int64_t reset(std::string_view text) { return parse_reset_time(text, kNow, fake_zones()).value_or(-1); }

void test_parse_reset_time() {
	const auto z = fake_zones();
	// the CLI's own words: a clock time within a day, in the computer's zone
	CHECK_EQ(reset("You've hit your 5-hour limit \xC2\xB7 resets 8:40pm (America/Sao_Paulo)"), utc(2026, 11, 30, 23, 40));
	CHECK_EQ(reset("You've hit your limit \xC2\xB7 resets 8:40pm (America/Sao_Paulo)"), utc(2026, 11, 30, 23, 40));
	CHECK_EQ(reset("You've hit your session limit \xC2\xB7 resets 9pm (America/Sao_Paulo)"), utc(2026, 12, 1, 0, 0));
	// a time already past today: tomorrow's
	CHECK_EQ(reset("You've hit your 5-hour limit \xC2\xB7 resets 9am (America/Sao_Paulo)"), utc(2026, 12, 1, 12, 0));
	CHECK_EQ(reset("resets 12am"), utc(2026, 12, 1, 3, 0));  // midnight
	CHECK_EQ(reset("resets 12pm"), utc(2026, 12, 1, 15, 0)); // noon (past today)
	CHECK_EQ(reset("resets 12:15am (America/Sao_Paulo)"), utc(2026, 12, 1, 3, 15));
	// a date: further than a day
	CHECK_EQ(reset("You've hit your weekly limit \xC2\xB7 resets Dec 3, 9am (America/Sao_Paulo)"), utc(2026, 12, 3, 12, 0));
	CHECK_EQ(reset("You've hit your Opus limit \xC2\xB7 resets Dec 3, 9:30am"), utc(2026, 12, 3, 12, 30));
	CHECK_EQ(reset("resets Jan 2, 2027, 10am (UTC)"), utc(2027, 1, 2, 10, 0));
	CHECK_EQ(reset("resets Jan 2, 10am (UTC)"), utc(2027, 1, 2, 10, 0)); // January already past: next year's
	CHECK_EQ(reset("resets Dec 31, 11pm"), utc(2027, 1, 1, 2, 0));
	CHECK_EQ(reset("resets 3 Dec 09:00"), utc(2026, 12, 3, 12, 0));
	CHECK_EQ(reset("resets December 3rd at 9 AM"), utc(2026, 12, 3, 12, 0));
	// 24-hour clocks, spaces, dots
	CHECK_EQ(reset("resets 20:40"), utc(2026, 11, 30, 23, 40));
	CHECK_EQ(reset("Usage limit reached. Resets at 8:40 PM."), utc(2026, 11, 30, 23, 40));
	CHECK_EQ(reset("limit reached, resets at 8:40 p.m. (America/Sao_Paulo)"), utc(2026, 11, 30, 23, 40));
	CHECK_EQ(reset("resets 21h05"), utc(2026, 12, 1, 0, 5));
	CHECK_EQ(reset("resets tomorrow at 9am"), utc(2026, 12, 1, 12, 0));
	// other zones
	CHECK_EQ(reset("You've hit your limit \xC2\xB7 resets 4pm (America/Los_Angeles)"), utc(2026, 12, 1, 0, 0));
	CHECK_EQ(reset("resets 8:40 PM (Europe/Paris)"), utc(2026, 12, 1, 19, 40)); // 19:40 UTC today is past
	CHECK_EQ(reset("resets 6:30am (Asia/Kolkata)"), utc(2026, 12, 1, 1, 0));
	CHECK_EQ(reset("resets 11pm UTC"), utc(2026, 11, 30, 23, 0));
	CHECK_EQ(reset("resets 8:40pm (Mars/Olympus_Mons)"), utc(2026, 11, 30, 23, 40)); // unknown zone: the computer's
	// relative
	CHECK_EQ(reset("Rate limit exceeded. Try again in 2h 15m."), kNow + 2 * 3600 + 15 * 60);
	CHECK_EQ(reset("rate limited: retry after 30 seconds"), kNow + 30);
	CHECK_EQ(reset("429 Too Many Requests, Retry-After: 120"), kNow + 120);
	CHECK_EQ(reset("Your limit resets in 45 minutes"), kNow + 45 * 60);
	CHECK_EQ(reset("quota exhausted, available again in 1 day 3 hours"), kNow + 27 * 3600);
	CHECK_EQ(reset("try again in 1.5 hours"), kNow + 5400);
	CHECK_EQ(reset("wait 90s"), kNow + 90);
	// the older CLI's "|<epoch>", an ISO time
	CHECK_EQ(reset("Claude AI usage limit reached|1764544800"), int64_t{ 1764544800 });
	CHECK_EQ(reset("Claude AI usage limit reached|1764544800000"), int64_t{ 1764544800 });
	CHECK_EQ(reset("limited until 2026-12-01T02:00:00Z"), utc(2026, 12, 1, 2, 0));
	CHECK_EQ(reset("resets_at=2026-12-01T02:00:00.000+01:00"), utc(2026, 12, 1, 1, 0));
	// no time in it
	CHECK(!parse_reset_time("You've hit your limit", kNow, z));
	CHECK(!parse_reset_time("API Error: 429 rate_limit_error", kNow, z));
	CHECK(!parse_reset_time("resets 3", kNow, z));
	CHECK(!parse_reset_time("", kNow, z));
	// DST: a zone's offset changing between the guess and the answer
	const ZoneOffset dst = [](std::string_view, int64_t t) -> std::optional<int> { return t >= utc(2027, 3, 14, 10, 0) ? -7 * 3600 : -8 * 3600; };
	CHECK_EQ(zone_time_to_unix(2027, 3, 14, 12, 0, "America/Los_Angeles", dst), utc(2027, 3, 14, 19, 0));
	CHECK_EQ(zone_time_to_unix(2027, 3, 13, 12, 0, "America/Los_Angeles", dst), utc(2027, 3, 13, 20, 0));
}

void test_is_limit_text() {
	CHECK(is_limit_text("You've hit your 5-hour limit \xC2\xB7 resets 8:40pm (America/Sao_Paulo)"));
	CHECK(is_limit_text("You've hit your weekly limit \xC2\xB7 resets Dec 3, 9am"));
	CHECK(is_limit_text("You're out of extra usage \xC2\xB7 resets 5pm"));
	CHECK(is_limit_text("Claude AI usage limit reached|1764544800"));
	CHECK(is_limit_text("API Error: 429 {\"type\":\"error\",\"error\":{\"type\":\"rate_limit_error\",\"message\":\"Number of request tokens has exceeded your per-minute rate limit\"}}"));
	CHECK(is_limit_text("API Error: 529 {\"type\":\"error\",\"error\":{\"type\":\"overloaded_error\",\"message\":\"Overloaded\"}}"));
	CHECK(is_limit_text("Repeated 529 Overloaded errors"));
	CHECK(is_limit_text("The agent failed: Rate limit exceeded"));
	CHECK(is_limit_text("RESOURCE_EXHAUSTED: quota exceeded for model"));
	CHECK(is_limit_text("You've hit your monthly spend limit"));
	CHECK(!is_limit_text("Context limit reached \xC2\xB7 /compact or /clear to continue"));
	CHECK(!is_limit_text("Prompt is too long"));
	CHECK(!is_limit_text("Error: file not found"));
	CHECK(!is_limit_text("test failed at line 429"));
	CHECK(!is_limit_text("Done."));
	CHECK(!is_limit_text(""));
	const auto l = limit_from_text("You've hit your weekly limit \xC2\xB7 resets Dec 3, 9am (America/Sao_Paulo)", kNow, fake_zones());
	CHECK(l.has_value());
	CHECK(l && l->kind == "seven_day");
	CHECK(l && l->resets_at == utc(2026, 12, 3, 12, 0));
	CHECK(l && !l->exact);
	const auto o = limit_from_text("API Error: 529 overloaded_error", kNow, fake_zones());
	CHECK(o && o->kind == "overloaded" && o->resets_at == 0);
	CHECK(describe_kind("five_hour") == "5-hour limit");
	CHECK(describe_kind("seven_day") == "weekly limit");
	CHECK(describe_kind("whatever") == "usage limit");
}

Json parse(const char* text) { return Json::parse(text).value_or(Json()); }

void test_watch() {
	const auto z = fake_zones();
	{
		// Claude Code 2.1: the event (exact reset), the synthetic message, the result
		LimitWatch w;
		CHECK(!w.line(parse(R"j({"type":"system","subtype":"init","session_id":"s1"})j"), kNow, z));
		CHECK(!w.line(parse(R"j({"type":"rate_limit_event","rate_limit_info":{"status":"rejected","resetsAt":1796168400,"rateLimitType":"five_hour"}})j"), kNow, z));
		CHECK(w.pending().has_value());
		CHECK(!w.line(parse(R"j({"type":"assistant","error":"rate_limit","parent_tool_use_id":null,"message":{"model":"<synthetic>","content":[{"type":"text","text":"You've hit your 5-hour limit · resets 8:40pm (America/Sao_Paulo)"}]}})j"), kNow, z));
		const auto l = w.line(parse(R"j({"type":"result","subtype":"success","is_error":true,"result":"You've hit your 5-hour limit · resets 8:40pm (America/Sao_Paulo)"})j"), kNow, z);
		CHECK(l.has_value());
		CHECK(l && l->resets_at == 1796168400 && l->exact);
		CHECK(l && l->kind == "five_hour");
		CHECK(l && l->text.find("5-hour limit") != std::string::npos);
		CHECK(!w.pending());
	}
	{
		// the text alone (an older CLI): the reset read from it
		LimitWatch w;
		const auto l = w.line(parse(R"j({"type":"result","subtype":"error_during_execution","is_error":true,"result":"Claude AI usage limit reached|1796168400"})j"), kNow, z);
		CHECK(l && l->resets_at == 1796168400 && !l->exact);
	}
	{
		// the model talking about limits is no limit
		LimitWatch w;
		CHECK(!w.line(parse(R"j({"type":"assistant","message":{"model":"claude-opus","content":[{"type":"text","text":"When you hit your usage limit, it resets 8pm."}]}})j"), kNow, z));
		CHECK(!w.line(parse(R"j({"type":"result","subtype":"success","is_error":false,"result":"When you hit your usage limit, it resets 8pm."})j"), kNow, z));
	}
	{
		// rejected, then allowed again (a fallback took over): the turn went on
		LimitWatch w;
		w.line(parse(R"j({"type":"rate_limit_event","rate_limit_info":{"status":"rejected","resetsAt":1796168400}})j"), kNow, z);
		w.line(parse(R"j({"type":"rate_limit_event","rate_limit_info":{"status":"allowed"}})j"), kNow, z);
		CHECK(!w.line(parse(R"j({"type":"result","subtype":"success","is_error":false,"result":"ok"})j"), kNow, z));
	}
	{
		// a warning is no limit; a rejected event and a successful turn neither
		LimitWatch w;
		w.line(parse(R"j({"type":"rate_limit_event","rate_limit_info":{"status":"allowed_warning","resetsAt":1796168400,"utilization":0.9}})j"), kNow, z);
		CHECK(!w.pending());
		w.line(parse(R"j({"type":"rate_limit_event","rate_limit_info":{"status":"rejected","resetsAt":1796168400}})j"), kNow, z);
		CHECK(!w.line(parse(R"j({"type":"result","subtype":"success","is_error":false,"result":"done"})j"), kNow, z));
	}
	{
		// a failed turn while the limit was rejected: that limit (with the event's reset)
		LimitWatch w;
		w.line(parse(R"j({"type":"rate_limit_event","rate_limit_info":{"status":"rejected","resetsAt":1796168400,"rateLimitType":"seven_day"}})j"), kNow, z);
		const auto l = w.line(parse(R"j({"type":"result","subtype":"error_during_execution","is_error":true,"result":""})j"), kNow, z);
		CHECK(l && l->kind == "seven_day" && l->resets_at == 1796168400);
	}
	{
		// the process ended after the limit, before any result
		LimitWatch w;
		w.line(parse(R"j({"type":"assistant","error":"rate_limit","message":{"model":"<synthetic>","content":[{"type":"text","text":"You've hit your limit · resets 9pm"}]}})j"), kNow, z);
		const auto l = w.exited();
		CHECK(l && l->resets_at == utc(2026, 12, 1, 0, 0));
		CHECK(!w.exited());
	}
	{
		// a subagent's own error does not end the session's turn
		LimitWatch w;
		w.line(parse(R"j({"type":"assistant","error":"rate_limit","parent_tool_use_id":"toolu_1","message":{"model":"<synthetic>","content":[{"type":"text","text":"You've hit your limit"}]}})j"), kNow, z);
		CHECK(!w.line(parse(R"j({"type":"result","subtype":"success","is_error":false,"result":"done"})j"), kNow, z));
	}
	{
		// other errors are not limits; Claude Code's own retries are not either
		LimitWatch w;
		CHECK(!w.line(parse(R"j({"type":"system","subtype":"api_retry","attempt":1,"max_retries":10,"retry_delay_ms":500,"error_status":429,"error":"rate_limit"})j"), kNow, z));
		CHECK(!w.line(parse(R"j({"type":"result","subtype":"success","is_error":true,"result":"Prompt is too long"})j"), kNow, z));
		CHECK(!w.line(parse(R"j({"type":"result","subtype":"success","is_error":true,"result":"API Error: 500 internal"})j"), kNow, z));
		CHECK(w.line(parse(R"j({"type":"result","subtype":"success","is_error":true,"result":"API Error","api_error_status":429})j"), kNow, z).has_value());
	}
	{
		// an engine with only words (ACP): its error notice, then its failed result
		LimitWatch w;
		w.notice("The agent failed: rate limit exceeded, try again in 10 minutes", kNow, z);
		const auto l = w.line(parse(R"j({"type":"result","subtype":"error_during_execution","is_error":true})j"), kNow, z);
		CHECK(l && l->resets_at == kNow + 600 && l->kind == "rate_limit");
	}
}

void test_resume_time() {
	UsageLimit known;
	known.resets_at = kNow + 3600;
	ResumePolicy p;
	for (uint32_t seed : { 0u, 7u, 30u, 31u, 12345u }) {
		const int64_t t = resume_time(known, kNow, 0, seed, p);
		CHECK(t >= known.resets_at + p.margin && t <= known.resets_at + p.margin + p.jitter);
	}
	// no jitter: exact
	ResumePolicy flat;
	flat.jitter = 0;
	CHECK_EQ(resume_time(known, kNow, 0, 99, flat), known.resets_at + 75);
	// unknown reset: a backoff doubling up to an hour
	UsageLimit unknown;
	unknown.kind = "rate_limit";
	CHECK_EQ(resume_time(unknown, kNow, 0, 0, flat), kNow + 300);
	CHECK_EQ(resume_time(unknown, kNow, 1, 0, flat), kNow + 600);
	CHECK_EQ(resume_time(unknown, kNow, 5, 0, flat), kNow + 3600);
	CHECK_EQ(resume_time(unknown, kNow, 50, 0, flat), kNow + 3600);
	UsageLimit busy;
	busy.kind = "overloaded";
	CHECK_EQ(resume_time(busy, kNow, 0, 0, flat), kNow + 60);
	CHECK_EQ(resume_time(busy, kNow, 10, 0, flat), kNow + 900);
	// the reset already past and still limited (a second hit): a backoff after now
	UsageLimit past;
	past.resets_at = kNow - 10;
	CHECK_EQ(resume_time(past, kNow, 0, 0, flat), kNow + 75);
	CHECK_EQ(resume_time(past, kNow, 1, 0, flat), kNow + 600 + 75);
}

void test_labels_and_message() {
	CHECK(until_label(0) == "0s");
	CHECK(until_label(45) == "45s");
	CHECK(until_label(12 * 60) == "12m");
	CHECK(until_label(3600 + 12 * 60) == "1h 12m");
	CHECK(until_label(2 * 3600) == "2h");
	CHECK(until_label(2 * 86400 + 3 * 3600 + 5) == "2d 3h");
	CHECK(until_label(-5) == "0s");
	const int64_t now = utc(2026, 11, 30, 15, 0);
	CHECK(clock_label(now + 60, now).size() == 5); // "HH:MM" (same local day for any zone at 15:00 UTC? not at the edges: checked below)
	CHECK(clock_label(now + 86400, now).starts_with("tomorrow ") || clock_label(now + 86400, now).size() == 5);
	CHECK(clock_label(now + 20 * 86400, now).find("Dec") != std::string::npos);
	CHECK(clock_label(now + 3 * 86400, now).size() == 9); // "Thu 12:00"
	CHECK(std::string(kResumeMessage).find("usage limit has reset") != std::string::npos);
	CHECK(resume_message({}, {}, {}) == kResumeMessage);
	const std::string m = resume_message("Go on.", { "Agent: review the parser", "Bash: cmake --build build" }, "fix the\nbuild");
	CHECK(m.starts_with("Go on."));
	CHECK(m.find("- Agent: review the parser") != std::string::npos);
	CHECK(m.find("- Bash: cmake --build build") != std::string::npos);
	CHECK(m.find("\"fix the build\"") != std::string::npos);
}

// ---- the fake `claude` ------------------------------------------------------------------------

struct Fake {
	std::unique_ptr<Process> process;
	std::mutex mutex;
	std::vector<std::string> lines;
	std::string partial;
	std::atomic<bool> exited{ false };

	bool start(const std::vector<std::string>& argv, const std::vector<std::string>& env) {
		exited = false;
		process = Process::spawn(argv, std::filesystem::temp_directory_path(),
			[this](std::string_view chunk) {
				std::lock_guard lock(mutex);
				partial.append(chunk);
				size_t nl;
				while ((nl = partial.find('\n')) != std::string::npos) {
					lines.push_back(partial.substr(0, nl));
					partial.erase(0, nl + 1);
				}
			},
			[this](int) { exited = true; }, env);
		return process != nullptr;
	}
	// the next line, waiting up to `seconds`
	std::optional<std::string> next(double seconds, size_t& cursor) {
		const auto until = std::chrono::steady_clock::now() + std::chrono::duration<double>(seconds);
		while (std::chrono::steady_clock::now() < until) {
			{
				std::lock_guard lock(mutex);
				if (cursor < lines.size()) return lines[cursor++];
			}
			std::this_thread::sleep_for(std::chrono::milliseconds(10));
		}
		return std::nullopt;
	}
};

std::string user_line(const std::string& text) {
	return Json::object({ { "type", "user" }, { "message", Json::object({ { "role", "user" }, { "content", text } }) } }).dump() + "\n";
}

// reads lines up to a result: the limit it ended with, if any (nullopt result: none came)
std::optional<std::optional<UsageLimit>> run_turn(Fake& f, size_t& cursor, LimitWatch& w, std::string* said = nullptr) {
	while (auto line = f.next(15.0, cursor)) {
		const auto j = Json::parse(*line);
		if (!j) continue;
		const auto l = w.line(*j, std::time(nullptr), system_zone_offset());
		if ((*j)["type"].as_string() == "result") {
			if (said) *said = (*j)["result"].as_string();
			return l;
		}
	}
	return std::nullopt;
}

std::string read_file(const std::filesystem::path& p) {
	std::ifstream in(p);
	std::stringstream s;
	s << in.rdbuf();
	return s.str();
}

void test_fake_claude() {
	std::string python = Process::which("python3");
	if (python.empty()) python = Process::which("python");
	// a stub that only opens a store (Windows) is no python
	if (!python.empty() && Process::run({ python, "-c", "print(42)" }, std::filesystem::temp_directory_path()).out.find("42") == std::string::npos) python.clear();
	if (python.empty()) {
		std::printf("(no python: the fake claude is not run)\n");
		return;
	}
	const std::filesystem::path script = std::filesystem::path(FAKES_DIR) / "fake_claude_limit.py";
	const std::filesystem::path dir = std::filesystem::temp_directory_path() / std::format("usage_limit_test_{}", std::rand());
	std::filesystem::create_directories(dir);
	const auto log = dir / "log.jsonl", state = dir / "state";
	auto argv = [&](const std::string& resume) {
		std::vector<std::string> a = { python, script.string(), "-p", "--input-format", "stream-json", "--output-format", "stream-json" };
		if (!resume.empty()) {
			a.push_back("--resume");
			a.push_back(resume);
		}
		return a;
	};
	const std::string message = resume_message({}, {}, "build the parser");
	{
		// the process stays: the limit, a wait until the (short) reset, the message on stdin, success
		std::vector<std::string> env = { "FAKE_CLAUDE_LOG=" + log.string(), "FAKE_CLAUDE_STATE=" + state.string(), "FAKE_LIMIT_RESET_IN=2" };
		Fake f;
		CHECK(f.start(argv({}), env));
		size_t cursor = 0;
		LimitWatch w;
		f.process->write(user_line("build the parser"));
		const auto first = run_turn(f, cursor, w);
		CHECK(first.has_value() && first->has_value());
		if (!first || !*first) return;
		const UsageLimit l = **first;
		const int64_t now = std::time(nullptr);
		CHECK(l.exact);
		CHECK(l.kind == "five_hour");
		CHECK(l.resets_at >= now && l.resets_at <= now + 3);
		// the policy without its margin (tests): the reset itself
		ResumePolicy quick;
		quick.margin = 0;
		quick.jitter = 0;
		const int64_t at = resume_time(l, now, 0, 1, quick);
		CHECK(at == l.resets_at);
		while (std::time(nullptr) < at) std::this_thread::sleep_for(std::chrono::milliseconds(50));
		CHECK(f.process->running());
		f.process->write(user_line(message));
		std::string said;
		const auto second = run_turn(f, cursor, w, &said);
		CHECK(second.has_value() && !second->has_value());
		CHECK(said.starts_with("Resumed"));
		f.process->terminate();
		const std::string text = read_file(log);
		CHECK(text.find("\"user\": \"build the parser\"") != std::string::npos);
		CHECK(text.find("The usage limit has reset") != std::string::npos);
	}
	std::filesystem::remove(log);
	std::filesystem::remove(state);
	{
		// the process exits after the limit: restarted with --resume <session>, then the message;
		// a second limit (FAKE_LIMIT_TIMES=2) is seen again (rescheduled), the third turn works
		std::vector<std::string> env = { "FAKE_CLAUDE_LOG=" + log.string(), "FAKE_CLAUDE_STATE=" + state.string(), "FAKE_LIMIT_RESET_IN=1",
			"FAKE_LIMIT_EXIT=1", "FAKE_LIMIT_TIMES=2" };
		Fake f;
		CHECK(f.start(argv({}), env));
		size_t cursor = 0;
		LimitWatch w;
		std::string session;
		f.process->write(user_line("build the parser"));
		// the init line says the session id
		const auto first = run_turn(f, cursor, w);
		CHECK(first && first->has_value());
		for (size_t i = 0; i < f.lines.size(); ++i) {
			if (const auto j = Json::parse(f.lines[i]); j && (*j)["subtype"].as_string() == "init") session = (*j)["session_id"].as_string();
		}
		CHECK(session == "fake-limit-session");
		for (int i = 0; i < 100 && !f.exited; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(20));
		CHECK(f.exited);
		int attempts = 0;
		std::optional<UsageLimit> again;
		do {
			Fake g;
			CHECK(g.start(argv(session), env));
			size_t c2 = 0;
			LimitWatch w2;
			g.process->write(user_line(message));
			const auto r = run_turn(g, c2, w2);
			CHECK(r.has_value());
			again = r ? *r : std::nullopt;
			++attempts;
			if (g.process->running()) g.process->terminate();
		} while (again && attempts < 4);
		CHECK(attempts == 2); // limited once more, then it went on
		const std::string text = read_file(log);
		CHECK(text.find("\"--resume\", \"fake-limit-session\"") != std::string::npos);
	}
	std::error_code ec;
	std::filesystem::remove_all(dir, ec);
}

} // namespace

int main() {
	test_parse_reset_time();
	test_is_limit_text();
	test_watch();
	test_resume_time();
	test_labels_and_message();
	test_fake_claude();
	std::printf("%d checks, %d failures\n", g_checks, g_failures);
	return g_failures == 0 ? 0 : 1;
}
