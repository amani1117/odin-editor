// The search scope as an AI session's reach (docs/features.md, "Search scope"): where a session runs and
// what else it may work in, the workspace map of its first-turn instructions, the approver's check, the
// files the MCP tools search / find_files look in. The pure side: workspace/scope_reach.
#include "session/sessions.hpp"

#include "app/editor_app.hpp"
#include "core/config.hpp"
#include "core/files.hpp"
#include "editor/document_manager.hpp"
#include "session/session_index.hpp"
#include "workspace/file_index.hpp"
#include "workspace/scope_reach.hpp"
#include "workspace/workspace.hpp"
#include "workspace/workspaces_panel.hpp"

#include <algorithm>

namespace ed {

using session::SessionRecord;

namespace {

std::string clean(const std::string& path) {
	std::string s = files::generic(fs::path(path).lexically_normal());
	while (s.size() > 1 && s.back() == '/') s.pop_back();
	return s;
}

} // namespace

std::optional<Sessions::ScopeOf> Sessions::scope_of_record(const SessionRecord& r) const {
	const std::string folder = r.cwd.empty() ? r.repo : r.cwd;
	if (folder.empty()) return std::nullopt;
	const fs::path cwd(folder);
	if (files::is_remote(cwd)) return std::nullopt;
	std::string id;
	if (app_.workspaces().ready()) id = app_.workspaces().workspace_of(r);
	ScopeOf of;
	if (id.empty() || id == app_.workspaces().active_id()) {
		const Workspace& ws = app_.workspace();
		if (!ws.has_folder() || ws.remote()) return std::nullopt;
		of.roots = ws.roots();
		of.scope = ws.search_scope();
		of.top_folders = ws.top_folders();
		of.workspace_key = files::generic(ws.key());
		of.active = true;
	} else {
		const wslist::Entry* e = app_.workspaces().list().find(id);
		if (!e || e->roots.empty()) return std::nullopt;
		std::vector<fs::path> folders;
		std::vector<std::string> names;
		if (!e->file.empty()) {
			if (const auto f = WorkspaceFile::load(fs::path(e->file))) {
				folders = f->folders;
				names = f->names;
			}
		}
		if (folders.empty())
			for (const std::string& root : e->roots) folders.emplace_back(root);
		of.roots = WorkspaceRoots(folders, names);
		of.workspace_key = files::generic(fs::path(e->file.empty() ? e->roots.front() : e->file));
		of.scope = scope::load(scope::file_for(files::config_dir(), of.workspace_key));
	}
	if (of.roots.root_of(cwd) < 0) return std::nullopt; // a worktree elsewhere, another project: not this scope's
	if (of.top_folders.empty() && !of.roots.multi()) {
		if (const auto it = other_tops_.find(of.workspace_key); it != other_tops_.end()) of.top_folders = it->second;
	}
	if (of.roots.multi()) of.top_folders = scope::root_paths(of.roots);
	return of;
}

std::optional<Sessions::ScopeOf> Sessions::scope_of(const std::string& key) const {
	for (const SessionRecord& r : records_) {
		if (r.key == key) return scope_of_record(r);
	}
	return std::nullopt;
}

void Sessions::apply_reach(SessionRecord& r, bool can_move) {
	const std::optional<ScopeOf> of = scope_of_record(r);
	if (!of || !of->scope.active()) return; // no scope: as it always was
	std::vector<std::string> tops;
	for (const std::string& t : scope::top_in_scope(of->scope, scope::root_paths(of->roots))) tops.push_back(scope::absolute_of(of->roots, t));
	std::string prefer;
	if (can_move && of->active) {
		if (const Document* d = app_.docs().current(); d && !d->path().empty() && !d->remote()) prefer = clean(files::generic(d->path().parent_path()));
	}
	const std::string cwd = clean(r.cwd.empty() ? r.repo : r.cwd);
	const std::optional<scope::Reach> reach = scope::session_reach(tops, cwd, prefer, can_move);
	if (!reach) return;
	if (can_move && reach->cwd != cwd) {
		r.cwd = reach->cwd;
		const fs::path root = session::find_repo_root(fs::path(reach->cwd));
		r.repo = files::generic(root.empty() ? fs::path(reach->cwd) : root);
	}
	r.add_dirs = reach->add_dirs;
}

std::optional<std::string> Sessions::scope_denial(const std::string& key, const std::string& tool, const Json& input, const fs::path& cwd) const {
	if (!app_.config().ai_enforce_scope) return std::nullopt;
	const std::optional<ScopeOf> of = scope_of(key);
	if (!of || !of->scope.active()) return std::nullopt;
	return scope::scope_denial(of->scope, of->roots, tool, input, clean(files::generic(cwd)));
}

std::string Sessions::workspace_map_of(const std::string& key) {
	const std::optional<ScopeOf> of = scope_of(key);
	if (!of || !of->scope.active()) return {};
	std::vector<scope::MapFolder> in;
	std::vector<std::string> missing;
	for (const std::string& t : scope::top_in_scope(of->scope, scope::root_paths(of->roots))) {
		scope::MapFolder f{ scope::absolute_of(of->roots, t), {} };
		if (const auto it = folder_about_.find(f.path); it != folder_about_.end()) f.about = it->second;
		else missing.push_back(f.path);
		in.push_back(std::move(f));
	}
	std::vector<std::string> candidates = of->top_folders;
	for (const scope::Rule& r : of->scope.rules()) candidates.push_back(r.path);
	std::vector<std::string> excluded;
	for (const std::string& e : scope::excluded_folders(of->scope, candidates)) excluded.push_back(scope::absolute_of(of->roots, e));
	const bool tops_known = !of->top_folders.empty() || other_tops_.count(of->workspace_key);
	if (!missing.empty() || !tops_known) read_scope_details(*of, std::move(missing));
	return scope::workspace_map(in, excluded);
}

void Sessions::read_scope_details(const ScopeOf& of, std::vector<std::string> folders) {
	std::erase_if(folders, [&](const std::string& f) { return about_pending_.count("about:" + f) > 0; });
	const bool tops = of.top_folders.empty() && !other_tops_.count(of.workspace_key) && !about_pending_.count("tops:" + of.workspace_key);
	if (folders.empty() && !tops) return;
	for (const std::string& f : folders) about_pending_.insert("about:" + f);
	if (tops) about_pending_.insert("tops:" + of.workspace_key);
	std::weak_ptr<bool> alive = alive_;
	run_async([this, alive, folders, tops, roots = of.roots, key = of.workspace_key] {
		auto about = std::make_shared<std::map<std::string, std::string>>();
		for (const std::string& f : folders) (*about)[f] = scope::folder_about(f);
		auto top_list = std::make_shared<std::vector<std::string>>();
		if (tops) {
			// the root's folders, as the explorer's tree has them (the excluded ones among them)
			for (const std::string& r : scope::root_paths(roots)) {
				for (const fs::directory_entry& d : files::list(fs::path(scope::absolute_of(roots, r)))) {
					std::error_code ec;
					if (!d.is_directory(ec)) continue;
					const std::string name = d.path().filename().string();
					if (name.empty() || name.front() == '.' || file_index::skipped_dir(name)) continue;
					top_list->push_back(r.empty() ? name : r + "/" + name);
				}
			}
		}
		post_ui([this, alive, about, top_list, tops, key] {
			const auto a = alive.lock();
			if (!a || !*a) return;
			for (auto& [f, line] : *about) {
				folder_about_[f] = line;
				about_pending_.erase("about:" + f);
			}
			if (tops) {
				other_tops_[key] = *top_list;
				about_pending_.erase("tops:" + key);
			}
			// the sessions open now get the map with what was read
			std::vector<std::string> keys;
			for (const auto& v : views_)
				if (v && v->valid()) keys.push_back(v->key());
			for (const std::string& k : keys) apply_scope(k);
		});
	});
}

void Sessions::warm_scope_details() {
	const Workspace& ws = app_.workspace();
	if (!ws.has_folder() || ws.remote() || !ws.search_scope().active()) return;
	ScopeOf of;
	of.roots = ws.roots();
	of.scope = ws.search_scope();
	of.top_folders = ws.roots().multi() ? scope::root_paths(ws.roots()) : ws.top_folders();
	of.workspace_key = files::generic(ws.key());
	of.active = true;
	std::vector<std::string> missing;
	for (const std::string& t : scope::top_in_scope(of.scope, scope::root_paths(of.roots))) {
		std::string path = scope::absolute_of(of.roots, t);
		if (!folder_about_.count(path)) missing.push_back(std::move(path));
	}
	if (of.top_folders.empty()) {
		if (const auto it = other_tops_.find(of.workspace_key); it != other_tops_.end()) of.top_folders = it->second;
	}
	read_scope_details(of, std::move(missing));
}

void Sessions::apply_scope(const std::string& key) {
	SessionRecord* r = record(key);
	if (!r) return;
	apply_reach(*r, false);
	session::AgentView* v = view_of(key);
	if (!v || !v->valid()) return;
	v->session().set_add_dirs(r->add_dirs);
	v->session().set_system_prompt(workspace_map_of(key));
}

void Sessions::scope_files(const std::string& key, const fs::path& cwd, std::function<void(std::vector<IndexedFile>, WorkspaceRoots)> done) {
	std::optional<ScopeOf> of;
	if (const std::string k = resolve_session(key, cwd); !k.empty()) of = scope_of(k);
	const Workspace& ws = app_.workspace();
	if (!of || of->active) {
		// the workspace shown: its index (in scope already; .git, node_modules, build folders never in it)
		if (!ws.has_folder()) {
			done({}, {});
			return;
		}
		std::vector<IndexedFile> list;
		list.reserve(ws.entries().size());
		for (const IndexEntry& e : ws.entries()) {
			if (e.is_dir || e.root < 0 || !ws.in_search_scope(e)) continue;
			list.push_back({ e.path, {} });
		}
		done(std::move(list), ws.roots());
		return;
	}
	// another workspace's: its folders read now (what is out of scope never walked)
	std::weak_ptr<bool> alive = alive_;
	run_async([alive, roots = of->roots, sc = of->scope, done = std::move(done)] {
		std::vector<file_index::ScanRoot> scan_roots;
		for (size_t i = 0; i < roots.size(); ++i) {
			const WorkspaceRoot& r = roots.list()[i];
			if (roots.multi()) scan_roots.push_back({ r.path, r.name + "/", static_cast<int>(i), r.name, 1 });
			else scan_roots.push_back({ r.path, "", 0, "", 0 });
		}
		auto list = std::make_shared<std::vector<IndexedFile>>();
		file_index::scan(scan_roots, 300000, &file_index::skipped_dir, [&sc](std::string_view shown) { return sc.active() && !sc.walk(shown); },
			[&](std::vector<IndexEntry>&& batch) {
				for (IndexEntry& e : batch)
					if (!e.is_dir && sc.in_scope(e.path)) list->push_back({ std::move(e.path), {} });
				return true;
			});
		post_ui([alive, list, roots, done] {
			const auto a = alive.lock();
			if (!a || !*a) return;
			done(std::move(*list), roots);
		});
	});
}

} // namespace ed
