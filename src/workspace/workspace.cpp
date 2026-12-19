#include "workspace/workspace.hpp"
#include "workspace/workspaces_panel.hpp"

#include "app/editor_app.hpp"
#include "app/session.hpp"
#include "session/session_workspace.hpp"
#include "core/crash.hpp"
#include "core/files.hpp"
#include "core/process.hpp"
#include "core/profile.hpp"
#include "core/raven.hpp"
#include "editor/document_manager.hpp"
#include "editor/keymap.hpp"
#include "git/git.hpp"
#include "remote/host.hpp"
#include "remote/target.hpp"
#include "workspace/explorer.hpp"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdint>
#include <format>
#include <fstream>
#include <memory>
#include <mutex>
#include <iterator>
#include <optional>

namespace ed {


bool Workspace::skipped_dir(std::string_view name) { return file_index::skipped_dir(name); }

namespace {
// a Claude project's entries: absolute paths ("/abs/x", "C:/x"), outside the search scope's rules
bool is_absolute_shown(std::string_view p) { return (!p.empty() && p[0] == '/') || (p.size() > 1 && p[1] == ':'); }
} // namespace

bool Workspace::remote() const { return !roots_.empty() && remote::is_remote_path(roots_.primary()); }

void Workspace::close_folder() {
	if (roots_.empty()) return;
	set_roots(WorkspaceRoots(), {}, true);
}

const fs::path& Workspace::current_root() const {
	if (const Document* doc = app_.docs().current(); doc && !doc->untitled()) {
		const int root = roots_.root_of(doc->path());
		if (root >= 0) return roots_.list()[static_cast<size_t>(root)].path;
	}
	return roots_.primary();
}

std::string Workspace::display_name() const {
	if (!context_label_.empty()) return context_label_;
	if (roots_.empty()) return "No folder";
	const size_t projects = roots_.size();
	if (!file_.empty()) {
		std::string name = file_.stem().string();
		return roots_.multi() ? std::format("{} ({} folders)", name, projects) : name;
	}
	return roots_.multi() ? std::format("{} +{}", roots_.list().front().name, projects - 1) : roots_.list().front().name;
}

size_t Workspace::max_entries() const {
	return static_cast<size_t>(std::max(1000, app_.config().max_index_entries));
}

void Workspace::reindex_soon(double seconds) {
	reindex_timer_.start(seconds, false, [this] { reindex(); });
}

void Workspace::reindex() {
	if (roots_.empty()) return;
	reindex_timer_.cancel();
	index_started_ = std::chrono::steady_clock::now();
	first_batch_logged_ = false;
	const int generation = ++generation_;
	generation_alive_->store(generation);
	indexing_ = true;
	const size_t max = max_entries();
	if (remote()) {
		reindex_remote(generation, file_index::cache_file(key()), entries_.empty());
		return;
	}
	// what the scan covers: every root, then the projects Claude works in (absolute paths, root -1)
	std::vector<file_index::ScanRoot> scan_roots;
	for (size_t i = 0; i < roots_.size(); ++i) {
		const WorkspaceRoot& r = roots_.list()[i];
		if (roots_.multi()) scan_roots.push_back({ r.path, r.name + "/", static_cast<int>(i), r.name, 1 });
		else scan_roots.push_back({ r.path, "", 0, "", 0 });
	}
	for (const fs::path& root : claude_roots_) scan_roots.push_back({ root, files::generic(root) + "/", -1, "", 0 });
	// nothing on screen yet: the last index of this workspace, from the disk, at once
	const fs::path cache = file_index::cache_file(key());
	// an empty index (a workspace just opened) fills in batch by batch; a rescan of one on
	// screen replaces it at its end (no tree emptying and refilling under the user)
	const bool try_cache = entries_.empty();
	auto alive = generation_alive_;
	scope_scans_ = 0; // a subtree being read is part of this scan
	run_async([this, alive, generation, scan_roots = std::move(scan_roots), max, cache, try_cache, scope = scope_] {
		auto current = [&] { return alive->load() == generation; };
		bool from_cache = false;
		const bool stream = try_cache; // else: replaced at the end
		if (try_cache) {
			profile::Scope load_time("workspace.cache load (worker)");
			if (auto cached = file_index::load(cache); cached && !cached->empty() && current()) {
				from_cache = true;
				auto shared = std::make_shared<std::vector<IndexEntry>>(std::move(*cached));
				post_ui([this, alive, generation, shared] {
					if (alive->load() != generation) return;
					apply_index(std::move(*shared), true, false);
				});
			}
		}
		profile::Scope scan_time("workspace.scan (worker)");
		// the whole result, for the cache and (cache shown) the final swap
		auto all = std::make_shared<std::vector<IndexEntry>>();
		all->reserve(std::min<size_t>(max, 1u << 16));
		// the folders out of the search scope: their row, nothing inside read
		const auto out_of_scope = [&scope](std::string_view shown) { return scope.active() && !is_absolute_shown(shown) && !scope.walk(shown); };
		file_index::scan(scan_roots, max, &Workspace::skipped_dir, out_of_scope, [&](std::vector<IndexEntry>&& batch) {
			if (!current()) return false; // a newer scan replaced this one
			all->insert(all->end(), batch.begin(), batch.end());
			// a cached index stays on screen until the scan is over; else the tree fills in batch by batch
			if (stream && !from_cache && !batch.empty()) {
				auto part = std::make_shared<std::vector<IndexEntry>>(std::move(batch));
				post_ui([this, alive, generation, part] {
					if (alive->load() != generation) return;
					apply_index(std::move(*part), false, true);
				});
			}
			return true;
		});
		if (!current()) return;
		file_index::save(cache, *all);
		const bool replace = !stream || from_cache;
		post_ui([this, alive, generation, all, replace] {
			if (alive->load() != generation) return;
			// streamed: entries_ already has everything; else the fresh index replaces the one shown
			if (replace) apply_index(std::move(*all), true, false);
			indexing_ = false;
			showing_cache_ = false;
			for (auto& listener : listeners_) listener();
			app_.status("Indexed {} files.", files_.size());
		});
	});
}

// A remote root: its server scans it (the same breadth-first scan) and streams the batches; the last
// index of it is kept in the local cache like a local one's, shown at once when it opens again.
void Workspace::reindex_remote(int generation, const fs::path& cache, bool try_cache) {
	if (auto old = std::static_pointer_cast<remote::Op>(remote_op_)) old->cancel();
	remote_op_.reset();
	const remote::Located located = remote::host_for(roots_.primary());
	if (!located.host || !located.host->connected()) {
		indexing_ = false;
		app_.status("{}: not connected (the target selector in the header connects it)", display_name());
		if (try_cache) {
			if (auto cached = file_index::load(cache); cached && !cached->empty()) apply_index(std::move(*cached), true, false);
		}
		return;
	}
	auto alive = generation_alive_;
	struct Scan {
		std::mutex mutex;
		std::vector<IndexEntry> all;
		bool from_cache = false;
	};
	auto scan = std::make_shared<Scan>();
	if (try_cache) {
		if (auto cached = file_index::load(cache); cached && !cached->empty()) {
			scan->from_cache = true;
			apply_index(std::move(*cached), true, false);
		}
	}
	const bool stream = try_cache && !scan->from_cache;
	std::shared_ptr<remote::Op> op = located.host->index({ { located.path, "", 0, "", 0 } }, max_entries(),
		[this, alive, generation, scan, stream](std::vector<IndexEntry>&& batch) {
			if (alive->load() != generation) return;
			{
				std::lock_guard lock(scan->mutex);
				scan->all.insert(scan->all.end(), batch.begin(), batch.end());
			}
			if (!stream) return;
			auto part = std::make_shared<std::vector<IndexEntry>>(std::move(batch));
			post_ui([this, alive, generation, part] {
				if (alive->load() == generation) apply_index(std::move(*part), false, true);
			});
		},
		[this, alive, generation, scan, stream, cache](remote::Result<size_t> result) {
			if (alive->load() != generation) return;
			std::vector<IndexEntry> all;
			{
				std::lock_guard lock(scan->mutex);
				all = std::move(scan->all);
			}
			if (result.ok()) file_index::save(cache, all);
			auto shared = std::make_shared<std::vector<IndexEntry>>(std::move(all));
			post_ui([this, alive, generation, shared, stream, result] {
				if (alive->load() != generation) return;
				if (!result.ok()) {
					indexing_ = false;
					if (result.error->code != "CANCELLED") app_.status("Indexing {} failed: {}", display_name(), result.error->message);
					return;
				}
				if (!stream) apply_index(std::move(*shared), true, false);
				indexing_ = false;
				showing_cache_ = false;
				for (auto& listener : listeners_) listener();
				app_.status("Indexed {} files on {}.", files_.size(), remote::split_path(roots_.primary())->target.label());
			});
		});
	remote_op_ = op;
}

void Workspace::watch_remote() {
	if (remote_watch_) {
		if (auto host = remote::host_by_key(remote_watch_key_)) host->unwatch(remote_watch_);
		remote_watch_ = 0;
		remote_watch_key_.clear();
	}
	if (!remote()) return;
	const remote::Located located = remote::host_for(roots_.primary());
	if (!located.host) return;
	auto alive = generation_alive_;
	const int generation = generation_;
	remote_watch_key_ = remote::key_of(files::generic(roots_.primary()));
	remote_watch_ = located.host->watch(located.path, true, [this, alive, generation](std::vector<remote::Change>&& changes) {
		std::vector<std::pair<std::string, int>> list;
		for (const remote::Change& c : changes) list.emplace_back(c.path, static_cast<int>(c.type));
		post_ui([this, alive, generation, list = std::move(list)]() mutable {
			if (alive->load() == generation) on_remote_changes(std::move(list));
		});
	});
}

void Workspace::remote_connected(const std::string& key) {
	if (!remote() || remote::key_of(files::generic(roots_.primary())) != key) return;
	if (!remote_watch_) watch_remote();
	reindex(); // what changed while it was away
}

void Workspace::on_remote_changes(std::vector<std::pair<std::string, int>> changes) {
	const std::optional<remote::Split> root = remote::split_path(roots_.primary());
	if (!root) return;
	bool tree_changed = false;
	for (const auto& [path, type] : changes) {
		const auto kind = static_cast<remote::Change::Type>(type);
		if (kind != remote::Change::Type::Changed) tree_changed = true;
		// an open file changed by another program on the remote: reloaded, or a warning when edited here
		if (kind != remote::Change::Type::Overflow) app_.docs().remote_file_changed(fs::path(remote::join(root->target, path)), kind == remote::Change::Type::Deleted);
	}
	if (tree_changed) reindex_soon(0.4);
}

// replace: the whole index (from the cache or a finished scan); partial: a batch of a scan in progress
void Workspace::apply_index(std::vector<IndexEntry> entries, bool replace, bool partial) {
	profile::Scope apply_time("workspace.apply (UI)");
	if (profile::enabled() && !first_batch_logged_) {
		first_batch_logged_ = true;
		std::fprintf(stderr, "[profile] workspace first entries on screen %.1f ms after the scan began (%zu entries, %s)\n",
			std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - index_started_).count(), entries.size(),
			replace ? "whole index" : "first batch");
	}
	if (replace) {
		++index_revision_;
		entries_ = std::move(entries);
		showing_cache_ = indexing_;
		// later batches append without moving what files_ points to
		entries_.reserve(std::max(entries_.size(), max_entries()));
		rebuild_files();
	} else {
		if (entries_.capacity() < max_entries()) entries_.reserve(max_entries());
		const size_t first = entries_.size();
		for (IndexEntry& e : entries) entries_.push_back(std::move(e));
		append_files(first);
	}
	// the tree, quick open, the count: refreshed at most every batch (~100 ms)
	for (auto& listener : listeners_) listener();
	if (partial) app_.status("Indexing... {} files", files_.size());
}

