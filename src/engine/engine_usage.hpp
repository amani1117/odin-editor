// How much of its plan's limit an engine has used, for the status bar ("✦ Claude · 50%").
//
// Each engine reports what it knows, never asked over the network and never with a credential:
//   Claude Code  the rate_limit_event lines of its sessions' stream-json (utilization of the
//                five-hour / seven-day windows, or the warning threshold passed)
//   Codex        the rate_limits of the newest rollout in $CODEX_HOME/sessions (used_percent of
//                its primary / secondary windows), read from disk, at most once a minute
// Other engines say nothing: no percentage is shown for them.
#pragma once

#include "core/json.hpp"

#include <cstdint>
#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

namespace ed::engine {

struct Usage {
	double percent = -1;    // 0..100 of the window nearest to its limit; < 0 unknown
	std::string window;     // "5h", "7d", "" unknown
	int64_t resets_at = 0;  // Unix time, 0 unknown
	double seen = 0;        // wall clock of the reading
};

// "50%" (rounded); "" when unknown
std::string usage_label(const Usage& usage);
// "50% of the 5-hour window used · resets 14:30" (tooltips)
std::string usage_detail(const Usage& usage);

// a Claude Code stream-json line: the usage it carries (rate_limit_event), if any
std::optional<Usage> claude_usage_of(const Json& line, double now);
// a Codex rollout's text (JSON lines): the last rate_limits in it, if any
std::optional<Usage> codex_usage_of(std::string_view rollout, double now);

class UsageStore {
public:
	static UsageStore& get();
	void report(const std::string& engine_id, const Usage& usage);
	// what is known of the engine ("" = claude); reads the engine's files when they may have changed
	std::optional<Usage> of(const std::string& engine_id);
	// called (on the thread that reported) when a value changed
	void on_changed(std::function<void()> listener);

private:
	std::mutex mutex_;
	std::map<std::string, Usage> known_;
	std::map<std::string, double> read_at_;
	std::vector<std::function<void()>> listeners_;
};

} // namespace ed::engine
