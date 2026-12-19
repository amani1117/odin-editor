#include "core/privacy.hpp"

#include "core/files.hpp"
#include "core/json.hpp"

#include <format>
#include <random>

namespace ed::privacy {

fs::path file() { return files::config_dir() / "privacy.json"; }

Settings load() {
	Settings s;
	std::string text;
	if (!files::read(file(), text)) return s;
	const auto json = Json::parse(text);
	if (!json || !json->is_object()) return s;
	s.chosen = (*json)["chosen"].as_bool(false);
	// the user's own choice, else on (an older file's false was the opt-in default, not a choice)
	s.send_crash_reports = s.chosen ? (*json)["send_crash_reports"].as_bool(true) : true;
	s.asked = (*json)["asked"].as_bool(false);
	s.install_id = (*json)["install_id"].as_string();
	return s;
}

bool save(const Settings& s) {
	Json json = Json::object({ { "send_crash_reports", s.send_crash_reports }, { "chosen", s.chosen }, { "asked", s.asked }, { "install_id", s.install_id } });
	return files::write(file(), json.dump() + "\n");
}

std::string new_uuid() {
	std::random_device device;
	std::mt19937_64 random((static_cast<uint64_t>(device()) << 32) ^ device());
	const uint64_t a = random(), b = random();
	return std::format("{:08x}-{:04x}-4{:03x}-{:04x}-{:012x}", static_cast<uint32_t>(a >> 32), static_cast<unsigned>((a >> 16) & 0xFFFF),
		static_cast<unsigned>(a & 0x0FFF), static_cast<unsigned>(0x8000 | ((b >> 48) & 0x3FFF)), b & 0xFFFFFFFFFFFFull);
}

std::string install_id() {
	Settings s = load();
	if (s.install_id.empty()) {
		s.install_id = new_uuid();
		save(s);
	}
	return s.install_id;
}

} // namespace ed::privacy