void Workspace::set_claude_roots(std::vector<fs::path> roots) {
	std::sort(roots.begin(), roots.end());
	roots.erase(std::unique(roots.begin(), roots.end()), roots.end());
	if (roots == claude_roots_) return;
	claude_roots_ = std::move(roots);
	reindex();
}

void Workspace::rebuild_files() {
	files_.clear();
	files_.reserve(entries_.size());
	append_files(0);
}

void Workspace::append_files(size_t first) {
	const bool folders = searched(Scope::Folders), claude = searched(Scope::Claude);
	// a place chosen in PLACES: that place, whatever the scopes (it was chosen to be looked in)
	const bool scoped = !place_scope_key_.empty();
	for (size_t i = first; i < entries_.size(); ++i) {
		const IndexEntry& e = entries_[i];
		if (e.is_dir) continue;
		if (!in_search_scope(e)) continue;
		if (scoped ? in_place_scope(e) : (e.root >= 0 ? folders : claude)) files_.push_back(&e);
	}
}

void Workspace::set_place_scope(const fs::path& folder) {
	std::string key = ed::place_scope_key(roots_, folder);
	if (key == place_scope_key_ && files::same_path(folder, place_scope_)) return;
	place_scope_ = folder;
	place_scope_key_ = std::move(key);
	rebuild_files(); // a filter of the index: no rescan
}

