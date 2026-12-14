#include "engine/engine_usage.hpp"


#include <algorithm>
#include <cmath>
#include <ctime>
#include <format>

namespace ed::engine {

namespace {

// a fraction (0..1) or already a percentage
double as_percent(double v) { return v <= 1.0 ? v * 100.0 : v; }

} // namespace

std::string usage_label(const Usage& u) {
	if (u.percent < 0) return {};
	return std::format("{}%", static_cast<int>(std::lround(std::clamp(u.percent, 0.0, 100.0))));
}

std::string usage_detail(const Usage& u) {
	if (u.percent < 0) return {};
	std::string out = usage_label(u) + " of the " + (u.window == "5h" ? std::string("5-hour") : u.window == "7d" ? std::string("weekly") : std::string("plan's")) + " limit used";
	if (u.resets_at > 0) {
		const std::time_t t = static_cast<std::time_t>(u.resets_at);
		std::tm tm{};
#ifdef _WIN32
		localtime_s(&tm, &t);
#else
		localtime_r(&t, &tm);
#endif
		out += std::format(" \xC2\xB7 resets {:02}:{:02}", tm.tm_hour, tm.tm_min);
		if (u.resets_at - static_cast<int64_t>(std::time(nullptr)) > 24 * 3600) out += std::format(" on {:02}/{:02}", tm.tm_mday, tm.tm_mon + 1);
	}
	return out;
}

std::optional<Usage> claude_usage_of(const Json& line, double now) {
	if (line["type"].as_string() != "rate_limit_event") return std::nullopt;
	const Json& info = line["rate_limit_info"];
	if (!info.is_object()) return std::nullopt;
	Usage best;
	auto consider = [&](double percent, const std::string& window, int64_t resets) {
		if (percent < 0 || percent <= best.percent) return;
		best.percent = percent;
		best.window = window;
		best.resets_at = resets;
	};
	auto window_name = [](const std::string& type) {
		return type == "five_hour" ? std::string("5h") : type.starts_with("seven_day") ? std::string("7d") : std::string();
	};
	// the windows, when the CLI passes them on
	const Json& windows = info["unifiedWindows"];
	if (windows.is_object()) {
		for (const char* key : { "five_hour", "seven_day" }) {
			const Json& w = windows[key];
			if (w.is_object() && w["utilization"].is_number())
				consider(as_percent(w["utilization"].as_number()), window_name(key), static_cast<int64_t>(w["resetsAt"].as_number()));
		}
	}
	const std::string window = window_name(info["rateLimitType"].as_string());
	const int64_t resets = static_cast<int64_t>(info["resetsAt"].as_number());
	if (info["utilization"].is_number()) consider(as_percent(info["utilization"].as_number()), window, resets);
	if (info["surpassedThreshold"].is_number()) consider(as_percent(info["surpassedThreshold"].as_number()), window, resets);
	const std::string& status = info["status"].as_string();
	if (status == "rejected") consider(100.0, window, resets);
	if (best.percent < 0) {
		// "allowed" with no number: below every warning threshold; nothing to show
		if (status != "allowed") return std::nullopt;
		best.percent = -1;
	}
	best.seen = now;
	return best;
}

std::optional<Usage> codex_usage_of(std::string_view text, double now) {
	// the last line that has rate_limits ("event_msg" token_count)
	size_t end = text.size();
	while (end > 0) {
		const size_t start = text.rfind('\n', end - 1);
		const size_t from = start == std::string_view::npos ? 0 : start + 1;
		const std::string_view line = text.substr(from, end - from);
		end = start == std::string_view::npos ? 0 : start;
		if (line.find("\"rate_limits\"") == std::string_view::npos) continue;
		const std::optional<Json> j = Json::parse(line);
		if (!j) continue;
		const Json* limits = nullptr;
		for (const Json* c : { &(*j)["payload"]["rate_limits"], &(*j)["payload"]["info"]["rate_limits"], &(*j)["rate_limits"] }) {
			if (c->is_object()) {
				limits = c;
				break;
			}
		}
		if (!limits) continue;
		Usage best;
		for (const char* key : { "primary", "secondary" }) {
			const Json& w = (*limits)[key];
			if (!w.is_object() || !w["used_percent"].is_number()) continue;
			const double p = w["used_percent"].as_number();
			if (p <= best.percent) continue;
			best.percent = p;
			const double minutes = w["window_minutes"].as_number();
			best.window = minutes > 0 && minutes <= 360 ? "5h" : minutes >= 7 * 24 * 60 - 60 ? "7d" : "";
			int64_t resets = static_cast<int64_t>(w["resets_at"].as_number());
			if (resets <= 0 && w["resets_in_seconds"].is_number()) resets = static_cast<int64_t>(std::time(nullptr)) + static_cast<int64_t>(w["resets_in_seconds"].as_number());
			best.resets_at = resets;
		}
		if (best.percent < 0) continue;
		best.seen = now;
		return best;
	}
	return std::nullopt;
}

} // namespace ed::engine
