#include "engine/node_runtime.hpp"

#include "core/files.hpp"
#include "core/process.hpp"

#include <algorithm>
#include <cstdlib>
#include <format>
#include <mutex>

namespace ed::node {

std::optional<Version> parse(std::string_view text) {
	// the first run of digits: "v22.15.0", "node-v20.1.0", "22.15"
	size_t i = 0;
	while (i < text.size() && (text[i] < '0' || text[i] > '9')) ++i;
	if (i == text.size()) return std::nullopt;
	int parts[3] = { 0, 0, 0 };
	int n = 0;
	bool digits = false;
	for (; i < text.size() && n < 3; ++i) {
		const char c = text[i];
		if (c >= '0' && c <= '9') {
			parts[n] = parts[n] * 10 + (c - '0');
			digits = true;
		} else if (c == '.' && digits) {
			++n;
			digits = false;
		} else {
			break;
		}
	}
	return Version{ parts[0], parts[1], parts[2] };
}

bool at_least(const Version& v, const Version& min) {
	if (v.major != min.major) return v.major > min.major;
	if (v.minor != min.minor) return v.minor > min.minor;
	return v.patch >= min.patch;
}

std::string to_string(const Version& v) { return std::format("{}.{}.{}", v.major, v.minor, v.patch); }

namespace {

// <root>/<version><suffix>: one install per version folder
void scan(const fs::path& root, const fs::path& suffix, std::vector<Install>& out) {
	std::error_code error;
	for (const auto& entry : fs::directory_iterator(root, error)) {
		const auto v = parse(entry.path().filename().string());
		if (!v) continue;
		const fs::path bin = suffix.empty() ? entry.path() : entry.path() / suffix;
#ifdef _WIN32
		if (fs::exists(bin / "node.exe", error)) out.push_back({ bin, *v });
#else
		if (fs::exists(bin / "node", error)) out.push_back({ bin, *v });
#endif
	}
}

} // namespace

std::vector<Install> managed_installs(const fs::path& home) {
	std::vector<Install> out;
#ifdef _WIN32
	if (const char* appdata = std::getenv("APPDATA")) scan(fs::path(appdata) / "nvm", {}, out); // nvm-windows: %APPDATA%\nvm\v22.15.0
	if (const char* nvm = std::getenv("NVM_HOME")) scan(fs::path(nvm), {}, out);
	// fnm: %FNM_DIR% or %APPDATA%\fnm, node-versions\v22.15.0\installation\node.exe (not fnm_multishells:
	// its folders are named <pid>_<timestamp>, which would read as a version)
	if (const char* fnm = std::getenv("FNM_DIR")) scan(fs::path(fnm) / "node-versions", "installation", out);
	if (const char* appdata = std::getenv("APPDATA")) scan(fs::path(appdata) / "fnm" / "node-versions", "installation", out);
	// volta: %VOLTA_HOME% or %LOCALAPPDATA%\Volta, tools\image\node\22.15.0\node.exe
	if (const char* volta = std::getenv("VOLTA_HOME")) scan(fs::path(volta) / "tools" / "image" / "node", {}, out);
	else if (const char* local = std::getenv("LOCALAPPDATA")) scan(fs::path(local) / "Volta" / "tools" / "image" / "node", {}, out);
	scan(home / ".volta" / "tools" / "image" / "node", {}, out);
#else
	scan(home / ".nvm" / "versions" / "node", "bin", out);
	if (const char* nvm = std::getenv("NVM_DIR")) scan(fs::path(nvm) / "versions" / "node", "bin", out);
	scan(home / "Library" / "Application Support" / "fnm" / "node-versions", "installation/bin", out);
	scan(home / ".local" / "share" / "fnm" / "node-versions", "installation/bin", out);
	scan(home / ".fnm" / "node-versions", "installation/bin", out);
	if (const char* fnm = std::getenv("FNM_DIR")) scan(fs::path(fnm) / "node-versions", "installation/bin", out);
	scan(home / ".volta" / "tools" / "image" / "node", "bin", out);
	scan(home / ".asdf" / "installs" / "nodejs", "bin", out);
	scan(home / ".local" / "share" / "mise" / "installs" / "node", "bin", out);
	scan(fs::path("/usr/local/n/versions/node"), "bin", out); // n
	// Homebrew's kegs: node@22 has no version folder name of its own, its Cellar does
	for (const char* cellar : { "/opt/homebrew/Cellar", "/usr/local/Cellar" }) {
		std::error_code error;
		for (const auto& keg : fs::directory_iterator(fs::path(cellar), error)) {
			const std::string name = keg.path().filename().string();
			if (name == "node" || name.starts_with("node@")) scan(keg.path(), "bin", out);
		}
	}
#endif
	// newest first
	std::sort(out.begin(), out.end(), [](const Install& a, const Install& b) { return !at_least(b.version, a.version); });
	return out;
}

Pick choose(const Version& min, const std::string& path_version, const std::vector<Install>& installs) {
	Pick pick;
	pick.found = path_version;
	if (const auto v = parse(path_version); v && at_least(*v, min)) {
		pick.ok = true;
		return pick;
	}
	// the newest one that does
	const Install* best = nullptr;
	for (const Install& i : installs)
		if (at_least(i.version, min) && (!best || at_least(i.version, best->version))) best = &i;
	if (best) {
		pick.ok = true;
		pick.bin = best->bin;
	}
	return pick;
}

Pick pick(const Version& min) {
	// the PATH's node: asked once per run of the editor
	static std::once_flag once;
	static std::string path_version;
	std::call_once(once, [] {
		if (Process::which("node").empty()) return;
		const ProcessResult r = Process::run({ "node", "--version" }, files::home());
		if (r.exit_code == 0) path_version = r.out;
		while (!path_version.empty() && (path_version.back() == '\n' || path_version.back() == '\r' || path_version.back() == ' ')) path_version.pop_back();
	});
	if (const auto v = parse(path_version); v && at_least(*v, min)) return choose(min, path_version, {});
	return choose(min, path_version, managed_installs(files::home()));
}

} // namespace ed::node
