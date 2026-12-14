// The Model popup of a teammate (the teammate form, a card's engine · model menu): the entries
// an engine offers, with friendly names, and which one a teammate's saved model is. Pure code
// (unit tested in tests/unit_core.cpp).
//
//   ""            "Default (inherit)": the session's / the engine's default (nothing saved)
//   the list      as the engine reported it (Claude Code's handshake, an ACP agent's models;
//                 cached in <config>/models.json), else what is known without asking: the
//                 engine profile's aliases (Claude Code's fable, opus, sonnet, haiku) and models
//   "Other…"      a custom id: the popup's last item (the form shows a field for it)
#pragma once

#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace ed::team {

// a model as an engine lists it ("opus", "Opus 5.5", "claude-opus-5-5")
struct EngineModel {
	std::string value, label, resolved;
};

struct ModelEntry {
	std::string value; // what is saved ("" the default)
	std::string label; // what the popup shows
};

// the entries of `engine`'s Model popup (Default first; "Other…" is not one of them: the caller adds it)
// listed: what the engine reported (may be empty); when it reported none, `aliases` (the profile's model_aliases:
// value, name) then `fallback` (the profile's models). Every engine alike: `engine` only names it
std::vector<ModelEntry> model_entries(std::string_view engine, const std::vector<EngineModel>& listed,
	const std::vector<std::string>& fallback = {}, const std::vector<std::pair<std::string, std::string>>& aliases = {});
// the entry of a saved model: its value, else the same value / label in any case; -1 none ("Other…")
int model_index(const std::vector<ModelEntry>& entries, std::string_view model);
// the model's friendly name ("opus" -> "Opus 5.5"), the id itself when unknown, "default model" for ""
std::string model_display(const std::vector<ModelEntry>& entries, std::string_view model);

} // namespace ed::team
