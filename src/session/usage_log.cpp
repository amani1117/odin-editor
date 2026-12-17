#include "session/usage_log.hpp"

#include "core/files.hpp"
#include "core/json.hpp"

#include <ctime>
#include <format>
#include <system_error>

namespace ed::session {

namespace {

Json head(const UsageMeta& meta, const char* kind, int64_t when) {
	return Json::object({ { "v", 1 }, { "kind", kind }, { "t", static_cast<double>(when) }, { "session", meta.session }, { "title", meta.title },
		{ "engine", meta.engine.empty() ? std::string("claude") : meta.engine }, { "model", meta.model }, { "cwd", meta.cwd },
		{ "bot", meta.bot }, { "origin", meta.origin.empty() ? std::string("chat") : meta.origin } });
}

double n(int64_t v) { return static_cast<double>(v < 0 ? 0 : v); }

std::string date_of(int64_t when) {
	const std::time_t t = static_cast<std::time_t>(when);
	std::tm tm{};
#ifdef _WIN32
	gmtime_s(&tm, &t);
#else
	gmtime_r(&t, &tm);
#endif
	return std::format("{:04}-{:02}-{:02}", tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday);
}

} // namespace

std::string usage_turn_line(const UsageMeta& meta, const TurnStats& s, int64_t when) {
	Json line = head(meta, "turn", when);
	line.set("in", n(s.fresh_input));
	line.set("cache_read", n(s.cache_read));
	line.set("cache_write", n(s.cache_write));
	line.set("out", n(s.output_tokens));
	line.set("cost", s.cost_usd > 0.0 ? s.cost_usd : 0.0);
	line.set("seconds", s.seconds > 0.0 ? s.seconds : 0.0);
	line.set("ctx_used", n(s.context_used));
	line.set("ctx_size", n(s.context_size));
	const Injected& i = s.injected;
	line.set("injected", Json::object({ { "handoff", n(Injected::tokens(i.handoff)) }, { "instructions", n(Injected::tokens(i.instructions)) },
							 { "persona", n(Injected::tokens(i.persona)) }, { "skills", n(Injected::tokens(i.skills)) },
							 { "other", n(Injected::tokens(i.other)) } }));
	line.set("error", s.error);
	line.set("tools", tool_stats_json(s.tools));
	return line.dump();
}

std::string usage_compaction_line(const UsageMeta& meta, const Compaction& c, int64_t when) {
	Json line = head(meta, "compaction", when);
	line.set("trigger", c.trigger.empty() ? std::string("auto") : c.trigger);
	line.set("pre_tokens", n(c.pre_tokens));
	return line.dump();
}

bool usage_append(const fs::path& dir, const std::string& line, int64_t when, uintmax_t max_bytes) {
	std::error_code ec;
	fs::create_directories(dir, ec);
	const fs::path file = dir / "turns.jsonl";
	if (const uintmax_t size = fs::file_size(file, ec); !ec && size >= max_bytes) {
		const std::string date = date_of(when);
		fs::path to = dir / ("turns-" + date + ".jsonl");
		for (int k = 2; fs::exists(to, ec) && k < 1000; ++k) to = dir / std::format("turns-{}-{}.jsonl", date, k);
		fs::rename(file, to, ec);
	}
	return files::append(file, line + "\n");
}

fs::path usage_dir() { return files::config_dir() / "usage"; }

} // namespace ed::session
