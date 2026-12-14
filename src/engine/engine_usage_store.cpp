#include "engine/engine_usage.hpp"

#include "core/files.hpp"
#include "core/power.hpp"
#include "core/raven.hpp"

#include <algorithm>
#include <cstdlib>
#include <ctime>
#include <filesystem>
#include <fstream>

namespace ed::engine {

namespace fs = std::filesystem;

namespace {

fs::path codex_home() {
	if (const char* d = std::getenv("CODEX_HOME"); d && *d) return fs::path(d);
	return files::home() / ".codex";
}

// the newest rollout-*.jsonl under sessions/<yyyy>/<mm>/<dd>: the newest day folders first
fs::path newest_rollout(const fs::path& sessions) {
	std::error_code ec;
	auto newest_child = [&](const fs::path& dir, bool want_dir) {
		fs::path best;
		for (fs::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
			const bool is_dir = it->is_directory(ec);
			if (is_dir != want_dir) continue;
			if (!want_dir && it->path().extension() != ".jsonl") continue;
			if (best.empty() || it->path().filename() > best.filename()) best = it->path();
		}
		return best;
	};
	fs::path p = sessions;
	for (int level = 0; level < 3; ++level) {
		p = newest_child(p, true);
		if (p.empty()) return {};
	}
	// files are named rollout-<time>-<id>: the greatest name is the newest
	return newest_child(p, false);
}

} // namespace

UsageStore& UsageStore::get() {
	static UsageStore store;
	return store;
}

void UsageStore::report(const std::string& engine_id, const Usage& usage) {
	const std::string id = engine_id.empty() ? std::string("claude") : engine_id;
	std::vector<std::function<void()>> listeners;
	{
		std::lock_guard lock(mutex_);
		Usage& u = known_[id];
		if (u.percent == usage.percent && u.window == usage.window && u.resets_at == usage.resets_at) {
			u.seen = usage.seen;
			return;
		}
		u = usage;
		listeners = listeners_;
	}
	for (auto& l : listeners) l();
}

std::optional<Usage> UsageStore::of(const std::string& engine_id) {
	const std::string id = engine_id.empty() ? std::string("claude") : engine_id;
	const double now = power::wall_now();
	if (id == "codex") {
		bool read = false;
		{
			std::lock_guard lock(mutex_);
			double& at = read_at_[id];
			if (now - at >= 60.0) {
				at = now;
				read = true;
			}
		}
		if (read) {
			// on a worker: the newest rollout's last 512 KB (its latest token_count lines)
			run_async([this, id, now] {
				const fs::path file = newest_rollout(codex_home() / "sessions");
				if (file.empty()) return;
				std::ifstream in(file, std::ios::binary);
				if (!in) return;
				in.seekg(0, std::ios::end);
				const std::streamoff size = in.tellg();
				const std::streamoff from = std::max<std::streamoff>(0, size - 512 * 1024);
				in.seekg(from);
				std::string text(static_cast<size_t>(size - from), '\0');
				in.read(text.data(), static_cast<std::streamsize>(text.size()));
				text.resize(static_cast<size_t>(in.gcount()));
				if (auto u = codex_usage_of(text, now)) report(id, *u);
			});
		}
	}
	std::lock_guard lock(mutex_);
	const auto it = known_.find(id);
	if (it == known_.end() || it->second.percent < 0) return std::nullopt;
	Usage u = it->second;
	// a window that reset since: nothing used of the new one is known
	if (u.resets_at > 0 && u.resets_at < static_cast<int64_t>(std::time(nullptr))) return std::nullopt;
	return u;
}

void UsageStore::on_changed(std::function<void()> listener) {
	std::lock_guard lock(mutex_);
	listeners_.push_back(std::move(listener));
}

} // namespace ed::engine