// ---------------------------------------------------------------------------
//  The search scope (workspace/search_scope)
// ---------------------------------------------------------------------------

void Workspace::load_scope() {
	const std::string key = roots_.empty() ? std::string() : files::generic(this->key());
	if (key == scope_key_) return;
	scope_key_ = key;
	scope_ = key.empty() ? scope::SearchScope{} : scope::load(scope::file_for(files::config_dir(), key));
	for (auto& listener : scope_listeners_) listener();
}

std::vector<std::string> Workspace::index_folders() const {
	std::vector<std::string> out;
	if (roots_.multi()) {
		for (const WorkspaceRoot& r : roots_.list()) out.push_back(r.name);
	}
	for (const IndexEntry& e : entries_) {
		if (e.is_dir && e.root >= 0) out.push_back(e.path);
	}
	std::sort(out.begin(), out.end());
	out.erase(std::unique(out.begin(), out.end()), out.end());
	return out;
}

std::vector<std::string> Workspace::top_folders() const {
	std::vector<std::string> out;
	if (roots_.multi()) {
		for (const WorkspaceRoot& r : roots_.list()) out.push_back(r.name);
		return out;
	}
	for (const IndexEntry& e : entries_) {
		if (e.is_dir && e.root >= 0 && e.depth == 0) out.push_back(e.path);
	}
	return out;
}

