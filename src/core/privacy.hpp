// The user's choice about crash reports leaving the machine: <config>/privacy.json
//   { "send_crash_reports": true, "chosen": false, "asked": false, "install_id": "<random UUID>" }
// On unless the user turns it off (Settings › Privacy): every crash reaches the developers, scrubbed
// (core/scrub). `chosen`: the user set it in Settings; a file without it (the old opt-in default)
// counts as not chosen, so it is on. Read by the editor, the daemon and the remote server alike
// (each only sends when it is on). The install id is random, made the first
// time it is needed: no e-mail, no host name, nothing that names the user.
#pragma once

#include <filesystem>
#include <string>

namespace ed::privacy {

struct Settings {
	bool send_crash_reports = true;
	bool chosen = false; // the user set send_crash_reports in Settings (else the default: on)
	bool asked = false;  // the first-run notice was shown
	std::string install_id;
};

std::filesystem::path file(); // <config>/privacy.json
Settings load();
bool save(const Settings& settings);
// the install id, made (and saved) when there is none yet
std::string install_id();
// a random UUID v4 ("1b4e28ba-2fa1-41d2-883f-0016d3cca427")
std::string new_uuid();

} // namespace ed::privacy
