#include "engine/context_window.hpp"

#include <algorithm>
#include <cctype>
#include <string>

namespace ed::engine {

int64_t context_window_estimate(std::string_view engine, std::string_view model) {
	std::string m(model);
	std::transform(m.begin(), m.end(), m.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
	auto has = [&](std::string_view part) { return m.find(part) != std::string::npos; };
	// the model's name first (an engine can run another maker's models: OpenCode, Kiro)
	if (has("[1m]") || has("-1m") || has("1m]")) return 1'000'000;
	if (has("claude") || has("opus") || has("sonnet") || has("haiku") || has("fable")) return 200'000;
	if (has("gemini")) return 1'000'000;
	if (has("gpt-5") || has("gpt5")) return has("codex") ? 272'000 : 400'000;
	// no model named (the engine's default): the engine's usual one
	if (m.empty() || m == "default") {
		if (engine == "claude") return 200'000;
		if (engine == "codex") return 272'000;
		if (engine == "gemini" || engine == "agy") return 1'000'000;
	}
	return 0;
}

} // namespace ed::engine
