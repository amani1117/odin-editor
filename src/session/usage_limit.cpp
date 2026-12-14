#include "session/usage_limit.hpp"
#include "core/brand.hpp"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <ctime>
#include <filesystem>
#include <format>
#include <mutex>

#if !defined(_WIN32)
#include <unistd.h>
#endif

namespace ed::session {

// ---------------------------------------------------------------------------
//  Calendar
// ---------------------------------------------------------------------------

// Howard Hinnant's algorithms (proleptic Gregorian, days since 1970-01-01)
int64_t days_from_civil(int64_t y, unsigned m, unsigned d) {
	y -= m <= 2;
	const int64_t era = (y >= 0 ? y : y - 399) / 400;
	const unsigned yoe = static_cast<unsigned>(y - era * 400);
	const unsigned doy = (153 * (m > 2 ? m - 3 : m + 9) + 2) / 5 + d - 1;
	const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
	return era * 146097 + static_cast<int64_t>(doe) - 719468;
}

namespace {

struct Civil {
	int64_t y;
	unsigned m, d;
};

Civil civil_from_days(int64_t z) {
	z += 719468;
	const int64_t era = (z >= 0 ? z : z - 146096) / 146097;
	const unsigned doe = static_cast<unsigned>(z - era * 146097);
	const unsigned yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
	const int64_t y = static_cast<int64_t>(yoe) + era * 400;
	const unsigned doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
	const unsigned mp = (5 * doy + 2) / 153;
	const unsigned d = doy - (153 * mp + 2) / 5 + 1;
	const unsigned m = mp < 10 ? mp + 3 : mp - 9;
	return { y + (m <= 2), m, d };
}

int64_t floor_div(int64_t a, int64_t b) { return a / b - ((a % b != 0) && ((a < 0) != (b < 0))); }

bool utc_zone(std::string_view zone) {
	std::string z(zone);
	for (char& c : z) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
	return z == "utc" || z == "gmt" || z == "z" || z == "etc/utc" || z == "etc/gmt" || z == "universal" || z == "zulu";
}

int offset_of(std::string_view zone, int64_t t, const ZoneOffset& offset) {
	if (!zone.empty() && utc_zone(zone)) return 0;
	if (offset) {
		if (auto o = offset(zone, t)) return *o;
		if (!zone.empty()) {
			if (auto o = offset({}, t)) return *o; // an unknown zone: the computer's own
		}
	}
	return 0;
}

std::optional<int> local_offset(int64_t t) {
	const std::time_t tt = static_cast<std::time_t>(t);
	std::tm tm{};
#if defined(_WIN32)
	if (localtime_s(&tm, &tt) != 0) return std::nullopt;
	return static_cast<int>(_mkgmtime(&tm) - tt);
#else
	if (!localtime_r(&tt, &tm)) return std::nullopt;
	return static_cast<int>(tm.tm_gmtoff);
#endif
}

#if !defined(_WIN32)
// the computer's zone by name: $TZ, else where /etc/localtime points ("…/zoneinfo/America/Sao_Paulo")
std::string local_zone_name() {
	if (const char* tz = std::getenv("TZ"); tz && *tz) return std::string(*tz == ':' ? tz + 1 : tz);
	char buffer[512];
	const ssize_t n = readlink("/etc/localtime", buffer, sizeof(buffer) - 1);
	if (n <= 0) return {};
	const std::string target(buffer, static_cast<size_t>(n));
	const size_t at = target.find("zoneinfo/");
	return at == std::string::npos ? std::string() : target.substr(at + 9);
}

// another zone: the C library asked with TZ set to it for a moment (rare: the CLI writes the
// computer's own zone)
std::optional<int> named_offset(const std::string& zone, int64_t t) {
	std::error_code ec;
	bool known = false;
	for (const char* root : { "/usr/share/zoneinfo/", "/var/db/timezone/zoneinfo/", "/usr/lib/zoneinfo/" }) {
		if (std::filesystem::is_regular_file(std::filesystem::path(root) / zone, ec)) known = true;
	}
	if (!known) return std::nullopt;
	static std::mutex mutex;
	std::lock_guard lock(mutex);
	const char* old = std::getenv("TZ");
	const std::string saved = old ? old : "";
	setenv("TZ", zone.c_str(), 1);
	tzset();
	const std::time_t tt = static_cast<std::time_t>(t);
	std::tm tm{};
	const bool ok = localtime_r(&tt, &tm) != nullptr;
	if (old) setenv("TZ", saved.c_str(), 1);
	else unsetenv("TZ");
	tzset();
	if (!ok) return std::nullopt;
	return static_cast<int>(tm.tm_gmtoff);
}
#endif

} // namespace

ZoneOffset system_zone_offset() {
	return [](std::string_view zone, int64_t t) -> std::optional<int> {
		if (zone.empty()) return local_offset(t);
		if (utc_zone(zone)) return 0;
#if defined(_WIN32)
		return std::nullopt; // Windows names its zones otherwise: the computer's own is used
#else
		static const std::string local = local_zone_name();
		if (zone == local) return local_offset(t);
		return named_offset(std::string(zone), t);
#endif
	};
}

int64_t zone_time_to_unix(int y, int m, int d, int hour, int minute, std::string_view zone, const ZoneOffset& offset) {
	const int64_t naive = days_from_civil(y, static_cast<unsigned>(m), static_cast<unsigned>(d)) * 86400 + hour * 3600 + minute * 60;
	const int first = offset_of(zone, naive, offset);
	int64_t t = naive - first;
	const int second = offset_of(zone, t, offset); // across a change of offset (DST)
	if (second != first) t = naive - second;
	return t;
}

// ---------------------------------------------------------------------------
//  Reading the reset time
// ---------------------------------------------------------------------------

namespace {

std::string lower(std::string_view s) {
	std::string out(s);
	for (char& c : out) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
	return out;
}

bool is_digit(char c) { return c >= '0' && c <= '9'; }
bool is_alpha(char c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'); }

// a parser over the lower-cased text (`orig` keeps the case: a zone's name)
struct Cursor {
	std::string_view s, orig;
	size_t i = 0;
	bool done() const { return i >= s.size(); }
	char peek(size_t k = 0) const { return i + k < s.size() ? s[i + k] : '\0'; }
	void spaces() {
		while (!done() && (s[i] == ' ' || s[i] == '\t' || s[i] == '\n')) ++i;
	}
	// a word (letters); does not move when there is none
	std::string_view word() const {
		size_t j = i;
		while (j < s.size() && (is_alpha(s[j]) || s[j] == '.')) ++j;
		return s.substr(i, j - i);
	}
	bool eat(std::string_view w) {
		if (s.substr(i, w.size()) != w) return false;
		// whole words only
		if (!w.empty() && is_alpha(w.back()) && i + w.size() < s.size() && is_alpha(s[i + w.size()])) return false;
		i += w.size();
		return true;
	}
	std::optional<int64_t> number() {
		if (!is_digit(peek())) return std::nullopt;
		int64_t n = 0;
		int digits = 0;
		while (is_digit(peek()) && digits < 15) {
			n = n * 10 + (s[i] - '0');
			++i;
			++digits;
		}
		return n;
	}
};

// "2h 15m", "45 minutes", "1 day 3 hours", "30s"; bare: a lone number is seconds (retry-after)
std::optional<int64_t> parse_duration(Cursor c, bool bare_seconds) {
	int64_t total = 0;
	int parts = 0;
	while (true) {
		c.spaces();
		if (parts > 0) {
			if (c.eat(",")) c.spaces();
			if (c.eat("and")) c.spaces();
		}
		const size_t at = c.i;
		const auto n = c.number();
		if (!n) break;
		// a decimal ("1.5 hours"): kept as a fraction
		double value = static_cast<double>(*n);
		if (c.peek() == '.' && is_digit(c.peek(1))) {
			++c.i;
			double scale = 0.1;
			while (is_digit(c.peek())) {
				value += (c.peek() - '0') * scale;
				scale /= 10.0;
				++c.i;
			}
		}
		c.spaces();
		std::string_view w = c.word();
		if (!w.empty() && w.back() == '.') w.remove_suffix(1); // "15m." at the end of a sentence
		int64_t unit = 0;
		if (w == "d" || w == "day" || w == "days") unit = 86400;
		else if (w == "h" || w == "hr" || w == "hrs" || w == "hour" || w == "hours") unit = 3600;
		else if (w == "m" || w == "min" || w == "mins" || w == "minute" || w == "minutes") unit = 60;
		else if (w == "s" || w == "sec" || w == "secs" || w == "second" || w == "seconds") unit = 1;
		else if (w == "ms" || w == "milliseconds") unit = -1;
		if (unit == 0) {
			if (bare_seconds && parts == 0 && (w.empty() || w == "." || c.done())) {
				total = static_cast<int64_t>(value);
				parts = 1;
			} else {
				c.i = at;
			}
			break;
		}
		c.i += w.size();
		total += unit < 0 ? static_cast<int64_t>(value / 1000.0) : static_cast<int64_t>(value * static_cast<double>(unit));
		++parts;
	}
	if (parts == 0) return std::nullopt;
	return total;
}

int month_of(std::string_view w) {
	static const char* const kMonths[] = { "jan", "feb", "mar", "apr", "may", "jun", "jul", "aug", "sep", "oct", "nov", "dec" };
	if (w.size() < 3) return 0;
	if (w.back() == '.') w.remove_suffix(1);
	for (int m = 0; m < 12; ++m) {
		if (w.substr(0, 3) != kMonths[m]) continue;
		// "mar", "march", "sept"
		static const char* const kFull[] = { "january", "february", "march", "april", "may", "june", "july", "august", "september",
			"october", "november", "december" };
		const std::string_view full = kFull[m];
		if (w.size() == 3 || full.starts_with(w) || w == "sept") return m + 1;
	}
	return 0;
}

bool weekday_word(std::string_view w) {
	if (w.back() == '.') w.remove_suffix(1);
	static const char* const kDays[] = { "mon", "tue", "tues", "wed", "thu", "thur", "thurs", "fri", "sat", "sun", "monday", "tuesday",
		"wednesday", "thursday", "friday", "saturday", "sunday" };
	return std::any_of(std::begin(kDays), std::end(kDays), [&](const char* d) { return w == d; });
}

// "8:40pm", "8pm", "8:40 p.m.", "20:40", "noon", "midnight" -> minutes after midnight
std::optional<int> parse_clock(Cursor& c) {
	c.spaces();
	if (c.eat("noon")) return 12 * 60;
	if (c.eat("midnight")) return 0;
	const size_t at = c.i;
	const auto h = c.number();
	if (!h || *h > 24) {
		c.i = at;
		return std::nullopt;
	}
	int minute = 0;
	bool colon = false;
	if ((c.peek() == ':' || c.peek() == '.' || c.peek() == 'h') && is_digit(c.peek(1)) && is_digit(c.peek(2))) {
		++c.i;
		minute = static_cast<int>(*c.number());
		colon = true;
		if (minute > 59) {
			c.i = at;
			return std::nullopt;
		}
		if (c.peek() == ':' && is_digit(c.peek(1))) { // seconds: dropped
			++c.i;
			c.number();
		}
	}
	const size_t before_meridian = c.i;
	c.spaces();
	int hour = static_cast<int>(*h);
	if (c.eat("am") || c.eat("a.m.") || c.eat("a.m") || c.eat("a")) {
		if (hour < 1 || hour > 12) {
			c.i = at;
			return std::nullopt;
		}
		if (hour == 12) hour = 0;
	} else if (c.eat("pm") || c.eat("p.m.") || c.eat("p.m") || c.eat("p")) {
		if (hour < 1 || hour > 12) {
			c.i = at;
			return std::nullopt;
		}
		if (hour != 12) hour += 12;
	} else {
		c.i = before_meridian;
		if (!colon) { // "resets 3" is no time
			c.i = at;
			return std::nullopt;
		}
		if (hour == 24) hour = 0;
	}
	return hour * 60 + minute;
}

// " (America/Sao_Paulo)", " UTC", " GMT" -> the zone's name ("" none)
std::string parse_zone(Cursor& c) {
	const size_t at = c.i;
	c.spaces();
	if (c.peek() == '(') {
		const size_t close = c.s.find(')', c.i);
		if (close != std::string_view::npos && close - c.i < 64) {
			std::string zone(c.orig.substr(c.i + 1, close - c.i - 1));
			while (!zone.empty() && zone.front() == ' ') zone.erase(0, 1);
			while (!zone.empty() && zone.back() == ' ') zone.pop_back();
			const bool name = !zone.empty() && std::all_of(zone.begin(), zone.end(), [](char ch) {
				return is_alpha(ch) || is_digit(ch) || ch == '/' || ch == '_' || ch == '-' || ch == '+';
			});
			if (name) {
				c.i = close + 1;
				return zone;
			}
		}
	}
	for (std::string_view z : { "utc", "gmt" }) {
		if (c.eat(z)) return std::string(z);
	}
	c.i = at;
	return {};
}

struct ZoneDate {
	int64_t y;
	int m, d;
};
ZoneDate today_in(std::string_view zone, int64_t now, const ZoneOffset& offset) {
	const int64_t local = now + offset_of(zone, now, offset);
	const Civil c = civil_from_days(floor_div(local, 86400));
	return { c.y, static_cast<int>(c.m), static_cast<int>(c.d) };
}

// after "resets" (and the like): a date and / or a clock time, a zone
std::optional<int64_t> parse_moment(Cursor c, int64_t now, const ZoneOffset& offset) {
	c.spaces();
	if (!c.eat("at")) c.eat("on");
	c.spaces();
	int day_shift = 0;
	if (c.eat("tomorrow")) {
		day_shift = 1;
		c.spaces();
		c.eat(",");
		c.spaces();
		c.eat("at");
	} else if (c.eat("today")) {
		c.spaces();
		c.eat(",");
		c.spaces();
		c.eat("at");
	}
	c.spaces();
	if (const std::string_view w = c.word(); !w.empty() && weekday_word(w)) {
		c.i += w.size();
		c.spaces();
		c.eat(",");
		c.spaces();
	}
	// a date: "Dec 3", "Dec 3, 2027", "3 Dec", "December 3rd"
	int month = 0, day = 0;
	int64_t year = 0;
	{
		const size_t at = c.i;
		if (const std::string_view w = c.word(); (month = month_of(w)) != 0) {
			c.i += w.size();
			c.spaces();
			if (const auto d = c.number(); d && *d >= 1 && *d <= 31) {
				day = static_cast<int>(*d);
				for (std::string_view suffix : { "st", "nd", "rd", "th" }) {
					if (c.eat(suffix)) break;
				}
			} else {
				month = 0;
				c.i = at;
			}
		} else if (const auto d = c.number(); d && *d >= 1 && *d <= 31) {
			c.spaces();
			if (const std::string_view w2 = c.word(); (month = month_of(w2)) != 0) {
				c.i += w2.size();
				day = static_cast<int>(*d);
			} else {
				month = 0;
				c.i = at;
			}
		} else {
			c.i = at;
		}
		if (month != 0) {
			const size_t after_day = c.i;
			c.spaces();
			c.eat(",");
			c.spaces();
			if (const auto y = c.number(); y && *y >= 2000 && *y < 2200) {
				year = *y;
			} else {
				c.i = after_day;
			}
			c.spaces();
			c.eat(",");
			c.spaces();
			c.eat("at");
		}
	}
	const auto minutes = parse_clock(c);
	if (!minutes && month == 0) return std::nullopt;
	const std::string zone = parse_zone(c);
	const int hour = minutes ? *minutes / 60 : 0, minute = minutes ? *minutes % 60 : 0;
	const ZoneDate today = today_in(zone, now, offset);
	if (month != 0) {
		int64_t y = year ? year : today.y;
		int64_t t = zone_time_to_unix(static_cast<int>(y), month, day, hour, minute, zone, offset);
		// "Dec 3" seen in December of last year's... : the next one
		if (!year && t < now - 86400) t = zone_time_to_unix(static_cast<int>(y + 1), month, day, hour, minute, zone, offset);
		return t;
	}
	const Civil base = civil_from_days(days_from_civil(today.y, static_cast<unsigned>(today.m), static_cast<unsigned>(today.d)) + day_shift);
	int64_t t = zone_time_to_unix(static_cast<int>(base.y), static_cast<int>(base.m), static_cast<int>(base.d), hour, minute, zone, offset);
	// a clock time already past today: tomorrow's (a reset is always ahead)
	if (day_shift == 0 && t < now - 120) {
		const Civil next = civil_from_days(days_from_civil(base.y, base.m, base.d) + 1);
		t = zone_time_to_unix(static_cast<int>(next.y), static_cast<int>(next.m), static_cast<int>(next.d), hour, minute, zone, offset);
	}
	return t;
}

// "2026-12-03T21:40:00Z", "2026-12-03T21:40:00.123+01:00", "2026-12-03 21:40 UTC"
std::optional<int64_t> parse_iso(std::string_view s) {
	for (size_t i = 0; i + 16 <= s.size(); ++i) {
		auto dig = [&](size_t k, int n) {
			for (int j = 0; j < n; ++j) {
				if (k + j >= s.size() || !is_digit(s[k + j])) return false;
			}
			return true;
		};
		if (!(dig(i, 4) && s[i + 4] == '-' && dig(i + 5, 2) && s[i + 7] == '-' && dig(i + 8, 2) && (s[i + 10] == 't' || s[i + 10] == ' ') &&
				dig(i + 11, 2) && s[i + 13] == ':' && dig(i + 14, 2)))
			continue;
		if (i > 0 && is_digit(s[i - 1])) continue;
		auto num = [&](size_t k, int n) { return std::atoi(std::string(s.substr(k, static_cast<size_t>(n))).c_str()); };
		const int y = num(i, 4), mo = num(i + 5, 2), d = num(i + 8, 2), h = num(i + 11, 2), mi = num(i + 14, 2);
		if (mo < 1 || mo > 12 || d < 1 || d > 31 || h > 23 || mi > 59) continue;
		size_t k = i + 16;
		int sec = 0;
		if (k + 2 < s.size() + 0 && s[k] == ':' && dig(k + 1, 2)) {
			sec = num(k + 1, 2);
			k += 3;
		}
		if (k < s.size() && s[k] == '.') {
			++k;
			while (k < s.size() && is_digit(s[k])) ++k;
		}
		int off = 0;
		if (k < s.size() && (s[k] == '+' || s[k] == '-') && dig(k + 1, 2)) {
			const int sign = s[k] == '-' ? -1 : 1;
			int oh = num(k + 1, 2), om = 0;
			if (k + 3 < s.size() && s[k + 3] == ':' && dig(k + 4, 2)) om = num(k + 4, 2);
			else if (dig(k + 3, 2)) om = num(k + 3, 2);
			off = sign * (oh * 3600 + om * 60);
		}
		return days_from_civil(y, static_cast<unsigned>(mo), static_cast<unsigned>(d)) * 86400 + h * 3600 + mi * 60 + sec - off;
	}
	return std::nullopt;
}

bool word_at(std::string_view s, size_t at, std::string_view w) {
	if (s.substr(at, w.size()) != w) return false;
	const bool left = at == 0 || !(is_alpha(s[at - 1]) || is_digit(s[at - 1]));
	const size_t end = at + w.size();
	const bool right = end >= s.size() || !(is_alpha(s[end]) || is_digit(s[end]));
	return left && right;
}

bool has_word(std::string_view s, std::string_view w) {
	for (size_t at = s.find(w); at != std::string_view::npos; at = s.find(w, at + 1)) {
		if (word_at(s, at, w)) return true;
	}
	return false;
}

} // namespace

std::optional<int64_t> parse_reset_time(std::string_view text, int64_t now, const ZoneOffset& offset) {
	const std::string s = lower(text);
	// "Claude AI usage limit reached|1764544800" (older Claude Code)
	if (const size_t bar = s.find('|'); bar != std::string::npos) {
		Cursor c{ s, text, bar + 1 };
		c.spaces();
		if (const auto n = c.number(); n && *n > 1000000000LL) return *n > 100000000000LL ? *n / 1000 : *n;
	}
	// relative: "in 2h 15m", "retry after 30 seconds", "retry-after: 30"
	struct Anchor {
		std::string_view text;
		bool relative, bare;
	};
	static const Anchor kAnchors[] = {
		{ "retry-after:", true, true }, { "retry-after", true, true }, { "retry after", true, true }, { "try again in", true, false },
		{ "try again after", true, false }, { "retry in", true, false }, { "resets in", true, false }, { "reset in", true, false },
		{ "available again in", true, false }, { "available in", true, false }, { "wait", true, false }, { "in", true, false },
		{ "resets", false, false }, { "reset at", false, false }, { "reset on", false, false }, { "resets at", false, false },
		{ "try again at", false, false }, { "try again on", false, false }, { "try again", false, false }, { "available again at", false, false },
		{ "available at", false, false }, { "until", false, false }, { "after", false, false },
	};
	// the first anchor in the text that is followed by a time wins
	struct Found {
		size_t at;
		int64_t value;
	};
	std::optional<Found> best;
	for (const Anchor& a : kAnchors) {
		for (size_t at = s.find(a.text); at != std::string::npos; at = s.find(a.text, at + 1)) {
			if (!word_at(s, at, a.text) && a.text.back() != ':') continue;
			if (best && at > best->at) break;
			Cursor c{ s, text, at + a.text.size() };
			std::optional<int64_t> value;
			if (a.relative) {
				c.spaces();
				if (!c.eat(":")) c.eat("=");
				if (const auto d = parse_duration(c, a.bare)) value = now + *d;
			} else {
				value = parse_moment(c, now, offset);
			}
			if (value && (!best || at < best->at)) best = Found{ at, *value };
			if (value) break;
		}
	}
	if (best) return best->value;
	if (const auto iso = parse_iso(s)) return iso;
	return std::nullopt;
}

bool is_limit_text(std::string_view text) {
	const std::string s = lower(text);
	// another kind of limit: the context, the answer's length, a tool's output
	for (std::string_view no : { "context", "prompt is too long", "max_tokens", "max tokens", "output token", "too long", "file size", "line limit" }) {
		if (s.find(no) != std::string::npos) return false;
	}
	for (std::string_view yes : { "usage limit", "rate limit", "rate_limit", "ratelimit", "rate-limit", "too many requests", "overloaded", "out of usage",
			 "out of extra usage", "spend limit", "quota", "resource_exhausted", "resource exhausted", "session limit", "weekly limit", "5-hour limit",
			 "usage credits", "limit reached", "credit balance is too low" }) {
		if (s.find(yes) != std::string::npos) return true;
	}
	if (s.find("hit your") != std::string::npos && s.find("limit") != std::string::npos) return true;
	if ((has_word(s, "429") || has_word(s, "529")) && (s.find("error") != std::string::npos || s.find("status") != std::string::npos || s.find("api") != std::string::npos))
		return true;
	return false;
}

namespace {

std::string kind_of_text(std::string_view text) {
	const std::string s = lower(text);
	if (s.find("overloaded") != std::string::npos || has_word(s, "529")) return "overloaded";
	if (s.find("5-hour") != std::string::npos || s.find("five hour") != std::string::npos || s.find("session limit") != std::string::npos) return "five_hour";
	if (s.find("opus limit") != std::string::npos) return "seven_day_opus";
	if (s.find("sonnet limit") != std::string::npos) return "seven_day_sonnet";
	if (s.find("weekly") != std::string::npos || s.find("7-day") != std::string::npos) return "seven_day";
	if (s.find("rate limit") != std::string::npos || s.find("rate_limit") != std::string::npos || has_word(s, "429") ||
		s.find("too many requests") != std::string::npos)
		return "rate_limit";
	return "usage";
}

} // namespace

std::optional<UsageLimit> limit_from_text(std::string_view text, int64_t now, const ZoneOffset& offset) {
	if (!is_limit_text(text)) return std::nullopt;
	UsageLimit l;
	l.text = std::string(text.substr(0, 600));
	l.kind = kind_of_text(text);
	if (const auto t = parse_reset_time(text, now, offset); t && *t > now - 86400 && *t < now + 40LL * 86400) l.resets_at = *t;
	return l;
}

std::string describe_kind(std::string_view kind) {
	if (kind == "five_hour") return "5-hour limit";
	if (kind == "seven_day") return "weekly limit";
	if (kind == "seven_day_opus") return "weekly Opus limit";
	if (kind == "seven_day_sonnet") return "weekly Sonnet limit";
	if (kind == "seven_day_overage_included" || kind == "overage") return "usage credit limit";
	if (kind == "rate_limit") return "rate limit";
	if (kind == "overloaded") return "API overloaded";
	return "usage limit";
}

// ---------------------------------------------------------------------------
//  The stream
// ---------------------------------------------------------------------------

namespace {

int64_t unix_of(const Json& v) {
	if (v.is_number()) {
		const double d = v.as_number();
		if (d <= 0) return 0;
		return static_cast<int64_t>(d > 1e11 ? d / 1000.0 : d); // milliseconds by mistake
	}
	if (v.is_string()) {
		if (const auto t = parse_iso(lower(v.as_string()))) return *t;
	}
	return 0;
}

std::string text_of(const Json& message) {
	const Json& content = message["content"];
	if (content.is_string()) return content.as_string();
	std::string out;
	for (const Json& block : content.items()) {
		if (block["type"].as_string() != "text") continue;
		if (!out.empty()) out += "\n";
		out += block["text"].as_string();
	}
	return out;
}

void merge(std::optional<UsageLimit>& into, const UsageLimit& from) {
	if (!into) {
		into = from;
		return;
	}
	if (from.exact || (!into->exact && into->resets_at == 0)) {
		if (from.resets_at) {
			into->resets_at = from.resets_at;
			into->exact = from.exact;
		}
	}
	if (into->text.empty()) into->text = from.text;
	if ((into->kind.empty() || into->kind == "usage" || into->kind == "rate_limit") && !from.kind.empty() && from.kind != "usage") into->kind = from.kind;
}

} // namespace

std::optional<UsageLimit> LimitWatch::line(const Json& line, int64_t now, const ZoneOffset& offset) {
	const std::string& type = line["type"].as_string();
	if (type == "rate_limit_event") {
		const Json& info = line["rate_limit_info"];
		const std::string& status = info["status"].as_string();
		if (status == "rejected") {
			UsageLimit l;
			l.kind = info["rateLimitType"].as_string();
			if (l.kind.empty()) l.kind = "usage";
			l.resets_at = unix_of(info["resetsAt"]);
			if (!l.resets_at) l.resets_at = unix_of(info["resets_at"]);
			// out of the window but on usage credits until they run out: those reset too
			if (!l.resets_at && info["overageStatus"].as_string() == "rejected") l.resets_at = unix_of(info["overageResetsAt"]);
			l.exact = l.resets_at != 0;
			// a later event without a reset does not lose the one known
			if (!(event_ && event_->exact && !l.exact)) event_ = l;
		} else if (status == "allowed") {
			event_.reset(); // allowed again (or another window took over)
		}
		return std::nullopt;
	}
	if (type == "assistant") {
		// the CLI's own error message (not the model's words): "error" set, model "<synthetic>"
		const std::string& error = line["error"].as_string();
		const Json& message = line["message"];
		if (line["parent_tool_use_id"].is_string() && !line["parent_tool_use_id"].as_string().empty()) return std::nullopt; // a subagent's
		const bool synthetic = !error.empty() || message["model"].as_string() == "<synthetic>" || line["isApiErrorMessage"].as_bool();
		if (!synthetic) return std::nullopt;
		const std::string text = text_of(message);
		if (error == "rate_limit" || is_limit_text(text)) {
			UsageLimit l;
			if (auto t = limit_from_text(text.empty() ? std::string("rate limit") : text, now, offset)) l = *t;
			else l.kind = "rate_limit";
			l.text = text;
			merge(error_, l);
		}
		return std::nullopt;
	}
	if (type == "result") {
		const bool error = line["is_error"].as_bool() || (line["subtype"].is_string() && line["subtype"].as_string() != "success");
		const std::string& said = line["result"].as_string();
		std::optional<UsageLimit> found;
		if (error_) merge(found, *error_);
		if (error) {
			if (auto t = limit_from_text(said, now, offset)) merge(found, *t);
			else if (line["api_error_status"].as_int() == 429 || line["api_error_status"].as_int() == 529) {
				UsageLimit l;
				l.kind = line["api_error_status"].as_int() == 529 ? "overloaded" : "rate_limit";
				l.text = said;
				merge(found, l);
			}
			// only the event said it: the turn failed while the limit was rejected
			if (!found && event_) found = event_;
		}
		if (found && event_) merge(found, *event_);
		if (found && found->text.empty()) found->text = said;
		reset();
		return found;
	}
	return std::nullopt;
}

void LimitWatch::notice(std::string_view text, int64_t now, const ZoneOffset& offset) {
	if (auto l = limit_from_text(text, now, offset)) merge(error_, *l);
}

std::optional<UsageLimit> LimitWatch::exited() {
	std::optional<UsageLimit> found = error_;
	if (event_) merge(found, *event_);
	reset();
	return found;
}

// ---------------------------------------------------------------------------
//  When to resume, what to say
// ---------------------------------------------------------------------------

int64_t resume_time(const UsageLimit& limit, int64_t now, int attempt, uint32_t seed, const ResumePolicy& p) {
	attempt = std::clamp(attempt, 0, 12);
	const bool overloaded = limit.kind == "overloaded";
	const int64_t first = overloaded ? p.overloaded_first : p.unknown_first, most = overloaded ? p.overloaded_max : p.unknown_max;
	const int64_t backoff = std::min<int64_t>(most, first << attempt);
	const int64_t jitter = p.jitter > 0 ? static_cast<int64_t>(seed % static_cast<uint32_t>(p.jitter + 1)) : 0;
	if (limit.resets_at > 0) {
		// the reset is known; a reset already past (still limited after it): a backoff from now
		const int64_t base = limit.resets_at > now ? limit.resets_at : now + (attempt > 0 ? backoff : 0);
		return base + p.margin + jitter;
	}
	return now + backoff + jitter;
}

std::optional<int> resume_override() {
	const char* v = brand::env("LIMIT_RESUME_SECONDS");
	if (!v || !*v) return std::nullopt;
	return std::max(0, std::atoi(v));
}

std::string resume_message(std::string_view base, const std::vector<std::string>& interrupted, std::string_view last_request) {
	std::string out(base.empty() ? std::string_view(kResumeMessage) : base);
	if (!interrupted.empty()) {
		out += "\n\nBackground work that was running when the limit was hit:";
		size_t n = 0;
		for (const std::string& t : interrupted) {
			if (++n > 12) {
				out += std::format("\n- and {} more", interrupted.size() - 12);
				break;
			}
			out += "\n- " + t;
		}
	}
	if (!last_request.empty()) {
		std::string req(last_request.substr(0, 400));
		for (char& c : req) {
			if (c == '\n' || c == '\r') c = ' ';
		}
		if (last_request.size() > 400) req += "\xE2\x80\xA6";
		out += "\n\nThe last request was: \"" + req + "\"";
	}
	return out;
}

std::string clock_label(int64_t when, int64_t now) {
	const auto off_when = local_offset(when).value_or(0), off_now = local_offset(now).value_or(0);
	const int64_t lw = when + off_when, ln = now + off_now;
	const int64_t dw = floor_div(lw, 86400), dn = floor_div(ln, 86400);
	const int64_t sec = lw - dw * 86400;
	const std::string hm = std::format("{:02}:{:02}", sec / 3600, (sec % 3600) / 60);
	if (dw == dn) return hm;
	if (dw == dn + 1) return "tomorrow " + hm;
	static const char* const kDays[] = { "Thu", "Fri", "Sat", "Sun", "Mon", "Tue", "Wed" }; // 1970-01-01 was a Thursday
	if (dw > dn && dw - dn < 7) return std::format("{} {}", kDays[((dw % 7) + 7) % 7], hm);
	static const char* const kMonths[] = { "Jan", "Feb", "Mar", "Apr", "May", "Jun", "Jul", "Aug", "Sep", "Oct", "Nov", "Dec" };
	const Civil c = civil_from_days(dw);
	return std::format("{} {} {}", c.d, kMonths[c.m - 1], hm);
}

std::string until_label(int64_t s) {
	if (s < 0) s = 0;
	if (s < 60) return std::format("{}s", s);
	if (s < 3600) return std::format("{}m", (s + 30) / 60 >= 60 ? 59 : (s + 30) / 60);
	if (s < 86400) {
		const int64_t m = (s % 3600) / 60;
		return m ? std::format("{}h {}m", s / 3600, m) : std::format("{}h", s / 3600);
	}
	const int64_t h = (s % 86400) / 3600;
	return h ? std::format("{}d {}h", s / 86400, h) : std::format("{}d", s / 86400);
}

} // namespace ed::session
