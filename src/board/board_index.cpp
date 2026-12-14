#include "board/board_index.hpp"

#include "session/session_index.hpp"
#include "core/files.hpp"
#include "core/json.hpp"

#include <algorithm>
#include <cstdlib>

namespace ed::board {

namespace {

constexpr int kVersion = 1;
constexpr size_t kChunk = 4u << 20;

// a subagent file's id ("agent-a1b2" -> "a1b2")
std::string agent_of(const fs::path& file) {
	std::string id = file.stem().string();
	if (id.starts_with("agent-")) id = id.substr(6);
	return id;
}

fs::path subs_dir(const fs::path& transcript) { return transcript.parent_path() / transcript.stem() / "subagents"; }

struct SubFile {
	fs::path path;
	uintmax_t size = 0;
};

std::vector<SubFile> list_subs(const fs::path& transcript, uintmax_t* signature) {
	std::vector<SubFile> out;
	uintmax_t sig = 0;
	std::error_code error;
	for (fs::directory_iterator it(subs_dir(transcript), error), end; !error && it != end; it.increment(error)) {
		if (it->path().extension() != ".jsonl") continue;
		std::error_code e;
		const uintmax_t size = it->file_size(e);
		if (e) continue;
		out.push_back({ it->path(), size });
		sig += size + 1;
	}
	std::sort(out.begin(), out.end(), [](const SubFile& a, const SubFile& b) { return a.path < b.path; });
	if (signature) *signature = sig;
	return out;
}

} // namespace

struct BoardIndex::Reader {
	Extractor x;
	uintmax_t offset = 0;
	std::string partial;
	std::map<std::string, std::pair<uintmax_t, std::string>> subs; // agent id -> (offset, unfinished line)
	int64_t used = 0;
	Reader(std::string session, std::string transcript) : x(std::move(session), std::move(transcript)) {}
};

BoardIndex::BoardIndex(fs::path dir) : dir_(std::move(dir)) {}
BoardIndex::~BoardIndex() = default;

std::vector<fs::path> BoardIndex::project_folders(const fs::path& home) { return history_folders(home / "projects"); }

std::vector<fs::path> BoardIndex::history_folders(const fs::path& root) {
	std::vector<fs::path> out;
	if (root.empty()) return out;
	std::error_code error;
	for (fs::directory_iterator it(root, error), end; !error && it != end; it.increment(error)) {
		std::error_code e;
		if (it->is_directory(e)) out.push_back(it->path());
	}
	std::sort(out.begin(), out.end());
	return out;
}

void BoardIndex::load() {
	std::lock_guard lock(mutex_);
	if (loaded_) return;
	loaded_ = true;
	std::string text;
	if (files::read(dir_ / "index.json", text)) {
		const auto doc = Json::parse(text);
		if (doc && doc->is_object() && (*doc)["version"].as_int() == kVersion) {
			for (const Json& e : (*doc)["transcripts"].items()) {
				Entry entry;
				entry.path = e["path"].as_string();
				if (entry.path.empty()) continue;
				entry.size = static_cast<uintmax_t>(e["size"].as_number());
				entry.stamp = std::strtoll(e["stamp"].as_string().c_str(), nullptr, 10);
				entry.subs = static_cast<uintmax_t>(e["subs"].as_number());
				for (const Json& t : e["tasks"].items()) {
					Task task;
					if (task_from_json(t, task)) {
						task.transcript = entry.path;
						entry.tasks.push_back(std::move(task));
					}
				}
				entries_.emplace(entry.path, std::move(entry));
			}
		}
	}
	text.clear();
	if (files::read(dir_ / "costs.json", text)) {
		const auto doc = Json::parse(text);
		if (doc && doc->is_object()) {
			for (const auto& [session, list] : (*doc)["sessions"].members()) {
				auto& v = costs_[session];
				for (const Json& c : list.items()) v.emplace_back(static_cast<int64_t>(c[size_t{ 0 }].as_number()), c[1].as_number());
			}
		}
	}
	++revision_;
}

void BoardIndex::save_locked() const {
	Json list = Json::array();
	for (const auto& [path, e] : entries_) {
		Json tasks = Json::array();
		for (const Task& t : e.tasks) tasks.push(task_json(t));
		list.push(Json::object({ { "path", e.path }, { "size", static_cast<double>(e.size) }, { "stamp", std::to_string(e.stamp) },
			{ "subs", static_cast<double>(e.subs) }, { "tasks", std::move(tasks) } }));
	}
	std::error_code error;
	fs::create_directories(dir_, error);
	const Json doc = Json::object({ { "version", kVersion }, { "transcripts", std::move(list) } });
	// written beside, then renamed: a reader never sees half a file
	const fs::path tmp = dir_ / "index.json.tmp";
	if (files::write(tmp, doc.dump())) fs::rename(tmp, dir_ / "index.json", error);
}

void BoardIndex::save_costs_locked() const {
	Json sessions = Json::object();
	for (const auto& [session, list] : costs_) {
		Json v = Json::array();
		for (const auto& [when, usd] : list) v.push(Json::array({ static_cast<double>(when), usd }));
		sessions.set(session, std::move(v));
	}
	std::error_code error;
	fs::create_directories(dir_, error);
	files::write(dir_ / "costs.json", Json::object({ { "version", 1 }, { "sessions", std::move(sessions) } }).dump());
}

void BoardIndex::add_cost(const std::string& session, int64_t when, double usd) {
	if (session.empty() || usd <= 0.0) return;
	std::lock_guard lock(mutex_);
	auto& list = costs_[session];
	for (const auto& [w, u] : list) {
		if (w == when && u == usd) return;
	}
	list.emplace_back(when, usd);
	if (list.size() > 2000) list.erase(list.begin());
	save_costs_locked();
	++revision_;
}

bool BoardIndex::read(Entry& entry, const fs::path& path, uintmax_t size, int64_t stamp, uintmax_t subs_sig, int64_t now, bool live) {
	const std::string key = files::generic(path);
	std::unique_ptr<Reader>& slot = readers_[key];
	// read from where it was left only when that is where the index is (else from the start)
	if (slot && (slot->offset > size || slot->offset != entry.size)) slot.reset();
	if (!slot) slot = std::make_unique<Reader>(path.stem().string(), key);
	Reader& r = *slot;
	r.used = ++clock_;
	auto feed = [this](const fs::path& file, uintmax_t& offset, std::string& partial, uintmax_t to, const std::function<void(std::string_view)>& line) {
		while (offset < to) {
			const size_t want = static_cast<size_t>(std::min<uintmax_t>(kChunk, to - offset));
			std::string chunk = session::read_range(file, offset, want);
			if (chunk.empty()) break;
			offset += chunk.size();
			bytes_parsed_ += chunk.size();
			size_t at = 0;
			if (!partial.empty()) {
				const size_t nl = chunk.find('\n');
				if (nl == std::string::npos) {
					partial += chunk;
					continue;
				}
				partial.append(chunk, 0, nl);
				line(partial);
				partial.clear();
				at = nl + 1;
			}
			while (at < chunk.size()) {
				const size_t nl = chunk.find('\n', at);
				if (nl == std::string::npos) {
					partial.assign(chunk, at, std::string::npos);
					break;
				}
				line(std::string_view(chunk).substr(at, nl - at));
				at = nl + 1;
			}
		}
	};
	feed(path, r.offset, r.partial, size, [&](std::string_view l) { r.x.main_line(l); });
	uintmax_t sig = 0;
	for (const SubFile& s : list_subs(path, &sig)) {
		const std::string id = agent_of(s.path);
		auto& [offset, partial] = r.subs[id];
		if (offset > s.size) {
			// rewritten: the whole session again
			slot.reset();
			Entry fresh;
			fresh.path = entry.path;
			return read(fresh, path, size, stamp, subs_sig, now, live) && (entry = std::move(fresh), true);
		}
		feed(s.path, offset, partial, s.size, [&](std::string_view l) { r.x.sub_line(id, l); });
	}
	// a line still being written (no line break yet) is read once it ends; a whole file without one: now
	if (!r.partial.empty() && !live && r.offset == size) {
		r.x.main_line(r.partial);
		r.partial.clear();
	}
	entry.size = size;
	entry.stamp = stamp;
	entry.subs = subs_sig ? subs_sig : sig;
	entry.tasks = r.x.tasks(now, live);
	return true;
}

size_t BoardIndex::update(const std::vector<fs::path>& folders, int64_t now, const std::set<std::string>& live) {
	load();
	std::lock_guard updating(update_mutex_);
	struct Seen {
		fs::path path;
		uintmax_t size = 0;
		int64_t stamp = 0, mtime = 0;
	};
	std::vector<Seen> seen;
	for (const fs::path& folder : folders) {
		std::error_code error;
		for (fs::directory_iterator it(folder, error), end; !error && it != end; it.increment(error)) {
			if (it->path().extension() != ".jsonl") continue;
			std::error_code e;
			const uintmax_t size = it->file_size(e);
			const fs::file_time_type time = it->last_write_time(e);
			if (e) continue;
			seen.push_back({ it->path(), size, static_cast<int64_t>(time.time_since_epoch().count()), session::unix_seconds(time) });
		}
	}
	std::map<std::string, Entry> known;
	{
		std::lock_guard lock(mutex_);
		known = entries_;
	}
	std::map<std::string, Entry> next;
	size_t reads = 0;
	bool changed = false;
	for (const Seen& s : seen) {
		const std::string key = files::generic(s.path);
		const bool is_live = live.count(s.path.stem().string()) > 0;
		auto it = known.find(key);
		// subagents write their own files while the main one may not move: checked for recent sessions only
		uintmax_t subs = it != known.end() ? it->second.subs : 0;
		const bool recent = now - s.mtime < 24 * 3600 || is_live;
		if (recent) list_subs(s.path, &subs);
		if (it != known.end() && it->second.size == s.size && it->second.stamp == s.stamp && it->second.subs == subs) {
			// unchanged; a live session's last task may have to say "running" (or not) again
			Entry e = std::move(it->second);
			if (recent) {
				for (Task& t : e.tasks) {
					if (t.kind == Kind::Main && t.outcome == Outcome::Running && !is_live && now - t.end > 120) {
						if (const auto r = readers_.find(key); r != readers_.end() && r->second) {
							e.tasks = r->second->x.tasks(now, false);
							changed = true;
						}
						break;
					}
				}
			}
			next.emplace(key, std::move(e));
			continue;
		}
		Entry e = it != known.end() ? std::move(it->second) : Entry{};
		e.path = key;
		if (read(e, s.path, s.size, s.stamp, subs, now, is_live)) {
			++reads;
			changed = true;
		}
		next.emplace(key, std::move(e));
	}
	if (next.size() != known.size()) changed = true;
	// the readers of transcripts that went away, and the oldest beyond the few kept
	for (auto it = readers_.begin(); it != readers_.end();) {
		if (!it->second || !next.count(it->first)) it = readers_.erase(it);
		else ++it;
	}
	while (readers_.size() > kKeepLive) {
		auto oldest = std::min_element(readers_.begin(), readers_.end(), [](const auto& a, const auto& b) { return a.second->used < b.second->used; });
		readers_.erase(oldest);
	}
	{
		std::lock_guard lock(mutex_);
		entries_ = std::move(next);
		if (changed) {
			++revision_;
			save_locked();
		}
	}
	return reads;
}

bool BoardIndex::update_one(const fs::path& transcript, int64_t now, bool live) {
	load();
	std::lock_guard updating(update_mutex_);
	std::error_code error;
	const uintmax_t size = fs::file_size(transcript, error);
	if (error) return false;
	const fs::file_time_type time = fs::last_write_time(transcript, error);
	const std::string key = files::generic(transcript);
	Entry e;
	{
		std::lock_guard lock(mutex_);
		if (const auto it = entries_.find(key); it != entries_.end()) e = it->second;
	}
	uintmax_t subs = 0;
	list_subs(transcript, &subs);
	const int64_t stamp = static_cast<int64_t>(time.time_since_epoch().count());
	if (e.size == size && e.stamp == stamp && e.subs == subs) return false;
	e.path = key;
	read(e, transcript, size, stamp, subs, now, live);
	std::lock_guard lock(mutex_);
	entries_[key] = std::move(e);
	++revision_;
	save_locked();
	return true;
}

std::vector<Task> BoardIndex::tasks() const {
	std::lock_guard lock(mutex_);
	std::vector<Task> out;
	for (const auto& [path, e] : entries_) {
		const size_t first = out.size();
		out.insert(out.end(), e.tasks.begin(), e.tasks.end());
		// a turn's result comes as it ends: its cost goes to the latest prompt started before it
		// (a session's main tasks follow each other), unless that one ended long before
		std::map<std::string, std::vector<Task*>> mains;
		for (size_t i = first; i < out.size(); ++i) {
			if (out[i].kind == Kind::Main && costs_.count(out[i].session)) mains[out[i].session].push_back(&out[i]);
		}
		for (auto& [session, list] : mains) {
			std::sort(list.begin(), list.end(), [](const Task* a, const Task* b) { return a->start < b->start; });
			for (const auto& [when, usd] : costs_.at(session)) {
				Task* owner = nullptr;
				for (Task* t : list) {
					if (t->start <= when) owner = t;
				}
				if (!owner || when > owner->end + 600) continue;
				owner->cost = (owner->cost < 0.0 ? 0.0 : owner->cost) + usd;
			}
		}
	}
	std::stable_sort(out.begin(), out.end(), [](const Task& a, const Task& b) { return a.start > b.start; });
	return out;
}

size_t BoardIndex::transcripts() const {
	std::lock_guard lock(mutex_);
	return entries_.size();
}

uint64_t BoardIndex::revision() const {
	std::lock_guard lock(mutex_);
	return revision_;
}

} // namespace ed::board
