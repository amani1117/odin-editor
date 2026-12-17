// The size of a model's context window when its engine does not say it (Claude Code says it in its
// result line's modelUsage.<model>.contextWindow; an ACP agent in usage_update's `size`). An ESTIMATE
// from the model's name, kept here in one place: the session header's context meter and the usage log
// (session/usage_log) use it only when the engine gave nothing. Pure (tests/unit_usage_log.cpp).
#pragma once

#include <cstdint>
#include <string_view>

namespace ed::engine {

// tokens; 0 when nothing is known of the model or the engine
//   Claude (any engine running it)  200k; 1M for a "[1m]" / "-1m" model
//   GPT-5 codex models               272k ("codex" in the name), other GPT-5 400k
//   Gemini                           1M
int64_t context_window_estimate(std::string_view engine, std::string_view model);

} // namespace ed::engine