void Workspace::set_search_scope(scope::SearchScope next) {
	if (next == scope_) return;
	const scope::SearchScope before = std::move(scope_);
	scope_ = std::move(next);
	if (!roots_.empty()) scope::save(scope::file_for(files::config_dir(), files::generic(key())), scope_);
	if (roots_.empty() || remote()) {
		// a remote's index is its server's (it walks everything): the scope filters what is searched
		rebuild_files();
	} else if (indexing_ || scope_scans_ > 0) {
		reindex(); // a scan in progress read with the old scope: read again with the new one
	} else {
		// what went out: dropped from the index (a folder walked before and not now: what is
		// inside it; walking is monotone upward, so an entry stays when its folder is walked)
		const auto walked = [&](const IndexEntry& e) {
			if (e.root < 0) return true;
			const size_t slash = e.path.rfind('/');
			return scope_.walk(slash == std::string::npos ? std::string_view() : std::string_view(e.path).substr(0, slash));
		};
		std::vector<std::string> back_in;
		const bool any_out = std::any_of(entries_.begin(), entries_.end(), [&](const IndexEntry& e) { return !walked(e); });
		if (any_out) {
			std::vector<IndexEntry> kept;
			kept.reserve(std::max(entries_.size(), max_entries()));
			for (IndexEntry& e : entries_) {
				if (walked(e)) kept.push_back(std::move(e));
			}
			entries_ = std::move(kept);
			++index_revision_;
		}
		// what came back: the folders walked now that were not (their content was never read)
		for (const IndexEntry& e : entries_) {
			if (e.is_dir && e.root >= 0 && !skipped_dir(e.path.substr(e.path.rfind('/') + 1)) && scope_.walk(e.path) && !before.walk(e.path))
				back_in.push_back(e.path);
		}
		// several roots: a root that came back
		if (roots_.multi()) {
			for (const WorkspaceRoot& r : roots_.list()) {
				if (scope_.walk(r.name) && !before.walk(r.name)) back_in.push_back(r.name);
			}
		}
		rebuild_files();
		for (auto& listener : listeners_) listener();
		if (!back_in.empty()) scan_subtrees(std::move(back_in));
		else if (any_out) file_index::save(file_index::cache_file(key()), entries_);
	}
	for (auto& listener : scope_listeners_) listener();
	app_.status("{}", scope_.active() ? scope_.chip_text() : std::string("Search scope: every folder"));
}

void Workspace::scan_subtrees(std::vector<std::string> folders) {
	std::vector<file_index::ScanRoot> scan_roots;
	for (const std::string& f : folders) {
		int root = 0;
		if (roots_.multi()) {
			root = -1;
			const std::string name = f.substr(0, f.find('/'));
			for (size_t i = 0; i < roots_.size(); ++i) {
				if (roots_.list()[i].name == name) root = static_cast<int>(i);
			}
		}
		if (root < 0) continue;
		// its children's depth: one more than its slashes (a root of several, "api": 1)
		int depth = 1;
		for (char c : f) depth += c == '/';
		scan_roots.push_back({ absolute(f), f + "/", root, "", depth });
	}
	if (scan_roots.empty()) return;
	++scope_scans_;
	const int generation = generation_;
	auto alive = generation_alive_;
	const size_t room = max_entries() > entries_.size() ? max_entries() - entries_.size() : 0;
	run_async([this, alive, generation, scan_roots = std::move(scan_roots), room, scope = scope_] {
		const auto out_of_scope = [&scope](std::string_view shown) { return scope.active() && !is_absolute_shown(shown) && !scope.walk(shown); };
		auto all = std::make_shared<std::vector<IndexEntry>>();
		file_index::scan(scan_roots, room, &Workspace::skipped_dir, out_of_scope, [&](std::vector<IndexEntry>&& batch) {
			if (alive->load() != generation) return false;
			all->insert(all->end(), std::make_move_iterator(batch.begin()), std::make_move_iterator(batch.end()));
			return true;
		});
		post_ui([this, alive, generation, all] {
			if (alive->load() != generation || scope_scans_ == 0) return; // a full scan took over
			--scope_scans_;
			apply_index(std::move(*all), false, false);
			if (scope_scans_ == 0) file_index::save(file_index::cache_file(key()), entries_);
			app_.status("{} · {} files searched", scope_.active() ? scope_.chip_text() : std::string("Search scope: every folder"), files_.size());
		});
	});
}

