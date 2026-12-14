#include "team/model_choices.hpp"

#include <algorithm>
#include <cctype>

namespace ed::team {

namespace {

bool same(std::string_view a, std::string_view b) {
	return a.size() == b.size() &&
		std::equal(a.begin(), a.end(), b.begin(), [](char x, char y) { return std::tolower(static_cast<unsigned char>(x)) == std::tolower(static_cast<unsigned char>(y)); });
}

// "Opus" + "claude-opus-5-5" -> "Opus 5.5" (a label without its version, as a logged-out CLI gives it)
std::string with_version(const std::string& label, std::string_view resolved) {
	if (label.empty() || std::any_of(label.begin(), label.end(), [](unsigned char c) { return std::isdigit(c) != 0; })) return label;
	std::string family;
	for (char c : label) family += static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
	const std::string prefix = "claude-" + family + "-";
	if (!resolved.starts_with(prefix)) return label;
	std::string_view rest = resolved.substr(prefix.size());
	std::string version;
	while (!rest.empty()) {
		const size_t dash = rest.find('-');
		const std::string_view part = rest.substr(0, dash);
		// the version's numbers (a date, 8 digits, is no part of it)
		if (part.empty() || part.size() > 2 || !std::all_of(part.begin(), part.end(), [](unsigned char c) { return std::isdigit(c) != 0; })) break;
		version += (version.empty() ? "" : ".") + std::string(part);
		if (dash == std::string_view::npos) break;
		rest.remove_prefix(dash + 1);
	}
	return version.empty() ? label : label + " " + version;
}

} // namespace

std::vector<ModelEntry> model_entries(std::string_view, const std::vector<EngineModel>& listed, const std::vector<std::string>& fallback,
	const std::vector<std::pair<std::string, std::string>>& aliases) {
	std::vector<ModelEntry> out = { { "", "Default (inherit)" } };
	auto add = [&](const std::string& value, const std::string& label) {
		// "default" is the engine's own default: the inherit entry already
		if (value.empty() || same(value, "default")) return;
		if (std::any_of(out.begin(), out.end(), [&](const ModelEntry& e) { return e.value == value; })) return;
		out.push_back({ value, label.empty() ? value : label });
	};
	for (const EngineModel& m : listed) add(m.value, with_version(m.label, m.resolved));
	// nothing listed yet: the profile's aliases with their names, then its models
	if (out.size() == 1) {
		for (const auto& [value, label] : aliases) add(value, label);
		for (const std::string& m : fallback) add(m, m);
	}
	return out;
}

int model_index(const std::vector<ModelEntry>& entries, std::string_view model) {
	for (size_t i = 0; i < entries.size(); ++i) {
		if (entries[i].value == model) return static_cast<int>(i);
	}
	if (model.empty()) return -1;
	if (same(model, "default")) return 0;
	for (size_t i = 0; i < entries.size(); ++i) {
		if (same(entries[i].value, model) || same(entries[i].label, model)) return static_cast<int>(i);
	}
	return -1;
}

std::string model_display(const std::vector<ModelEntry>& entries, std::string_view model) {
	if (model.empty()) return "default model";
	const int i = model_index(entries, model);
	return i > 0 ? entries[static_cast<size_t>(i)].label : std::string(model);
}

} // namespace ed::team
