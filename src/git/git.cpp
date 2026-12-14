#include "git/git.hpp"
#include "core/process.hpp"
#include "ci/ci_center.hpp"

#include "app/editor_app.hpp"
#include "app/layout.hpp"
#include "core/toast.hpp"
#include "core/modal_panel.hpp"
#include "session/sessions.hpp"
#include "core/profile.hpp"
#include "core/files.hpp"
#include "core/raven.hpp"
#include "core/ui_kit.hpp"
#include "editor/document_manager.hpp"
#include "git/change_gutter.hpp"
#include "git/conflict_view.hpp"
#include "git/diff_view.hpp"
#include "git/git_blame.hpp"
#include "git/git_history.hpp"
#include "git/git_studio.hpp"
#include "remote/host.hpp"
#include "workspace/explorer.hpp"
#include "workspace/workspace.hpp"

#include <algorithm>
#include <chrono>
#include <format>
#include <unordered_map>

namespace ed {

namespace {

std::string trim_line(std::string text) {
	while (!text.empty() && (text.back() == '\n' || text.back() == '\r' || text.back() == ' ')) text.pop_back();
	return text;
}

// the first line of git's message, for the status bar
std::string first_line(const ProcessResult& r) {
	std::string text = r.err.empty() ? r.out : r.err;
	const size_t nl = text.find('\n');
	if (nl != std::string::npos) text.resize(nl);
	return trim_line(text);
}

std::vector<std::string> git_argv(std::vector<std::string> args) {
	// no pager, no colors, paths as they are, never wait for a password prompt
	std::vector<std::string> argv = { "git", "--no-pager", "-c", "color.ui=false", "-c", "core.quotepath=off" };
	argv.insert(argv.end(), std::make_move_iterator(args.begin()), std::make_move_iterator(args.end()));
	return argv;
}

} // namespace

Git::Git(EditorApp& app) : Module(app) {}
Git::~Git() = default;

// ---------------------------------------------------------------------------
//  The serial queue
// ---------------------------------------------------------------------------

void Git::enqueue(Job job) {
	queue_.push_back(std::move(job));
	if (!running_) start_next();
}

void Git::start_next() {
	if (queue_.empty()) {
		running_ = false;
		return;
	}
	running_ = true;
	auto job = std::make_shared<Job>(std::move(queue_.front()));
	queue_.pop_front();
	std::weak_ptr<bool> alive = alive_;
	run_async([this, job, alive] {
		job->work();
		post_ui([this, job, alive] {
			if (alive.expired()) return;
			if (job->done) job->done();
			start_next();
		});
	});
}

void Git::run(std::vector<std::string> args, std::function<void(const ProcessResult&)> done, std::string input) {
	if (root_.empty()) return;
	auto result = std::make_shared<ProcessResult>();
	enqueue({ [result, argv = git_argv(std::move(args)), cwd = root_, input = std::move(input)] { *result = Process::run(argv, cwd, input); },
		[result, done = std::move(done)] {
			if (done) done(*result);
		} });
}

// a command that changes the repository: report, reload what changed on disk, refresh
void Git::run_mutation(std::vector<std::string> args, std::string what) {
	run(std::move(args), [this, what = std::move(what)](const ProcessResult& r) {
		if (!r.started) app_.status("git is not installed or not in PATH.");
		else if (r.exit_code != 0) app_.status("git {} failed: {}", what, first_line(r));
		else app_.status("git {}: {}", what, first_line(r).empty() ? std::string("done") : first_line(r));
		if (studio_) studio_->set_output(r.exit_code == 0 ? what + " ✓" : what + " failed");
		reload_clean_documents();
		refresh();
	});
}

// ---------------------------------------------------------------------------
//  Status
// ---------------------------------------------------------------------------

// The folder whose repository is shown: the one chosen in Git Studio, else the
// root of the current file (several roots may be several repositories).
fs::path Git::target_folder() const {
	const WorkspaceRoots& roots = app_.workspace().roots();
	for (const WorkspaceRoot& r : roots.list()) {
		if (!pinned_.empty() && files::same_path(r.path, pinned_)) return r.path;
	}
	// a repository below a root (~/dev/billing), chosen by show_repo
	if (!pinned_.empty()) {
		for (const auto& [key, snap] : repos_) {
			if (snap && files::same_path(snap->repo.root, pinned_)) return snap->repo.root;
		}
		// below a root but not found by the status engine yet (a workspace that just opened: open_git)
		const std::string pin = files::generic(pinned_);
		for (const WorkspaceRoot& r : roots.list()) {
			const std::string root = files::generic(r.path);
			if (pin.size() > root.size() && pin.starts_with(root) && pin[root.size()] == '/') return pinned_;
		}
	}
	const fs::path& root = app_.workspace().current_root();
	// a folder above several repositories (~/dev): the repository of the current file, as the
	// status engine found it below the folder
	if (const Document* doc = app_.docs().current(); doc && !doc->untitled() && !repos_.empty()) {
		const std::string path = files::generic(doc->path());
		const std::string top = gitstatus::key_of(root);
		const gitstatus::SnapshotPtr* best = nullptr;
		size_t best_size = 0;
		for (const auto& [key, snap] : repos_) {
			if (key.size() > top.size() && key.size() > best_size && path.size() > key.size() && path.starts_with(key) && path[key.size()] == '/' &&
				key.starts_with(top) && key[top.size()] == '/') {
				best = &snap;
				best_size = key.size();
			}
		}
		if (best) return (*best)->repo.root;
	}
	return root;
}

void Git::follow_current() {
	if (!files::same_path(target_folder(), last_folder_)) refresh();
}

void Git::refresh() {
	const fs::path folder = target_folder();
	if (!files::same_path(folder, last_folder_)) {
		// another repository: what is pending belongs to the old one
		last_folder_ = folder;
		++generation_;
		root_.clear();
		status_ = {};
		commits_.clear();
		if (history_) history_->reset();
	}
	// a remote workspace: git runs there (Process routes it through the target's Host, docs/remote.md)
	if (folder.empty()) {
		apply_status({}, {}, {});
		return;
	}
	if (refresh_queued_) {
		refresh_again_ = true;
		return;
	}
	refresh_queued_ = true;
	struct Result {
		fs::path root, git_dir;
		gitmodel::RepoStatus status;
		std::vector<gitmodel::Commit> commits;
		gitmodel::Operation op;
	};
	auto result = std::make_shared<Result>();
	const int generation = generation_;
	sweep_repos(); // the other repositories of the workspace, gated (throttled)
	enqueue({ [result, folder, engine = engine_, previous = expanded_] {
		profile::Scope time("git.status (worker)");
		if (auto repo = gitfiles::locate(folder)) {
			// found from the files git keeps; the status in process (libgit2, else git status), the
			// focused repository's untracked folders file by file
			result->root = repo->root;
			result->git_dir = repo->git_dir;
			engine->add_repo(*repo);
			if (!previous.empty() && !files::same_path(previous, repo->root)) engine->set_expanded(previous, false);
			engine->set_expanded(repo->root, true);
			if (const gitstatus::SnapshotPtr snap = engine->refresh_now(*repo, true); snap && snap->ok) result->status = snap->status;
		} else if (gitfiles::any_git_above(folder)) {
			// a repository only git can describe (core.worktree...)
			const ProcessResult top = Process::run(git_argv({ "rev-parse", "--show-toplevel" }), folder);
			if (!top.started || top.exit_code != 0) return;
			result->root = fs::path(trim_line(top.out));
			const ProcessResult st = Process::run(
				git_argv({ "--no-optional-locks", "status", "--porcelain=v2", "--branch", "-z" }), result->root);
			if (st.exit_code == 0) result->status = gitmodel::parse_status_v2(st.out);
			const ProcessResult gd = Process::run(git_argv({ "rev-parse", "--absolute-git-dir" }), result->root);
			if (gd.exit_code == 0) result->git_dir = fs::path(trim_line(gd.out));
		} else {
			return; // no repository (a folder above several: ~/dev)
		}
		// a merge / rebase / cherry-pick in progress: the files git keeps in its folder (a worktree has its own)
		if (!result->git_dir.empty()) {
			const fs::path dir = result->git_dir;
			const bool remote_dir = is_remote_cwd(dir);
			result->op = gitmodel::detect_operation([&dir, remote_dir](std::string_view name) -> std::optional<std::string> {
				std::string text;
				// a remote one: a read that fails is a file that is not there (one round trip, not two)
				if (remote_dir) return files::read(dir / fs::path(std::string(name)), text) ? std::optional<std::string>(text) : std::nullopt;
				std::error_code error;
				if (!fs::exists(dir / fs::path(std::string(name)), error)) return std::nullopt;
				files::read(dir / fs::path(std::string(name)), text);
				return text;
			});
			gitmodel::Operation& op = result->op;
			if (op.kind == gitmodel::Operation::Kind::Rebase && !op.head_sha.empty()) {
				// onto what: a branch name for the sha ("develop", "origin/develop")
				const ProcessResult n = Process::run(git_argv({ "name-rev", "--name-only", "--no-undefined", op.head_sha }), result->root);
				std::string name = n.exit_code == 0 ? trim_line(n.out) : std::string();
				if (name.starts_with("remotes/")) name = name.substr(8);
				op.incoming = !name.empty() ? name : op.head_sha.substr(0, 7);
			} else if ((op.kind == gitmodel::Operation::Kind::CherryPick || op.kind == gitmodel::Operation::Kind::Revert) && !op.head_sha.empty()) {
				const ProcessResult l = Process::run(git_argv({ "log", "-1", "--format=%h %s", op.head_sha }), result->root);
				if (l.exit_code == 0 && !trim_line(l.out).empty()) op.incoming = trim_line(l.out);
			}
		}
	},
		[this, result, generation] {
			refresh_queued_ = false;
			if (!result->root.empty()) expanded_ = result->root;
			if (generation == generation_) {
				op_ = std::move(result->op);
				git_dir_ = result->git_dir;
				apply_status(result->root, std::move(result->status), std::move(result->commits));
				update_operation_ui();
			}
			if (refresh_again_) {
				refresh_again_ = false;
				refresh();
			}
		} });
}

void Git::apply_status(const fs::path& root, gitmodel::RepoStatus status, std::vector<gitmodel::Commit> commits) {
	profile::Scope time("git.apply (UI)");
	root_ = root;
	status_ = std::move(status);
	commits_ = std::move(commits);

	update_badges();
	app_.refresh_chrome();
	if (studio_) studio_->update();
	if (history_) history_->on_status();
	if (blame_) blame_->on_status();
	if (gutter_) gutter_->on_status();
}

// The explorer's badges and the tabs' colors: the focused repository's status and every other
// repository's the engine knows (paths relative to the workspace; a repository may be above,
// below or beside it)
void Git::update_badges() {
	profile::Scope time("git.badges (UI)");
	const Workspace& ws = app_.workspace();
	std::unordered_map<std::string, char> badges;
	std::unordered_map<std::string, char> by_file; // absolute '/' path -> badge (the open documents)
	auto add = [&](const fs::path& root, const gitmodel::RepoStatus& st) {
		for (const auto& e : st.entries) {
			const char badge = e.badge();
			if (!badge) continue;
			const fs::path file = root / fs::path(e.path);
			by_file[files::generic(file)] = badge;
			const std::string relative = ws.relative(file);
			if (!relative.empty() && relative.front() != '/' && relative.find(':') == std::string::npos) badges[relative] = badge;
		}
	};
	if (!root_.empty()) add(root_, status_);
	const std::string own = root_.empty() ? std::string() : gitstatus::key_of(root_);
	for (const auto& [key, snap] : repos_) {
		if (snap && snap->ok && key != own) add(snap->repo.root, snap->status);
	}
	for (const auto& doc : app_.docs().all()) {
		char badge = 0;
		if (!doc->untitled()) {
			if (const auto it = by_file.find(files::generic(doc->path())); it != by_file.end()) badge = it->second;
		}
		doc->set_git_status(badge);
	}
	app_.explorer().set_git_statuses(std::move(badges));
}

gitstatus::SnapshotPtr Git::repo_status(const fs::path& root) const {
	const auto it = repos_.find(gitstatus::key_of(root));
	return it == repos_.end() ? nullptr : it->second;
}

// the engine's deltas, a burst at a time (one post_ui for all of them)
void Git::apply_repo_deltas() {
	std::vector<gitstatus::SnapshotPtr> list;
	{
		std::lock_guard lock(pending_->mutex);
		list.swap(pending_->list);
		pending_->posted = false;
	}
	bool any = false;
	for (gitstatus::SnapshotPtr& snap : list) {
		gitstatus::SnapshotPtr& slot = repos_[gitstatus::key_of(snap->repo.root)];
		if (slot && slot->when > snap->when) continue; // an older computation arriving late
		slot = std::move(snap);
		any = true;
	}
	if (!any) return;
	update_badges();
	for (const auto& listener : repos_listeners_) listener();
	follow_current(); // the current file's repository may just have been found
}

void Git::sweep_repos() {
	if (!engine_) return;
	const double now = std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
	if (now - last_sweep_ < 2.0) return;
	last_sweep_ = now;
	std::weak_ptr<bool> alive = alive_;
	// a status older than two minutes is computed again whatever the gate says (an edit deep in a
	// tree moves no top-level time); the rest only when their git files or top level moved
	engine_->sweep(std::chrono::minutes(2), [this, alive](bool changed) {
		if (!changed) return; // nothing moved: no timer until the next focus, save or watcher event
		post_ui([this, alive] {
			if (alive.expired()) return;
			// while the window is in front, once more a little later (a build or a checkout still going)
			if (Rwindow_is_active(app_.window())) sweep_timer_.start(5.0, false, [this] { sweep_repos(); });
		});
	});
}

void Git::file_changed(const fs::path& file) {
	if (!engine_) return;
	const std::string path = files::generic(file);
	std::string best;
	for (const gitstatus::RepoInfo& r : engine_->repos()) {
		const std::string key = gitstatus::key_of(r.root);
		if (key.size() > best.size() && path.size() > key.size() && path.starts_with(key) && path[key.size()] == '/') best = key;
	}
	// the focused repository: refresh() computes it
	if (!best.empty() && (root_.empty() || best != gitstatus::key_of(root_))) engine_->request(fs::path(best), gitstatus::Engine::Priority::High, true);
}

// The repositories of the workspace's folders: from <config>/repo-index at once, then scanned
// again in the background (the index rewritten when it changed)
void Git::discover_repos() {
	if (!engine_) return;
	const int generation = ++discovery_generation_;
	std::vector<fs::path> roots;
	for (const WorkspaceRoot& r : app_.workspace().roots().list()) roots.push_back(r.path);
	std::weak_ptr<bool> alive = alive_;
	run_async([this, alive, roots, generation, config = files::config_dir()] {
		profile::Scope time("git.discover (worker)");
		auto publish = [&](std::vector<gitstatus::RepoInfo> list) {
			post_ui([this, alive, generation, list = std::move(list)] {
				if (alive.expired() || generation != discovery_generation_ || !engine_) return;
				engine_->set_repos(list);
				const std::vector<gitstatus::RepoInfo> known = engine_->repos();
				std::erase_if(repos_, [&](const auto& kv) {
					return std::none_of(known.begin(), known.end(), [&](const gitstatus::RepoInfo& r) { return gitstatus::key_of(r.root) == kv.first; });
				});
				update_badges();
				last_sweep_ = -1e9;
				sweep_repos();
			});
		};
		std::vector<gitstatus::RepoInfo> cached, fresh;
		std::vector<std::optional<std::vector<gitstatus::RepoInfo>>> per_root;
		for (const fs::path& root : roots) {
			per_root.push_back(gitstatus::load_index(config, root));
			if (per_root.back()) cached.insert(cached.end(), per_root.back()->begin(), per_root.back()->end());
		}
		if (!cached.empty()) publish(cached);
		for (size_t i = 0; i < roots.size(); ++i) {
			std::vector<gitstatus::RepoInfo> found = gitstatus::discover(roots[i], 2);
			if (!per_root[i] || *per_root[i] != found) gitstatus::save_index(config, roots[i], found);
			fresh.insert(fresh.end(), found.begin(), found.end());
		}
		if (fresh != cached) publish(fresh);
	});
}

void Git::reload_clean_documents() {
	for (const auto& doc : app_.docs().all()) {
		if (!doc->modified() && doc->changed_on_disk()) app_.docs().reload_from_disk(*doc);
	}
}

// ---------------------------------------------------------------------------
//  Operations
// ---------------------------------------------------------------------------

void Git::stage(std::vector<std::string> paths) {
	if (paths.empty()) return;
	std::vector<std::string> args = { "add", "--" };
	args.insert(args.end(), paths.begin(), paths.end());
	run_mutation(std::move(args), "stage");
}

void Git::unstage(std::vector<std::string> paths) {
	if (paths.empty()) return;
	std::vector<std::string> args = { "restore", "--staged", "--" };
	args.insert(args.end(), paths.begin(), paths.end());
	run_mutation(std::move(args), "unstage");
}

void Git::discard(std::vector<std::string> tracked, std::vector<std::string> untracked) {
	const size_t count = tracked.size() + untracked.size();
	if (count == 0) return;
	const std::string what = count == 1 ? (tracked.empty() ? untracked.front() : tracked.front()) : std::format("{} files", count);
	if (!confirm(app_.window(), "Discard changes", "Discard the changes to " + what + "? This cannot be undone.")) return;
	if (!tracked.empty()) {
		std::vector<std::string> args = { "restore", "--worktree", "--" };
		args.insert(args.end(), tracked.begin(), tracked.end());
		run_mutation(std::move(args), "discard");
	}
	if (!untracked.empty()) {
		std::vector<std::string> args = { "clean", "-fdq", "--" };
		args.insert(args.end(), untracked.begin(), untracked.end());
		run_mutation(std::move(args), "delete untracked");
	}
}

void Git::stage_all() { run_mutation({ "add", "-A" }, "stage all"); }
void Git::unstage_all() { run_mutation({ "reset", "-q" }, "unstage all"); }

void Git::commit(const std::string& message) { commit(message, false, false, false); }

void Git::commit(const std::string& message, bool amend, bool signoff, bool then_push) {
	if (!amend && status_.count_staged() == 0 && status_.count_conflicts() == 0) {
		app_.status("Nothing staged to commit.");
		return;
	}
	if (message.find_first_not_of(" \t\r\n") == std::string::npos) {
		app_.status("Write a commit message first.");
		return;
	}
	// the message goes through stdin: no quoting problem, any length
	std::vector<std::string> args = { "commit", "-q", "-F", "-" };
	if (amend) args.push_back("--amend");
	if (signoff) args.push_back("--signoff");
	run(args, [this, then_push](const ProcessResult& r) {
		if (r.exit_code == 0) {
			app_.status("Committed.");
			if (studio_) studio_->clear_message();
			if (then_push) push();
		} else {
			app_.status("git commit failed: {}", first_line(r));
		}
		refresh();
	}, message);
}

void Git::checkout(const std::string& branch, bool remote) {
	if (app_.docs().any_modified() && !confirm(app_.window(), "Switch branch", "Some files have unsaved changes. Switch anyway?")) return;
	if (remote) run_mutation({ "switch", "--track", branch }, "switch to " + branch);
	else run_mutation({ "switch", branch }, "switch to " + branch);
}

void Git::fetch() {
	app_.status("git fetch...");
	run_mutation({ "fetch", "--all", "--prune" }, "fetch");
}

void Git::pull() {
	app_.status("git pull...");
	run_mutation({ "pull", "--no-edit" }, "pull");
}

void Git::push() {
	app_.status("git push...");
	const bool first = status_.upstream.empty() && !status_.branch.empty() && status_.branch != "(detached)";
	std::vector<std::string> args = first ? std::vector<std::string>{ "push", "-u", "origin", status_.branch } : std::vector<std::string>{ "push" };
	const std::string branch = status_.branch;
	const fs::path folder = target_folder();
	run(std::move(args), [this, branch, folder](const ProcessResult& r) {
		if (!r.started) app_.status("git is not installed or not in PATH.");
		else if (r.exit_code != 0) app_.status("git push failed: {}", first_line(r));
		else app_.status("git push: {}", first_line(r).empty() ? std::string("done") : first_line(r));
		if (studio_) {
			studio_->set_output(r.exit_code == 0 ? "push \xE2\x9C\x93" : "push failed");
			// pushed: its merge request is one click away (Git Studio's New MR)
			if (r.exit_code == 0) studio_->show_new_mr(true);
		}
		// a branch the remote did not have: offer to open its merge request
		if (r.started && r.exit_code == 0 && (r.err + r.out).find("[new branch]") != std::string::npos) app_.ci().offer_new_mr(folder, branch);
		reload_clean_documents();
		refresh();
	});
}

void Git::merge_continue() { operation_continue(); }
void Git::merge_abort() { operation_abort(); }

void Git::operation_continue() {
	if (status_.count_conflicts() > 0) {
		app_.status("Resolve the {} conflict(s) first.", status_.count_conflicts());
		return;
	}
	using Kind = gitmodel::Operation::Kind;
	const std::string verb = gitmodel::operation_verb(op_.kind);
	// no editor: git would wait for one (core.editor=true keeps the prepared message)
	switch (op_.kind) {
	case Kind::Rebase: run_mutation({ "-c", "core.editor=true", "rebase", "--continue" }, "rebase continue"); break;
	case Kind::CherryPick: run_mutation({ "-c", "core.editor=true", "cherry-pick", "--continue" }, "cherry-pick continue"); break;
	case Kind::Revert: run_mutation({ "-c", "core.editor=true", "revert", "--continue" }, "revert continue"); break;
	case Kind::Merge:
	case Kind::None: {
		// the message of Git Studio's box when one was written, else git's prepared one
		const std::string typed = studio_ ? studio_->message() : std::string();
		if (typed.find_first_not_of(" \t\r\n") != std::string::npos) {
			run({ "commit", "-q", "-F", "-" }, [this](const ProcessResult& r) {
				app_.status(r.exit_code == 0 ? std::string("Merge committed.") : "git commit failed: " + first_line(r));
				if (r.exit_code == 0 && studio_) studio_->clear_message();
				reload_clean_documents();
				refresh();
			}, typed);
		} else {
			run_mutation({ "commit", "--no-edit", "-q" }, "merge continue");
		}
		break;
	}
	}
}

void Git::operation_abort() {
	using Kind = gitmodel::Operation::Kind;
	const std::string verb = op_.kind == Kind::None ? std::string("merge") : std::string(gitmodel::operation_verb(op_.kind));
	if (!confirm(app_.window(), "Abort " + verb, "Abort the " + verb + " and go back to the state before it? Resolutions made so far are lost.")) return;
	run_mutation({ verb, "--abort" }, verb + " abort");
}

std::string Git::operation_line() const {
	const int conflicts = status_.count_conflicts();
	if (!op_.active() && conflicts == 0) return {};
	return gitmodel::describe_operation(op_, status_.branch, conflicts);
}

std::string Git::next_conflict(const std::string& path) const {
	bool after = path.empty();
	std::string first;
	for (const auto& e : status_.entries) {
		if (!e.conflicted()) continue;
		if (first.empty()) first = e.path;
		if (after && e.path != path) return e.path;
		if (e.path == path) after = true;
	}
	return first == path ? std::string() : first;
}

void Git::resolve(const std::string& path) {
	// no file named: the list of them (IntelliJ's Conflicts dialog)
	if (path.empty() && !next_conflict({}).empty()) {
		show_conflicts();
		return;
	}
	const std::string target = !path.empty() ? path : next_conflict({});
	if (target.empty()) {
		if (op_.active()) app_.status("No conflict left: {} can continue (Git Studio › Continue).", gitmodel::operation_verb(op_.kind));
		else app_.status("No conflict to resolve.");
		return;
	}
	// the resolver takes the editor: Git Studio steps aside unless pinned
	ModalPanel& studio = app_.layout().panel(ToolPanel::Git);
	if (studio.visible() && !studio.pinned()) studio.close();
	open_conflicts(target);
}

bool Git::open_if_conflicted(const fs::path& file) {
	if (root_.empty()) return false;
	const std::string rel = files::relative_to(file, root_);
	if (rel.empty() || rel.starts_with("..")) return false;
	for (const auto& e : status_.entries) {
		if (e.conflicted() && e.path == rel) {
			resolve(rel);
			return true;
		}
	}
	return false;
}

void Git::resolve_in(const fs::path& folder) {
	pinned_ = folder;
	resolve_after_refresh_ = true;
	refresh();
}

void Git::show_repo(const fs::path& folder, std::function<void()> then) {
	pinned_ = folder;
	after_refresh_ = std::move(then);
	refresh();
}

void Git::ask_claude() {
	std::vector<std::string> list;
	for (const auto& e : status_.entries) {
		if (e.conflicted()) list.push_back(e.path + " (" + gitmodel::conflict_kind(e) + ")");
	}
	if (list.empty()) {
		app_.status("No conflict to resolve.");
		return;
	}
	std::string text = std::format("{} in {}. Resolve the conflicts in these files, keeping the intent of both sides; ",
		operation_line(), files::generic(root_));
	text += "explain each choice briefly, stage the files with git add, but do not continue or commit the " +
		std::string(op_.active() ? gitmodel::operation_verb(op_.kind) : "merge") + " (I will):\n";
	for (const auto& l : list) text += "- " + l + "\n";
	if (!app_.sessions().draft(text)) app_.status("Open an AI session first (AI: New Session...).");
}

void Git::update_operation_ui() {
	const std::string line = operation_line();
	const int conflicts = status_.count_conflicts();
	if (const Rid item = app_.widget("status.gitop"); item != R_INVALID_ID) {
		set_visible(item, !line.empty());
		if (!line.empty()) Rbutton_set_text(item, ("\xE2\x9A\xA0 " + line).c_str());
	}
	if (studio_) studio_->set_operation(line, op_, conflicts);
	if (conflict_list_ && conflict_list_->visible()) conflict_list_->refresh();
	// once per operation with conflicts: a toast where the user is
	const std::string key = files::generic(root_) + "|" + gitmodel::operation_verb(op_.kind) + "|" + op_.head_sha + "|" + std::to_string(op_.step);
	if (conflicts > 0 && key != toasted_) {
		toasted_ = key;
		app_.toast().show(Toast::Kind::Info, line, "Resolve", [this] { resolve(); }, 12.0);
	}
	if (conflicts == 0) toasted_.clear();
	if (resolve_after_refresh_) {
		resolve_after_refresh_ = false;
		resolve();
	}
	if (after_refresh_) {
		auto then = std::move(after_refresh_);
		after_refresh_ = nullptr;
		then();
	}
	// git changes its own folder (index, MERGE_HEAD, rebase-merge/) without touching the work tree:
	// watched, so a merge started in a terminal shows at once
	if (!git_dir_.empty() && is_remote_cwd(git_dir_) && !files::same_path(git_dir_ / "index", watched_)) {
		// on a remote: the server watches the git folder and pushes its changes (no polling)
		watched_ = git_dir_ / "index";
		if (watcher_) watcher_->stop();
		stop_remote_watch();
		const remote::Located at = remote::host_for(git_dir_);
		if (at.host) {
			std::weak_ptr<bool> alive = alive_;
			remote_watch_host_ = at.host;
			remote_watch_ = at.host->watch(at.path, false, [this, alive](std::vector<remote::Change>&& changes) {
				bool relevant = false;
				for (const remote::Change& c : changes) {
					const std::string name = fs::path(c.path).filename().string();
					// a lock comes and goes around every write: the write itself is the change
					relevant = relevant || c.type == remote::Change::Type::Overflow || !name.ends_with(".lock");
				}
				if (!relevant) return;
				post_ui([this, alive] {
					if (alive.expired()) return;
					watch_timer_.start(0.4, false, [this] { refresh(); });
				});
			});
		}
	} else if (!git_dir_.empty() && !is_remote_cwd(git_dir_) && !files::same_path(git_dir_ / "index", watched_)) {
		stop_remote_watch();
		watched_ = git_dir_ / "index";
		if (!watcher_) watcher_ = std::make_unique<FileWatcher>();
		watcher_->stop();
		watcher_->ignore_attributes(true); // git reading the index (its access time) is no change
		std::weak_ptr<bool> alive = alive_;
		watcher_->start(watched_, [this, alive] {
			post_ui([this, alive] {
				if (alive.expired()) return;
				watch_timer_.start(0.4, false, [this] { refresh(); });
			});
		});
	}
}

void Git::stop_remote_watch() {
	if (remote_watch_host_ && remote_watch_) remote_watch_host_->unwatch(remote_watch_);
	remote_watch_ = 0;
	remote_watch_host_.reset();
}

void Git::load_branches(std::function<void(std::vector<gitmodel::Branch>)> done) {
	run({ "for-each-ref", "--sort=-committerdate", "--format=%(refname)%1f%(HEAD)", "refs/heads", "refs/remotes" },
		[done = std::move(done)](const ProcessResult& r) { done(gitmodel::parse_branches(r.out)); });
}

void Git::open_diff(const std::string& path, bool staged, bool untracked) { diffs_->open(path, staged, untracked); }

void Git::open_conflicts(const std::string& path) { conflicts_->open(path); }

void Git::show_conflicts() {
	ModalPanel& studio = app_.layout().panel(ToolPanel::Git);
	if (studio.visible() && !studio.pinned()) studio.close();
	if (conflict_list_) conflict_list_->open();
}

std::string Git::repo_relative_of_current(int* line) const {
	Document* doc = app_.docs().current();
	if (!doc || doc->untitled() || root_.empty()) return {};
	if (line) *line = doc->cursor().line;
	return files::relative_to(doc->path(), root_);
}

void Git::blame_current_line() {
	int line = 0;
	const std::string path = repo_relative_of_current(&line);
	if (path.empty()) {
		app_.status("Blame: the current file is not in a repository.");
		return;
	}
	const std::string range = std::format("{},{}", line + 1, line + 1);
	run({ "blame", "--porcelain", "-L", range, "--", path }, [this, line](const ProcessResult& r) {
		const auto blame = r.exit_code == 0 ? gitmodel::parse_blame_line(r.out) : std::nullopt;
		if (!blame) app_.status("Blame: {}", first_line(r).empty() ? "not committed yet" : first_line(r));
		else if (blame->hash.find_first_not_of('0') == std::string::npos) app_.status("Ln {}: not committed yet", line + 1);
		else app_.status("Ln {}: {} · {} · {} — {}", line + 1, blame->author, blame->date, blame->hash, blame->summary);
	});
}

// ---------------------------------------------------------------------------
//  Module
// ---------------------------------------------------------------------------

void Git::init() {
	// the status engine's workers wait (no CPU) until asked; their deltas come here in bursts
	engine_ = std::make_shared<gitstatus::Engine>();
	{
		std::weak_ptr<bool> alive = alive_;
		engine_->set_listener([this, alive, pending = pending_](const std::vector<gitstatus::SnapshotPtr>& changed) {
			{
				std::lock_guard lock(pending->mutex);
				pending->list.insert(pending->list.end(), changed.begin(), changed.end());
				if (pending->posted) return;
				pending->posted = true;
			}
			post_ui([this, alive] {
				if (!alive.expired()) apply_repo_deltas();
			});
		});
	}
	studio_ = std::make_unique<GitStudio>(app_, *this);
	diffs_ = std::make_unique<DiffView>(app_, *this);
	conflicts_ = std::make_unique<ConflictView>(app_, *this);
	conflict_list_ = std::make_unique<ConflictList>(app_, *this, *conflicts_);
	history_ = std::make_unique<GitHistory>(app_, *this);
	blame_ = std::make_unique<GitBlame>(app_, *this);
	gutter_ = std::make_unique<ChangeGutter>(app_, *this);
	studio_->init();
	diffs_->init();
	conflicts_->init();
	history_->init();

	// another workspace: the repositories of the new one (open tabs' blame and marks go with the old)
	app_.workspace().on_changed([this](bool switched) {
		if (switched) {
			pinned_.clear();
			if (blame_) blame_->reset();
			if (gutter_) gutter_->reset();
		}
		discover_repos();
		refresh();
	});
	discover_repos();

	auto& c = app_.commands();
	auto repo = [this] { return in_repo(); };
	c.add("git.choose_repo", "Git: Choose Repository...", "", [this] { choose_repo(); });
	c.add("git.refresh", "Git: Refresh", "", [this] { refresh(); });
	c.add("git.commit", "Git: Commit", "Mod+Enter", [this] {
		if (studio_) commit(studio_->message(), studio_->amend(), studio_->signoff(), false);
	}, repo);
	c.add("git.commit_push", "Git: Commit and Push", "", [this] {
		if (studio_) commit(studio_->message(), studio_->amend(), studio_->signoff(), true);
	}, repo);
	c.add("git.view.changes", "Git Studio: Changes", "", [this] {
		if (studio_) studio_->show_changes();
	}, repo);
	c.add("git.stage_all", "Git: Stage All", "", [this] { stage_all(); }, repo);
	c.add("git.unstage_all", "Git: Unstage All", "", [this] { unstage_all(); }, repo);
	c.add("git.fetch", "Git: Fetch", "", [this] { fetch(); }, repo);
	c.add("git.pull", "Git: Pull", "", [this] { pull(); }, repo);
	c.add("git.push", "Git: Push", "", [this] { push(); }, repo);
	c.add("git.new_mr", "Git: New Merge Request of This Branch\xE2\x80\xA6", "", [this] { app_.ci().new_mr(target_folder()); }, repo);
	c.add("git.checkout", "Git: Switch Branch...", "", [this] { studio_->open_branch_picker(); }, repo);
	c.add("git.merge_continue", "Git: Continue Merge / Rebase / Cherry-pick", "", [this] { operation_continue(); }, repo);
	c.add("git.merge_abort", "Git: Abort Merge / Rebase / Cherry-pick", "", [this] { operation_abort(); }, repo);
	c.add("git.resolve", "Git: Resolve Conflicts...", "", [this] { resolve(); }, repo);
	c.add("git.merge_next", "Git: Merge the Next Conflicted File...", "", [this] {
		const std::string next = next_conflict({});
		if (next.empty()) app_.status("No conflict to resolve.");
		else open_conflicts(next);
	}, repo);
	c.add("git.ask_claude", "Git: Ask the Agent to Resolve the Conflicts", "", [this] { ask_claude(); }, repo);
	c.add("git.diff_file", "Git: Diff Current File", "", [this] {
		const std::string path = repo_relative_of_current(nullptr);
		if (path.empty()) return;
		for (const auto& e : status_.entries) {
			if (e.path != path) continue;
			if (e.conflicted()) resolve(path);
			else open_diff(path, !e.modified() && e.staged(), e.untracked());
			return;
		}
		app_.status("{} has no changes.", path);
	}, repo);
	c.add("git.blame_toggle", "Git: Toggle Blame", "Mod+Alt+L", [this] { blame_->toggle(); }, repo);
	c.add("git.blame_line", "Git: Blame Current Line", "", [this] { blame_->show_line_details(); }, repo);
	c.add("git.blame_commit", "Git: Show Commit of Current Line", "", [this] { blame_->open_line_commit(); }, repo);
	c.add("git.stage_selected", "Git: Stage Selection", "", [this] { studio_->stage_selection(); }, repo);
	c.add("git.unstage_selected", "Git: Unstage Selection", "", [this] { studio_->unstage_selection(); }, repo);
	c.add("git.discard_selected", "Git: Discard Selection", "", [this] { studio_->discard_selection(); }, repo);
	c.add("git.diff_selected", "Git: Diff Selection", "", [this] { studio_->diff_selection(); }, repo);
}

void Git::shutdown() {
	stop_remote_watch();
	alive_.reset();
	queue_.clear();
	sweep_timer_.cancel();
	if (engine_) engine_->set_listener({}); // workers of other modules may still hold it
}

// Several roots: which one Git Studio shows (else it follows the current file).
void Git::choose_repo() {
	const WorkspaceRoots& roots = app_.workspace().roots();
	if (!roots.multi()) {
		app_.status("The workspace has one folder.");
		return;
	}
	if (repo_menu_ != R_INVALID_ID) Rwidget_destroy(repo_menu_);
	repo_menu_ = Rwidget_create(R_WIDGET_MENU);
	auto add = [this](const std::string& text, size_t value) {
		const Rid item = Rmenu_add_item(repo_menu_, text.c_str());
		Rwidget_set_user_handle(item, reinterpret_cast<void*>(static_cast<uintptr_t>(value)));
		Rmenu_item_set_clicked_callback(item, [](Rid item, void* user_data) {
			auto* self = static_cast<Git*>(user_data);
			const size_t value = reinterpret_cast<uintptr_t>(Rwidget_get_user_handle(item));
			post_ui([self, value] {
				const WorkspaceRoots& rs = self->app_.workspace().roots();
				self->pinned_ = value == 0 || value > rs.size() ? fs::path() : rs.list()[value - 1].path;
				self->refresh();
			});
		}, this);
	};
	add("Follow the current file", 0);
	for (size_t i = 0; i < roots.size(); ++i) add(roots.list()[i].name + "   " + files::generic(roots.list()[i].path), i + 1);
	float x = 0, y = 0;
	Rwindow_get_mouse_position(app_.window(), &x, &y);
	Rmenu_open(repo_menu_, app_.window(), x, y);
}

} // namespace ed