void Workspace::set_searched(Scope scope, bool included) {
	bool& flag = searched_[static_cast<size_t>(scope)];
	if (flag == included) return;
	flag = included;
	rebuild_files(); // no rescan: the index has every scope
}

bool Workspace::searches_anything() const {
	return std::any_of(searched_.begin(), searched_.end(), [](bool b) { return b; });
}

void Workspace::open_folder(const fs::path& path) {
	if (remote::is_remote_path(path)) {
		// checked by the remote folder picker (a folder on a connected host): no local look at it
		set_roots(WorkspaceRoots({ fs::path(remote::canonical(files::generic(path))) }), {}, true);
		return;
	}
	if (WorkspaceFile::is_workspace_file(path)) {
		open_workspace_file(path);
		return;
	}
	std::error_code error;
	const fs::path absolute = fs::weakly_canonical(path, error);
	if (error || !fs::is_directory(absolute, error)) {
		app_.status("Not a folder: {}", files::generic(path));
		return;
	}
	set_roots(WorkspaceRoots({ absolute }), {}, true);
}

void Workspace::open_workspace_file(const fs::path& file) {
	std::error_code error;
	const fs::path absolute = fs::weakly_canonical(file, error);
	const std::optional<WorkspaceFile> ws = WorkspaceFile::load(absolute);
	if (!ws) {
		app_.status("Cannot read the workspace file {}", files::generic(file));
		return;
	}
	std::vector<fs::path> folders;
	std::vector<std::string> names;
	for (size_t i = 0; i < ws->folders.size(); ++i) {
		const fs::path f = fs::weakly_canonical(ws->folders[i], error);
		if (fs::is_directory(f, error)) {
			folders.push_back(f);
			names.push_back(ws->names[i]);
		} else {
			app_.status("Workspace folder not found: {}", files::generic(ws->folders[i]));
		}
	}
	if (folders.empty()) return;
	set_roots(WorkspaceRoots(folders, names), absolute, true);
}

void Workspace::add_folder(const fs::path& path) {
	if (remote() || remote::is_remote_path(path)) {
		if (roots_.empty()) open_folder(path);
		else app_.status("Workspaces with several folders on a remote host come in a later phase: open the folder on its own.");
		return;
	}
	std::error_code error;
	const fs::path absolute = fs::weakly_canonical(path, error);
	if (error || !fs::is_directory(absolute, error)) {
		app_.status("Not a folder: {}", files::generic(path));
		return;
	}
	if (roots_.empty()) {
		open_folder(absolute);
		return;
	}
	std::vector<fs::path> folders;
	std::vector<std::string> names;
	for (const WorkspaceRoot& r : roots_.list()) {
		folders.push_back(r.path);
		names.push_back(r.name);
	}
	folders.push_back(absolute);
	WorkspaceRoots next(folders, names);
	if (next.size() == roots_.size()) {
		app_.status("{} is already in the workspace", files::generic(absolute));
		return;
	}
	set_roots(std::move(next), file_, false);
	if (!file_.empty()) save_workspace_as(file_);
	else app_.status("Added {}. The workspace has {} folders: \"Save Workspace As...\" keeps them in a .ced-workspace file.",
		absolute.filename().string(), roots_.size());
}

size_t Workspace::add_folders(const std::vector<fs::path>& paths) {
	if (paths.empty() || remote()) return 0;
	if (roots_.empty()) {
		open_folder(paths.front());
		return add_folders(std::vector<fs::path>(paths.begin() + 1, paths.end())) + 1;
	}
	std::vector<fs::path> folders;
	std::vector<std::string> names;
	for (const WorkspaceRoot& r : roots_.list()) {
		folders.push_back(r.path);
		names.push_back(r.name);
	}
	std::error_code error;
	for (const fs::path& p : paths) {
		const fs::path absolute = fs::weakly_canonical(p, error);
		if (error || !fs::is_directory(absolute, error)) continue;
		if (roots_.root_of(absolute) >= 0 && std::any_of(roots_.list().begin(), roots_.list().end(),
			[&](const WorkspaceRoot& r) { return files::same_path(r.path, absolute); }))
			continue;
		folders.push_back(absolute);
	}
	WorkspaceRoots next(folders, names);
	const size_t added = next.size() - roots_.size();
	if (added == 0) return 0;
	set_roots(std::move(next), file_, false);
	if (!file_.empty()) save_workspace_as(file_);
	return added;
}

void Workspace::set_context_label(std::string label) {
	if (label == context_label_) return;
	context_label_ = std::move(label);
	app_.refresh_chrome();
}

