// Node.js for the engines that run on it (Codex's ACP adapter, Gemini CLI): an adapter can need a
// newer Node than the first one on the PATH (codex-acp imports zlib's zstd, Node 22.15+), and an
// older one fails with a SyntaxError deep in its bundle. So before such an engine starts, the
// editor looks for a Node that is new enough: the PATH's, then the version managers' (nvm, fnm,
// volta, asdf, mise, n, nvm-windows) and Homebrew's kegs; the one found goes first on the agent's
// PATH. None: the session says which version it needs and how to get it.
#pragma once

#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace ed::node {

namespace fs = std::filesystem;

struct Version {
	int major = 0, minor = 0, patch = 0;
};

// "v22.15.0", "22.15", "node-v20.1.0" -> the numbers; nullopt for anything else
std::optional<Version> parse(std::string_view text);
bool at_least(const Version& v, const Version& min);
std::string to_string(const Version& v);

struct Install {
	fs::path bin;    // the folder with node (and npx)
	Version version;
};

// Node installs in the version managers' folders under `home` (named by version, nothing run)
std::vector<Install> managed_installs(const fs::path& home);

// What to run an engine that needs Node `min` with
struct Pick {
	bool ok = false;       // the PATH's node will do, or `bin` is one that does
	fs::path bin;          // "" the PATH's node will do; else put it first on the PATH
	std::string found;     // the PATH's node version ("" none on the PATH)
};
// `path_version`: what `node --version` says on the PATH ("" none); pure, for tests
Pick choose(const Version& min, const std::string& path_version, const std::vector<Install>& installs);
// the same with the real PATH's node (run once, cached) and the real folders. Blocks briefly.
Pick pick(const Version& min);

} // namespace ed::node