bool Workspace::back_to_project() {
	if (last_project_.empty()) return false;
	std::error_code error;
	if (!fs::exists(last_project_, error)) {
		app_.status("The last project is gone: {}", files::generic(last_project_));
		return false;
	}
	const fs::path project = last_project_;
	if (WorkspaceFile::is_workspace_file(project)) open_workspace_file(project);
	else open_folder(project);
	return true;
}

void Workspace::remove_folder(size_t index) {
	if (index >= roots_.size() || roots_.size() < 2) return;
	std::vector<fs::path> folders;
	std::vector<std::string> names;
	for (size_t i = 0; i < roots_.size(); ++i) {
		if (i == index) continue;
		folders.push_back(roots_.list()[i].path);
		names.push_back(roots_.list()[i].name);
	}
	if (folders.empty()) return; // the last folder of the workspace stays
	// a session's place taken out: it is not added back by itself when the session touches it again
	if (const std::string key = session::session_key_of(file_); !key.empty()) {
		std::vector<fs::path> removed = session::load_removed(key);
		removed.push_back(roots_.list()[index].path);
		session::save_removed(key, removed);
	}
	set_roots(WorkspaceRoots(folders, names), file_, false);
	if (!file_.empty()) save_workspace_as(file_);
}

bool Workspace::save_workspace_as(const fs::path& file) {
	if (roots_.empty()) return false;
	fs::path target = file;
	if (!WorkspaceFile::is_workspace_file(target)) target += WorkspaceFile::kExtension;
	WorkspaceFile out;
	for (const WorkspaceRoot& r : roots_.list()) {
		out.folders.push_back(r.path);
		out.names.push_back(r.name == r.path.filename().string() ? std::string() : r.name);
	}
	// the name the user gave the workspace (WORKSPACES) goes with it: reopened, it is named again
	if (!session::is_session_workspace(target) && app_.workspaces().custom_name()) out.name = app_.workspaces().name();
	if (!out.save(target)) {
		app_.status("Cannot write {}", files::generic(target));
		return false;
	}
	const bool renamed = !files::same_path(file_, target);
	file_ = target;
	// a session's workspace is the editor's own bookkeeping: no message, not a recent file
	if (!session::is_session_workspace(target)) {
		if (renamed) app_.status("Saved the workspace as {}", files::generic(target));
		touch_recent(target);
	}
	app_.refresh_chrome();
	return true;
}

bool Workspace::switch_to(const std::vector<fs::path>& folders, const fs::path& file, const std::string& tabs_key, bool restore_layout) {
	std::vector<fs::path> found;
	std::vector<std::string> names;
	std::error_code error;
	for (const fs::path& f : folders) {
		if (remote::is_remote_path(f)) {
			found.emplace_back(remote::canonical(files::generic(f)));
		} else if (fs::is_directory(f, error)) {
			found.push_back(fs::weakly_canonical(f, error));
		} else {
			app_.status("Workspace folder not found: {}", files::generic(f));
			continue;
		}
		names.emplace_back();
	}
	// the names a .ced-workspace file gives its folders
	if (!file.empty() && !found.empty() && !remote::is_remote_path(found.front())) {
		if (const auto wf = WorkspaceFile::load(file)) {
			for (size_t i = 0; i < found.size(); ++i)
				for (size_t k = 0; k < wf->folders.size() && k < wf->names.size(); ++k)
					if (files::same_path(wf->folders[k], found[i])) names[i] = wf->names[k];
		}
	}
	WorkspaceRoots next = found.empty() ? WorkspaceRoots() : WorkspaceRoots(found, names);
	const fs::path next_file = found.empty() ? fs::path() : file;
	const std::string id = tabs_key;
	switching_to_ = &id;
	restore_layout_ = restore_layout;
	switched_ = false;
	set_roots(std::move(next), next_file, true);
	switching_to_ = nullptr;
	restore_layout_ = true;
	// a switch the user cancelled (unsaved work) leaves the roots and the tabs as they were
	return switched_;
}

void Workspace::set_roots(WorkspaceRoots roots, fs::path file, bool switching) {
	const fs::path old_key = key();
	const fs::path old_tabs = tabs_key();
	// another workspace of WORKSPACES is a change even on the same folders (several workspaces may
	// share a folder, each with its own tabs and sessions)
	const bool other_workspace = switching_to_ && !tabs_key_.empty() && *switching_to_ != tabs_key_;
	const bool project_change = switching && (roots_.empty() || !(roots == roots_) || !files::same_path(file, file_) || other_workspace);
	// another project opened from anywhere (Open Folder, a recent, a link, Back to Project): WORKSPACES
	// decides which of the window's workspaces it is (one with these folders, or a new one) and switches
	// to it, which comes back here
	if (project_change && !switching_to_ && !roots.empty() && app_.workspaces().route_open(roots, file)) return;
	if (project_change) {
		// Claude's projects belong to the workspace being left (its session brings them back)
		claude_roots_.clear();
		searched_ = { true, false }; // the new workspace's come back with its tabs
	}
	// a project left for a session: "Back to Project" returns to it; a project opened: its own name
	const bool session_now = session::is_session_workspace(file);
	if (project_change && !roots_.empty() && !session::is_session_workspace(file_)) last_project_ = old_key;
	if (!session_now) context_label_.clear();
	if (project_change && !roots_.empty()) {
		// the tabs of the workspace being left are kept for when it is opened again
		app_.session().save_tabs(old_tabs);
		if (!app_.docs().close_all()) return; // unsaved work, and the user cancelled
	}
	roots_ = std::move(roots);
	file_ = std::move(file);
	if (switching_to_) {
		tabs_key_ = *switching_to_;
		switched_ = true;
	}
	// the place chosen in PLACES: another project starts with everything; a root added keeps it
	if (project_change) place_scope_.clear();
	place_scope_key_ = ed::place_scope_key(roots_, place_scope_);
	// the workspace's own editor.toml (of its first folder) goes over the user's
	std::error_code error;
	if (!remote() && !roots_.empty() && fs::exists(folder() / "editor.toml", error)) {
		app_.config().load_file(folder() / "editor.toml");
		app_.docs().apply_options();
		app_.keymap().set_mode(app_.config().keymap);
	}
	load_scope(); // this workspace's search scope (before the scan: it skips what is out)
	++generation_; // a scan of the old roots is dropped
	generation_alive_->store(generation_);
	entries_.clear();
	++index_revision_;
	files_.clear();
	app_.explorer().rebuild();
	reindex();
	watch_remote();
	for (auto& listener : changed_listeners_) listener(project_change);
	if (project_change) {
		// the workspace's own tabs; a workspace that has none saved yet: the ones its folder had
		// (before workspaces had ids), so nothing is lost on the way to the new model
		// (only the first one opened takes those: a workspace switched to from another starts on its own)
		if (app_.session().has_tabs(tabs_key()) || tabs_key() == key()) app_.session().restore_tabs(tabs_key(), restore_layout_);
		else if (!other_workspace) app_.session().restore_tabs(key(), restore_layout_);
	}
	app_.refresh_chrome();
	if (roots_.empty()) app_.status("Closed the folder");
	else if (remote()) app_.status("Opened {} on {}", display_name(), remote::split_path(roots_.primary())->target.label());
	else app_.status("Opened {}", display_name());
}

// ---------------------------------------------------------------------------
//  Recent files, most recent first, in the config folder
// ---------------------------------------------------------------------------

void Workspace::load_recents() {
	std::ifstream file(files::config_dir() / "recents.txt");
	std::string line;
	while (recents_.size() < kMaxRecents && std::getline(file, line)) {
		if (!line.empty() && line.back() == '\r') line.pop_back();
		if (!line.empty()) recents_.push_back(line);
	}
}

void Workspace::save_recents() const {
	std::string text;
	for (const auto& r : recents_) text += r + '\n';
	files::write(files::config_dir() / "recents.txt", text);
}

void Workspace::touch_recent(const fs::path& path) {
	const std::string p = files::generic(path);
	std::erase(recents_, p);
	recents_.insert(recents_.begin(), p);
	if (recents_.size() > kMaxRecents) recents_.resize(kMaxRecents);
	save_recents();
}

// Ctrl+Tab in the Odin editor: the previous file, like Alt+Tab
void Workspace::switch_to_recent() {
	const Document* current = app_.docs().current();
	std::error_code error;
	for (const auto& r : recents_) {
		if (current && !current->untitled() && files::same_path(current->path(), r)) continue;
		if (remote::is_uri(r) ? remote::host_for(fs::path(r)).host != nullptr : fs::exists(r, error)) {
			app_.docs().open(r);
			return;
		}
	}
}

void Workspace::shutdown() {
	reindex_timer_.cancel();
	if (remote_watch_)
		if (auto host = remote::host_by_key(remote_watch_key_)) host->unwatch(remote_watch_);
	remote_watch_ = 0;
	if (auto op = std::static_pointer_cast<remote::Op>(remote_op_)) op->cancel();
	++generation_;
	generation_alive_->store(-1);
}

void Workspace::init() {
	load_recents();
	auto& c = app_.commands();
	c.add("workspace.recent", "Open Recent File (not open in a tab)", "", [this] { switch_to_recent(); });
	c.add("workspace.reindex", "Reindex Workspace Files", "", [this] { reindex(); });
	c.add("file.open_folder", "Open Folder (no AI session)...", "Mod+Shift+K", [this] { choose_folder(); });
	c.add("workspace.open_file", "Open Workspace File...", "", [this] {
		ask_path(Ask::OpenFile, "Open a .ced-workspace file", [this](fs::path p) { open_workspace_file(p); });
	});
	c.add("workspace.add_folder", "Add Folder to Workspace...", "", [this] {
		ask_path(Ask::Folder, "Add a folder to the workspace", [this](fs::path p) { add_folder(p); });
	});
	c.add("workspace.remove_folder", "Remove Folder from Workspace...", "", [this] {
		if (!roots_.multi()) {
			app_.status("The workspace has one folder.");
			return;
		}
		if (menu_ != R_INVALID_ID) Rwidget_destroy(menu_);
		menu_ = Rwidget_create(R_WIDGET_MENU);
		for (size_t i = 0; i < roots_.size(); ++i) {
			const Rid item = Rmenu_add_item(menu_, std::format("{}   {}", roots_.list()[i].name, files::generic(roots_.list()[i].path)).c_str());
			Rwidget_set_user_handle(item, reinterpret_cast<void*>(static_cast<uintptr_t>(i + 1)));
			Rmenu_item_set_clicked_callback(item, [](Rid item, void* user_data) {
				auto* self = static_cast<Workspace*>(user_data);
				const size_t index = reinterpret_cast<uintptr_t>(Rwidget_get_user_handle(item)) - 1;
				post_ui([self, index] { self->remove_folder(index); });
			}, this);
		}
		int width = 0, height = 0;
		Rwindow_get_size(app_.window(), &width, &height);
		Rmenu_open(menu_, app_.window(), static_cast<float>(width) * 0.5f - 220.0f, 120.0f);
	});
	c.add("workspace.save_as", "Save Workspace As...", "", [this] {
		if (roots_.empty()) return;
		ask_path(Ask::SaveFile, "Save the workspace", [this](fs::path p) { save_workspace_as(p); });
	});
}

void Workspace::choose_folder() {
	ask_path(Ask::Folder, "Open workspace folder", [this](fs::path p) { open_folder(p); });
}

void Workspace::choose_folder_then(std::function<void(const fs::path&)> done) {
	ask_path(Ask::Folder, "Choose a folder", [done = std::move(done)](fs::path p) {
		if (done && !p.empty()) done(p);
	});
}

void Workspace::ask_path(Ask kind, const std::string& prompt, std::function<void(fs::path)> done) {
	const fs::path start = roots_.empty() || remote() ? files::home() : current_root();
#ifdef __APPLE__
	// Raven has no native file dialogs on macOS and its own browser only takes the
	// folder it shows when nothing is selected: the system panels, through
	// osascript on a worker (the UI stays live)
	auto quote = [](std::string text) {
		for (size_t i = 0; (i = text.find_first_of("\\\"", i)) != std::string::npos; i += 2) text.insert(i, "\\");
		return "\"" + text + "\"";
	};
	const std::string where = " default location (POSIX file " + quote(files::generic(start)) + ")";
	std::string script;
	switch (kind) {
	case Ask::Folder: script = "POSIX path of (choose folder with prompt " + quote(prompt) + where + ")"; break;
	case Ask::OpenFile: script = "POSIX path of (choose file with prompt " + quote(prompt) + where + ")"; break;
	case Ask::SaveFile:
		script = "POSIX path of (choose file name with prompt " + quote(prompt) + " default name " +
			quote(display_name().substr(0, display_name().find(' ')) + WorkspaceFile::kExtension) + where + ")";
		break;
	}
	run_async([script, done = std::move(done)] {
		const ProcessResult result = Process::run({ "osascript", "-e", script }, files::home());
		std::string path = result.out;
		while (!path.empty() && (path.back() == '\n' || path.back() == '\r')) path.pop_back();
		if (!result.started || result.exit_code != 0 || path.empty()) return; // cancelled
		post_ui([done, path] { done(fs::path(path)); });
	});
#else
	RFileDialogDesc desc{};
	const std::string folder = files::generic(start);
	desc.parent = app_.window();
	desc.title = prompt.c_str();
	desc.directory = folder.empty() ? nullptr : folder.c_str();
	static const RFileFilter filter{ "Workspace", "*.ced-workspace" };
	const char* chosen = nullptr;
	const crash::UiWait ui_wait; // a native modal: no hang report while it is open
	switch (kind) {
	case Ask::Folder: chosen = Rfile_dialog_select_folder(&desc); break;
	case Ask::OpenFile:
		desc.filters = &filter;
		desc.filter_count = 1;
		chosen = Rfile_dialog_open(&desc);
		break;
	case Ask::SaveFile: {
		const std::string name = display_name().substr(0, display_name().find(' ')) + WorkspaceFile::kExtension;
		desc.file_name = name.c_str();
		desc.filters = &filter;
		desc.filter_count = 1;
		chosen = Rfile_dialog_save(&desc);
		break;
	}
	}
	if (chosen) done(fs::path(chosen));
#endif
}

} // namespace ed
