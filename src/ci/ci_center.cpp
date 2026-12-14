#include "ci/ci_center.hpp"
#include "ci/ci_cli.hpp"
#include "ci/mr_sheet.hpp"
#include "core/signals.hpp"
#include "daemon/ci_fetch.hpp"

#include "app/editor_app.hpp"
#include "session/agent_protocol.hpp"
#include "session/builds.hpp"
#include "session/chat_view.hpp"
#include "session/session_model.hpp"
#include "session/sessions.hpp"
#include "session/changes_tree.hpp"
#include "core/appearance.hpp"
#include "core/avatar.hpp"
#include "core/config.hpp"
#include "core/files.hpp"
#include "core/modal_panel.hpp"
#include "git/diff_preview.hpp"
#include "git/diff_view.hpp"
#include "core/process.hpp"
#include "core/toast.hpp"
#include "core/ui_kit.hpp"
#include "editor/document.hpp"
#include "editor/document_manager.hpp"
#include "features/palette.hpp"
#include "git/git.hpp"
#include "remote/host.hpp"
#include "remote/target.hpp"
#include "team/team.hpp"
#include "workspace/workspace.hpp"
#include "workspace/workspace_roots.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <format>
#include <fstream>
#include <map>
#include <mutex>
#include <sstream>

namespace ed {

namespace {

using ci::Forge;
using ci::Node;
using ci::Status;

constexpr double kMinInterval = 5.0, kMaxInterval = 60.0;
constexpr double kFindFor = 180.0; // a push without a pipeline after 3 minutes: none comes
constexpr size_t kLogKeep = 2u << 20; // a job's log kept: its last 2 MB
constexpr size_t kEnrich = 15;     // MRs whose approvals / threads / pipeline are read for the list

double epoch() {
	using namespace std::chrono;
	return duration<double>(system_clock::now().time_since_epoch()).count();
}

std::string lower(std::string_view s) {
	std::string out(s);
	std::transform(out.begin(), out.end(), out.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
	return out;
}

std::string trimmed(std::string s) {
	while (!s.empty() && (s.back() == '\n' || s.back() == '\r' || s.back() == ' ')) s.pop_back();
	while (!s.empty() && (s.front() == ' ' || s.front() == '\n')) s.erase(0, 1);
	return s;
}

std::string first_line(const std::string& s, size_t max = 120) {
	std::string line = trimmed(s.substr(0, s.find('\n')));
	if (line.size() > max) line = line.substr(0, max - 1) + "\xE2\x80\xA6";
	return line;
}

std::string generic(const fs::path& p) {
	std::string s = files::generic(p);
	while (s.size() > 1 && s.back() == '/') s.pop_back();
	return s;
}

// ---- the CLIs (worker threads only) ----

std::mutex g_hosts_mutex;
bool g_hosts_read = false;
std::vector<std::string> g_gitlab_hosts, g_github_hosts;

// a status as GitLab's icons show it
RichList::Icon icon_of(Status s, bool warnings = false) {
	using I = RichList::Icon;
	switch (s) {
	case Status::Success: return warnings ? I::Warning : I::Passed;
	case Status::Failed: return I::Failed;
	case Status::Running: return I::Running;
	case Status::Pending: case Status::Waiting: return I::Pending;
	case Status::Created: return I::Created;
	case Status::Manual: return I::Manual;
	case Status::Scheduled: return I::Scheduled;
	case Status::Skipped: return I::Skipped;
	case Status::Canceled: return I::Canceled;
	default: return I::Created;
	}
}

std::string env(const char* name) {
	const char* v = std::getenv(name);
	return v ? std::string(v) : std::string();
}

std::string read_file(const fs::path& p) {
	std::ifstream in(p, std::ios::binary);
	if (!in) return {};
	std::ostringstream s;
	s << in.rdbuf();
	return s.str();
}

void read_hosts() {
	std::lock_guard lock(g_hosts_mutex);
	if (g_hosts_read) return;
	g_hosts_read = true;
	const fs::path home = files::home();
	std::vector<fs::path> glab, gh;
	if (const std::string d = env("GLAB_CONFIG_DIR"); !d.empty()) glab.push_back(fs::path(d) / "config.yml");
	if (const std::string d = env("GH_CONFIG_DIR"); !d.empty()) gh.push_back(fs::path(d) / "hosts.yml");
	if (const std::string x = env("XDG_CONFIG_HOME"); !x.empty()) {
		glab.push_back(fs::path(x) / "glab-cli" / "config.yml");
		gh.push_back(fs::path(x) / "gh" / "hosts.yml");
	}
	glab.push_back(home / ".config" / "glab-cli" / "config.yml");
	gh.push_back(home / ".config" / "gh" / "hosts.yml");
#ifdef _WIN32
	if (const std::string a = env("APPDATA"); !a.empty()) {
		glab.push_back(fs::path(a) / "glab-cli" / "config.yml");
		gh.push_back(fs::path(a) / "GitHub CLI" / "hosts.yml");
	}
	if (const std::string l = env("LOCALAPPDATA"); !l.empty()) glab.push_back(fs::path(l) / "glab-cli" / "config.yml");
#elif defined(__APPLE__)
	glab.push_back(home / "Library" / "Application Support" / "glab-cli" / "config.yml");
#endif
	for (const fs::path& p : glab) {
		for (std::string& h : ci::config_hosts(read_file(p))) g_gitlab_hosts.push_back(std::move(h));
	}
	for (const fs::path& p : gh) {
		for (std::string& h : ci::config_hosts(read_file(p))) g_github_hosts.push_back(std::move(h));
	}
	if (const std::string h = env("GITLAB_HOST"); !h.empty()) g_gitlab_hosts.push_back(lower(ci::parse_remote("https://" + h + "/x/y").host));
}

// the remote's url from a repository's config file ("[remote \"origin\"]" first, else the first one)
// git's config indents with tabs
std::string blank_trimmed(std::string_view v) {
	while (!v.empty() && std::isspace(static_cast<unsigned char>(v.front()))) v.remove_prefix(1);
	while (!v.empty() && std::isspace(static_cast<unsigned char>(v.back()))) v.remove_suffix(1);
	return std::string(v);
}

std::string remote_url(const fs::path& common_dir) {
	std::istringstream in(read_file(common_dir / "config"));
	std::string section, first, origin;
	for (std::string line; std::getline(in, line);) {
		const std::string t = blank_trimmed(line);
		if (t.empty() || t[0] == '#' || t[0] == ';') continue;
		if (t[0] == '[') {
			section = t;
			continue;
		}
		if (!section.starts_with("[remote \"")) continue;
		const size_t eq = t.find('=');
		if (eq == std::string::npos || blank_trimmed(t.substr(0, eq)) != "url") continue;
		const std::string url = blank_trimmed(t.substr(eq + 1));
		if (section == "[remote \"origin\"]" && origin.empty()) origin = url;
		if (first.empty()) first = url;
	}
	return origin.empty() ? first : origin;
}

// a folder's repository, read from the files git keeps (no git process: ~/dev with 80
// repositories is 80 reads, not 300 processes). The folder or the nearest one above with .git
// A repository on a remote (docs/remote.md, phase 2): git and the remote's glab / gh configs are
// asked there (worker thread: Process and files route to the target's Host)
std::optional<CiCenter::Repo> read_remote_repo(const fs::path& dir) {
	const ProcessResult rp = Process::run({ "git", "rev-parse", "--show-toplevel", "--abbrev-ref", "HEAD", "--git-dir", "--git-common-dir" }, dir);
	if (!rp.started || rp.exit_code != 0) return std::nullopt;
	std::vector<std::string> lines;
	std::istringstream in(rp.out);
	for (std::string line; std::getline(in, line);) lines.push_back(blank_trimmed(line));
	if (lines.size() < 4) return std::nullopt;
	CiCenter::Repo r;
	r.dir = fs::path(lines[0]);
	r.branch = lines[1].empty() ? std::string("HEAD") : lines[1];
	r.worktree = lines[2] != lines[3] && fs::path(lines[2]).filename() != ".git";
	std::string url;
	const ProcessResult urls = Process::run({ "git", "config", "--get-regexp", "^remote\\..*\\.url$" }, r.dir);
	std::istringstream ul(urls.out);
	for (std::string line; std::getline(ul, line);) {
		const size_t sp = line.find(' ');
		if (sp == std::string::npos) continue;
		if (line.starts_with("remote.origin.url ") || url.empty()) url = blank_trimmed(line.substr(sp + 1));
		if (line.starts_with("remote.origin.url ")) break;
	}
	// the remote's own self-hosted GitLab / GitHub hosts (its glab / gh are the ones that run)
	std::vector<std::string> gitlab_hosts, github_hosts;
	{
		std::lock_guard lock(g_hosts_mutex);
		gitlab_hosts = g_gitlab_hosts;
		github_hosts = g_github_hosts;
	}
	if (const std::optional<remote::Split> s = remote::split_path(dir)) {
		static std::mutex mutex;
		static std::map<std::string, std::pair<std::vector<std::string>, std::vector<std::string>>> by_target;
		std::unique_lock lock(mutex);
		auto it = by_target.find(s->target.key());
		if (it == by_target.end()) {
			lock.unlock();
			std::pair<std::vector<std::string>, std::vector<std::string>> hosts;
			const std::shared_ptr<remote::Host> host = remote::host_by_key(s->target.key());
			const std::string home = host ? host->home() : std::string();
			if (!home.empty()) {
				std::string text;
				if (files::read(fs::path(remote::join(s->target, home + "/.config/glab-cli/config.yml")), text)) hosts.first = ci::config_hosts(text);
				text.clear();
				if (files::read(fs::path(remote::join(s->target, home + "/.config/gh/hosts.yml")), text)) hosts.second = ci::config_hosts(text);
			}
			lock.lock();
			it = by_target.emplace(s->target.key(), std::move(hosts)).first;
		}
		gitlab_hosts.insert(gitlab_hosts.end(), it->second.first.begin(), it->second.first.end());
		github_hosts.insert(github_hosts.end(), it->second.second.begin(), it->second.second.end());
	}
	r.remote = ci::parse_remote(url, gitlab_hosts, github_hosts);
	r.name = r.dir.filename().string();
	return r;
}

std::optional<CiCenter::Repo> read_repo(const fs::path& dir) {
	read_hosts();
	if (is_remote_cwd(dir)) return read_remote_repo(dir);
	std::error_code error;
	if (dir.empty() || !fs::is_directory(dir, error)) return std::nullopt;
	fs::path top = fs::absolute(dir, error);
	std::optional<GitLocation> where;
	for (int up = 0; up < 40 && !top.empty(); ++up) {
		if (fs::exists(top / ".git", error) && (where = git_location(top))) break;
		const fs::path parent = top.parent_path();
		if (parent == top) break;
		top = parent;
	}
	if (!where) return std::nullopt;
	CiCenter::Repo r;
	r.dir = top;
	r.branch = where->branch.empty() ? std::string("HEAD") : where->branch;
	r.worktree = where->worktree;
	const std::string url = remote_url(where->common_dir);
	{
		std::lock_guard lock(g_hosts_mutex);
		r.remote = ci::parse_remote(url, g_gitlab_hosts, g_github_hosts);
	}
	r.name = r.dir.filename().string();
	return r;
}

std::vector<std::string> cli_argv(const CiCenter::Repo& repo, std::vector<std::string> args) {
	std::vector<std::string> argv{ ci::forge_cli(repo.remote.forge) };
	if (repo.remote.forge == Forge::GitLab && !args.empty() && args[0] == "api" && !repo.remote.host.empty()) {
		args.insert(args.begin() + 1, { "--hostname", repo.remote.host });
	}
	argv.insert(argv.end(), args.begin(), args.end());
	return argv;
}

ProcessResult cli(const CiCenter::Repo& repo, std::vector<std::string> args) { return Process::run(cli_argv(repo, std::move(args)), repo.dir); }

// "-R host/owner/repo" for gh (github.com: owner/repo)
std::vector<std::string> gh_repo(const CiCenter::Repo& repo, const std::string& path = {}) {
	const std::string p = path.empty() ? repo.remote.path : path;
	return { "-R", repo.remote.host == "github.com" || repo.remote.host.empty() ? p : repo.remote.host + "/" + p };
}

std::string cli_error(const ProcessResult& r, const CiCenter::Repo& repo) {
	if (!r.started) {
		return repo.remote.forge == Forge::GitLab ? "glab is not installed (https://gitlab.com/gitlab-org/cli), or not on the PATH."
												  : "gh is not installed (https://cli.github.com), or not on the PATH.";
	}
	std::string e = trimmed(r.err.empty() ? r.out : r.err);
	if (e.size() > 600) e = e.substr(0, 600) + "\xE2\x80\xA6";
	if (lower(e).find("auth") != std::string::npos || lower(e).find("401") != std::string::npos || lower(e).find("not logged") != std::string::npos)
		e += std::format("\n\nLog in once in a terminal: {} auth login{}", ci::forge_cli(repo.remote.forge),
			repo.remote.host.empty() || repo.remote.host == "gitlab.com" || repo.remote.host == "github.com" ? std::string() : " --hostname " + repo.remote.host);
	return e.empty() ? std::format("{} exited with code {}", ci::forge_cli(repo.remote.forge), r.exit_code) : e;
}

std::optional<Json> gl_get(const CiCenter::Repo& repo, const std::string& endpoint, std::string* error = nullptr) {
	const ProcessResult r = cli(repo, { "api", endpoint });
	if (!r.started || r.exit_code != 0) {
		if (error) *error = cli_error(r, repo);
		return std::nullopt;
	}
	auto j = Json::parse(r.out);
	if (!j && error) *error = "glab api answered something that is not JSON.";
	return j;
}

std::optional<Json> gh_json(const CiCenter::Repo& repo, std::vector<std::string> args, std::string* error = nullptr) {
	const ProcessResult r = cli(repo, std::move(args));
	if (!r.started || r.exit_code != 0) {
		if (error) *error = cli_error(r, repo);
		return std::nullopt;
	}
	auto j = Json::parse(r.out);
	if (!j && error) *error = "gh answered something that is not JSON.";
	return j;
}

std::string url_param(std::string_view s) {
	std::string out;
	for (char c : s) {
		if (std::isalnum(static_cast<unsigned char>(c)) || c == '-' || c == '_' || c == '.' || c == '~') out += c;
		else out += std::format("%{:02X}", static_cast<unsigned char>(c));
	}
	return out;
}

constexpr const char* kGhRunFields = "databaseId,status,conclusion,workflowName,displayTitle,headBranch,headSha,event,createdAt,updatedAt,url";
constexpr const char* kGhPrFields =
	"number,title,url,author,headRefName,baseRefName,isDraft,mergeable,reviewDecision,latestReviews,statusCheckRollup,updatedAt,state";

std::vector<Node> fetch_pipelines(const CiCenter::Repo& repo, const std::string& ref, const std::string& workflow, std::string& error) {
	if (repo.remote.forge == Forge::GitLab) {
		std::string endpoint = std::format("projects/{}/pipelines?per_page=12&order_by=id&sort=desc", repo.remote.encoded());
		if (!ref.empty()) endpoint += "&ref=" + url_param(ref);
		auto j = gl_get(repo, endpoint, &error);
		return j ? ci::gl_pipelines(*j) : std::vector<Node>{};
	}
	std::vector<std::string> args{ "run", "list", "--limit", "12", "--json", kGhRunFields };
	if (!ref.empty()) args.insert(args.end(), { "--branch", ref });
	if (!workflow.empty()) args.insert(args.end(), { "--workflow", workflow });
	for (std::string& a : gh_repo(repo)) args.push_back(std::move(a));
	auto j = gh_json(repo, std::move(args), &error);
	return j ? ci::gh_runs(*j) : std::vector<Node>{};
}

// a page of the project's pipelines as GitLab lists them. GitLab: GraphQL (stages, commit
// title, who, duration in one call), REST when GraphQL is not there (`graphql` false: no
// stages nor titles then). GitHub: gh run list, `page` pages of 20.
constexpr int kPipePage = 20;
ci::PipelinePage fetch_pipeline_page(const CiCenter::Repo& repo, const std::string& scope, const std::string& ref, const std::string& cursor, int page,
	bool& graphql, std::string& error) {
	ci::PipelinePage out;
	if (repo.remote.forge == Forge::GitLab) {
		if (graphql) {
			const std::string query = ci::gl_pipelines_query(repo.remote.path, kPipePage, cursor, scope, ref);
			const ProcessResult r = cli(repo, { "api", "graphql", "-f", "query=" + query });
			if (r.started && r.exit_code == 0) {
				if (auto j = Json::parse(r.out); j && j->is_object()) {
					out = ci::gl_pipelines_page(*j, "https://" + repo.remote.host);
					if (out.error.empty() || !out.items.empty()) {
						ci::mark_latest(out.items);
						return out;
					}
				}
			}
			graphql = false; // REST from here on
		}
		std::string endpoint = std::format("projects/{}/pipelines?per_page={}&page={}&order_by=id&sort=desc", repo.remote.encoded(), kPipePage, page);
		if (scope == "finished" || scope == "branches") endpoint += "&scope=" + scope;
		if (!ref.empty()) endpoint += "&ref=" + url_param(ref);
		auto j = gl_get(repo, endpoint, &error);
		if (j) {
			out.items = ci::gl_pipelines(*j);
			out.more = out.items.size() == static_cast<size_t>(kPipePage);
		}
		ci::mark_latest(out.items);
		return out;
	}
	const int limit = kPipePage * page;
	std::vector<std::string> args{ "run", "list", "--limit", std::to_string(limit), "--json", kGhRunFields };
	if (!ref.empty()) args.insert(args.end(), { "--branch", ref });
	if (scope == "finished") args.insert(args.end(), { "--status", "completed" });
	for (std::string& a : gh_repo(repo)) args.push_back(std::move(a));
	auto j = gh_json(repo, std::move(args), &error);
	if (!j) return out;
	std::vector<Node> all = ci::gh_runs(*j);
	out.more = all.size() == static_cast<size_t>(limit);
	if (scope == "branches") {
		std::set<std::string> seen;
		std::vector<Node> kept;
		for (Node& n : all) {
			if (seen.insert(n.ref).second) kept.push_back(std::move(n));
		}
		all = std::move(kept);
	}
	// the page asked: what comes after the ones read before
	const size_t from = static_cast<size_t>(kPipePage) * static_cast<size_t>(page - 1);
	for (size_t i = scope == "branches" ? 0 : from; i < all.size(); ++i) out.items.push_back(std::move(all[i]));
	ci::mark_latest(out.items);
	return out;
}

// my login on the forge ("Mine")
std::string fetch_me(const CiCenter::Repo& repo) {
	if (repo.remote.forge == Forge::GitLab) {
		if (auto j = gl_get(repo, "user")) return (*j)["username"].as_string();
		return {};
	}
	std::vector<std::string> args{ "api", "user" };
	if (!repo.remote.host.empty() && repo.remote.host != "github.com") args.insert(args.end(), { "--hostname", repo.remote.host });
	if (auto j = gh_json(repo, std::move(args))) return (*j)["login"].as_string();
	return {};
}

std::optional<Node> fetch_tree(const CiCenter::Repo& repo, long long id, long long project, std::string& error) {
	if (repo.remote.forge == Forge::GitLab) {
		ci::Api api = [&](const std::string& endpoint) { return gl_get(repo, endpoint, &error); };
		auto tree = ci::gl_tree(api, project ? std::to_string(project) : repo.remote.encoded(), id);
		if (tree) error.clear();
		return tree;
	}
	std::vector<std::string> args{ "run", "view", std::to_string(id), "--json", std::string(kGhRunFields) + ",jobs" };
	for (std::string& a : gh_repo(repo)) args.push_back(std::move(a));
	auto j = gh_json(repo, std::move(args), &error);
	if (!j) return std::nullopt;
	return ci::gh_run(*j);
}

// a job's log, cleaned; `running`: GitHub has none until it ends
std::string fetch_log(const CiCenter::Repo& repo, long long job, long long project, bool& ok) {
	ok = false;
	if (repo.remote.forge == Forge::GitLab) {
		const ProcessResult r = cli(repo, { "api", std::format("projects/{}/jobs/{}/trace", project ? std::to_string(project) : repo.remote.encoded(), job) });
		if (!r.started || r.exit_code != 0) return cli_error(r, repo);
		ok = true;
		// a long job's trace is many megabytes: its last 2 MB are what is shown and parsed
		return ci::clean_trace(r.out.size() > kLogKeep ? std::string_view(r.out).substr(r.out.size() - kLogKeep) : std::string_view(r.out));
	}
	std::vector<std::string> args{ "run", "view", "--job", std::to_string(job), "--log" };
	for (std::string& a : gh_repo(repo)) args.push_back(std::move(a));
	const ProcessResult r = cli(repo, std::move(args));
	if (!r.started || r.exit_code != 0) {
		std::string e = cli_error(r, repo);
		if (lower(e).find("in progress") != std::string::npos) e = "GitHub gives a job's log once it ends: it still runs.";
		return e;
	}
	ok = true;
	// "job\tstep\t2026-11-26T10:00:00.1234567Z text"
	std::string out;
	size_t start = 0;
	const std::string& text = r.out;
	while (start < text.size()) {
		size_t end = text.find('\n', start);
		if (end == std::string::npos) end = text.size();
		std::string_view line(text.data() + start, end - start);
		start = end + 1;
		for (int i = 0; i < 2; ++i) {
			const size_t tab = line.find('\t');
			if (tab == std::string_view::npos) break;
			line.remove_prefix(tab + 1);
		}
		if (line.size() > 28 && line[4] == '-' && line[10] == 'T') {
			const size_t space = line.find(' ');
			if (space != std::string_view::npos && space < 40) line.remove_prefix(space + 1);
		}
		out.append(line);
		out += '\n';
	}
	if (out.size() > kLogKeep) out.erase(0, out.size() - kLogKeep);
	return session::strip_ansi(out);
}

std::vector<ci::MergeRequest> fetch_mrs(const CiCenter::Repo& repo, const std::string& scope, std::string& error) {
	if (repo.remote.forge == Forge::GitLab) {
		std::string endpoint;
		if (scope == "mine") endpoint = "merge_requests?scope=created_by_me&state=opened&per_page=50&order_by=updated_at";
		else if (scope == "review") {
			auto me = gl_get(repo, "user", &error);
			if (!me) return {};
			endpoint = std::format("merge_requests?scope=all&reviewer_username={}&state=opened&per_page=50&order_by=updated_at", url_param((*me)["username"].as_string()));
		} else endpoint = std::format("projects/{}/merge_requests?state=opened&per_page=50&order_by=updated_at", repo.remote.encoded());
		auto j = gl_get(repo, endpoint, &error);
		return j ? ci::gl_mrs(*j) : std::vector<ci::MergeRequest>{};
	}
	std::vector<std::string> args;
	if (scope == "mine" || scope == "review") {
		args = { "search", "prs", "--state", "open", "--limit", "50", "--json", "number,title,url,author,repository,isDraft,updatedAt,state",
			scope == "mine" ? "--author=@me" : "--review-requested=@me" };
	} else {
		args = { "pr", "list", "--state", "open", "--limit", "50", "--json", kGhPrFields };
		for (std::string& a : gh_repo(repo)) args.push_back(std::move(a));
	}
	auto j = gh_json(repo, std::move(args), &error);
	return j ? ci::gh_prs(*j) : std::vector<ci::MergeRequest>{};
}

// approvals, threads, conflicts, pipeline, how far behind
bool fetch_mr_detail(const CiCenter::Repo& repo, ci::MergeRequest& mr, std::string& error) {
	if (mr.forge == Forge::GitLab) {
		const std::string p = mr.project ? std::to_string(mr.project) : ci::Remote{ Forge::GitLab, "", mr.project_path, "" }.encoded();
		const std::string base = std::format("projects/{}/merge_requests/{}", p, mr.iid);
		auto d = gl_get(repo, base + "?include_diverged_commits_count=true", &error);
		if (!d) return false;
		ci::gl_mr_detail(mr, *d);
		if (auto a = gl_get(repo, base + "/approvals")) ci::gl_approvals(mr, *a);
		std::vector<Json> pages;
		for (int page = 1; page <= 5; ++page) {
			auto j = gl_get(repo, std::format("{}/discussions?per_page=100&page={}", base, page));
			if (!j || !j->is_array()) break;
			const size_t n = j->size();
			pages.push_back(std::move(*j));
			if (n < 100) break;
		}
		ci::gl_discussions(mr, pages);
		return true;
	}
	const std::string path = mr.project_path.empty() ? repo.remote.path : mr.project_path;
	std::vector<std::string> args{ "pr", "view", std::to_string(mr.iid), "--json", std::string(kGhPrFields) + ",body" };
	for (std::string& a : gh_repo(repo, path)) args.push_back(std::move(a));
	auto j = gh_json(repo, std::move(args), &error);
	if (!j) return false;
	auto list = ci::gh_prs(*j);
	if (list.empty()) return false;
	const std::string keep = mr.project_path;
	mr = std::move(list.front());
	if (mr.project_path.empty()) mr.project_path = keep.empty() ? path : keep;
	mr.detailed = true;
	const size_t slash = path.find('/');
	if (slash != std::string::npos) {
		std::vector<std::string> q{ "api", "graphql", "-f", "query=" + ci::gh_threads_query(path.substr(0, slash), path.substr(slash + 1), mr.iid) };
		if (repo.remote.host != "github.com" && !repo.remote.host.empty()) q.insert(q.begin() + 2, { "--hostname", repo.remote.host });
		if (auto g = gh_json(repo, q)) ci::gh_threads(mr, *g);
	}
	return true;
}

// the open MR of a branch (iid 0 when none)
ci::MergeRequest fetch_branch_mr(const CiCenter::Repo& repo, std::string& error) {
	ci::MergeRequest none;
	if (repo.branch.empty() || repo.branch == "HEAD") return none;
	if (repo.remote.forge == Forge::GitLab) {
		auto j = gl_get(repo, std::format("projects/{}/merge_requests?state=opened&source_branch={}", repo.remote.encoded(), url_param(repo.branch)), &error);
		if (!j) return none;
		auto list = ci::gl_mrs(*j);
		return list.empty() ? none : list.front();
	}
	std::vector<std::string> args{ "pr", "list", "--state", "open", "--head", repo.branch, "--json", kGhPrFields };
	for (std::string& a : gh_repo(repo)) args.push_back(std::move(a));
	auto j = gh_json(repo, std::move(args), &error);
	if (!j) return none;
	auto list = ci::gh_prs(*j);
	return list.empty() ? none : list.front();
}

std::vector<std::string> fetch_workflows(const CiCenter::Repo& repo) {
	std::vector<std::string> args{ "workflow", "list", "--json", "name,path,state" };
	for (std::string& a : gh_repo(repo)) args.push_back(std::move(a));
	std::vector<std::string> out;
	if (auto j = gh_json(repo, std::move(args))) {
		for (const Json& w : j->items()) {
			if (w["state"].as_string() != "active") continue;
			std::string path = w["path"].as_string();
			if (const size_t slash = path.rfind('/'); slash != std::string::npos) path = path.substr(slash + 1);
			out.push_back(path.empty() ? w["name"].as_string() : path);
		}
	}
	return out;
}

std::string without_draft(std::string title) {
	for (const char* p : { "Draft: ", "Draft:", "[Draft] ", "[Draft]", "(Draft) ", "(Draft)", "WIP: ", "WIP:" }) {
		if (title.starts_with(p)) return trimmed(title.substr(std::string_view(p).size()));
	}
	return title;
}

} // namespace

ProcessResult ci::forge_run(const CiCenter::Repo& repo, std::vector<std::string> args, std::string_view input) {
	return Process::run(cli_argv(repo, std::move(args)), repo.dir, input);
}
std::string ci::forge_error(const ProcessResult& r, const CiCenter::Repo& repo) { return cli_error(r, repo); }
std::vector<std::string> ci::gh_repo_args(const CiCenter::Repo& repo) { return gh_repo(repo); }
std::optional<CiCenter::Repo> ci::repo_at(const fs::path& dir) { return read_repo(dir); }
std::vector<std::string> ci::forge_hosts(Forge forge) {
	read_hosts();
	std::lock_guard lock(g_hosts_mutex);
	std::vector<std::string> out;
	for (const std::string& h : forge == Forge::GitLab ? g_gitlab_hosts : g_github_hosts) {
		if (!h.empty() && std::find(out.begin(), out.end(), h) == out.end()) out.push_back(h);
	}
	return out;
}

// ---------------------------------------------------------------------------

CiCenter::CiCenter(EditorApp& app) : Module(app) {}

CiCenter::~CiCenter() {
	*alive_ = false;
	poll_timer_.cancel();
	log_timer_.cancel();
}

void CiCenter::init() {
	auto& c = app_.commands();
	c.add("ci.show", "Pipelines & MRs... (GitLab / GitHub: pipelines, jobs, merge requests)", "Mod+Alt+I", [this] { open("pipelines"); });
	c.add("ci.unmute_all", "Pipelines & MRs: Unmute Every Repository", "", [this] {
		const size_t n = muted_.size();
		muted_.clear();
		update_muted_pill();
		save_muted();
		app_.status("{} repositor{} unmuted", n, n == 1 ? "y" : "ies");
	});
	c.add("ci.mrs", "Pipelines & MRs: Merge Requests of the Repository", "", [this] { open("mrs"); });
	c.add("ci.mine", "Pipelines & MRs: My Merge Requests", "", [this] { open("mine"); });
	c.add("ci.review", "Pipelines & MRs: Merge Requests to Review", "", [this] { open("review"); });
	c.add("ci.run", "Pipelines & MRs: Run Pipeline...", "", [this] {
		open("pipelines");
		run_pipeline_form();
	});
	c.add("ci.new_mr", "Git: New Merge Request\xE2\x80\xA6 (GitLab / GitHub: target, title, description, reviewers)", "", [this] { new_mr(); });
	load_folds();
	load_cards();
	load_muted();
}

void CiCenter::new_mr(const fs::path& dir, bool draft) {
	fs::path where = dir;
	if (where.empty() && modal_ && modal_->visible()) {
		if (const Repo* r = repo()) where = r->dir;
	}
	if (where.empty()) where = app_.workspace().current_root();
	if (where.empty()) {
		app_.status("Open a folder of a Git repository first.");
		return;
	}
	if (!sheet_) sheet_ = std::make_unique<NewMrSheet>(app_, *this);
	std::weak_ptr<bool> alive = alive_;
	// the repository read off the UI thread (its files, glab's / gh's hosts)
	run_async([this, alive, where, draft] {
		auto r = std::make_shared<std::optional<Repo>>(ci::repo_at(where));
		post_ui([this, alive, r, where, draft] {
			const auto a = alive.lock();
			if (!a || !*a) return;
			if (!*r) {
				app_.toast().show(Toast::Kind::Info, std::format("{} is not in a Git repository.", generic(where)), {}, {}, 6.0);
				return;
			}
			if ((*r)->remote.forge == Forge::None) {
				app_.toast().show(Toast::Kind::Info, std::format("{}: its remote is neither GitLab nor GitHub (glab / gh).", (*r)->name), {}, {}, 6.0);
				return;
			}
			if (modal_ && modal_->visible() && !modal_->pinned()) modal_->close();
			sheet_->open(**r, draft);
		});
	});
}

void CiCenter::show_created_mr(const Repo& repo, long long iid, const std::string& branch) {
	preferred_repo_ = generic(repo.dir);
	if (iid > 0) selected_mr_key_ = repo.remote.path + "!" + std::to_string(iid);
	mr_tab_ = MrTab::Overview;
	open("mrs");
	// its pipelines (the branch's, the MR's): watched, told when they end
	if (!muted(generic(repo.dir)) && !branch.empty()) {
		Watch w;
		w.repo = repo;
		w.ref = branch;
		w.pipeline = 0;
		w.since = epoch() - 120.0; // the push's pipeline started a moment ago
		w.found_by = epoch() + kFindFor;
		w.who = "You";
		w.emoji = "\xF0\x9F\x9A\x80"; // 🚀
		w.next = epoch() + 4.0;
		add_watch(std::move(w));
	}
}

void CiCenter::offer_new_mr(const fs::path& dir, const std::string& branch) {
	if (branch.empty() || branch == "HEAD") return;
	const fs::path d = dir;
	app_.toast().show(Toast::Kind::Info, std::format("{} is on the remote now.", branch), "Create MR", [this, d] { new_mr(d); }, 12.0);
}

void CiCenter::shutdown() {
	*alive_ = false;
	poll_timer_.cancel();
	log_timer_.cancel();
}

// ---------------------------------------------------------------------------
//  Repositories
// ---------------------------------------------------------------------------

void CiCenter::discover(std::function<void()> then) {
	if (then) after_discover_.push_back(std::move(then));
	if (discovering_) return;
	discovering_ = true;
	std::vector<fs::path> dirs;
	const Workspace& ws = app_.workspace();
	for (const WorkspaceRoot& r : ws.roots().list()) dirs.push_back(r.path);
	for (const fs::path& p : ws.claude_roots()) dirs.push_back(p);
	for (const Watch& w : watches_) dirs.push_back(w.repo.dir);
	// the repositories the status engine found below the workspace's folders (cached per folder)
	std::vector<fs::path> known;
	if (const auto engine = app_.git().engine()) {
		for (const auto& r : engine->repos()) known.push_back(r.root);
	}
	std::weak_ptr<bool> alive = alive_;
	run_async([this, alive, dirs, known] {
		auto found = std::make_shared<std::vector<Repo>>();
		std::set<std::string> seen;
		auto add = [&](const fs::path& d) {
			if (auto r = read_repo(d); r && seen.insert(generic(r->dir)).second) found->push_back(std::move(*r));
		};
		for (const fs::path& d : dirs) {
			std::error_code error;
			const size_t before = found->size();
			add(d);
			if (found->size() != before || !fs::is_directory(d, error)) continue;
			// a folder above the repositories (~/dev with the microservices): its repositories,
			// as the status engine knows them, else looked for here
			const std::string under = generic(d) + "/";
			for (const fs::path& k : known) {
				if (generic(k).starts_with(under)) add(k);
			}
			if (found->size() != before) continue;
			size_t n = 0;
			for (const auto& e : fs::directory_iterator(d, fs::directory_options::skip_permission_denied, error)) {
				if (++n > 200) break;
				std::error_code e2;
				if (e.is_directory(e2) && fs::exists(e.path() / ".git", e2)) add(e.path());
			}
		}
		post_ui([this, alive, found] {
			const auto a = alive.lock();
			if (!a || !*a) return;
			discovering_ = false;
			const std::string was = repo() ? generic(repo()->dir) : std::string();
			repos_ = std::move(*found);
			// the picker's order: the sessions' worktrees, their folders, the recent picks, the rest
			const std::vector<std::string> recent = recent_repos();
			for (Repo& r : repos_) {
				const std::string d = generic(r.dir);
				for (const fs::path& c : app_.workspace().claude_roots()) {
					const std::string cd = generic(c);
					if (cd == d || cd.starts_with(d + "/")) r.pin = std::min(r.pin, r.worktree ? 0 : 1);
				}
				for (const Watch& w : watches_) {
					if (generic(w.repo.dir) == d) r.pin = std::min(r.pin, 1);
				}
				if (std::find(recent.begin(), recent.end(), d) != recent.end()) r.pin = std::min(r.pin, 2);
			}
			std::stable_sort(repos_.begin(), repos_.end(), [&](const Repo& x, const Repo& y) {
				if (x.pin != y.pin) return x.pin < y.pin;
				if (x.pin == 2) {
					return std::find(recent.begin(), recent.end(), generic(x.dir)) < std::find(recent.begin(), recent.end(), generic(y.dir));
				}
				if ((x.remote.forge == Forge::None) != (y.remote.forge == Forge::None)) return y.remote.forge == Forge::None;
				return lower(x.name) < lower(y.name);
			});
			// the one asked for, else the one shown, else the last one picked here, else the current root's
			std::string want = !preferred_repo_.empty() ? preferred_repo_ : was;
			if (want.empty() && !recent.empty()) want = recent.front();
			if (want.empty()) want = generic(app_.workspace().current_root());
			repo_index_ = repos_.size();
			for (size_t i = 0; i < repos_.size(); ++i) {
				const std::string d = generic(repos_[i].dir);
				if (d == want || (want.size() > d.size() && want.starts_with(d + "/"))) repo_index_ = i;
			}
			const bool chosen = repo_index_ < repos_.size();
			if (!chosen) repo_index_ = 0;
			preferred_repo_.clear();
			show_repo_name();
			// a folder above the repositories (~/dev): nothing is "the" repository, the list says which
			if (repo_picking_ || (!chosen && repos_.size() > 1 && modal_ && modal_->visible())) {
				show_repo_pick(true);
				fill_repo_list();
			}
			auto waiting = std::move(after_discover_);
			after_discover_.clear();
			for (auto& f : waiting) f();
		});
	});
}

const CiCenter::Repo* CiCenter::repo() const { return repo_index_ < repos_.size() ? &repos_[repo_index_] : nullptr; }

const CiCenter::Repo* CiCenter::repo_of_mr(const ci::MergeRequest& mr) const {
	for (const Repo& r : repos_) {
		if (!mr.project_path.empty() && lower(r.remote.path) == lower(mr.project_path)) {
			// a worktree on the MR's branch first
			if (r.branch == mr.source) return &r;
		}
	}
	for (const Repo& r : repos_) {
		if (!mr.project_path.empty() && lower(r.remote.path) == lower(mr.project_path)) return &r;
	}
	const Repo* here = repo();
	if (here && (mr.project_path.empty() || here->remote.forge == mr.forge)) return mr.project_path.empty() ? here : nullptr;
	return nullptr;
}

void CiCenter::select_repo(size_t index) {
	if (index >= repos_.size()) return;
	if (index != repo_index_ || repos_[index].remote.host != (repo() ? repo()->remote.host : std::string())) me_.clear();
	repo_index_ = index;
	pipelines_.clear();
	pipe_ref_.clear();
	has_tree_ = false;
	shown_pipeline_ = 0;
	has_current_mr_ = false;
	workflows_.clear();
	log_job_ = 0;
	log_text_.clear();
	show_repo_name();
	if (view_ == View::Pipelines) load_pipelines();
	else load_mrs();
}

// ---------------------------------------------------------------------------
//  Pipelines
// ---------------------------------------------------------------------------

void CiCenter::busy(const std::string& text) {
	set_visible(empty_, true);
	set_visible(Rwidget_get_parent(Rwidget_get_parent(log_)), false);
	set_visible(errors_list_, false);
	set_text(empty_title_, text);
	set_text(empty_text_, "");
}

void CiCenter::load_pipelines(bool more) {
	const Repo* r = repo();
	if (root_ == R_INVALID_ID) return;
	auto nothing = [this](const std::string& title, const std::string& text) {
		pipelines_.clear();
		pipe_more_ = false;
		show_pipeline_rows();
		rows_.clear();
		has_tree_ = false;
		Rlist_view_set_virtual_items(tree_list_, 0, &CiCenter::item_text, this);
		set_text(title_, "");
		set_text(pipe_title_, "");
		set_text(empty_title_, title);
		set_text(empty_text_, text);
		set_visible(empty_, true);
		set_visible(Rwidget_get_parent(Rwidget_get_parent(log_)), false);
		update_buttons();
	};
	if (!r) {
		nothing(discovering_ ? "Reading the repositories\xE2\x80\xA6" : "No repository",
			discovering_ ? "" : "Open a folder of a git repository (or a session working in one): its GitLab / GitHub pipelines show here.");
		return;
	}
	if (r->remote.forge == Forge::None) {
		nothing("No GitLab / GitHub remote", r->remote.url.empty() ? "This repository has no remote." :
			std::format("Its remote ({}) is not a GitLab or GitHub host glab / gh knows. A self-hosted GitLab: log in once with glab auth login --hostname {}.", r->remote.url, r->remote.host));
		return;
	}
	if (more && (!pipe_more_ || pipe_loading_)) return;
	if (!more) {
		pipe_cursor_.clear();
		pipe_page_ = 1;
		pipe_error_.clear();
	}
	pipe_loading_ = true;
	if (!more) {
		pipelines_.clear();
		show_pipeline_rows();
		if (!has_tree_) busy("Reading the pipelines\xE2\x80\xA6");
	}
	const Repo copy = *r;
	const std::string scope = pipe_scope_, ref = pipe_ref_, cursor = more ? pipe_cursor_ : std::string();
	const int page = more ? pipe_page_ + 1 : 1;
	bool graphql = !no_graphql_.count(copy.remote.host);
	const uint64_t generation = more ? tree_generation_ : ++tree_generation_;
	std::weak_ptr<bool> alive = alive_;
	run_async_slow([this, alive, copy, scope, ref, cursor, page, graphql, generation, more]() mutable {
		std::string error;
		auto result = std::make_shared<ci::PipelinePage>(fetch_pipeline_page(copy, scope, ref, cursor, page, graphql, error));
		post_ui([this, alive, result, error, generation, more, page, graphql, host = copy.remote.host] {
			const auto a = alive.lock();
			if (!a || !*a || generation != tree_generation_) return;
			pipe_loading_ = false;
			if (!graphql) no_graphql_.insert(host);
			pipe_cursor_ = result->cursor;
			pipe_page_ = page;
			pipe_more_ = result->more;
			pipe_error_ = error;
			if (more) {
				std::set<long long> have;
				for (const Node& p : pipelines_) have.insert(p.id);
				for (Node& p : result->items) {
					if (!have.count(p.id)) pipelines_.push_back(std::move(p));
				}
			} else {
				pipelines_ = std::move(result->items);
			}
			show_pipeline_rows();
			if (more) return;
			if (pipelines_.empty()) {
				has_tree_ = false;
				rows_.clear();
				Rlist_view_set_virtual_items(tree_list_, 0, &CiCenter::item_text, this);
				set_text(pipe_title_, "");
				set_text(empty_title_, !error.empty() ? "The pipelines could not be read" : "No pipeline");
				set_text(empty_text_, !error.empty() ? error : "Run one with \xE2\x96\xB6 Run pipeline, or push a branch.");
				set_visible(empty_, true);
				set_visible(Rwidget_get_parent(Rwidget_get_parent(log_)), false);
				update_buttons();
				return;
			}
			// the one shown before, else the newest of the current branch, else the newest
			long long pick = 0;
			for (const Node& p : pipelines_) {
				if (p.id == shown_pipeline_) pick = p.id;
			}
			const Repo* r = repo();
			for (size_t i = 0; i < pipelines_.size() && !pick; ++i) {
				if (r && pipelines_[i].ref == r->branch) pick = pipelines_[i].id;
			}
			if (!pick) pick = pipelines_.front().id;
			pick_pipeline(pick);
		});
	});
}

bool CiCenter::pipeline_matches(const Node& p) const {
	if (pipe_mine_ && !me_.empty() && p.user != me_) return false;
	if (pipe_filter_.empty()) return true;
	const std::string needle = lower(trimmed(pipe_filter_));
	if (needle.empty()) return true;
	const std::string hay = lower(std::format("#{} {} {} {} {} {} {} {}", p.id, p.ref, p.title, p.user, p.user_name, p.sha.substr(0, std::min<size_t>(p.sha.size(), 12)), p.source, p.name));
	return hay.find(needle) != std::string::npos;
}

RichList::Row CiCenter::pipeline_row(const Node& p, double now) const {
	using T = RichList::Tone;
	auto tone_of = [](Status st, bool warnings) {
		switch (st) {
		case Status::Success: return warnings ? T::Warning : T::Success;
		case Status::Failed: return T::Danger;
		case Status::Running: return T::Info;
		case Status::Pending: case Status::Created: case Status::Waiting: case Status::Scheduled: return T::Warning;
		case Status::Manual: return T::Accent;
		case Status::Canceled: return T::DangerDim;
		default: return T::Faint;
		}
	};
	RichList::Row row;
	row.key = std::to_string(p.id);
	std::string word = ci::word(p.status);
	if (p.status == Status::Success && p.warnings) word = "warnings";
	row.line1.push_back({ .text = std::format("{} {}", ci::glyph(p.status), word), .tone = tone_of(p.status, p.warnings), .width = 112.0f, .chip = true });
	std::string title = p.title;
	if (title.empty()) title = p.name.starts_with("#") ? std::string() : p.name; // GitHub: the workflow
	if (title.empty()) title = p.ref;
	row.line1.push_back({ .text = title, .tone = T::Text, .fill = true });
	const std::string who = !p.user_name.empty() ? p.user_name : p.user;
	if (!who.empty()) row.line1.push_back({ .text = who, .tone = T::Dim, .width = 120.0f, .right = true, .size = -1.0f });
	// the stages as GitLab draws them: an icon each, joined by a line; then "→" and the downstream
	// pipelines. A click opens the stage's jobs under it (a popover), with their play / retry.
	size_t shown = 0;
	bool first_down = true;
	for (size_t i = 0; i < p.children.size() && shown < 14; ++i, ++shown) {
		const Node& c = p.children[i];
		const bool down = c.kind == Node::Kind::Pipeline;
		if (down && first_down) {
			row.line1.push_back({ .text = "\xE2\x86\x92", .tone = T::Dim, .right = true, .size = 2.0f, .tip = "Downstream pipelines" });
			first_down = false;
		}
		std::string word = ci::word(c.status);
		if (c.status == Status::Success && c.warnings) word = "passed with warnings";
		RichList::Seg seg{ .tone = T::Text, .right = true, .size = 5.0f, .action = std::format("{}:{}", down ? "down" : "stage", i), .icon = icon_of(c.status, c.warnings),
			.link = !down && i > 0, .tip = down ? std::format("{} #{}: {}", c.name, c.id, word) : std::format("{}: {}", c.name, word) };
		row.line1.push_back(std::move(seg));
	}
	if (p.children.size() > shown) row.line1.push_back({ .text = std::format("+{}", p.children.size() - shown), .tone = T::Faint, .right = true, .size = -1.0f });
	// its buttons, as GitLab's: ▶ (its manual jobs), ↻ (retry the failed ones), ⋮ (the rest)
	bool manual = p.status == Status::Manual || p.status == Status::Scheduled;
	for (const Node& c : p.children) manual |= c.status == Status::Manual || c.status == Status::Scheduled;
	// read in full already: a manual job in a stage that runs / passed counts too (GitLab shows ▶ then)
	for (const auto& [key, e] : trees_) {
		if (manual || !e.tree || e.tree->id != p.id) continue;
		ci::walk(*e.tree, [&](const Node& n, int) { manual |= n.kind == Node::Kind::Job && (n.status == Status::Manual || n.status == Status::Scheduled); });
	}
	if (manual) row.line1.push_back({ .text = "\xE2\x96\xB8 \xE2\x96\xBE", .tone = T::Text, .right = true, .size = -1.0f, .action = "play", .tip = "Run a manual job of this pipeline" });
	if (p.status == Status::Failed || p.status == Status::Canceled)
		row.line1.push_back({ .text = "\xE2\x86\xBB", .tone = T::Text, .right = true, .action = "retry_failed", .tip = "Retry the failed jobs (asks first)" });
	if (ci::active(p.status)) row.line1.push_back({ .text = "\xE2\x9C\x95", .tone = T::Danger, .right = true, .action = "cancel", .tip = "Cancel the pipeline (asks first)" });
	row.line1.push_back({ .text = "\xE2\x8B\xAE", .tone = T::Text, .right = true, .action = "more", .tip = "Run again, open, copy the link" });
	// line 2: time, then #id, branch, commit, latest
	std::string clock = ci::clock_text(p.duration);
	row.line2.push_back({ .text = clock.empty() ? std::string() : "\xE2\x8F\xB1 " + clock, .tone = T::Dim, .width = 112.0f, .size = -1.0f });
	row.line2.push_back({ .text = std::format("#{}", p.id), .tone = T::Info, .size = -1.0f });
	if (!p.ref.empty()) row.line2.push_back({ .text = "\xE2\x8E\x87 " + p.ref, .tone = T::Dim, .size = -1.0f });
	if (!p.sha.empty()) row.line2.push_back({ .text = p.sha.substr(0, 8), .tone = T::Faint, .size = -1.0f });
	if (p.latest) row.line2.push_back({ .text = "latest", .tone = T::Success, .chip = true, .size = -2.0f });
	if (!p.source.empty() && p.source != "push") row.line2.push_back({ .text = p.source, .tone = T::Faint, .size = -1.0f });
	for (const Watch& w : watches_) {
		if (w.pipeline == p.id && !w.done) row.line2.push_back({ .text = "watched \xC2\xB7 " + w.who, .tone = T::Accent, .chip = true, .size = -2.0f });
	}
	const std::string when = ci::ago(p.finished_at.empty() ? p.created_at : p.finished_at, now);
	if (!when.empty()) row.line2.push_back({ .text = when, .tone = T::Faint, .right = true, .size = -1.0f });
	return row;
}

void CiCenter::show_pipeline_rows() {
	if (!pipe_view_) return;
	pipe_rows_.clear();
	for (size_t i = 0; i < pipelines_.size(); ++i) {
		if (pipeline_matches(pipelines_[i])) pipe_rows_.push_back(i);
	}
	const double now = epoch();
	std::vector<RichList::Row> rows;
	rows.reserve(pipe_rows_.size());
	for (size_t i : pipe_rows_) rows.push_back(pipeline_row(pipelines_[i], now));
	pipe_view_->set_rows(std::move(rows));
	pipe_view_->select_key(std::to_string(shown_pipeline_));
	pipe_view_->set_more(pipe_more_);
	pipe_view_->set_empty_text(pipe_loading_ ? "Reading the pipelines\xE2\x80\xA6" : !pipe_error_.empty() ? first_line(pipe_error_, 160) :
		pipelines_.empty() ? "No pipeline" : "None matches the filter");
	set_class(scope_all_, "active", pipe_scope_.empty());
	set_class(scope_finished_, "active", pipe_scope_ == "finished");
	set_class(scope_branches_, "active", pipe_scope_ == "branches");
	set_class(mine_toggle_, "active", pipe_mine_);
	if (view_ == View::Pipelines) {
		std::string count = pipe_loading_ && pipelines_.empty() ? std::string("Reading the pipelines\xE2\x80\xA6") :
			std::format("{} pipeline{}{}", pipe_rows_.size(), pipe_rows_.size() == 1 ? "" : "s", pipe_more_ ? " (scroll for more)" : "");
		if (!pipe_ref_.empty()) count += " \xC2\xB7 branch " + pipe_ref_;
		if (pipe_mine_) count += me_.empty() ? " \xC2\xB7 mine (reading who I am\xE2\x80\xA6)" : " \xC2\xB7 mine (@" + me_ + ")";
		if (pipe_loading_ && !pipelines_.empty()) count += " \xC2\xB7 reading\xE2\x80\xA6";
		set_text(count_, count);
	}
	// few shown (a filter) and more on the server: the next page
	if (pipe_more_ && !pipe_loading_ && pipe_rows_.size() < 8 && (pipe_mine_ || !pipe_filter_.empty()) && pipe_page_ < 10) {
		post_ui([this] { load_pipelines(true); });
	}
}

void CiCenter::pick_pipeline(long long id) {
	const bool same = id == shown_pipeline_ && has_tree_;
	shown_pipeline_ = id;
	if (pipe_view_) pipe_view_->select_key(std::to_string(id));
	if (same) {
		update_buttons();
		return;
	}
	has_tree_ = false;
	selected_path_.clear();
	rows_.clear();
	Rlist_view_set_virtual_items(tree_list_, 0, &CiCenter::item_text, this);
	if (const Node* p = selected_pipeline_head()) set_text(pipe_title_, ci::verdict(*p) + (p->ref.empty() ? std::string() : "  \xC2\xB7  " + p->ref));
	load_tree(false);
}

void CiCenter::pipeline_action(int row, const std::string& what) {
	if (row < 0 || static_cast<size_t>(row) >= pipe_rows_.size() || !pipe_view_) return;
	const Node p = pipelines_[pipe_rows_[static_cast<size_t>(row)]];
	if (p.id != shown_pipeline_) pick_pipeline(p.id);
	const Repo* r = repo();
	if (!r) return;
	const PipeRef ref{ *r, 0, p.id };
	if (row_action(*pipe_view_, ref, p, row, what, false)) return;
	pipe_command(ref, p, what);
}

bool CiCenter::row_action(RichList& list, const PipeRef& ref, const Node& p, int index, const std::string& what, bool from_mr) {
	float x = 0, y = 0, w = 0, h = 0;
	if (!list.action_rect(index, what, x, y, w, h)) {
		Rwidget_get_rect(list.widget(), &x, &y, &w, &h);
		w = 40.0f;
		h = 28.0f;
	}
	if (what.starts_with("stage:") || what.starts_with("down:")) {
		const size_t i = static_cast<size_t>(std::atoi(what.c_str() + what.find(':') + 1));
		if (i >= p.children.size()) return true;
		const Node c = p.children[i];
		list.set_focus_action(what);
		const float ax = x + w * 0.5f, ay = y, ah = h;
		with_tree(ref, false, [this, ref, c, ax, ay, ah, from_mr](std::shared_ptr<const Node> tree, const std::string& error) {
			if (!tree) {
				app_.status("The pipeline could not be read: {}", first_line(error, 160));
				return;
			}
			std::string path;
			ci::walk(*tree, [&](const Node& n, int depth) {
				if (!path.empty()) return;
				if (c.kind == Node::Kind::Pipeline) {
					if (n.kind == Node::Kind::Bridge && n.down_id == c.id) path = n.path;
				} else if (depth == 1 && n.name == c.name) {
					path = n.path;
				}
			});
			if (path.empty()) {
				// a downstream pipeline the tree did not follow: its page
				if (c.kind == Node::Kind::Pipeline && !c.url.empty()) Ropen_url(c.url.c_str());
				else app_.status("{}: no job in it yet.", c.name);
				return;
			}
			open_popover(ref, tree, path, ax, ay, ah, from_mr);
		});
		return true;
	}
	if (what == "play") {
		const std::string ref_name = p.ref;
		with_tree(ref, false, [this, ref, ref_name, x, y, h](std::shared_ptr<const Node> tree, const std::string& error) {
			if (!tree) {
				app_.status("The pipeline could not be read: {}", first_line(error, 160));
				return;
			}
			std::vector<std::pair<std::string, std::function<void()>>> items;
			ci::walk(*tree, [&](const Node& n, int) {
				if (n.kind != Node::Kind::Job || (n.status != Status::Manual && n.status != Status::Scheduled) || items.size() >= 40) return;
				const Node job = n;
				items.emplace_back(std::format("\xE2\x96\xB8  {}   \xC2\xB7 {}", n.name, n.stage), [this, ref, job, ref_name] { job_command(ref, job, ref_name, "play"); });
			});
			if (items.empty()) {
				app_.status("No manual job waits in pipeline #{}.", ref.id);
				return;
			}
			open_menu(std::move(items), x, y + h);
		});
		return true;
	}
	if (what == "more") {
		std::vector<std::pair<std::string, std::function<void()>>> items;
		const Node head = p;
		items.emplace_back("Run again", [this, ref, head] { pipe_command(ref, head, "again"); });
		if (p.status == Status::Failed || p.status == Status::Canceled) items.emplace_back("Retry failed jobs", [this, ref, head] { pipe_command(ref, head, "retry_failed"); });
		if (ci::active(p.status)) items.emplace_back("Cancel pipeline", [this, ref, head] { pipe_command(ref, head, "cancel"); });
		if (!p.url.empty()) {
			items.emplace_back("", nullptr);
			items.emplace_back("Open in the browser", [head] { Ropen_url(head.url.c_str()); });
			items.emplace_back("Copy link", [this, head] {
				Rclipboard_set_text(head.url.c_str());
				app_.status("Copied: {}", head.url);
			});
		}
		open_menu(std::move(items), x, y + h);
		return true;
	}
	if (what == "open" && from_mr) {
		if (!p.url.empty()) Ropen_url(p.url.c_str());
		return true;
	}
	return false;
}

void CiCenter::watch_pipeline(const Repo& repo, long long id, const std::string& ref) {
	Watch w;
	w.repo = repo;
	w.ref = ref;
	w.pipeline = id;
	w.since = 0.0;
	w.found_by = epoch() + kFindFor;
	w.who = "You";
	w.emoji = "\xF0\x9F\x9A\x80"; // 🚀
	w.next = epoch() + 3.0;
	add_watch(std::move(w));
}

void CiCenter::pipe_command(const PipeRef& ref, const Node& head, const std::string& what) {
	const Repo& via = ref.via;
	if (via.remote.forge == Forge::None) return;
	const bool gh = via.remote.forge == Forge::GitHub;
	const bool local = ref.project == 0; // the repository's own pipeline: watched after
	const std::string project = ref.project ? std::to_string(ref.project) : head.project && !gh ? std::to_string(head.project) : via.remote.encoded();
	const std::string where = local ? via.name : head.title.empty() ? std::string("its project") : head.title;
	if (what == "open" || what == "copy") {
		if (head.url.empty()) return;
		if (what == "open") Ropen_url(head.url.c_str());
		else {
			Rclipboard_set_text(head.url.c_str());
			app_.status("Copied: {}", head.url);
		}
		return;
	}
	const long long id = head.id;
	const std::string ref_name = head.ref.empty() ? via.branch : head.ref;
	auto refresh = [this, ref] {
		trees_.erase(tree_key(ref));
		if (ref.project == 0 && ref.id == shown_pipeline_) load_tree(true);
		else with_tree(ref, true, [](std::shared_ptr<const Node>, const std::string&) {});
	};
	if (what == "cancel") {
		if (!confirm(app_.window(), "Cancel pipeline", std::format("Cancel pipeline #{} of {} ({})? Its running jobs stop.", id, where, ref_name))) return;
		std::vector<std::string> args = gh ? std::vector<std::string>{ "run", "cancel", std::to_string(id) } :
											 std::vector<std::string>{ "api", "-X", "POST", std::format("projects/{}/pipelines/{}/cancel", project, id) };
		if (gh)
			for (std::string& a : gh_repo(via)) args.push_back(std::move(a));
		run_cli(via, std::move(args), std::format("Cancelling pipeline #{}", id), [refresh](bool ok, const std::string&) {
			if (ok) refresh();
		});
	} else if (what == "retry_failed") {
		if (!confirm(app_.window(), "Retry failed jobs", std::format("Retry the failed jobs of pipeline #{} ({})?", id, ref_name))) return;
		std::vector<std::string> args = gh ? std::vector<std::string>{ "run", "rerun", std::to_string(id), "--failed" } :
											 std::vector<std::string>{ "api", "-X", "POST", std::format("projects/{}/pipelines/{}/retry", project, id) };
		if (gh)
			for (std::string& a : gh_repo(via)) args.push_back(std::move(a));
		run_cli(via, std::move(args), std::format("Retrying pipeline #{}", id), [this, via, id, ref_name, local, refresh](bool ok, const std::string&) {
			if (!ok) return;
			if (local) watch_pipeline(via, id, ref_name);
			refresh();
		});
	} else if (what == "again") {
		std::vector<std::string> args;
		std::string shown;
		if (gh) {
			args = { "run", "rerun", std::to_string(id) };
			for (std::string& a : gh_repo(via)) args.push_back(std::move(a));
			shown = std::format("gh run rerun {}", id);
		} else if (local) {
			args = { "ci", "run", "-b", ref_name };
			shown = "glab ci run -b " + ref_name;
		} else {
			args = { "api", "-X", "POST", std::format("projects/{}/pipeline", project), "-f", "ref=" + ref_name };
			shown = std::format("glab api -X POST projects/{}/pipeline -f ref={}", project, ref_name);
		}
		if (!confirm(app_.window(), "Run again", std::format("A new pipeline of {} on {}:\n\n{}", where, ref_name, shown))) return;
		const double since = epoch() - 10.0;
		run_cli(via, std::move(args), std::format("Running {} again", ref_name), [this, via, ref_name, since, gh, id, local](bool ok, const std::string& out) {
			if (!ok) return;
			if (!local) {
				if (view_ != View::Pipelines) {
					for (ci::MergeRequest& m : mrs_) m.pipelines_read = false;
					show_mr(true);
				}
				return;
			}
			Watch w;
			w.repo = via;
			w.ref = ref_name;
			w.since = gh ? 0.0 : since;
			w.pipeline = gh ? id : 0;
			if (const size_t at = out.find("/pipelines/"); at != std::string::npos) w.pipeline = std::atoll(out.c_str() + at + 11);
			w.found_by = epoch() + kFindFor;
			w.who = "You";
			w.emoji = "\xF0\x9F\x9A\x80";
			w.next = epoch() + 3.0;
			add_watch(std::move(w));
			load_pipelines();
		});
	}
}

void CiCenter::job_command(const PipeRef& ref, const Node& job, const std::string& ref_name, const std::string& what) {
	const Repo& via = ref.via;
	const bool gh = via.remote.forge == Forge::GitHub;
	if (gh && what != "retry") {
		app_.status("GitHub reruns a job; playing / cancelling one is done on the run.");
		return;
	}
	const std::string project = job.project ? std::to_string(job.project) : ref.project ? std::to_string(ref.project) : via.remote.encoded();
	const char* verb = what == "play" ? "Run" : what == "retry" ? "Retry" : "Cancel";
	close_popover();
	if (!confirm(app_.window(), std::format("{} job", verb), std::format("{} the job {}{} of pipeline #{}?", verb, job.name, job.stage.empty() ? std::string() : " (stage " + job.stage + ")", ref.id)))
		return;
	std::vector<std::string> args;
	if (gh) {
		args = { "run", "rerun", std::to_string(ref.id), "--job", std::to_string(job.id) };
		for (std::string& a : gh_repo(via)) args.push_back(std::move(a));
	} else {
		args = { "api", "-X", "POST", std::format("projects/{}/jobs/{}/{}", project, job.id, what) };
	}
	const char* doing = what == "play" ? "Running" : what == "retry" ? "Retrying" : "Cancelling";
	run_cli(via, std::move(args), std::format("{} {}", doing, job.name), [this, ref, ref_name](bool ok, const std::string&) {
		if (!ok) return;
		if (ref.project == 0) watch_pipeline(ref.via, ref.id, ref_name);
		trees_.erase(tree_key(ref));
		if (ref.project == 0 && ref.id == shown_pipeline_) load_tree(true);
		else with_tree(ref, true, [](std::shared_ptr<const Node>, const std::string&) {});
	});
}

// ---------------------------------------------------------------------------
//  Pipelines read in full, kept a while
// ---------------------------------------------------------------------------

std::string CiCenter::tree_key(const PipeRef& ref) const {
	return std::format("{}|{}|{}", ref.via.remote.host, ref.project ? std::to_string(ref.project) : ref.via.remote.path, ref.id);
}

void CiCenter::remember_tree(const PipeRef& ref, const Node& tree) {
	TreeEntry& e = trees_[tree_key(ref)];
	e.tree = std::make_shared<const Node>(tree);
	e.at = epoch();
	// a few dozen at most: the oldest ones go
	while (trees_.size() > 24) {
		auto oldest = trees_.end();
		for (auto it = trees_.begin(); it != trees_.end(); ++it) {
			if (!it->second.loading && it->second.waiters.empty() && (oldest == trees_.end() || it->second.at < oldest->second.at)) oldest = it;
		}
		if (oldest == trees_.end()) break;
		trees_.erase(oldest);
	}
}

void CiCenter::with_tree(const PipeRef& ref, bool fresh, TreeThen then) {
	const std::string key = tree_key(ref);
	{
		TreeEntry& e = trees_[key];
		// a terminal pipeline does not change; a running one is read again after a few seconds
		if (e.tree && !fresh && (ci::terminal(e.tree->status) || epoch() - e.at < 8.0)) {
			const auto tree = e.tree;
			then(tree, {});
			return;
		}
		e.waiters.push_back(std::move(then));
		if (e.loading) return;
		// the shown pipeline being read already: its answer serves both
		if (ref.project == 0 && ref.id == shown_pipeline_ && tree_loading_ && repo() && generic(repo()->dir) == generic(ref.via.dir)) return;
		e.loading = true;
	}
	std::weak_ptr<bool> alive = alive_;
	const PipeRef copy = ref;
	run_async_slow([this, alive, copy, key] {
		std::string error;
		auto tree = std::make_shared<std::optional<Node>>(fetch_tree(copy.via, copy.id, copy.project, error));
		post_ui([this, alive, tree, error, key, copy] {
			const auto a = alive.lock();
			if (!a || !*a) return;
			if (*tree) remember_tree(copy, **tree);
			auto it = trees_.find(key);
			if (it == trees_.end()) return;
			it->second.loading = false;
			std::vector<TreeThen> waiters = std::move(it->second.waiters);
			it->second.waiters.clear();
			const auto shared = *tree ? it->second.tree : nullptr;
			for (TreeThen& w : waiters) w(shared, error);
			if (shared && pop_open_ && tree_key(pop_ref_) == key) {
				pop_tree_ = shared;
				fill_popover();
			}
			if (shared && view_ != View::Pipelines) {
				// an MR's pipelines list follows what was read
				for (ci::MergeRequest& m : mrs_) {
					for (Node& p : m.pipelines) ci::sync_row(p, *shared);
				}
				show_mr_pipelines();
			}
		});
	});
}

// the shown pipeline's tree came (read now, or kept): the tree pane, its list row, the popover
void CiCenter::apply_tree(long long id, const Node& tree) {
	tree_ = tree;
	has_tree_ = true;
	for (Node& p : pipelines_) {
		if (p.id == id) ci::sync_row(p, tree_);
	}
	show_pipeline_rows();
	set_text(pipe_title_, ci::verdict(tree_) + (tree_.ref.empty() ? std::string() : "  \xC2\xB7  " + tree_.ref));
	if (!pending_reveal_.empty() && ci::walk_find(tree_, pending_reveal_)) {
		const std::string path = std::move(pending_reveal_);
		pending_reveal_.clear();
		reveal_job(path);
	} else {
		refresh_tree_rows();
		show_selected_node(false);
	}
	if (pop_open_ && pop_ref_.project == 0 && pop_ref_.id == id) {
		if (const Repo* r = repo(); r && tree_key(pop_ref_) == tree_key(PipeRef{ *r, 0, id })) {
			pop_tree_ = trees_[tree_key(pop_ref_)].tree;
			fill_popover();
		}
	}
	schedule_poll();
}

void CiCenter::reveal_job(const std::string& path) {
	if (!has_tree_) return;
	// its stage (and the bridges above it) opened
	for (size_t slash = path.find('/'); slash != std::string::npos; slash = path.find('/', slash + 1)) folds_[path.substr(0, slash)] = true;
	selected_path_ = path;
	refresh_tree_rows();
	show_selected_node(true);
	if (tree_view_) tree_view_->focus();
}

// ---------------------------------------------------------------------------
//  The popover of a stage / a downstream pipeline
// ---------------------------------------------------------------------------

bool CiCenter::build_popover() {
	if (pop_root_ != R_INVALID_ID) return true;
	static constexpr char kXml[] = R"(<Border Class="overlay" Padding="0" Width="440">
		<VBox Spacing="4" Slot.Padding="10,8,10,8">
			<Label Name="pop.title" Class="section" Wrap="false"/>
			<VBox Name="pop.box" Height="200"/>
			<Label Class="dim" FontSize="11" Wrap="false">Click a job for its log · run / retry / cancel ask first · ← back · Esc</Label>
		</VBox>
	</Border>)";
	pop_root_ = Rwidget_create_from_xml(kXml, sizeof(kXml) - 1);
	if (pop_root_ == R_INVALID_ID) return false;
	pop_title_ = find_widget(pop_root_, "pop.title");
	pop_box_ = find_widget(pop_root_, "pop.box");
	pop_list_ = std::make_unique<RichList>();
	Rwidget_add_child(pop_box_, pop_list_->widget());
	Rslot_set_fill(pop_list_->widget(), 1.0f);
	pop_list_->on_action = [this](int row, const std::string& what) { post_ui([this, row, what] { popover_action(row, what); }); };
	pop_list_->on_activate = [this](int row) {
		post_ui([this, row] {
			if (row >= 0 && static_cast<size_t>(row) < pop_default_.size()) popover_action(row, pop_default_[static_cast<size_t>(row)]);
		});
	};
	pop_list_->on_key = [this](const REvent& e) {
		if ((e.key == R_KEY_LEFT || e.key == R_KEY_BACKSPACE) && pop_stack_.size() > 1) {
			post_ui([this] { popover_action(-1, "back"); });
			return true;
		}
		if (e.key == R_KEY_RIGHT) {
			const int row = pop_list_->selected();
			if (row >= 0 && static_cast<size_t>(row) < pop_default_.size() && pop_default_[static_cast<size_t>(row)].starts_with("drill:")) {
				post_ui([this, row] { popover_action(row, pop_default_[static_cast<size_t>(row)]); });
				return true;
			}
		}
		return false;
	};
	return true;
}

void CiCenter::open_popover(const PipeRef& ref, std::shared_ptr<const Node> tree, const std::string& path, float x, float y, float h, bool from_mr) {
	if (!tree || !build_popover()) return;
	pop_ref_ = ref;
	pop_tree_ = std::move(tree);
	pop_stack_ = { path };
	pop_from_mr_ = from_mr;
	fill_popover();
	const float px = std::max(8.0f, x - 40.0f), py = y + h + 4.0f;
	if (pop_open_ && Rpopup_is_open(pop_root_)) Rpopup_move(pop_root_, px, py);
	else Rpopup_open(app_.window(), pop_root_, px, py, &CiCenter::on_popover_closed, this);
	pop_open_ = true;
	pop_list_->focus();
}

void CiCenter::close_popover() {
	if (pop_open_ && pop_root_ != R_INVALID_ID && Rpopup_is_open(pop_root_)) Rpopup_close(pop_root_, 0);
	pop_open_ = false;
}

void CiCenter::on_popover_closed(Rid, int, void* user_data) {
	auto* self = static_cast<CiCenter*>(user_data);
	self->pop_open_ = false;
	if (self->pipe_view_) self->pipe_view_->set_focus_action({});
	if (self->mr_pipes_view_) self->mr_pipes_view_->set_focus_action({});
}

void CiCenter::fill_popover() {
	if (!pop_list_ || !pop_tree_ || pop_stack_.empty()) return;
	using T = RichList::Tone;
	const Node* node = ci::walk_find(*pop_tree_, pop_stack_.back());
	if (!node) {
		pop_stack_.pop_back();
		if (pop_stack_.empty()) {
			close_popover();
			return;
		}
		fill_popover();
		return;
	}
	const bool gh = pop_ref_.via.remote.forge == Forge::GitHub;
	std::vector<RichList::Row> rows;
	pop_default_.clear();
	auto add = [&](RichList::Row row, std::string fallback) {
		rows.push_back(std::move(row));
		pop_default_.push_back(std::move(fallback));
	};
	if (pop_stack_.size() > 1) {
		RichList::Row back;
		back.key = "back";
		back.line1.push_back({ .text = "\xE2\x80\xB9 back", .tone = T::Accent, .action = "back" });
		add(std::move(back), "back");
	}
	auto job_row = [&](const Node& n, float indent) {
		RichList::Row row;
		row.key = n.path;
		row.indent = indent;
		std::string word = ci::word(n.status);
		if (n.allow_failure && n.status == Status::Failed) word = "failed (allowed)";
		row.line1.push_back({ .tone = T::Text, .size = 3.0f, .icon = icon_of(n.status, n.allow_failure && n.status == Status::Failed), .tip = std::format("{}: {}", n.name, word) });
		if (n.kind == Node::Kind::Bridge) {
			row.line1.push_back({ .text = "\xE2\x86\x92 " + n.name, .tone = T::Text, .fill = true });
			if (n.down_id) row.line1.push_back({ .text = std::format("#{}", n.down_id), .tone = T::Faint, .right = true, .size = -1.0f });
			if (!n.children.empty()) row.line1.push_back({ .text = "\xE2\x80\xBA", .tone = T::Text, .right = true, .action = "drill:" + n.path, .tip = "Its stages and jobs" });
			add(std::move(row), n.children.empty() ? std::string() : "drill:" + n.path);
			return;
		}
		const bool job = n.kind == Node::Kind::Job && n.id;
		row.line1.push_back({ .text = n.name, .tone = n.status == Status::Failed && !n.allow_failure ? T::Danger : T::Text, .fill = true });
		if (const std::string d = ci::duration_text(n.duration); !d.empty()) row.line1.push_back({ .text = d, .tone = T::Faint, .right = true, .size = -1.0f });
		if (job) {
			if (n.status == Status::Manual || n.status == Status::Scheduled) {
				if (!gh) row.line1.push_back({ .text = "\xE2\x96\xB8", .tone = T::Text, .right = true, .action = "play:" + n.path, .tip = "Run this manual job (asks first)" });
			} else if (ci::active(n.status)) {
				if (!gh) row.line1.push_back({ .text = "\xE2\x9C\x95", .tone = T::Danger, .right = true, .action = "cancel:" + n.path, .tip = "Cancel this job (asks first)" });
			} else if (n.status != Status::Skipped && n.status != Status::Created && n.status != Status::Unknown) {
				row.line1.push_back({ .text = "\xE2\x86\xBB", .tone = T::Text, .right = true, .action = "retry:" + n.path, .tip = "Retry this job (asks first)" });
			}
		}
		add(std::move(row), job ? "log:" + n.path : std::string());
	};
	std::string title;
	if (node->kind == Node::Kind::Bridge) {
		title = std::format("\xE2\x86\x92 {}  \xC2\xB7  {}{}", node->name, ci::word(node->status), node->down_id ? std::format("  \xC2\xB7  #{}", node->down_id) : std::string());
		// a downstream pipeline: its stages, each with its jobs
		for (const Node& stage : node->children) {
			if (stage.kind != Node::Kind::Stage) {
				job_row(stage, 0.0f);
				continue;
			}
			RichList::Row head;
			head.key = stage.path;
			head.header = true;
			head.line1.push_back({ .tone = T::Text, .size = 3.0f, .icon = icon_of(stage.status), .tip = std::format("{}: {}", stage.name, ci::word(stage.status)) });
			head.line1.push_back({ .text = stage.name, .tone = T::Text, .bold = true });
			head.line1.push_back({ .text = std::format("{} job{}", stage.children.size(), stage.children.size() == 1 ? "" : "s"), .tone = T::Faint, .right = true, .size = -1.0f });
			add(std::move(head), {});
			for (const Node& j : stage.children) job_row(j, 18.0f);
		}
	} else {
		title = std::format("{}  \xC2\xB7  {}  \xC2\xB7  {} job{}", node->name, ci::word(node->status), node->children.size(), node->children.size() == 1 ? "" : "s");
		for (const Node& j : node->children) job_row(j, 0.0f);
	}
	set_text(pop_title_, title);
	const float row_h = pop_list_->line_height() + 8.0f; // the list's own rows (its font's metrics)
	const float height = std::clamp(row_h * static_cast<float>(rows.size()) + 6.0f, row_h + 6.0f, 460.0f);
	Rwidget_set_size(pop_box_, 420.0f, height);
	const int keep = pop_list_->selected();
	pop_list_->set_rows(std::move(rows));
	if (pop_list_->selected() < 0 || keep < 0) {
		// the first job that failed, else the first one
		int pick = -1;
		for (size_t i = 0; i < pop_default_.size() && pick < 0; ++i) {
			if (pop_default_[i].starts_with("log:")) {
				const Node* n = ci::walk_find(*pop_tree_, pop_default_[i].substr(4));
				if (n && n->status == Status::Failed && !n->allow_failure) pick = static_cast<int>(i);
			}
		}
		for (size_t i = 0; i < pop_default_.size() && pick < 0; ++i) {
			if (!pop_default_[i].empty() && pop_default_[i] != "back") pick = static_cast<int>(i);
		}
		pop_list_->select(pick);
	}
}

void CiCenter::popover_action(int, const std::string& what) {
	if (!pop_tree_) return;
	if (what == "back") {
		if (pop_stack_.size() > 1) pop_stack_.pop_back();
		fill_popover();
		return;
	}
	const size_t colon = what.find(':');
	if (colon == std::string::npos) return;
	const std::string verb = what.substr(0, colon), path = what.substr(colon + 1);
	const Node* n = ci::walk_find(*pop_tree_, path);
	if (!n) return;
	if (verb == "drill") {
		pop_stack_.push_back(path);
		fill_popover();
		return;
	}
	const Node job = *n;
	const std::string ref_name = pop_tree_->ref;
	if (verb == "play" || verb == "retry" || verb == "cancel") {
		job_command(pop_ref_, job, ref_name, verb);
		return;
	}
	if (verb == "log") {
		close_popover();
		const PipeRef ref = pop_ref_;
		if (pop_from_mr_) {
			// the MR's repository in the workspace: its pipeline in Pipelines, the job's log there
			size_t index = repos_.size();
			for (size_t i = 0; i < repos_.size(); ++i) {
				if (generic(repos_[i].dir) == generic(ref.via.dir) && repos_[i].remote.path == ref.via.remote.path) index = i;
			}
			if (index >= repos_.size()) {
				if (!job.url.empty()) Ropen_url(job.url.c_str());
				return;
			}
			repo_index_ = index;
			show_repo_name();
			shown_pipeline_ = ref.id;
			pending_reveal_ = path;
			has_tree_ = false;
			set_view(View::Pipelines);
			return;
		}
		if (has_tree_ && tree_.id == ref.id) reveal_job(path);
		else {
			pending_reveal_ = path;
			pick_pipeline(ref.id);
		}
	}
}

void CiCenter::open_menu(std::vector<std::pair<std::string, std::function<void()>>> items, float x, float y) {
	if (menu_ != R_INVALID_ID && Rwidget_is_valid(menu_)) Rwidget_destroy(menu_);
	menu_ = Rwidget_create(R_WIDGET_MENU);
	menu_actions_.clear();
	for (auto& [label, fn] : items) {
		if (label.empty()) {
			Rmenu_add_separator(menu_);
			continue;
		}
		const Rid item = Rmenu_add_item(menu_, label.c_str());
		menu_actions_.push_back(std::move(fn));
		Rwidget_set_user_handle(item, reinterpret_cast<void*>(static_cast<uintptr_t>(menu_actions_.size())));
		Rmenu_item_set_clicked_callback(item, &CiCenter::on_menu_item, this);
	}
	Rmenu_open(menu_, app_.window(), x, y);
}

void CiCenter::on_menu_item(Rid item, void* user_data) {
	auto* self = static_cast<CiCenter*>(user_data);
	const size_t i = static_cast<size_t>(reinterpret_cast<uintptr_t>(Rwidget_get_user_handle(item)));
	if (i == 0 || i > self->menu_actions_.size()) return;
	std::function<void()> fn = self->menu_actions_[i - 1];
	post_ui([fn] {
		if (fn) fn();
	});
}

void CiCenter::set_scope(const std::string& scope) {
	pipe_scope_ = scope;
	load_pipelines();
}

void CiCenter::toggle_mine() {
	pipe_mine_ = !pipe_mine_;
	const Repo* r = repo();
	if (pipe_mine_ && me_.empty() && r && r->remote.forge != Forge::None) {
		const Repo copy = *r;
		std::weak_ptr<bool> alive = alive_;
		run_async_slow([this, alive, copy] {
			auto me = std::make_shared<std::string>(fetch_me(copy));
			post_ui([this, alive, me] {
				const auto a = alive.lock();
				if (!a || !*a) return;
				me_ = *me;
				if (me_.empty()) app_.status("Who am I on the forge? glab / gh did not say (logged in?)");
				show_pipeline_rows();
			});
		});
	}
	show_pipeline_rows();
}

const Node* CiCenter::selected_pipeline_head() const {
	for (const Node& p : pipelines_) {
		if (p.id == shown_pipeline_) return &p;
	}
	return nullptr;
}

void CiCenter::load_tree(bool quiet) {
	const Repo* r = repo();
	if (!r || shown_pipeline_ == 0) return;
	const PipeRef ref{ *r, 0, shown_pipeline_ };
	const std::string key = tree_key(ref);
	// one read already (a popover, an earlier pick) of a pipeline that ended: no need to ask again
	if (!quiet) {
		if (auto it = trees_.find(key); it != trees_.end() && it->second.tree && it->second.tree->id == shown_pipeline_ && ci::terminal(it->second.tree->status)) {
			const auto tree = it->second.tree;
			apply_tree(shown_pipeline_, *tree);
			return;
		}
	}
	// a quiet refresh waits for the one under way; a pipeline picked supersedes it
	if (tree_loading_ && quiet) return;
	if (!quiet && !has_tree_) busy("Reading the pipeline\xE2\x80\xA6");
	tree_loading_ = true;
	const Repo copy = *r;
	const long long id = shown_pipeline_;
	const uint64_t generation = ++tree_request_;
	std::weak_ptr<bool> alive = alive_;
	run_async_slow([this, alive, copy, id, generation, ref, key] {
		std::string error;
		auto tree = std::make_shared<std::optional<Node>>(fetch_tree(copy, id, 0, error));
		post_ui([this, alive, tree, error, id, generation, ref, key] {
			const auto a = alive.lock();
			if (!a || !*a) return;
			// kept (a popover waiting on it is answered), whichever pipeline shows now
			if (*tree) remember_tree(ref, **tree);
			if (auto it = trees_.find(key); it != trees_.end() && !it->second.loading) {
				std::vector<TreeThen> waiters = std::move(it->second.waiters);
				it->second.waiters.clear();
				const auto shared = *tree ? it->second.tree : nullptr;
				for (TreeThen& w : waiters) w(shared, error);
			}
			if (generation != tree_request_) return; // a newer one is on its way
			tree_loading_ = false;
			if (id != shown_pipeline_) return;
			if (!*tree) {
				set_text(empty_title_, "The pipeline could not be read");
				set_text(empty_text_, error);
				set_visible(empty_, true);
				set_visible(Rwidget_get_parent(Rwidget_get_parent(log_)), false);
				return;
			}
			apply_tree(id, **tree);
		});
	});
}

bool CiCenter::is_open(const Node& n) const {
	if (n.kind == Node::Kind::Pipeline) return true;
	if (const auto it = folds_.find(n.path); it != folds_.end()) return it->second;
	return ci::default_open(n);
}

void CiCenter::refresh_tree_rows() {
	if (root_ == R_INVALID_ID) return;
	std::vector<Row> rows;
	if (has_tree_) {
		std::function<void(const Node&, int)> add = [&](const Node& n, int depth) {
			Row r;
			r.node = &n;
			r.depth = depth;
			r.has_children = !n.children.empty();
			r.open = r.has_children && is_open(n);
			rows.push_back(r);
			if (r.open) {
				for (const Node& c : n.children) add(c, depth + 1);
			}
		};
		add(tree_, 0);
	}
	rows_ = std::move(rows);
	texts_.clear();
	for (const Row& r : rows_) texts_.push_back(node_text(r));
	int select = rows_.empty() ? -1 : 0;
	for (size_t i = 0; i < rows_.size(); ++i) {
		if (rows_[i].node->path == selected_path_ && !selected_path_.empty()) select = static_cast<int>(i);
	}
	if (selected_path_.empty()) {
		// the first failed job, else the first running one
		for (size_t i = 0; i < rows_.size() && select <= 0; ++i) {
			const Node& n = *rows_[i].node;
			if (n.kind == Node::Kind::Job && n.status == Status::Failed && !n.allow_failure) select = static_cast<int>(i);
		}
		for (size_t i = 0; i < rows_.size() && select <= 0; ++i) {
			if (rows_[i].node->kind == Node::Kind::Job && rows_[i].node->status == Status::Running) select = static_cast<int>(i);
		}
	}
	Rlist_view_set_virtual_items(tree_list_, static_cast<int>(rows_.size()), &CiCenter::item_text, this);
	// the same rows painted: a chevron, the status icon, the name, the duration at the right
	if (tree_view_) {
		using T = RichList::Tone;
		std::vector<RichList::Row> list;
		list.reserve(rows_.size());
		for (const Row& r : rows_) {
			const Node& n = *r.node;
			RichList::Row row;
			row.key = n.path;
			row.indent = static_cast<float>(r.depth) * 16.0f;
			row.header = n.kind == Node::Kind::Stage;
			// (a fold opens / closes with a double click or Enter, as before)
			row.line1.push_back({ .text = r.has_children ? (r.open ? "\xE2\x96\xBE" : "\xE2\x96\xB8") : "", .tone = T::Faint, .width = 12.0f });
			const bool allowed = n.allow_failure && n.status == Status::Failed;
			row.line1.push_back({ .tone = T::Text, .size = 2.0f, .icon = icon_of(n.status, allowed), .tip = ci::word(n.status) });
			std::string name;
			if (n.kind == Node::Kind::Pipeline) name = n.name.starts_with("#") ? std::format("Pipeline {}", n.name) : std::format("{} #{}", n.name, n.id);
			else name = n.name;
			const bool strong = n.kind == Node::Kind::Pipeline || n.kind == Node::Kind::Stage;
			row.line1.push_back({ .text = name, .tone = n.status == Status::Failed && !allowed ? T::Danger : T::Text, .bold = strong });
			if (n.kind == Node::Kind::Pipeline && !n.ref.empty()) row.line1.push_back({ .text = n.ref, .tone = T::Info, .size = -1.0f });
			if (n.kind == Node::Kind::Stage) row.line1.push_back({ .text = std::to_string(n.children.size()), .tone = T::Faint, .chip = true, .size = -2.0f, .tip = "jobs" });
			if (n.kind == Node::Kind::Bridge) row.line1.push_back({ .text = n.down_id ? std::format("\xE2\x87\xA2 pipeline #{}", n.down_id) : std::string("\xE2\x87\xA2"), .tone = T::Info, .size = -1.0f });
			row.line1.push_back({ .text = "", .fill = true });
			if (const std::string d = ci::duration_text(n.duration); !d.empty() && n.kind != Node::Kind::Step) row.line1.push_back({ .text = d, .tone = T::Faint, .right = true, .size = -1.0f });
			if (allowed) row.line1.push_back({ .text = "allowed", .tone = T::Warning, .right = true, .chip = true, .size = -2.0f, .tip = "Failed, allowed to fail" });
			else if (!n.failure_reason.empty() && n.status == Status::Failed) row.line1.push_back({ .text = n.failure_reason, .tone = T::Danger, .right = true, .chip = true, .size = -2.0f });
			else if (n.status == Status::Manual) row.line1.push_back({ .text = "manual", .tone = T::Dim, .right = true, .chip = true, .size = -2.0f });
			list.push_back(std::move(row));
		}
		tree_view_->set_rows(std::move(list));
	}
	if (select >= 0) {
		Rlist_view_set_selected(tree_list_, select);
		Rlist_view_scroll_to_item(tree_list_, select);
		if (tree_view_) tree_view_->select(select);
		selected_path_ = rows_[static_cast<size_t>(select)].node->path;
	}
	std::string count;
	if (has_tree_) {
		size_t jobs = 0, failed = 0, running = 0;
		ci::walk(tree_, [&](const Node& n, int) {
			if (n.kind != Node::Kind::Job) return;
			++jobs;
			failed += n.status == Status::Failed && !n.allow_failure;
			running += ci::active(n.status);
		});
		count = std::format("{} jobs", jobs);
		if (running) count += std::format(" \xC2\xB7 {} running", running);
		if (failed) count += std::format(" \xC2\xB7 {} failed", failed);
		if (!ci::terminal(tree_.status)) count += " \xC2\xB7 refreshed while it runs";
	}
	set_text(count_, count);
}

std::string CiCenter::node_text(const Row& r) const {
	const Node& n = *r.node;
	std::string text(static_cast<size_t>(r.depth) * 3, ' ');
	text += r.has_children ? (r.open ? "\xE2\x96\xBE " : "\xE2\x96\xB8 ") : "  ";
	text += ci::glyph(n.status);
	text += ' ';
	if (n.kind == Node::Kind::Pipeline) {
		text += n.name.starts_with("#") ? std::format("Pipeline {}", n.name) : std::format("{} #{}", n.name, n.id);
		if (!n.ref.empty()) text += "  \xC2\xB7 " + n.ref;
	} else {
		text += n.name;
		if (n.kind == Node::Kind::Stage) text += std::format("  ({})", n.children.size());
		if (n.kind == Node::Kind::Bridge) text += n.down_id ? std::format("  \xE2\x87\xA2 pipeline #{}", n.down_id) : std::string("  \xE2\x87\xA2");
	}
	text += std::format("  {}", ci::word(n.status));
	if (n.allow_failure && n.status == Status::Failed) text += " (allowed)";
	if (const std::string d = ci::duration_text(n.duration); !d.empty() && n.kind != Node::Kind::Step) text += "  \xC2\xB7 " + d;
	if (!n.failure_reason.empty() && n.status == Status::Failed) text += "  \xC2\xB7 " + n.failure_reason;
	return text;
}

const char* CiCenter::item_text(Rid list, int index, void* user_data) {
	auto* self = static_cast<CiCenter*>(user_data);
	const std::vector<std::string>& texts = list == self->mr_list_ ? self->mr_texts_ : list == self->repo_list_ ? self->repo_texts_ : self->texts_;
	if (index < 0 || static_cast<size_t>(index) >= texts.size()) return "";
	return texts[static_cast<size_t>(index)].c_str();
}

const Node* CiCenter::selected_node() const {
	if (tree_list_ == R_INVALID_ID) return nullptr;
	const int i = Rlist_view_get_selected(tree_list_);
	if (i < 0 || static_cast<size_t>(i) >= rows_.size()) return nullptr;
	return rows_[static_cast<size_t>(i)].node;
}

void CiCenter::show_selected_node(bool force) {
	update_buttons();
	const Node* n = selected_node();
	if (!n) return;
	selected_path_ = n->path;
	std::string title = n->kind == Node::Kind::Pipeline ? ci::verdict(*n) : std::format("{} {} \xC2\xB7 {}", ci::glyph(n->status), n->name, ci::word(n->status));
	set_text(title_, title);
	set_class(title_, "t-red", n->status == Status::Failed && !n->allow_failure);
	set_class(title_, "t-emerald", n->status == Status::Success);
	std::string hint;
	if (n->kind == Node::Kind::Job) {
		hint = n->stage.empty() ? std::string() : "stage " + n->stage;
		if (const std::string d = ci::duration_text(n->duration); !d.empty()) hint += (hint.empty() ? "" : "  \xC2\xB7  ") + d;
		if (!n->user.empty()) hint += "  \xC2\xB7  by " + n->user;
		if (!n->failure_reason.empty()) hint += "  \xC2\xB7  " + n->failure_reason;
	} else if (n->kind == Node::Kind::Pipeline) {
		hint = std::format("{}  \xC2\xB7  {}", n->ref, n->source);
		if (!n->sha.empty()) hint += "  \xC2\xB7  " + n->sha.substr(0, 8);
		if (!n->user.empty()) hint += "  \xC2\xB7  by " + n->user;
	} else if (n->kind == Node::Kind::Bridge) {
		hint = n->down_id ? std::format("downstream pipeline #{} (project {})", n->down_id, n->down_project) : std::string("not started");
	}
	set_text(hint_, hint);
	if (n->kind == Node::Kind::Job && n->id) {
		set_visible(empty_, false);
		set_visible(Rwidget_get_parent(Rwidget_get_parent(log_)), true);
		set_visible(errors_list_, log_job_ == n->id && !errors_.empty());
		if (force || log_job_ != n->id) load_log(*n, false);
		return;
	}
	// a pipeline, stage or bridge: what is in it
	log_job_ = 0;
	log_timer_.cancel();
	set_visible(Rwidget_get_parent(Rwidget_get_parent(log_)), false);
	set_visible(errors_list_, false);
	set_visible(empty_, true);
	set_text(empty_title_, title);
	std::string text;
	const auto failed = ci::failed_jobs(*n);
	if (!failed.empty()) {
		text = "Failed: ";
		for (size_t i = 0; i < failed.size() && i < 12; ++i) text += (i ? ", " : "") + failed[i]->name;
		text += "\n\nSelect a job for its log; To Bot drafts its errors for a bot.";
	} else {
		size_t jobs = 0;
		ci::walk(*n, [&](const Node& x, int) { jobs += x.kind == Node::Kind::Job; });
		text = std::format("{} jobs. Select one for its log. Enter folds / opens a node.", jobs);
	}
	set_text(empty_text_, text);
}

void CiCenter::load_log(const Node& job, bool quiet) {
	const Repo* r = repo();
	if (!r) return;
	if (log_loading_ && quiet) return;
	const bool same = log_job_ == job.id;
	log_job_ = job.id;
	if (!quiet && !same) {
		log_text_ = "Reading the log\xE2\x80\xA6\n";
		show_log();
	}
	log_loading_ = true;
	const Repo copy = *r;
	const long long id = job.id, project = job.project;
	const bool running = ci::active(job.status);
	std::weak_ptr<bool> alive = alive_;
	run_async_slow([this, alive, copy, id, project] {
		bool ok = false;
		auto text = std::make_shared<std::string>(fetch_log(copy, id, project, ok));
		post_ui([this, alive, text, id, ok] {
			const auto a = alive.lock();
			if (!a || !*a) return;
			log_loading_ = false;
			if (id != log_job_) return;
			if (*text == log_text_) return;
			log_text_ = ok && text->empty() ? std::string("(no log yet)\n") : std::move(*text);
			show_log();
		});
	});
	// a running job's log follows while it shows
	if (running && modal_ && modal_->visible()) {
		if (!log_timer_.active()) {
			log_timer_.start(3.0, true, [this] {
				const Node* n = selected_node();
				if (!modal_ || !modal_->visible() || !n || n->id != log_job_ || !ci::active(n->status)) {
					log_timer_.cancel();
					return;
				}
				load_log(*n, true);
			});
		}
	} else {
		log_timer_.cancel();
	}
}

void CiCenter::show_log() {
	if (log_ == R_INVALID_ID) return;
	const std::string shown = ci::tail_lines(log_text_, 5000, 2u << 20);
	Rtext_editor_set_text(log_, shown.c_str());
	color_log(shown);
	// Follow: the end in view (off: the place the user scrolled to stays)
	if (follow_) {
		const int last = std::max(0, Rtext_editor_get_line_count(log_) - 1);
		Rtext_editor_set_cursor(log_, last, 0);
		Rtext_editor_scroll_to_line(log_, last);
	}
	errors_.clear();
	Rlist_view_clear_items(errors_list_);
	for (const session::BuildError& e : session::parse_build_errors(shown, 80)) {
		if (e.path.empty() || e.line <= 0) continue;
		Shown s{ e.path, e.line, e.column, e.message };
		std::string where = e.path;
		if (const size_t slash = where.find_last_of("/\\"); slash != std::string::npos) where = where.substr(slash + 1);
		Rlist_view_add_item(errors_list_, std::format("{} {}:{}   {}", e.warning ? "\xE2\x9A\xA0" : "\xE2\x86\xB3", where, e.line, first_line(e.message, 140)).c_str());
		errors_.push_back(std::move(s));
		if (errors_.size() >= 60) break;
	}
	set_visible(errors_list_, !errors_.empty());
}

namespace {

bool has_word(std::string_view line, std::initializer_list<std::string_view> words) {
	for (std::string_view w : words) {
		if (line.find(w) != std::string_view::npos) return true;
	}
	return false;
}

} // namespace

void CiCenter::color_log(const std::string& shown) {
	if (log_ == R_INVALID_ID) return;
	// a language of its own with nothing in it: the editor paints token spans only over a language's lines
	static const bool registered = [] {
		RLanguageDesc d{};
		d.name = "CI Log";
		return Rlanguage_register(&d) != 0;
	}();
	if (registered) Rtext_editor_set_language(log_, "CI Log");
	std::vector<int> red;        // (line, from, to) triples: the error lines, tinted
	std::vector<uint32_t> marks; // a bar per line by the line numbers: red error, amber warning, green success, accent a command
	std::vector<int> spans;      // (line, from, to, token), sorted: the level's color, the links blue
	const auto pal = appearance::palette();
	auto hex = [](const appearance::Rgba& c) {
		return (static_cast<uint32_t>(c.r * 255.0f) << 16) | (static_cast<uint32_t>(c.g * 255.0f) << 8) | static_cast<uint32_t>(c.b * 255.0f);
	};
	const uint32_t bar = static_cast<uint32_t>(R_LINE_MARK_BAR) << 24;
	int index = 0;
	size_t start = 0;
	while (start <= shown.size()) {
		size_t end = shown.find('\n', start);
		if (end == std::string::npos) end = shown.size();
		const std::string_view line(shown.data() + start, end - start);
		uint32_t mark = 0;
		int token = static_cast<int>(R_TOKEN_VARIABLE); // the whole line's color (plain: the text's; no dotted names / numbers colored) (the theme's syntax: String red, Attribute amber, Function green, Heading, Comment dim)
		const bool error = has_word(line, { "error", "Error", "ERROR", "FAIL", "fatal", "Fatal", "panic:", "Exception", "\xE2\x9C\x95", "Job failed" }) &&
			!has_word(line, { "0 errors", "no error", "0 failed" });
		if (error) {
			red.insert(red.end(), { index, 0, static_cast<int>(line.size()) });
			mark = bar | hex(pal.red);
			token = static_cast<int>(R_TOKEN_STRING);
		} else if (has_word(line, { "warning", "Warning", "WARN", "deprecated", "Deprecated" })) {
			mark = bar | hex(pal.amber);
			token = static_cast<int>(R_TOKEN_ATTRIBUTE);
		} else if (has_word(line, { "Job succeeded", "PASS", "passed", "--- ok", " ok ", "\xE2\x9C\x93", "SUCCESS", "Success" }) || line.starts_with("ok ") || line.starts_with("ok\t")) {
			mark = bar | hex(pal.green);
			token = static_cast<int>(R_TOKEN_FUNCTION);
		} else if (line.starts_with("$ ")) {
			mark = bar | hex(pal.accent);
			token = static_cast<int>(R_TOKEN_HEADING);
		} else if (line.starts_with("section_") || line.starts_with("Running with") || line.starts_with("Executing") || line.starts_with("Preparing") ||
				   line.starts_with("Getting source") || line.starts_with("Fetching") || line.starts_with("Checking out") || line.starts_with("Skipping") ||
				   line.starts_with("Cleaning up") || line.starts_with("Using ") || line.starts_with("Uploading")) {
			token = static_cast<int>(R_TOKEN_COMMENT);
		}
		marks.push_back(mark);
		// file:line, drawn as a link (a click opens it)
		int link_from = -1, link_to = -1;
		if (!line.starts_with("$ ") && line.size() < 2000) {
			for (const session::BuildError& e : session::parse_build_errors(line, 2)) {
				if (e.path.empty() || e.line <= 0) continue;
				const size_t at = line.find(e.path);
				if (at == std::string_view::npos) continue;
				size_t to = at + e.path.size();
				while (to < line.size() && (line[to] == ':' || std::isdigit(static_cast<unsigned char>(line[to])))) ++to;
				link_from = static_cast<int>(at);
				link_to = static_cast<int>(to);
				break;
			}
		}
		const int n = static_cast<int>(line.size());
		auto piece = [&](int from, int to, int tok) {
			if (to > from && tok >= 0) spans.insert(spans.end(), { index, from, to, tok });
		};
		if (link_from >= 0) {
			piece(0, link_from, token);
			piece(link_from, link_to, static_cast<int>(R_TOKEN_LINK));
			piece(link_to, n, token);
		} else {
			piece(0, n, token);
		}
		++index;
		if (end == shown.size()) break;
		start = end + 1;
	}
	Rtext_editor_set_highlights(log_, red.empty() ? nullptr : red.data(), static_cast<int>(red.size() / 3), pal.red.r, pal.red.g, pal.red.b, 0.10f);
	Rtext_editor_set_line_marks(log_, marks.data(), static_cast<int>(marks.size()));
	Rtext_editor_set_token_spans(log_, spans.empty() ? nullptr : spans.data(), static_cast<int>(spans.size() / 4));
}

int CiCenter::on_log_event(Rid editor, const REvent* event, void* user_data) {
	auto* self = static_cast<CiCenter*>(user_data);
	if (event->type != R_EVENT_MOUSE_DOWN || event->button != R_MOUSE_LEFT || event->clicks != 1) return R_FALSE;
	int line = 0, column = 0;
	if (!Rtext_editor_get_position_at(editor, event->local_x, event->local_y, &line, &column)) return R_FALSE;
	const char* all = Rtext_editor_get_text(editor);
	if (!all) return R_FALSE;
	std::string_view text(all);
	for (int i = 0; i < line && !text.empty(); ++i) {
		const size_t nl = text.find('\n');
		text = nl == std::string_view::npos ? std::string_view() : text.substr(nl + 1);
	}
	const std::string_view row = text.substr(0, text.find('\n'));
	for (const session::BuildError& e : session::parse_build_errors(row, 2)) {
		if (e.path.empty() || e.line <= 0) continue;
		const size_t at = row.find(e.path);
		if (at == std::string_view::npos) continue;
		size_t to = at + e.path.size();
		while (to < row.size() && (row[to] == ':' || std::isdigit(static_cast<unsigned char>(row[to])))) ++to;
		// only a click on the link itself: the rest of the line selects as text does
		if (column < static_cast<int>(at) || column > static_cast<int>(to)) return R_FALSE;
		const std::string path = e.path;
		const int l = e.line, c = e.column;
		post_ui([self, path, l, c] { self->open_shown(path, l, c); });
		return R_TRUE;
	}
	return R_FALSE;
}

void CiCenter::open_location(size_t index) {
	if (index >= errors_.size()) return;
	const Shown& e = errors_[index];
	open_shown(e.path, e.line, e.column);
}

void CiCenter::open_shown(const std::string& where, int line, int column) {
	const Shown e{ where, line, column, {} };
	const Repo* r = repo();
	std::string written = e.path;
	std::replace(written.begin(), written.end(), '\\', '/');
	std::error_code error;
	fs::path path;
	if (fs::path(written).is_absolute() && fs::exists(written, error)) path = written;
	// a CI path (/builds/group/repo/svc/a.go): its tail under the worktree
	if (path.empty() && r) {
		std::string tail = written;
		while (tail.starts_with("./")) tail.erase(0, 2);
		while (!tail.empty()) {
			while (tail.starts_with("/")) tail.erase(0, 1);
			if (tail.empty()) break;
			if (fs::exists(r->dir / tail, error) && fs::is_regular_file(r->dir / tail, error)) {
				path = r->dir / tail;
				break;
			}
			const size_t slash = tail.find('/');
			if (slash == std::string::npos) break;
			tail = tail.substr(slash + 1);
		}
	}
	if (path.empty()) {
		app_.status("Not found in {}: {}", r ? r->name : std::string("the repository"), e.path);
		return;
	}
	TextPos pos;
	pos.line = std::max(0, e.line - 1);
	pos.column = std::max(0, e.column - 1);
	app_.docs().open_at(path, pos);
	if (modal_ && !modal_->pinned()) modal_->close();
}

// ---------------------------------------------------------------------------
//  Watching
// ---------------------------------------------------------------------------

void CiCenter::watch_command(const std::string& command, const std::string& cwd, const std::string& who, const std::string& emoji, Rid avatar, const fs::path& png) {
	const ci::Trigger t = ci::trigger_of(command, cwd);
	if (t.kind == ci::Trigger::Kind::None) return;
	const double since = epoch();
	std::weak_ptr<bool> alive = alive_;
	run_async([this, alive, t, who, emoji, avatar, png, since] {
		auto r = std::make_shared<std::optional<Repo>>(read_repo(t.cwd));
		post_ui([this, alive, r, t, who, emoji, avatar, png, since] {
			const auto a = alive.lock();
			if (!a || !*a || !*r || (*r)->remote.forge == Forge::None) return;
			if (t.forge != Forge::None && t.forge != (*r)->remote.forge) return;
			if (muted(generic((*r)->dir))) return; // muted from a card's ⋯
			Watch w;
			w.repo = **r;
			w.ref = t.ref.empty() ? w.repo.branch : t.ref;
			w.workflow = t.workflow;
			w.pipeline = t.id;
			// a retry restarts a pipeline that exists: no need for a new one
			w.since = t.kind == ci::Trigger::Kind::Retry ? 0.0 : since - 20.0;
			w.found_by = since + kFindFor;
			w.who = who;
			w.emoji = emoji;
			w.avatar = avatar;
			w.png = png;
			w.next = epoch() + (t.kind == ci::Trigger::Kind::Push ? 8.0 : 4.0);
			add_watch(std::move(w));
		});
	});
}

void CiCenter::add_watch(Watch w) {
	const std::string dir = generic(w.repo.dir);
	for (Watch& x : watches_) {
		if (x.done || generic(x.repo.dir) != dir) continue;
		const bool same = (w.pipeline && x.pipeline == w.pipeline) || (!w.pipeline && x.ref == w.ref && x.workflow == w.workflow && !x.has_tree);
		if (!same) continue;
		// already watched: who started it again, sooner
		x.who = w.who;
		x.emoji = w.emoji;
		x.avatar = w.avatar;
		x.png = w.png;
		x.since = std::min(x.since, w.since);
		x.found_by = std::max(x.found_by, w.found_by);
		x.next = std::min(x.next, w.next);
		x.interval = kMinInterval;
		schedule_poll();
		return;
	}
	std::erase_if(watches_, [](const Watch& x) { return x.done; });
	if (watches_.size() >= 20) watches_.erase(watches_.begin());
	watches_.push_back(std::move(w));
	update_status();
	schedule_poll();
}

void CiCenter::schedule_poll() {
	const double now = epoch();
	double next = 1e18;
	for (const Watch& w : watches_) {
		if (!w.done && !w.fetching) next = std::min(next, w.next);
	}
	// the pipeline in view, while it runs
	if (modal_ && modal_->visible() && has_tree_ && !ci::terminal(tree_.status)) next = std::min(next, now + 6.0);
	if (next >= 1e17) {
		poll_timer_.cancel();
		return;
	}
	poll_timer_.start(std::max(0.5, next - now), false, [this] { poll(); });
}

void CiCenter::poll() {
	const double now = epoch();
	if (modal_ && modal_->visible() && has_tree_ && !ci::terminal(tree_.status) && view_ == View::Pipelines) load_tree(true);
	for (size_t i = 0; i < watches_.size(); ++i) {
		Watch& w = watches_[i];
		if (w.done || w.fetching || w.next > now) continue;
		w.fetching = true;
		const Repo target = w.repo;
		const std::string ref = w.ref, workflow = w.workflow;
		const long long pipeline = w.pipeline;
		const double since = w.since;
		std::weak_ptr<bool> alive = alive_;
		const std::string key = generic(target.dir) + "\x01" + ref + "\x01" + std::to_string(pipeline);
		run_async_slow([this, alive, target, ref, workflow, pipeline, since, key] {
			std::string error;
			long long id = pipeline;
			if (id == 0) {
				for (const Node& p : fetch_pipelines(target, ref, workflow, error)) {
					const double created = ci::iso_seconds(p.created_at);
					if (since <= 0.0 || created >= since) {
						id = p.id;
						break;
					}
				}
			}
			auto tree = std::make_shared<std::optional<Node>>();
			if (id) *tree = fetch_tree(target, id, 0, error);
			post_ui([this, alive, tree, id, key] {
				const auto a = alive.lock();
				if (!a || !*a) return;
				const double now = epoch();
				std::vector<size_t> touched;
				for (size_t wi = 0; wi < watches_.size(); ++wi) {
					Watch& w = watches_[wi];
					if (w.done || !w.fetching || generic(w.repo.dir) + "\x01" + w.ref + "\x01" + std::to_string(w.pipeline) != key) continue;
					w.fetching = false;
					touched.push_back(wi);
					if (!*tree) {
						// no pipeline (yet): a push may take a few seconds to start one
						if (now > w.found_by) w.done = true;
						w.next = now + std::min(kMaxInterval, w.interval *= 1.5);
						continue;
					}
					w.pipeline = id;
					const std::string text = ci::tree_text(**tree);
					w.interval = text == w.last ? std::min(kMaxInterval, w.interval * 1.6) : kMinInterval;
					w.last = text;
					w.tree = std::make_shared<const Node>(std::move(**tree));
					w.has_tree = true;
					w.next = now + w.interval;
					if (ci::active(w.tree->status)) w.seen_active = true;
					else if (ci::terminal(w.tree->status)) {
						// told when it ran while watched, or when it is a new one (created after the command):
						// a retried pipeline that has not restarted yet looks finished
						if (w.seen_active || w.since > 0.0) finished(w);
						else if (now > w.found_by) w.done = true;
						else w.next = now + kMinInterval;
					}
					// the modal shows it: its tree follows
					if (modal_ && modal_->visible() && view_ == View::Pipelines && repo() && generic(repo()->dir) == generic(w.repo.dir) && shown_pipeline_ == w.pipeline) {
						if (!tree_loading_) {
							tree_ = *w.tree;
							has_tree_ = true;
							refresh_tree_rows();
							show_selected_node(false);
						}
					}
				}
				// the cards of the tool calls that wait on it
				for (size_t wi : touched) {
					if (wi < watches_.size()) update_links(watches_[wi]);
				}
				if (!touched.empty()) cards_changed();
				update_status();
				schedule_poll();
			});
		});
	}
	update_status();
	schedule_poll();
}

void CiCenter::finished(Watch& w) {
	if (w.done) return;
	w.done = true;
	const Node& p = *w.tree;
	const bool failed = p.status == Status::Failed;
	std::string verdict = ci::verdict(p);
	status_text_ = std::format("{} {}", w.repo.name, verdict);
	status_failed_ = failed;
	const std::string who = w.who.empty() ? std::string("You") : w.who;
	const std::string text = std::format("{} {} \xC2\xB7 {} \xC2\xB7 {}", w.emoji, who, w.repo.name, verdict);
	const std::string dir = generic(w.repo.dir);
	const long long id = p.id;
	auto go = [this, dir, id] {
		preferred_repo_ = dir;
		shown_pipeline_ = id;
		selected_path_.clear();
		open("pipelines");
	};
	const Toast::Kind kind = failed ? Toast::Kind::Error : Toast::Kind::Info;
	if (w.avatar != R_INVALID_ID) app_.toast().show_as(w.avatar, kind, text, "Open", go, failed ? 12.0 : 7.0);
	else app_.toast().show(kind, text, "Open", go, failed ? 12.0 : 7.0);
	if (!Rwindow_is_active(app_.window())) {
		const auto argv = session::notify_argv(std::format("{} {} \xC2\xB7 {}", w.emoji, who, w.repo.name), verdict, w.png);
		run_async_slow([argv] { Process::run(argv, {}); });
	}
	update_status();
	// the inbox and routines (pipeline_failed / pipeline_passed)
	if (signals::wanted() && (failed || p.status == Status::Success)) {
		signals::Signal sig;
		sig.kind = failed ? "pipeline_failed" : "pipeline_passed";
		sig.dir = dir;
		sig.vars = { { "pipeline.id", std::to_string(p.id) }, { "pipeline.url", p.url }, { "pipeline.ref", w.ref.empty() ? p.ref : w.ref },
			{ "pipeline.status", failed ? "failed" : "passed" }, { "pipeline.verdict", verdict }, { "repo.name", w.repo.name }, { "repo.dir", dir },
			{ "repo.branch", w.repo.branch }, { "who", who }, { "who.emoji", w.emoji }, { "pipeline.project", std::to_string(p.project) } };
		if (const auto jobs = ci::failed_jobs(p); !jobs.empty()) {
			sig.vars["failed.job"] = jobs.front()->name;
			sig.vars["failed.stage"] = jobs.front()->stage;
			sig.vars["failed.job_id"] = std::to_string(jobs.front()->id);
			sig.vars["failed.project"] = std::to_string(jobs.front()->project);
			std::string all;
			for (const Node* j : jobs) all += (all.empty() ? "" : ", ") + j->name;
			sig.vars["failed.jobs"] = all;
		}
		signals::emit(sig);
	}
}

// ---------------------------------------------------------------------------
//  Cards: the tool calls of a session that wait on a pipeline
// ---------------------------------------------------------------------------

void CiCenter::link(const std::string& key, const std::string& parent, const std::string& command, const std::string& description, const std::string& cwd,
	const std::string& who, const std::string& emoji, Rid avatar, const fs::path& png) {
	if (key.empty() || links_.count(key)) return;
	const ci::Link l = ci::link_of(command, description, cwd);
	if (!l.found) return;
	LinkRec& rec = links_[key];
	rec.key = key;
	rec.parent = parent;
	if (!parent.empty()) parents_.insert(parent);
	rec.cwd = l.cwd.empty() ? cwd : l.cwd;
	rec.ref = l.ref;
	rec.pipeline = l.id;
	rec.loose = l.loose;
	rec.trigger = ci::trigger_of(command, cwd).kind != ci::Trigger::Kind::None;
	rec.at = epoch();
	// the oldest ended ones go (a session can wait on many)
	if (links_.size() > 300) {
		auto oldest = links_.end();
		for (auto it = links_.begin(); it != links_.end(); ++it) {
			if (it->first != key && (oldest == links_.end() || it->second.at < oldest->second.at)) oldest = it;
		}
		if (oldest != links_.end()) links_.erase(oldest);
	}
	std::weak_ptr<bool> alive = alive_;
	const std::string dir = rec.cwd;
	const ci::Forge forge = l.forge;
	run_async([this, alive, key, dir, forge, who, emoji, avatar, png] {
		auto r = std::make_shared<std::optional<Repo>>(read_repo(dir));
		post_ui([this, alive, key, r, forge, who, emoji, avatar, png] {
			const auto a = alive.lock();
			if (!a || !*a) return;
			const auto it = links_.find(key);
			if (it == links_.end()) return;
			LinkRec& rec = it->second;
			// not a repository on a forge: nothing to show (kept: not asked again)
			if (!*r || (*r)->remote.forge == Forge::None || (forge != Forge::None && forge != (*r)->remote.forge) || muted(generic((*r)->dir))) {
				rec.failed = true;
				return;
			}
			rec.resolved = true;
			rec.repo = **r;
			const std::string dir = generic(rec.repo.dir);
			// only "the pipeline": the newest one watched in that repository
			if (rec.loose || (!rec.pipeline && rec.ref.empty())) {
				for (auto w = watches_.rbegin(); w != watches_.rend(); ++w) {
					if (generic(w->repo.dir) != dir) continue;
					rec.pipeline = w->pipeline;
					rec.ref = w->ref;
					update_links(*w);
					cards_changed();
					return;
				}
			}
			if (rec.ref.empty()) rec.ref = (*r)->branch;
			auto waiting_card = [&] {
				rec.card = {};
				rec.card.key = rec.key;
				rec.card.repo = (*r)->name;
				rec.card.host = (*r)->remote.host;
				rec.card.branch = rec.ref;
				rec.card.who = who;
				rec.card.emoji = emoji;
				rec.card.waiting = true;
				rec.has_card = true;
			};
			// a push / run: the pipeline it starts is found by the watch watch_command adds
			if (rec.trigger) {
				for (const Watch& w : watches_) {
					if (!w.done && w.since > 0.0 && w.since >= rec.at - 60.0 && generic(w.repo.dir) == dir && w.ref == rec.ref) {
						update_links(w);
						cards_changed();
						return;
					}
				}
				waiting_card();
				cards_changed();
				return;
			}
			if (const Watch* w = watch_of(rec); w && (!w->done || rec.pipeline)) {
				update_links(*w);
				cards_changed();
				return;
			}
			// watched from now on: its newest pipeline (or the one named)
			Watch w;
			w.repo = **r;
			w.ref = rec.ref;
			w.pipeline = rec.pipeline;
			w.since = 0.0;
			w.found_by = epoch() + kFindFor;
			w.who = who;
			w.emoji = emoji;
			w.avatar = avatar;
			w.png = png;
			w.next = epoch() + 0.5;
			waiting_card();
			add_watch(std::move(w));
			cards_changed();
		});
	});
}

const CiCenter::Watch* CiCenter::watch_of(const LinkRec& r) const {
	if (!r.resolved) return nullptr;
	const std::string dir = generic(r.repo.dir);
	for (auto w = watches_.rbegin(); w != watches_.rend(); ++w) {
		if (generic(w->repo.dir) != dir) continue;
		if (r.pipeline ? w->pipeline == r.pipeline : w->ref == r.ref) return &*w;
	}
	return nullptr;
}

void CiCenter::update_links(const Watch& w) {
	const std::string dir = generic(w.repo.dir);
	for (auto& [key, r] : links_) {
		if (!r.resolved || generic(r.repo.dir) != dir) continue;
		if (r.pipeline ? r.pipeline != w.pipeline : r.ref != w.ref) continue;
		// a push's card: the pipeline started after it, not an older one of the branch
		if (r.trigger && !r.pipeline && !(w.since > 0.0 && w.since >= r.at - 60.0)) continue;
		// pinned to the pipeline found: a newer one of the branch is another card
		if (w.pipeline) r.pipeline = w.pipeline;
		ci::Card c;
		c.key = key;
		c.repo = w.repo.name;
		c.host = w.repo.remote.host;
		c.branch = w.ref;
		c.who = w.who;
		c.emoji = w.emoji;
		c.waiting = !w.has_tree;
		if (w.has_tree) {
			c.g = ci::glance(*w.tree);
			r.tree = w.tree;
			r.has_tree = true;
		}
		c.done = w.done || (w.has_tree && ci::terminal(w.tree->status));
		if (r.has_card && r.card.g.id == c.g.id) c.errors = r.card.errors;
		const bool ended = c.done && !(r.has_card && r.card.done);
		r.card = std::move(c);
		r.has_card = true;
		if (r.card.g.status == Status::Failed) fetch_errors(r);
		if (ended) save_cards();
	}
}

void CiCenter::fetch_errors(LinkRec& r) {
	if (r.errors_asked || !r.has_tree) return;
	const auto failed = ci::failed_jobs(*r.tree);
	if (failed.empty() || !failed.front()->id) return;
	r.errors_asked = true;
	const Repo repo = r.repo;
	const long long job = failed.front()->id, project = failed.front()->project, pipeline = r.card.g.id;
	const std::string key = r.key;
	std::weak_ptr<bool> alive = alive_;
	run_async_slow([this, alive, repo, job, project, pipeline, key] {
		bool ok = false;
		const std::string log = fetch_log(repo, job, project, ok);
		auto errors = std::make_shared<std::vector<std::string>>();
		if (ok) {
			const std::string tail = ci::tail_lines(log, 400, 200000);
			for (const session::BuildError& e : session::parse_build_errors(tail, 40)) {
				if (e.warning || e.path.empty() || e.line <= 0) continue;
				std::string where = e.path;
				std::replace(where.begin(), where.end(), '\\', '/');
				// a CI path (/builds/group/repo/svc/a.go): from the repository on
				if (const size_t at = where.find("/" + repo.name + "/"); at != std::string::npos) where = where.substr(at + repo.name.size() + 2);
				errors->push_back(std::format("{}:{}: {}", where, e.line, first_line(e.message, 160)));
				if (errors->size() >= 3) break;
			}
			// nothing a compiler said: the log's last words
			if (errors->empty()) {
				std::vector<std::string> lines;
				std::istringstream in(ci::tail_lines(log, 12, 4000));
				for (std::string line; std::getline(in, line);) {
					if (!trimmed(line).empty()) lines.push_back(first_line(line, 160));
				}
				const size_t from = lines.size() > 3 ? lines.size() - 3 : 0;
				for (size_t i = from; i < lines.size(); ++i) errors->push_back(lines[i]);
			}
		}
		post_ui([this, alive, errors, pipeline, key] {
			const auto a = alive.lock();
			if (!a || !*a) return;
			const auto it = links_.find(key);
			if (it == links_.end() || it->second.card.g.id != pipeline || errors->empty()) return;
			// the other cards of the same pipeline too
			for (auto& [k, r] : links_) {
				if (r.has_card && r.card.g.id == pipeline && generic(r.repo.dir) == generic(it->second.repo.dir)) {
					r.card.errors = *errors;
					r.errors_asked = true;
				}
			}
			save_cards();
			cards_changed();
		});
	});
}

std::optional<ci::Card> CiCenter::card(const std::string& key) const {
	if (key.empty()) return std::nullopt;
	const LinkRec* found = nullptr;
	if (const auto it = links_.find(key); it != links_.end()) found = &it->second;
	// a subagent's step that waits on it
	if ((!found || !found->has_card) && parents_.count(key)) {
		for (const auto& [k, r] : links_) {
			if (r.parent == key && r.has_card && (!found || !found->has_card || r.at > found->at)) found = &r;
		}
	}
	if (!found || !found->has_card || found->dismissed || (found->resolved && muted(generic(found->repo.dir)))) return std::nullopt;
	return found->card;
}

void CiCenter::card_action(const std::string& key, const std::string& what) {
	const auto c = card(key);
	if (!c) return;
	const LinkRec* rec = nullptr;
	for (const auto& [k, r] : links_) {
		if (r.has_card && r.card.key == c->key) rec = &r;
	}
	if (!rec) return;
	if (what == "dismiss" || what == "unwatch" || what == "mute") {
		const std::string dir = generic(rec->repo.dir);
		const long long id = c->g.id;
		// the card goes (every link showing it), kept dismissed in ci-cards.json
		for (auto& [k, r] : links_) {
			if (r.has_card && r.card.key == c->key) r.dismissed = true;
		}
		if (what != "dismiss") {
			// no more polling of it (mute: of anything of that repository)
			for (Watch& w : watches_) {
				if (generic(w.repo.dir) == dir && (what == "mute" || w.pipeline == id || (w.has_tree && w.tree && w.tree->id == id))) w.done = true;
			}
		}
		if (what == "mute") set_muted(dir, true);
		save_cards();
		app_.status("{}", what == "mute" ? std::format("Pipelines of {} muted (Pipelines & MRs › Unmute)", rec->repo.name)
						 : what == "unwatch"   ? std::string("Not watching that pipeline any more")
											   : std::string("Card dismissed"));
		cards_changed();
		return;
	}
	if (what == "open" || what == "log") {
		preferred_repo_ = generic(rec->repo.dir);
		shown_pipeline_ = c->g.id;
		selected_path_ = what == "log" ? c->g.log_path : std::string();
		open("pipelines");
		return;
	}
	if (what == "send" && rec->has_tree) {
		const auto failed = ci::failed_jobs(*rec->tree);
		if (failed.empty()) return;
		const Node job = *failed.front();
		const Node head = *rec->tree;
		const Repo repo = rec->repo;
		const std::vector<std::string> errors = c->errors;
		std::weak_ptr<bool> alive = alive_;
		app_.status("Reading the log of {}\xE2\x80\xA6", job.name);
		run_async_slow([this, alive, job, head, repo, errors] {
			bool ok = false;
			auto log = std::make_shared<std::string>(fetch_log(repo, job.id, job.project, ok));
			post_ui([this, alive, job, head, repo, errors, log, ok] {
				const auto a = alive.lock();
				if (!a || !*a) return;
				const std::string tail = ok ? ci::tail_lines(*log, 80, 8000) : std::string();
				send_to_agent(ci::context_job(job, head, generic(repo.dir), tail, errors), repo.dir);
			});
		});
	}
}

void CiCenter::on_cards(std::function<bool()> changed) { card_listeners_.push_back(std::move(changed)); }

std::vector<CiCenter::WatchInfo> CiCenter::active_watches() const {
	std::vector<WatchInfo> out;
	for (const Watch& w : watches_) {
		if (w.done) continue;
		WatchInfo i;
		i.repo = w.repo.name.empty() ? w.repo.dir.filename().string() : w.repo.name;
		i.dir = generic(w.repo.dir);
		i.ref = w.ref;
		i.who = w.who;
		i.emoji = w.emoji;
		i.pipeline = w.has_tree && w.tree ? w.tree->id : w.pipeline;
		if (w.has_tree && w.tree) i.verdict = ci::verdict(*w.tree);
		i.since = w.since;
		out.push_back(std::move(i));
	}
	return out;
}

void CiCenter::cards_changed() {
	// a copy: a listener may add one
	std::vector<std::function<bool()>> listeners = card_listeners_;
	std::vector<bool> keep;
	for (const auto& f : listeners) keep.push_back(f());
	// the ones that said they are gone (added meanwhile: kept)
	std::vector<std::function<bool()>> next;
	for (size_t i = 0; i < listeners.size(); ++i) {
		if (keep[i]) next.push_back(listeners[i]);
	}
	for (size_t i = listeners.size(); i < card_listeners_.size(); ++i) next.push_back(card_listeners_[i]);
	card_listeners_ = std::move(next);
}

void CiCenter::load_cards() {
	const std::string text = read_file(files::config_dir() / "ci-cards.json");
	const auto j = Json::parse(text);
	if (!j || !j->is_array()) return;
	for (const Json& x : j->items()) {
		auto c = ci::card_from(x);
		if (!c) continue;
		LinkRec r;
		r.key = c->key;
		r.parent = x["parent"].as_string();
		r.at = x["at"].as_number();
		r.pipeline = c->g.id;
		r.errors_asked = true;
		r.card = std::move(*c);
		r.has_card = true;
		r.dismissed = x["dismissed"].is_bool() && x["dismissed"].as_bool();
		// not watched again: what it ended as
		r.card.done = true;
		if (!r.parent.empty()) parents_.insert(r.parent);
		links_[r.key] = std::move(r);
	}
}

bool CiCenter::muted(const std::string& repo_dir) const { return !repo_dir.empty() && muted_.count(repo_dir) > 0; }

void CiCenter::set_muted(const std::string& repo_dir, bool on) {
	if (repo_dir.empty()) return;
	if (on) muted_.insert(repo_dir);
	else muted_.erase(repo_dir);
	save_muted();
	update_muted_pill();
}

void CiCenter::update_muted_pill() {
	if (root_ == R_INVALID_ID) return;
	const Rid pill = find_widget(root_, "ci.muted");
	set_visible(pill, !muted_.empty());
	if (!muted_.empty()) Rbutton_set_text(pill, std::format("\xF0\x9F\x94\x95 {} muted", muted_.size()).c_str());
}

void CiCenter::open_muted_menu() {
	std::vector<std::pair<std::string, std::function<void()>>> items;
	for (const std::string& dir : muted_) {
		items.emplace_back(std::format("Unmute {}   \xC2\xB7 {}", fs::path(dir).filename().string(), dir), [this, dir] {
			set_muted(dir, false);
			app_.status("Unmuted {}", dir);
		});
	}
	if (items.size() > 1) {
		items.emplace_back("", nullptr);
		items.emplace_back("Unmute Every Repository", [this] { app_.commands().run("ci.unmute_all"); });
	}
	if (items.empty()) return;
	float x = 0, y = 0, w = 0, h = 0;
	const Rid pill = find_widget(root_, "ci.muted");
	Rwidget_get_rect(pill, &x, &y, &w, &h);
	open_menu(std::move(items), x, y + h + 4.0f);
}

void CiCenter::load_muted() {
	const auto j = Json::parse(read_file(files::config_dir() / "ci-muted.json"));
	if (!j || !j->is_array()) return;
	for (const Json& x : j->items())
		if (x.is_string()) muted_.insert(x.as_string());
}

void CiCenter::save_muted() const {
	Json out = Json::array();
	for (const std::string& d : muted_) out.push(Json(d));
	std::error_code error;
	fs::create_directories(files::config_dir(), error);
	files::write(files::config_dir() / "ci-muted.json", out.dump());
}

void CiCenter::save_cards() const {
	std::vector<const LinkRec*> ended;
	for (const auto& [k, r] : links_) {
		if (r.has_card && (r.card.done || r.dismissed)) ended.push_back(&r);
	}
	std::sort(ended.begin(), ended.end(), [](const LinkRec* a, const LinkRec* b) { return a->at > b->at; });
	if (ended.size() > 300) ended.resize(300);
	Json out = Json::array();
	for (const LinkRec* r : ended) {
		Json j = ci::card_json(r->card);
		j.set("parent", r->parent);
		j.set("at", r->at);
		if (r->dismissed) j.set("dismissed", Json(true));
		out.push(std::move(j));
	}
	std::error_code error;
	fs::create_directories(files::config_dir(), error);
	files::write(files::config_dir() / "ci-cards.json", out.dump());
}

void CiCenter::update_status() {
	if (status_ == R_INVALID_ID) status_ = app_.widget("status.ci");
	if (status_ == R_INVALID_ID) return;
	const Watch* running = nullptr;
	size_t n = 0;
	for (const Watch& w : watches_) {
		if (w.done) continue;
		++n;
		if (!running || (w.has_tree && !running->has_tree)) running = &w;
	}
	std::string text;
	if (running) {
		if (n > 1) text = std::format("\xE2\x97\x90 {} pipelines", n);
		else if (running->has_tree) {
			text = std::format("\xE2\x97\x90 {} #{}", running->repo.name, running->tree->id);
			if (const std::string d = ci::duration_text(running->tree->duration); !d.empty()) text += " \xC2\xB7 " + d;
		} else text = std::format("\xE2\x97\x8B {}: waiting for its pipeline", running->repo.name);
	} else text = status_text_;
	Rbutton_set_text(status_, text.c_str());
	set_class(status_, "t-red", !running && status_failed_);
	set_class(status_, "t-emerald", !running && !status_failed_ && !text.empty());
	set_visible(status_, !text.empty());
}

// ---------------------------------------------------------------------------
//  Running, retrying, cancelling
// ---------------------------------------------------------------------------

void CiCenter::run_cli(const Repo& repo, std::vector<std::string> args, const std::string& what, std::function<void(bool ok, const std::string& out)> then) {
	app_.status("{}\xE2\x80\xA6", what);
	std::weak_ptr<bool> alive = alive_;
	run_async_slow([this, alive, repo, args = std::move(args), what, then = std::move(then)]() mutable {
		const ProcessResult r = cli(repo, std::move(args));
		const bool ok = r.started && r.exit_code == 0;
		std::string out = ok ? r.out + r.err : cli_error(r, repo);
		post_ui([this, alive, ok, out = std::move(out), what, then = std::move(then)] {
			const auto a = alive.lock();
			if (!a || !*a) return;
			if (ok) app_.status("{}: done.", what);
			else app_.toast().show(Toast::Kind::Error, std::format("{} failed: {}", what, first_line(out, 160)), {}, {}, 10.0);
			if (then) then(ok, out);
		});
	});
}

void CiCenter::run_pipeline_form() {
	const Repo* r = repo();
	if (!r || r->remote.forge == Forge::None || form_ == R_INVALID_ID) return;
	const bool gh = r->remote.forge == Forge::GitHub;
	set_visible(form_, true);
	Rtext_input_set_text(form_ref_, (r->branch == "HEAD" ? std::string() : r->branch).c_str());
	set_visible(form_workflow_, gh);
	set_visible(form_workflow_label_, gh);
	set_text(form_vars_label_, gh ? "Inputs: key=value, one per line (-f)" : "Variables: KEY=value, one per line");
	if (gh && workflows_.empty()) {
		Rcombo_box_clear_items(form_workflow_);
		Rcombo_box_add_item(form_workflow_, "Reading the workflows\xE2\x80\xA6");
		Rcombo_box_set_selected(form_workflow_, 0);
		const Repo copy = *r;
		std::weak_ptr<bool> alive = alive_;
		run_async_slow([this, alive, copy] {
			auto list = std::make_shared<std::vector<std::string>>(fetch_workflows(copy));
			post_ui([this, alive, list] {
				const auto a = alive.lock();
				if (!a || !*a) return;
				workflows_ = std::move(*list);
				Rcombo_box_clear_items(form_workflow_);
				for (const std::string& w : workflows_) Rcombo_box_add_item(form_workflow_, w.c_str());
				if (workflows_.empty()) Rcombo_box_add_item(form_workflow_, "(no workflow with workflow_dispatch found)");
				Rcombo_box_set_selected(form_workflow_, 0);
			});
		});
	}
	Rwidget_focus(form_ref_);
}

void CiCenter::run_pipeline() {
	const Repo* r = repo();
	if (!r) return;
	const bool gh = r->remote.forge == Forge::GitHub;
	std::string ref = trimmed(Rtext_input_get_text(form_ref_) ? Rtext_input_get_text(form_ref_) : "");
	if (ref.empty()) ref = r->branch;
	std::string workflow;
	if (gh) {
		const int i = Rcombo_box_get_selected(form_workflow_);
		if (i < 0 || static_cast<size_t>(i) >= workflows_.size()) {
			app_.status("Pick a workflow first.");
			return;
		}
		workflow = workflows_[static_cast<size_t>(i)];
	}
	std::vector<std::pair<std::string, std::string>> vars;
	{
		const char* t = Rtext_editor_get_text(form_vars_);
		std::istringstream in(t ? t : "");
		std::string line;
		while (std::getline(in, line)) {
			line = trimmed(line);
			if (line.empty() || line.starts_with("#")) continue;
			const size_t eq = line.find('=');
			if (eq == std::string::npos || eq == 0) {
				app_.status("Not KEY=value: {}", line);
				return;
			}
			vars.emplace_back(trimmed(line.substr(0, eq)), line.substr(eq + 1));
		}
	}
	std::vector<std::string> args;
	std::string shown;
	if (gh) {
		args = { "workflow", "run", workflow, "--ref", ref };
		for (const auto& [k, v] : vars) args.insert(args.end(), { "-f", k + "=" + v });
		for (std::string& a : gh_repo(*r)) args.push_back(std::move(a));
	} else {
		args = { "ci", "run", "-b", ref };
		for (const auto& [k, v] : vars) args.insert(args.end(), { "--variables", k + ":" + v });
	}
	shown = std::string(ci::forge_cli(r->remote.forge));
	for (const std::string& a : args) shown += " " + (a.find(' ') != std::string::npos ? "\"" + a + "\"" : a);
	if (!confirm(app_.window(), "Run pipeline", std::format("{} on {}\n\n{}\n\nIt is watched here once it starts.", r->name, ref, shown))) return;
	set_visible(form_, false);
	const Repo copy = *r;
	const double since = epoch() - 10.0;
	run_cli(copy, std::move(args), std::format("Starting a pipeline on {}", ref), [this, copy, ref, workflow, since](bool ok, const std::string& out) {
		if (!ok) return;
		Watch w;
		w.repo = copy;
		w.ref = ref;
		w.workflow = workflow;
		w.since = since;
		w.found_by = epoch() + kFindFor;
		w.who = "You";
		w.emoji = "\xF0\x9F\x9A\x80"; // 🚀
		// "…/pipelines/1234" in glab's answer: that one
		if (const size_t at = out.find("/pipelines/"); at != std::string::npos) w.pipeline = std::atoll(out.c_str() + at + 11);
		w.next = epoch() + 3.0;
		add_watch(std::move(w));
		if (w.pipeline) shown_pipeline_ = w.pipeline;
		load_pipelines();
	});
}

void CiCenter::action(const std::string& what) {
	const Repo* r = repo();
	if (!r || r->remote.forge == Forge::None) return;
	// the pipeline: its tree once read, else its row of the list
	const Node* head = has_tree_ && tree_.id == shown_pipeline_ ? &tree_ : selected_pipeline_head();
	const Node* n = selected_node();
	if (what == "job.open") {
		if (n && !n->url.empty()) Ropen_url(n->url.c_str());
		else if (n && n->kind == Node::Kind::Bridge && !n->title.empty()) Ropen_url(n->title.c_str());
		return;
	}
	if (!head) return;
	const PipeRef ref{ *r, 0, head->id };
	if (what == "open" || what == "copy" || what == "cancel" || what == "retry_failed" || what == "again") {
		const Node copy = *head;
		pipe_command(ref, copy, what);
		return;
	}
	if ((what == "job.retry" || what == "job.play") && n && n->kind == Node::Kind::Job && n->id) {
		const Node job = *n;
		job_command(ref, job, head->ref, what == "job.play" ? "play" : "retry");
	} else if (what == "job.send" && n && n->kind == Node::Kind::Job) {
		std::vector<std::string> errors;
		for (const Shown& e : errors_) errors.push_back(std::format("{}:{}: {}", e.path, e.line, first_line(e.text, 200)));
		const std::string tail = log_job_ == n->id ? ci::tail_lines(log_text_, 80, 8000) : std::string();
		std::string text = ci::context_job(*n, *head, generic(r->dir), tail, errors);
		text += std::format("\nFind why this job fails and fix it in `{}`. Run the failing check locally before you say it is fixed.", generic(r->dir));
		send_to_agent(text, r->dir);
	}
}

// ---------------------------------------------------------------------------
//  Merge requests
// ---------------------------------------------------------------------------

void CiCenter::load_mrs() {
	if (root_ == R_INVALID_ID) return;
	const Repo* r = repo();
	mrs_.clear();
	mr_rows_.clear();
	mr_error_.clear();
	thread_rows_.clear();
	show_mr_list();
	if (!r || r->remote.forge == Forge::None) {
		mr_error_ = !r ? "No repository." : "This repository has no GitLab / GitHub remote.";
		show_mr_list();
		return;
	}
	mrs_loading_ = true;
	show_mr_list();
	const Repo copy = *r;
	const std::string scope = view_ == View::Mine ? "mine" : view_ == View::Review ? "review" : "repo";
	const uint64_t generation = ++mr_generation_;
	std::weak_ptr<bool> alive = alive_;
	run_async_slow([this, alive, copy, scope, generation] {
		std::string error;
		auto list = std::make_shared<std::vector<ci::MergeRequest>>(fetch_mrs(copy, scope, error));
		auto branch_mr = std::make_shared<ci::MergeRequest>();
		std::string ignored;
		if (scope == "repo") {
			for (const ci::MergeRequest& m : *list) {
				if (m.source == copy.branch) *branch_mr = m;
			}
		} else {
			*branch_mr = fetch_branch_mr(copy, ignored);
		}
		post_ui([this, alive, list, branch_mr, error, generation] {
			const auto a = alive.lock();
			if (!a || !*a || generation != mr_generation_) return;
			mrs_loading_ = false;
			mrs_ = std::move(*list);
			mr_error_ = error;
			current_mr_ = *branch_mr;
			has_current_mr_ = current_mr_.iid != 0;
			// the branch's own first
			std::stable_sort(mrs_.begin(), mrs_.end(), [this](const ci::MergeRequest& x, const ci::MergeRequest& y) {
				const Repo* r = repo();
				const bool xa = r && x.source == r->branch, ya = r && y.source == r->branch;
				return xa > ya;
			});
			show_mr_list();
			for (size_t i = 0; i < mrs_.size() && i < kEnrich; ++i) enrich(i, generation);
		});
	});
}

void CiCenter::enrich(size_t index, uint64_t generation) {
	const Repo* r = repo();
	if (!r || index >= mrs_.size()) return;
	const Repo copy = *r;
	auto mr = std::make_shared<ci::MergeRequest>(mrs_[index]);
	std::weak_ptr<bool> alive = alive_;
	run_async_slow([this, alive, copy, mr, index, generation] {
		std::string error;
		const bool ok = fetch_mr_detail(copy, *mr, error);
		post_ui([this, alive, mr, index, generation, ok] {
			const auto a = alive.lock();
			if (!a || !*a || generation != mr_generation_ || index >= mrs_.size()) return;
			if (!ok) {
				// not readable (no access, an old forge): not "Reading…" forever
				if (mrs_[index].iid == mr->iid) mrs_[index].detailed = true;
				show_mr(true);
				return;
			}
			if (mrs_[index].iid != mr->iid || mrs_[index].project_path != mr->project_path) {
				if (mrs_[index].iid != mr->iid) return;
			}
			const std::string keep = mrs_[index].project_path;
			mrs_[index] = std::move(*mr);
			if (mrs_[index].project_path.empty()) mrs_[index].project_path = keep;
			show_mr_list();
		});
	});
}

RichList::Row CiCenter::mr_row(const ci::MergeRequest& mr, double now) const {
	using T = RichList::Tone;
	const bool gh = mr.forge == Forge::GitHub;
	RichList::Row row;
	row.key = mr.project_path + "!" + std::to_string(mr.iid);
	const Repo* r = repo();
	if (r && view_ == View::Mrs && mr.source == r->branch) row.line1.push_back({ .text = "\xE2\x97\x86", .tone = T::Accent, .tip = "The current branch's" });
	row.line1.push_back({ .text = std::format("{}{}", gh ? "#" : "!", mr.iid), .tone = T::Info, .bold = true });
	if (mr.draft) row.line1.push_back({ .text = "Draft", .tone = T::Dim, .chip = true, .size = -2.0f });
	row.line1.push_back({ .text = mr.draft ? [](std::string t) {
		for (const char* p : { "Draft: ", "Draft:", "[Draft] ", "WIP: " }) {
			if (t.starts_with(p)) return t.substr(std::string_view(p).size());
		}
		return t;
	}(mr.title) : mr.title, .tone = T::Text, .fill = true });
	if (const std::string when = ci::ago(mr.updated_at, now); !when.empty()) row.line1.push_back({ .text = "updated " + when, .tone = T::Faint, .right = true, .size = -1.0f });
	// line 2: who, where to, its state at a glance
	if (!mr.author.empty()) {
		row.line2.push_back({ .text = mr.author, .tone = T::Dim, .size = -1.0f, .tip = "@" + mr.author, .avatar = true });
		row.line2.push_back({ .text = mr.author, .tone = T::Dim, .size = -1.0f });
	}
	row.line2.push_back({ .text = std::format("{} \xE2\x86\x92 {}", mr.source, mr.target), .tone = T::Info, .fill = true, .size = -1.5f });
	if (view_ != View::Mrs && !mr.project_path.empty()) row.line2.push_back({ .text = mr.project_path, .tone = T::Faint, .right = true, .size = -1.0f });
	if (mr.approvals >= 0) {
		const bool met = mr.approvals_required > 0 ? mr.approvals >= mr.approvals_required : mr.approvals > 0;
		std::string text = mr.approvals_required > 0 ? std::format("\xE2\x9C\x93 {}/{}", mr.approvals, mr.approvals_required) : std::format("\xE2\x9C\x93 {}", mr.approvals);
		std::string who;
		for (const std::string& a : mr.approved_by) who += (who.empty() ? "" : ", ") + ("@" + a);
		row.line2.push_back({ .text = text, .tone = met ? T::Success : T::Dim, .right = true, .chip = true, .size = -2.0f, .tip = who.empty() ? std::string("No approval yet") : "Approved by " + who });
	}
	if (mr.unresolved > 0)
		row.line2.push_back({ .text = std::format("\xF0\x9F\x92\xAC {}", mr.unresolved), .tone = T::Warning, .right = true, .chip = true, .size = -2.0f, .tip = std::format("{} unresolved thread{}", mr.unresolved, mr.unresolved == 1 ? "" : "s") });
	if (mr.conflicts) row.line2.push_back({ .text = "\xE2\x9A\xA0 conflicts", .tone = T::Danger, .right = true, .chip = true, .size = -2.0f, .tip = std::format("Conflicts with {}", mr.target) });
	if (mr.behind > 0) row.line2.push_back({ .text = std::format("\xE2\x86\x93{}", mr.behind), .tone = T::Faint, .right = true, .size = -1.0f, .tip = std::format("{} commits behind {}", mr.behind, mr.target) });
	if (mr.pipeline != Status::Unknown)
		row.line2.push_back({ .tone = T::Text, .right = true, .size = 2.0f, .action = "mrpipe", .icon = icon_of(mr.pipeline), .tip = std::format("Pipeline: {} (its pipelines)", ci::word(mr.pipeline)) });
	return row;
}

void CiCenter::show_mr_list() {
	if (!mr_rich_) return;
	const std::string needle = lower(mr_filter_);
	std::vector<size_t> rows;
	for (size_t i = 0; i < mrs_.size(); ++i) {
		const ci::MergeRequest& m = mrs_[i];
		if (!needle.empty()) {
			const std::string hay = lower(std::format("!{} #{} {} {} {} {} {}", m.iid, m.iid, m.title, m.source, m.target, m.author, m.project_path));
			if (hay.find(needle) == std::string::npos) continue;
		}
		rows.push_back(i);
	}
	mr_rows_ = std::move(rows);
	const double now = epoch();
	std::vector<RichList::Row> list;
	list.reserve(mr_rows_.size());
	for (size_t i : mr_rows_) list.push_back(mr_row(mrs_[i], now));
	mr_rich_->set_rows(std::move(list));
	mr_rich_->set_empty_text(mrs_loading_ ? "Reading the merge requests\xE2\x80\xA6" : !mr_error_.empty() ? first_line(mr_error_, 160) :
		mrs_.empty() ? "No open merge request" : "None matches the filter");
	if (!selected_mr_key_.empty()) mr_rich_->select_key(selected_mr_key_);
	if (mr_rich_->selected() < 0 && !mr_rows_.empty()) mr_rich_->select(0);
	std::string count;
	if (mrs_loading_) count = "Reading the merge requests\xE2\x80\xA6";
	else count = std::format("{} open merge request{}", mrs_.size(), mrs_.size() == 1 ? "" : "s");
	set_text(count_, count);
	show_mr(false);
}

ci::MergeRequest* CiCenter::selected_mr() {
	if (!mr_rich_) return nullptr;
	const int i = mr_rich_->selected();
	if (i < 0 || static_cast<size_t>(i) >= mr_rows_.size()) return nullptr;
	return &mrs_[mr_rows_[static_cast<size_t>(i)]];
}

const ci::Thread* CiCenter::selected_thread() {
	ci::MergeRequest* mr = selected_mr();
	if (!mr || mr_threads_ == R_INVALID_ID) return nullptr;
	const int i = Rlist_view_get_selected(mr_threads_);
	if (i < 0 || static_cast<size_t>(i) >= thread_rows_.size()) return nullptr;
	const size_t t = thread_rows_[static_cast<size_t>(i)];
	return t != kBots && t < mr->threads.size() ? &mr->threads[t] : nullptr;
}

void CiCenter::set_mr_tab(MrTab tab) {
	mr_tab_ = tab;
	show_mr(true);
}

void CiCenter::show_mr(bool force) {
	update_buttons();
	ci::MergeRequest* mr = selected_mr();
	set_class(mr_tab_overview_, "active", mr_tab_ == MrTab::Overview);
	set_class(mr_tab_threads_, "active", mr_tab_ == MrTab::Threads);
	set_class(mr_tab_pipes_, "active", mr_tab_ == MrTab::Pipelines);
	set_class(mr_tab_changes_, "active", mr_tab_ == MrTab::Changes);
	set_visible(mr_threads_pane_, mr && mr_tab_ == MrTab::Threads);
	set_visible(mr_pipes_box_, mr && mr_tab_ == MrTab::Pipelines);
	set_visible(mr_changes_pane_, mr && mr_tab_ == MrTab::Changes);
	set_visible(mr_text_box_, !mr || mr_tab_ == MrTab::Overview);
	show_mr_card(mr);
	if (!mr) {
		const Repo* r = repo();
		set_text(mr_title_, mrs_loading_ ? "Reading\xE2\x80\xA6" : !mr_error_.empty() ? "The merge requests could not be read" : "No open merge request");
		std::string text = mr_error_;
		if (text.empty() && !mrs_loading_ && r && view_ == View::Mrs && r->remote.forge != Forge::None)
			text = "New MR opens one for the current branch (" + r->branch + ").";
		set_text(mr_hint_, "");
		set_text(mr_tab_threads_, "Threads");
		set_text(mr_tab_changes_, "Changes");
		set_text(mr_tab_pipes_, "Pipelines");
		Rlist_view_clear_items(mr_threads_);
		thread_rows_.clear();
		show_markdown({ text });
		return;
	}
	const size_t index = mr_rows_[static_cast<size_t>(mr_rich_->selected())];
	const std::string key = mr->project_path + "!" + std::to_string(mr->iid);
	const bool changed = key != selected_mr_key_;
	selected_mr_key_ = key;
	const bool gh = mr->forge == Forge::GitHub;
	(void)gh;
	// the tabs with their counts
	set_text(mr_tab_threads_, mr->detailed ? (mr->unresolved > 0 ? std::format("Threads ({} open / {})", mr->unresolved, mr->threads.size()) : std::format("Threads ({})", mr->threads.size())) : std::string("Threads"));
	set_text(mr_tab_pipes_, mr->pipelines_read ? std::format("Pipelines ({})", mr->pipelines.size()) : std::string("Pipelines"));
	set_text(mr_tab_changes_, mr->changes_read ? std::format("Changes ({})", mr->changes.size()) : std::string("Changes"));
	if (!mr->detailed && changed) load_mr_detail(index);
	if (changed) {
		bots_open_ = false;
		Rlist_view_set_selected(mr_threads_, -1);
	}
	switch (mr_tab_) {
	case MrTab::Overview:
		if (changed || force) show_mr_overview(*mr);
		break;
	case MrTab::Threads:
		if (changed || force || mr->threads.size() != shown_threads_) fill_threads(*mr);
		show_thread();
		break;
	case MrTab::Pipelines:
		if (!mr->pipelines_read) load_mr_pipelines(index);
		show_mr_pipelines();
		break;
	case MrTab::Changes:
		if (!mr->changes_read) load_mr_changes(index);
		show_mr_changes();
		break;
	}
}

void CiCenter::show_mr_overview(const ci::MergeRequest& m) {
	// the state, the people and the branches are in the card above: the description here
	std::vector<std::string> blocks;
	if (!m.detailed) blocks.push_back("_Reading\xE2\x80\xA6_");
	else blocks.push_back(m.description.empty() ? std::string("_(no description)_") : m.description);
	show_markdown(blocks);
}

namespace {

std::string xml_escape(std::string_view text) {
	std::string out;
	out.reserve(text.size());
	for (char c : text) {
		if (c == '<') out += "&lt;";
		else if (c == '>') out += "&gt;";
		else if (c == '&') out += "&amp;";
		else if (c == '"') out += "&quot;";
		else out += c;
	}
	return out;
}

// a pill: <Border Class="chip-x"><Label Class="t-x">text</Label></Border>
Rid make_chip(const std::string& text, const char* chip, const char* label, const std::string& tip = {}) {
	const std::string xml = std::format(R"X(<Border Class="{}" Padding="8,1" Slot.VAlign="Center"{}><Label Class="{}" FontSize="11.5" Wrap="false">{}</Label></Border>)X", chip,
		tip.empty() ? std::string() : " Tooltip=\"" + xml_escape(tip) + "\"", label, xml_escape(text));
	return Rwidget_create_from_xml(xml.c_str(), xml.size());
}

Rid make_xml(const std::string& xml) { return Rwidget_create_from_xml(xml.c_str(), xml.size()); }

} // namespace

void CiCenter::show_mr_card(const ci::MergeRequest* mr) {
	if (root_ == R_INVALID_ID) return;
	auto w = [this](const char* name) { return find_widget(root_, name); };
	const Rid badges = w("ci.mr.badges"), author = w("ci.mr.author"), reviewers = w("ci.mr.reviewers");
	Rwidget_clear_children(badges);
	Rwidget_clear_children(author);
	Rwidget_clear_children(reviewers);
	for (const char* n : { "ci.mr.source.box", "ci.mr.arrow", "ci.mr.target.box", "ci.mr.reviewers.label" }) set_visible(w(n), mr != nullptr);
	set_visible(badges, mr != nullptr);
	if (!mr) {
		set_text(w("ci.mr.iid"), "");
		set_text(mr_title_, mrs_loading_ ? "Reading\xE2\x80\xA6" : !mr_error_.empty() ? "The merge requests could not be read" : "No open merge request");
		set_text(mr_hint_, "");
		set_visible(w("ci.mr.reviewers.label"), false);
		return;
	}
	const bool gh = mr->forge == Forge::GitHub;
	const double now = epoch();
	set_text(w("ci.mr.iid"), std::format("{}{}", gh ? "#" : "!", mr->iid));
	std::string title = mr->title;
	for (const char* p : { "Draft: ", "Draft:", "[Draft] ", "WIP: " }) {
		if (title.starts_with(p)) title = title.substr(std::string_view(p).size());
	}
	set_text(mr_title_, title);
	// the state, then what stands between it and a merge
	auto add = [&](Rid chip) {
		if (chip != R_INVALID_ID) Rwidget_add_child(badges, chip);
	};
	const std::string state = mr->state.empty() ? std::string("opened") : mr->state;
	const bool merged = state == "merged", closed = state == "closed";
	add(make_chip(merged ? "Merged" : closed ? "Closed" : "Open", merged ? "chip-violet" : closed ? "chip-red" : "chip-emerald",
		merged ? "t-violet" : closed ? "t-red" : "t-emerald"));
	if (mr->draft) add(make_chip("Draft", "chip", "muted", "A draft: not ready to merge"));
	if (mr->approvals >= 0) {
		const bool met = mr->approvals_required > 0 ? mr->approvals >= mr->approvals_required : mr->approvals > 0;
		std::string who;
		for (const std::string& a : mr->approved_by) who += (who.empty() ? "" : ", ") + ("@" + a);
		add(make_chip(mr->approvals_required > 0 ? std::format("\xE2\x9C\x93 {}/{} approvals", mr->approvals, mr->approvals_required)
												 : std::format("\xE2\x9C\x93 {} approval{}", mr->approvals, mr->approvals == 1 ? "" : "s"),
			met ? "chip-emerald" : "chip", met ? "t-emerald" : "muted", who.empty() ? std::string("No approval yet") : "Approved by " + who));
	}
	if (mr->unresolved > 0) add(make_chip(std::format("{} unresolved", mr->unresolved), "chip-amber", "t-amber", "Unresolved threads: the Threads tab"));
	if (mr->conflicts) add(make_chip("\xE2\x9A\xA0 Conflicts", "chip-red", "t-red", std::format("Conflicts with {}", mr->target)));
	if (mr->pipeline != Status::Unknown) {
		const Status p = mr->pipeline;
		const bool ok = p == Status::Success, bad = p == Status::Failed || p == Status::Canceled, run = ci::active(p);
		add(make_chip(std::format("{} Pipeline {}", ci::glyph(p), ci::word(p)), ok ? "chip-emerald" : bad ? "chip-red" : run ? "chip-cyan" : "chip",
			ok ? "t-emerald" : bad ? "t-red" : run ? "t-cyan" : "muted", "Its pipelines: the Pipelines tab"));
	}
	if (mr->behind > 0) add(make_chip(std::format("\xE2\x86\x93 {} behind", mr->behind), "chip", "muted", std::format("{} commits behind {}", mr->behind, mr->target)));
	// who opened it, the branches, when
	if (!mr->author.empty()) {
		if (const Rid a = make_xml(avatar::xml(mr->author, 20.0f, "@" + mr->author)); a != R_INVALID_ID) Rwidget_add_child(author, a);
		if (const Rid n = make_xml(std::format(R"X(<Label Class="name" Slot.VAlign="Center" Wrap="false">{}</Label>)X", xml_escape(mr->author))); n != R_INVALID_ID)
			Rwidget_add_child(author, n);
	}
	set_text(w("ci.mr.source"), mr->source);
	set_text(w("ci.mr.target"), mr->target);
	std::string hint;
	if (const std::string ag = ci::ago(mr->created_at, now); !ag.empty()) hint = "opened " + ag;
	if (const std::string ag = ci::ago(mr->updated_at, now); !ag.empty()) hint += (hint.empty() ? "" : " \xC2\xB7 ") + ("updated " + ag);
	if (view_ != View::Mrs && !mr->project_path.empty()) hint += (hint.empty() ? "" : " \xC2\xB7 ") + mr->project_path;
	set_text(mr_hint_, hint);
	// the reviewers as a row of avatars (an approval: a green ring by its name in the tooltip)
	set_visible(w("ci.mr.reviewers.label"), !mr->reviewers.empty());
	for (const std::string& r : mr->reviewers) {
		const bool approved = std::find(mr->approved_by.begin(), mr->approved_by.end(), r) != mr->approved_by.end();
		if (const Rid a = make_xml(avatar::xml(r, 22.0f, "@" + r + (approved ? " \xC2\xB7 approved" : " \xC2\xB7 reviewer"))); a != R_INVALID_ID) Rwidget_add_child(reviewers, a);
	}
}

CiCenter::PipeRef CiCenter::mr_ref(const ci::MergeRequest& mr, long long pipeline) const {
	PipeRef ref;
	ref.id = pipeline;
	if (const Repo* local = repo_of_mr(mr)) {
		ref.via = *local;
		// the repository's own project: its pipelines are the ones Pipelines shows (watched, revealed)
		if (local->remote.path != mr.project_path && mr.forge == Forge::GitLab) ref.project = mr.project;
	} else if (const Repo* r = repo()) {
		ref.via = *r;
		if (mr.forge == Forge::GitLab) ref.project = mr.project;
	}
	return ref;
}

void CiCenter::load_mr_pipelines(size_t index) {
	if (index >= mrs_.size()) return;
	ci::MergeRequest& mr = mrs_[index];
	mr.pipelines_read = true; // asked (an answer, an error or none)
	const PipeRef ref = mr_ref(mr, 0);
	if (ref.via.remote.forge == Forge::None) return;
	const Repo via = ref.via;
	const ci::MergeRequest copy = mr;
	const std::string key = mr.project_path + "!" + std::to_string(mr.iid);
	std::weak_ptr<bool> alive = alive_;
	run_async_slow([this, alive, via, copy, key] {
		std::string error;
		auto list = std::make_shared<std::vector<Node>>();
		if (copy.forge == Forge::GitLab) {
			bool done = false;
			for (const bool downstream : { true, false }) {
				const ProcessResult r = cli(via, { "api", "graphql", "-f", "query=" + ci::gl_mr_pipelines_query(copy.project_path, copy.iid, 20, downstream) });
				if (r.started && r.exit_code == 0) {
					if (auto j = Json::parse(r.out); j && j->is_object()) {
						std::string gerr;
						*list = ci::gl_mr_pipelines(*j, "https://" + via.remote.host, &gerr);
						if (gerr.empty() || !list->empty()) {
							done = true;
							break;
						}
					}
				}
			}
			if (!done) {
				const std::string p = copy.project ? std::to_string(copy.project) : ci::Remote{ Forge::GitLab, "", copy.project_path, "" }.encoded();
				if (auto j = gl_get(via, std::format("projects/{}/merge_requests/{}/pipelines?per_page=20", p, copy.iid), &error)) {
					*list = ci::gl_pipelines(*j);
					ci::mark_latest(*list);
				}
			}
		} else {
			std::vector<std::string> args{ "run", "list", "--limit", "20", "--branch", copy.source, "--json", kGhRunFields };
			for (std::string& a : gh_repo(via, copy.project_path)) args.push_back(std::move(a));
			if (auto j = gh_json(via, std::move(args), &error)) *list = ci::gh_runs(*j);
		}
		post_ui([this, alive, list, error, key] {
			const auto a = alive.lock();
			if (!a || !*a) return;
			for (ci::MergeRequest& m : mrs_) {
				if (m.project_path + "!" + std::to_string(m.iid) != key) continue;
				m.pipelines = std::move(*list);
				m.pipelines_read = true;
				if (m.pipelines.empty() && !error.empty()) app_.status("The MR's pipelines could not be read: {}", first_line(error, 160));
			}
			show_mr(false);
		});
	});
}

void CiCenter::show_mr_pipelines() {
	if (!mr_pipes_view_) return;
	ci::MergeRequest* mr = selected_mr();
	std::vector<RichList::Row> rows;
	if (mr) {
		const double now = epoch();
		for (const Node& p : mr->pipelines) rows.push_back(pipeline_row(p, now));
	}
	mr_pipes_view_->set_rows(std::move(rows));
	mr_pipes_view_->set_empty_text(mr && mr->pipelines_read && mr->pipelines.empty() ? "No pipeline" : "Reading the pipelines\xE2\x80\xA6");
}

void CiCenter::load_mr_changes(size_t index) {
	if (index >= mrs_.size()) return;
	ci::MergeRequest& mr = mrs_[index];
	mr.changes_read = true;
	const PipeRef ref = mr_ref(mr, 0);
	if (ref.via.remote.forge == Forge::None) return;
	const Repo via = ref.via;
	const ci::MergeRequest copy = mr;
	const std::string key = mr.project_path + "!" + std::to_string(mr.iid);
	std::weak_ptr<bool> alive = alive_;
	run_async_slow([this, alive, via, copy, key] {
		std::string error;
		auto result = std::make_shared<ci::MergeRequest>();
		if (copy.forge == Forge::GitLab) {
			const std::string p = copy.project ? std::to_string(copy.project) : ci::Remote{ Forge::GitLab, "", copy.project_path, "" }.encoded();
			std::vector<Json> pages;
			for (int page = 1; page <= 6; ++page) {
				auto j = gl_get(via, std::format("projects/{}/merge_requests/{}/diffs?per_page=50&page={}", p, copy.iid, page), page == 1 ? &error : nullptr);
				if (!j || !j->is_array()) break;
				const size_t n = j->size();
				pages.push_back(std::move(*j));
				if (n < 50) break;
			}
			// an older GitLab: /changes (one answer)
			if (pages.empty()) {
				if (auto j = gl_get(via, std::format("projects/{}/merge_requests/{}/changes", p, copy.iid), &error)) pages.push_back(std::move(*j));
			}
			if (!pages.empty()) error.clear();
			ci::gl_mr_changes(*result, pages);
		} else {
			std::vector<std::string> args{ "pr", "diff", std::to_string(copy.iid) };
			for (std::string& a : gh_repo(via, copy.project_path)) args.push_back(std::move(a));
			const ProcessResult r = cli(via, std::move(args));
			if (r.started && r.exit_code == 0) result->changes = ci::split_diff(r.out);
			else error = cli_error(r, via);
		}
		post_ui([this, alive, result, error, key] {
			const auto a = alive.lock();
			if (!a || !*a) return;
			for (ci::MergeRequest& m : mrs_) {
				if (m.project_path + "!" + std::to_string(m.iid) != key) continue;
				m.changes = std::move(result->changes);
				m.changes_read = true;
				if (m.changes.empty() && !error.empty()) app_.status("The MR's changes could not be read: {}", first_line(error, 160));
			}
			show_mr(false);
		});
	});
}

void CiCenter::show_mr_changes() {
	if (!changes_tree_) return;
	ci::MergeRequest* mr = selected_mr();
	const std::string key = mr ? std::format("{}!{}:{}:{}", mr->project_path, mr->iid, mr->changes_read ? 1 : 0, mr->changes.size()) : std::string();
	if (key == changes_for_) return; // the same files: the tree keeps its folds and selection
	changes_for_ = key;
	std::vector<session::ChangesTree::Group> groups;
	std::vector<session::ChangesTree::File> files;
	int plus = 0, minus = 0;
	if (mr && !mr->changes.empty()) {
		session::ChangesTree::Group g;
		g.key = "mr";
		g.title = std::format("{} file{} changed", mr->changes.size(), mr->changes.size() == 1 ? "" : "s");
		g.detail = std::format("{} \xE2\x86\x92 {}", mr->source, mr->target);
		groups.push_back(std::move(g));
		for (size_t i = 0; i < mr->changes.size(); ++i) {
			const ci::Change& c = mr->changes[i];
			session::ChangesTree::File f;
			f.group = "mr";
			f.rel = c.new_path.empty() ? c.old_path : c.new_path;
			f.id = std::to_string(i);
			f.added = c.plus;
			f.removed = c.minus;
			f.state = c.added ? 'A' : c.deleted ? 'D' : 'M';
			if (c.renamed && c.old_path != c.new_path) f.hint = "\xE2\x86\x90 " + c.old_path;
			plus += c.plus;
			minus += c.minus;
			files.push_back(std::move(f));
		}
	}
	changes_tree_->set(std::move(groups), std::move(files));
	if (!mr) return;
	if (mr->changes.empty()) {
		Rtree_view_add_item(changes_tree_->widget(), R_INVALID_ID, mr->changes_read ? "No change read (see the status bar)" : "Reading the changes\xE2\x80\xA6");
		if (changes_preview_) changes_preview_->message(mr->changes_read ? "No change" : "Reading the changes\xE2\x80\xA6");
		return;
	}
	set_text(count_, std::format("{} file{} changed \xC2\xB7 +{} \xE2\x88\x92{}", mr->changes.size(), mr->changes.size() == 1 ? "" : "s", plus, minus));
	preview_change(0); // the first file's diff right away
}

void CiCenter::preview_change(int index) {
	ci::MergeRequest* mr = selected_mr();
	if (!changes_preview_ || !mr || index < 0 || static_cast<size_t>(index) >= mr->changes.size()) return;
	const ci::Change& c = mr->changes[static_cast<size_t>(index)];
	const std::string path = c.new_path.empty() ? c.old_path : c.new_path;
	changes_preview_->show(ci::change_diff(c), path, c.added ? "new file" : c.deleted ? "deleted" : c.renamed ? "renamed" : "");
}

void CiCenter::open_change(int row) {
	ci::MergeRequest* mr = selected_mr();
	if (!mr || row < 0 || static_cast<size_t>(row) >= mr->changes.size()) return;
	const ci::Change& c = mr->changes[static_cast<size_t>(row)];
	const Repo* local = repo_of_mr(*mr);
	const std::string path = c.new_path.empty() ? c.old_path : c.new_path;
	const std::string title = std::format("{}{} {}", mr->forge == Forge::GitHub ? "#" : "!", mr->iid, path.substr(path.find_last_of('/') == std::string::npos ? 0 : path.find_last_of('/') + 1));
	app_.git().diffs().show(std::format("mr:{}!{}:{}", mr->project_path, mr->iid, path), title, ci::change_diff(c), local ? local->dir : fs::path());
	if (modal_ && !modal_->pinned()) modal_->close();
}


namespace {

// a bot's login: "group_205_bot1", "project_12_bot_ab", "renovate[bot]", "sonarqube-bot"
bool is_bot(std::string_view author) {
	const std::string a = lower(author);
	return a.find("[bot]") != std::string::npos || a.ends_with("bot") || a.find("_bot") != std::string::npos || a.find("-bot") != std::string::npos ||
		   a == "ghost";
}

bool thread_by_bot(const ci::Thread& t) { return !t.notes.empty() && is_bot(t.notes.front().author); }

} // namespace

void CiCenter::fill_threads(const ci::MergeRequest& mr) {
	shown_threads_ = mr.threads.size();
	const int keep = Rlist_view_get_selected(mr_threads_);
	const size_t kept = keep >= 0 && static_cast<size_t>(keep) < thread_rows_.size() ? thread_rows_[static_cast<size_t>(keep)] : kBots - 1;
	thread_rows_.clear();
	std::vector<size_t> bots;
	auto open = [&](const ci::Thread& t) { return t.resolvable && !t.resolved; };
	for (size_t i = 0; i < mr.threads.size(); ++i) {
		if (open(mr.threads[i]) && !thread_by_bot(mr.threads[i])) thread_rows_.push_back(i);
	}
	for (size_t i = 0; i < mr.threads.size(); ++i) {
		if (open(mr.threads[i]) && thread_by_bot(mr.threads[i])) thread_rows_.push_back(i); // a bot's unresolved one still needs an answer
	}
	for (size_t i = 0; i < mr.threads.size(); ++i) {
		if (open(mr.threads[i])) continue;
		if (thread_by_bot(mr.threads[i])) bots.push_back(i);
		else thread_rows_.push_back(i);
	}
	if (!bots.empty()) {
		thread_rows_.push_back(kBots);
		if (bots_open_) thread_rows_.insert(thread_rows_.end(), bots.begin(), bots.end());
	}
	Rlist_view_clear_items(mr_threads_);
	const double now = epoch();
	int select = -1;
	for (size_t row = 0; row < thread_rows_.size(); ++row) {
		const size_t i = thread_rows_[row];
		if (i == kBots) {
			std::set<std::string> who;
			for (size_t b : bots) who.insert("@" + mr.threads[b].notes.front().author);
			std::string names;
			for (const std::string& w : who) names += (names.empty() ? "" : ", ") + w;
			Rlist_view_add_item(mr_threads_, std::format("{} \xF0\x9F\xA4\x96 {} note{} from bots \xC2\xB7 {}", bots_open_ ? "\xE2\x96\xBE" : "\xE2\x96\xB8", bots.size(),
				bots.size() == 1 ? "" : "s", names).c_str());
			continue;
		}
		const ci::Thread& t = mr.threads[i];
		const bool bot = thread_by_bot(t);
		const char* mark = t.resolvable ? (t.resolved ? "\xE2\x9C\x93" : "\xE2\x97\x8F") : bot ? "  \xC2\xB7" : "\xF0\x9F\x92\xAC";
		std::string where = t.path.empty() ? std::string() : t.path;
		if (const size_t slash = where.find_last_of('/'); slash != std::string::npos) where = where.substr(slash + 1);
		if (t.line) where += std::format(":{}", t.line);
		const ci::Note& first = t.notes.front();
		std::string body = first_line(first.body, 110);
		// a Markdown heading / emphasis read as text in a one-line preview
		while (!body.empty() && (body.front() == '#' || body.front() == ' ' || body.front() == '>')) body.erase(0, 1);
		for (const char* mark : { "**", "__", "`" }) {
			for (size_t at = body.find(mark); at != std::string::npos; at = body.find(mark, at)) body.erase(at, std::strlen(mark));
		}
		std::string row_text = std::format("{} {}{}", mark, body, where.empty() ? std::string() : "  \xC2\xB7 " + where);
		row_text += "  \xC2\xB7 @" + first.author;
		if (const std::string ag = ci::ago(first.time, now); !ag.empty()) row_text += " " + ag;
		if (t.notes.size() > 1) row_text += std::format("  \xC2\xB7 {} repl{}", t.notes.size() - 1, t.notes.size() == 2 ? "y" : "ies");
		Rlist_view_add_item(mr_threads_, row_text.c_str());
		if (i == kept) select = static_cast<int>(row);
	}
	Rlist_view_set_selected(mr_threads_, select);
	fill_thread_cards(mr, bots);
}

void CiCenter::fill_thread_cards(const ci::MergeRequest& mr, const std::vector<size_t>& bots) {
	if (thread_cards_ == R_INVALID_ID) return;
	// the same threads (a refresh that changed nothing): the cards, their fields and scroll stay
	std::string sig = std::format("{}!{}:{}:{}", mr.project_path, mr.iid, mr.detailed ? 1 : 0, bots_open_ ? 1 : 0);
	for (const ci::Thread& t : mr.threads) {
		sig += t.id + (t.resolved ? "r" : "o") + std::to_string(t.notes.size());
		for (const ci::Note& n : t.notes) sig += n.time;
	}
	if (sig == cards_for_) return;
	cards_for_ = sig;
	Rwidget_clear_children(thread_cards_);
	note_views_.clear();
	note_convs_.clear();
	card_ctx_.clear();
	const double now = epoch();
	if (!mr.detailed || mr.threads.empty()) {
		const std::string text = !mr.detailed ? "Reading the threads\xE2\x80\xA6" : "No thread yet.";
		if (const Rid l = make_xml(std::format(R"X(<Label Class="muted" Slot.Padding="6,8,6,8">{}</Label>)X", text)); l != R_INVALID_ID) Rwidget_add_child(thread_cards_, l);
		return;
	}
	auto hook = [this](Rid card, const char* name, int row, const char* what, Rid input = R_INVALID_ID) {
		const Rid b = find_widget(card, name);
		if (b == R_INVALID_ID) return;
		auto ctx = std::make_unique<CardCtx>();
		ctx->self = this;
		ctx->row = row;
		ctx->input = input;
		const std::string action = what;
		CardCtx* raw = ctx.get();
		card_ctx_.push_back(std::move(ctx));
		if (action == "reply") {
			Rbutton_set_clicked_callback(b, [](Rid, void* u) {
				auto* c = static_cast<CardCtx*>(u);
				post_ui([self = c->self, row = c->row] { self->thread_card_action(row, "reply"); });
			}, raw);
		} else if (action == "open") {
			Rbutton_set_clicked_callback(b, [](Rid, void* u) {
				auto* c = static_cast<CardCtx*>(u);
				post_ui([self = c->self, row = c->row] { self->thread_card_action(row, "open"); });
			}, raw);
		} else if (action == "send") {
			Rbutton_set_clicked_callback(b, [](Rid, void* u) {
				auto* c = static_cast<CardCtx*>(u);
				post_ui([self = c->self, row = c->row] { self->thread_card_action(row, "send"); });
			}, raw);
		} else if (action == "bots") {
			Rbutton_set_clicked_callback(b, [](Rid, void* u) {
				auto* c = static_cast<CardCtx*>(u);
				post_ui([self = c->self, row = c->row] { self->thread_card_action(row, "bots"); });
			}, raw);
		}
	};
	const float body_size = std::max(10.0f, app_.config().font_size - 1.0f);
	for (size_t row = 0; row < thread_rows_.size(); ++row) {
		const size_t i = thread_rows_[row];
		if (i == kBots) {
			// the bots' notes: one quiet card, opened on demand
			std::set<std::string> who;
			for (size_t b : bots) who.insert("@" + mr.threads[b].notes.front().author);
			std::string names;
			for (const std::string& x : who) names += (names.empty() ? "" : ", ") + x;
			const std::string xml = std::format(R"X(<Border Class="card-dim" Padding="12,6,8,6"><HBox Spacing="8">
				<Label Class="muted" Slot.VAlign="Center" Wrap="false" Slot.Fill="1">{} note{} from bots · {}</Label>
				<Button Name="bots" Style="Flat">{}</Button></HBox></Border>)X", bots.size(), bots.size() == 1 ? "" : "s", xml_escape(names), bots_open_ ? "Hide" : "Show");
			if (const Rid card = make_xml(xml); card != R_INVALID_ID) {
				Rwidget_add_child(thread_cards_, card);
				hook(card, "bots", static_cast<int>(row), "bots");
			}
			continue;
		}
		const ci::Thread& t = mr.threads[i];
		const bool bot = thread_by_bot(t);
		const bool open = t.resolvable && !t.resolved;
		// the card: unresolved ringed in amber, resolved and bots quieter
		const char* card_class = open ? "card-unresolved" : (bot || t.resolved) ? "card-dim" : "card";
		std::string state;
		if (t.resolvable) state = t.resolved ? R"X(<Border Class="chip-emerald" Padding="8,1" Slot.VAlign="Center"><Label Class="t-emerald" FontSize="11">✓ Resolved</Label></Border>)X"
											 : R"X(<Border Class="chip-amber" Padding="8,1" Slot.VAlign="Center"><Label Class="t-amber" FontSize="11">● Unresolved</Label></Border>)X";
		else state = R"X(<Border Class="chip" Padding="8,1" Slot.VAlign="Center"><Label Class="muted" FontSize="11">Comment</Label></Border>)X";
		std::string where;
		if (!t.path.empty()) {
			where = std::format(R"X(<Button Name="open" Style="Flat" Tooltip="Open the file at the line, in the worktree"><Label Font="monospace" Class="t-cyan" FontSize="11.5">{}{}</Label></Button>)X",
				xml_escape(t.path), t.line ? std::format(":{}", t.line) : std::string());
		} else {
			where = R"X(<Label Class="dim" Slot.VAlign="Center">General comment</Label>)X";
		}
		std::string xml = std::format(R"X(<Border Class="{}" Padding="14,10,14,10"><VBox Spacing="10">
			<HBox Spacing="8">{}{}<Spacer Slot.Fill="1"/><Label Class="dim" Slot.VAlign="Center">{}</Label>
			<Button Name="send" Style="Flat" Class="ai" Tooltip="Draft this thread to the bot below (not sent)">To Agent</Button></HBox>
			<VBox Name="notes" Spacing="12"/>)X",
			card_class, state, where, t.notes.size() > 1 ? std::format("{} repl{}", t.notes.size() - 1, t.notes.size() == 2 ? "y" : "ies") : std::string());
		if (!t.id.empty())
			xml += R"X(<HBox Spacing="8"><TextInput Name="reply.input" Placeholder="Reply…" Slot.Fill="1"/><Button Name="reply" Class="pill" Tooltip="Post the reply in this thread">Reply</Button></HBox>)X";
		xml += "</VBox></Border>";
		const Rid card = make_xml(xml);
		if (card == R_INVALID_ID) continue;
		Rwidget_add_child(thread_cards_, card);
		const Rid notes = find_widget(card, "notes");
		for (const ci::Note& n : t.notes) {
			const std::string when = ci::ago(n.time, now);
			const std::string note_xml = std::format(R"X(<HBox Spacing="10">{}<VBox Spacing="2" Slot.Fill="1">
				<HBox Spacing="6"><Label Class="name" Wrap="false">{}</Label><Label Class="dim" Wrap="false">@{}{}</Label></HBox>
				<VBox Name="body"/></VBox></HBox>)X",
				avatar::xml(n.author, 28.0f, "@" + n.author), xml_escape(n.author), xml_escape(n.author), when.empty() ? std::string() : " \xC2\xB7 " + when);
			const Rid note = make_xml(note_xml);
			if (note == R_INVALID_ID) continue;
			if (const Rid a = Rwidget_get_child(note, 0); a != R_INVALID_ID) Rslot_set_valign(a, R_VALIGN_TOP);
			Rwidget_add_child(notes, note);
			// the text, drawn as the chat draws Markdown (as tall as it is)
			auto conv = std::make_unique<session::Conversation>();
			auto view = std::make_unique<session::ChatView>(Rfont_get_default(), app_.code_font(), body_size);
			view->fold_steps = false;
			view->document = true;
			view->fit_content();
			view->set_conversation(conv.get());
			if (const Repo* r = repo_of_mr(mr)) view->set_link_roots({ r->dir });
			view->on_open_location = [this](const fs::path& path, int line, int column, int, bool) {
				app_.docs().open_at(path, { std::max(0, line - 1), std::max(0, column - 1) });
				if (modal_ && !modal_->pinned()) modal_->close();
			};
			Json item = Json::object({ { "type", "text" }, { "text", trimmed(n.body).empty() ? std::string("_(empty)_") : std::string(trimmed(n.body)) } });
			Json content = Json::array();
			content.push(std::move(item));
			conv->apply(Json::object({ { "type", "assistant" },
				{ "message", Json::object({ { "id", std::format("n-{}", note_convs_.size()) }, { "role", "assistant" }, { "content", std::move(content) } }) } }));
			conv->settle();
			Rwidget_add_child(find_widget(note, "body"), view->widget());
			view->refresh();
			note_convs_.push_back(std::move(conv));
			note_views_.push_back(std::move(view));
		}
		const Rid input = find_widget(card, "reply.input");
		hook(card, "open", static_cast<int>(row), "open");
		hook(card, "send", static_cast<int>(row), "send");
		hook(card, "reply", static_cast<int>(row), "reply", input);
		if (input != R_INVALID_ID) {
			auto ctx = std::make_unique<CardCtx>();
			ctx->self = this;
			ctx->row = static_cast<int>(row);
			ctx->input = input;
			Rtext_input_set_committed_callback(input, [](Rid, const char*, void* u) {
				auto* c = static_cast<CardCtx*>(u);
				post_ui([self = c->self, row = c->row] { self->thread_card_action(row, "reply"); });
			}, ctx.get());
			card_ctx_.push_back(std::move(ctx));
		}
	}
}

void CiCenter::thread_card_action(int row, const std::string& what) {
	ci::MergeRequest* mr = selected_mr();
	if (!mr || row < 0 || static_cast<size_t>(row) >= thread_rows_.size()) return;
	if (what == "bots") {
		bots_open_ = !bots_open_;
		fill_threads(*mr);
		return;
	}
	// the thread as the selection (the actions below act on it)
	Rlist_view_set_selected(mr_threads_, row);
	if (what == "open") open_thread_file();
	else if (what == "send") test_action("thread.send");
	else if (what == "reply") {
		for (const auto& c : card_ctx_) {
			if (c->row != row || c->input == R_INVALID_ID) continue;
			const char* text = Rtext_input_get_text(c->input);
			const std::string body = text ? trimmed(text) : std::string();
			if (body.empty()) {
				Rwidget_focus(c->input);
				return;
			}
			reply_text_ = body;
			Rtext_input_set_text(c->input, "");
			break;
		}
		test_action("thread.reply");
		reply_text_.clear();
	}
}

void CiCenter::show_markdown(const std::vector<std::string>& blocks) {
	if (!mr_view_ || !mr_conv_) return;
	// file:line in the text opens in the repository
	if (const Repo* r = repo()) mr_view_->set_link_roots({ r->dir });
	mr_conv_->clear();
	int n = 0;
	for (const std::string& text : blocks) {
		if (text.empty()) continue;
		Json item = Json::object({ { "type", "text" }, { "text", text } });
		Json content = Json::array();
		content.push(std::move(item));
		mr_conv_->apply(Json::object({ { "type", "assistant" },
			{ "message", Json::object({ { "id", std::format("ci-{}", n++) }, { "role", "assistant" }, { "content", std::move(content) } }) } }));
	}
	mr_conv_->settle();
	// new text in the same places: the view lays them out again
	for (size_t i = 0; i < mr_conv_->size(); ++i) mr_conv_->block(i).revision = ++mr_revision_;
	mr_view_->refresh();
	mr_view_->scroll_to_top();
}

void CiCenter::show_thread() {
	update_buttons();
	ci::MergeRequest* mr = selected_mr();
	if (!mr) return;
	// the bots' row: a click opens / folds it
	const int at = Rlist_view_get_selected(mr_threads_);
	if (at >= 0 && static_cast<size_t>(at) < thread_rows_.size() && thread_rows_[static_cast<size_t>(at)] == kBots) {
		bots_open_ = !bots_open_;
		fill_threads(*mr);
		Rlist_view_set_selected(mr_threads_, -1);
	}
	const ci::Thread* t = selected_thread();
	const double now = epoch();
	std::vector<std::string> blocks;
	if (mr_tab_ != MrTab::Threads) return;
	if (!t) {
		if (!mr->detailed) blocks.push_back("_Reading the threads\xE2\x80\xA6_");
		else if (mr->threads.empty()) blocks.push_back("_No thread._");
		else {
			// the unresolved ones at a glance; a click on one shows it in full
			std::string text = mr->unresolved > 0 ? std::format("**{} unresolved thread{}.** Select one above for it in full.", mr->unresolved, mr->unresolved == 1 ? "" : "s")
												  : std::string("Every thread is resolved. Select one above for it in full.");
			blocks.push_back(text);
		}
	} else {
		std::string head = t->path.empty() ? std::string("**General comment**") : std::format("`{}{}`", t->path, t->line ? std::format(":{}", t->line) : std::string());
		if (t->resolvable) head += t->resolved ? "  \xC2\xB7  \xE2\x9C\x93 resolved" : "  \xC2\xB7  \xE2\x97\x8F **unresolved**";
		blocks.push_back(head);
		for (const ci::Note& n : t->notes) {
			std::string when = ci::ago(n.time, now);
			blocks.push_back(std::format("**@{}**{}\n\n{}", n.author, when.empty() ? std::string() : "  \xC2\xB7  " + when, trimmed(n.body)));
		}
	}
	show_markdown(blocks);
}

void CiCenter::load_mr_detail(size_t index) {
	const Repo* r = repo();
	if (!r || index >= mrs_.size()) return;
	enrich(index, mr_generation_);
}

void CiCenter::open_thread_file() {
	ci::MergeRequest* mr = selected_mr();
	const ci::Thread* t = selected_thread();
	if (!mr || !t || t->path.empty()) return;
	const Repo* r = repo_of_mr(*mr);
	if (!r) {
		app_.status("No local clone / worktree of {} in the workspace.", mr->project_path);
		return;
	}
	const fs::path path = r->dir / t->path;
	std::error_code error;
	if (!fs::exists(path, error)) {
		app_.status("Not in {} ({}): {}", r->name, r->branch, t->path);
		return;
	}
	if (r->branch != mr->source) app_.status("{} is on {}, not on the MR's branch {}: the line may differ.", r->name, r->branch, mr->source);
	TextPos pos;
	pos.line = std::max(0, t->line - 1);
	app_.docs().open_at(path, pos);
	if (modal_ && !modal_->pinned()) modal_->close();
}

// ---------------------------------------------------------------------------
//  To an agent
// ---------------------------------------------------------------------------

void CiCenter::send_to_agent(const std::string& context, const fs::path& dir) {
	std::string prefix;
	const int i = agent_combo_ != R_INVALID_ID ? Rcombo_box_get_selected(agent_combo_) : 0;
	if (i > 0 && static_cast<size_t>(i) < agent_ids_.size()) {
		if (const team::Teammate* t = app_.team().find(agent_ids_[static_cast<size_t>(i)])) {
			prefix = std::format("Delegate this to the {} agent (subagent_type \"{}\").\n\n", t->name, t->id);
		}
	}
	const std::string text = prefix + context;
	app_.sessions().draft_prompt(text, dir);
	if (modal_ && !modal_->pinned()) modal_->close();
	app_.status("Drafted in the session's composer: review it, then send.");
}

// ---------------------------------------------------------------------------
//  The modal
// ---------------------------------------------------------------------------

bool CiCenter::build_modal() {
	if (modal_) return root_ != R_INVALID_ID;
	const Rid find_bar = app_.widget("findwidget");
	const Rid overlay = find_bar != R_INVALID_ID ? Rwidget_get_parent(find_bar) : R_INVALID_ID;
	if (overlay == R_INVALID_ID) return false;
	modal_ = std::make_unique<ModalPanel>(overlay, files::generic(app_.ui_dir()), "Pipelines & MRs", "git", "ci.content");
	// most of the window: a list of pipelines with their stages, a tree and a log side by side
	modal_->set_size_policy("pipelines", 0.92f, 0.9f);
	const std::string path = files::generic(app_.ui_dir() / "panels" / "pipelines.xml");
	root_ = Rwidget_create_from_xml_file(path.c_str());
	if (root_ == R_INVALID_ID) return false;
	Rwidget_add_child(modal_->content(), root_);
	Rslot_set_fill(root_, 1.0f);
	auto w = [this](const char* name) { return find_widget(root_, name); };
	repo_filter_ = w("ci.repo.filter");
	repo_pick_ = w("ci.repo.pick");
	repo_list_ = w("ci.repo.list");
	branch_ = w("ci.branch");
	tab_pipes_ = w("ci.tab.pipes");
	tab_mrs_ = w("ci.tab.mrs");
	tab_mine_ = w("ci.tab.mine");
	tab_review_ = w("ci.tab.review");
	refresh_ = w("ci.refresh");
	pipes_box_ = w("ci.pipes");
	mrs_box_ = w("ci.mrs");
	pipe_title_ = w("ci.pipe.title");
	scope_all_ = w("ci.scope.all");
	scope_finished_ = w("ci.scope.finished");
	scope_branches_ = w("ci.scope.branches");
	mine_toggle_ = w("ci.mine.toggle");
	pipe_filter_input_ = w("ci.pipe.filter");
	pipe_view_ = std::make_unique<RichList>();
	pipe_view_->set_cards(true);
	pipelines_list_ = pipe_view_->widget();
	Rwidget_add_child(w("ci.pipelines.box"), pipelines_list_);
	Rslot_set_fill(pipelines_list_, 1.0f);
	pipe_view_->on_select = [this](int index) {
		post_ui([this, index] {
			if (index >= 0 && static_cast<size_t>(index) < pipe_rows_.size()) pick_pipeline(pipelines_[pipe_rows_[static_cast<size_t>(index)]].id);
		});
	};
	pipe_view_->on_activate = [this](int) { post_ui([this] { if (tree_view_) tree_view_->focus(); }); };
	pipe_view_->on_action = [this](int index, const std::string& what) { post_ui([this, index, what] { pipeline_action(index, what); }); };
	pipe_view_->on_more = [this] { post_ui([this] { load_pipelines(true); }); };
	// ← → walk the selected row's stages (and downstream pipelines), Enter opens one's jobs
	pipe_view_->on_key = [this](const REvent& e) {
		const RichList::Row* row = pipe_view_->selected_row();
		if (!row) return false;
		const std::string& focus = pipe_view_->focus_action();
		if (e.key == R_KEY_ENTER && !focus.empty()) {
			const int index = pipe_view_->selected();
			const std::string what = focus;
			post_ui([this, index, what] { pipeline_action(index, what); });
			return true;
		}
		if (e.key != R_KEY_LEFT && e.key != R_KEY_RIGHT) return false;
		std::vector<std::string> icons;
		for (const RichList::Seg& seg : row->line1) {
			if (seg.action.starts_with("stage:") || seg.action.starts_with("down:")) icons.push_back(seg.action);
		}
		if (icons.empty()) return false;
		int at = -1;
		for (size_t i = 0; i < icons.size(); ++i) {
			if (icons[i] == focus) at = static_cast<int>(i);
		}
		const int n = static_cast<int>(icons.size());
		if (e.key == R_KEY_LEFT) at = at < 0 ? n - 1 : std::max(0, at - 1);
		else at = at < 0 ? 0 : std::min(n - 1, at + 1);
		pipe_view_->set_focus_action(icons[static_cast<size_t>(at)]);
		return true;
	};
	tree_list_ = w("ci.tree");
	tree_view_ = std::make_unique<RichList>();
	Rwidget_add_child(w("ci.tree.box"), tree_view_->widget());
	Rslot_set_fill(tree_view_->widget(), 1.0f);
	tree_view_->on_select = [this](int index) {
		Rlist_view_set_selected(tree_list_, index);
		post_ui([this] { show_selected_node(false); });
	};
	tree_view_->on_activate = [this](int index) { on_tree_activated(tree_list_, index, this); };
	tree_view_->on_action = [this](int index, const std::string& what) {
		if (what == "fold") on_tree_activated(tree_list_, index, this);
	};
	if (const Rid follow = w("ci.log.follow"); follow != R_INVALID_ID) {
		Rcheckbox_set_changed_callback(follow, [](Rid, int on, void* u) {
			auto* self = static_cast<CiCenter*>(u);
			self->follow_ = on != 0;
			if (self->follow_ && self->log_ != R_INVALID_ID) {
				const int last = std::max(0, Rtext_editor_get_line_count(self->log_) - 1);
				Rtext_editor_scroll_to_line(self->log_, last);
			}
		}, this);
	}
	title_ = w("ci.title");
	hint_ = w("ci.hint");
	run_ = w("ci.run");
	again_ = w("ci.again");
	retry_failed_ = w("ci.retry_failed");
	cancel_ = w("ci.cancel");
	open_ = w("ci.open");
	copy_ = w("ci.copy");
	job_retry_ = w("ci.job.retry");
	job_play_ = w("ci.job.play");
	job_send_ = w("ci.job.send");
	job_open_ = w("ci.job.open");
	form_ = w("ci.form");
	form_ref_ = w("ci.form.ref");
	form_workflow_ = w("ci.form.workflow");
	form_workflow_label_ = w("ci.form.workflow.label");
	form_vars_label_ = w("ci.form.vars.label");
	form_go_ = w("ci.form.go");
	form_cancel_ = w("ci.form.cancel");
	errors_list_ = w("ci.errors");
	empty_ = w("ci.empty");
	empty_title_ = w("ci.empty.title");
	empty_text_ = w("ci.empty.text");
	mr_rich_ = std::make_unique<RichList>();
	mr_rich_->set_cards(true);
	mr_list_ = mr_rich_->widget();
	Rwidget_add_child(w("ci.mr.list.box"), mr_list_);
	Rslot_set_fill(mr_list_, 1.0f);
	mr_rich_->on_select = [this](int) { post_ui([this] { show_mr(false); }); };
	mr_rich_->on_action = [this](int, const std::string& what) {
		post_ui([this, what] {
			if (what == "mrpipe") set_mr_tab(MrTab::Pipelines);
		});
	};
	mr_tab_overview_ = w("ci.mr.tab.overview");
	mr_tab_threads_ = w("ci.mr.tab.threads");
	mr_tab_pipes_ = w("ci.mr.tab.pipes");
	mr_tab_changes_ = w("ci.mr.tab.changes");
	mr_threads_pane_ = w("ci.mr.threads.pane");
	mr_pipes_box_ = w("ci.mr.pipes.box");
	mr_changes_pane_ = w("ci.mr.changes.pane");
	mr_text_box_ = w("ci.mr.text.box");
	thread_cards_ = w("ci.mr.thread.cards");
	// Changes: a folder tree, the selected file's diff beside it
	if (const Rid tree = w("ci.mr.changes.tree"); tree != R_INVALID_ID) {
		changes_tree_ = std::make_unique<session::ChangesTree>(app_, tree);
		auto index_of = [](const session::ChangesTree::Target& t) {
			return t.kind == session::ChangesTree::Target::Kind::File && !t.files.empty() ? std::atoi(t.files.front()->id.c_str()) : -1;
		};
		changes_tree_->on_open = [this, index_of](const session::ChangesTree::Target& t) {
			const int i = index_of(t);
			post_ui([this, i] { open_change(i); });
		};
		changes_tree_->on_select = [this, index_of] {
			const auto sel = changes_tree_->selection();
			if (sel.size() == 1) preview_change(index_of(sel.front()));
		};
		changes_tree_->on_menu = [this, index_of](const session::ChangesTree::Target& t, Rid menu) {
			const int i = index_of(t);
			if (i < 0) return;
			Rmenu_item_set_clicked_callback(Rmenu_add_item(menu, "Open Diff"), [](Rid, void* u) {
				auto* self = static_cast<CiCenter*>(u);
				const auto sel = self->changes_tree_->selection();
				if (!sel.empty() && !sel.front().files.empty()) {
					const int index = std::atoi(sel.front().files.front()->id.c_str());
					post_ui([self, index] { self->open_change(index); });
				}
			}, this);
		};
	}
	if (const Rid host = w("ci.mr.changes.preview"); host != R_INVALID_ID) {
		changes_preview_ = std::make_unique<DiffPreview>(app_);
		Rwidget_add_child(host, changes_preview_->widget());
		Rslot_set_fill(changes_preview_->widget(), 1.0f);
		changes_preview_->on_open = [this] {
			ci::MergeRequest* mr = selected_mr();
			if (!mr) return;
			for (size_t i = 0; i < mr->changes.size(); ++i) {
				const ci::Change& c = mr->changes[i];
				if ((c.new_path.empty() ? c.old_path : c.new_path) == changes_preview_->path()) {
					const int index = static_cast<int>(i);
					post_ui([this, index] { open_change(index); });
				}
			}
		};
	}
	mr_pipes_view_ = std::make_unique<RichList>();
	mr_pipes_view_->set_cards(true);
	Rwidget_add_child(mr_pipes_box_, mr_pipes_view_->widget());
	Rslot_set_fill(mr_pipes_view_->widget(), 1.0f);
	mr_pipes_view_->on_action = [this](int index, const std::string& what) {
		post_ui([this, index, what] {
			ci::MergeRequest* mr = selected_mr();
			if (!mr || index < 0 || static_cast<size_t>(index) >= mr->pipelines.size()) return;
			const Node p = mr->pipelines[static_cast<size_t>(index)];
			const PipeRef ref = mr_ref(*mr, p.id);
			if (!row_action(*mr_pipes_view_, ref, p, index, what, true)) pipe_command(ref, p, what);
		});
	};
	mr_pipes_view_->on_activate = [this](int index) {
		post_ui([this, index] {
			// its pipeline in Pipelines (the MR's repository in the workspace), else its page
			ci::MergeRequest* mr = selected_mr();
			if (!mr || index < 0 || static_cast<size_t>(index) >= mr->pipelines.size()) return;
			const Node& p = mr->pipelines[static_cast<size_t>(index)];
			const Repo* local = repo_of_mr(*mr);
			if (!local || local->remote.path != mr->project_path) {
				if (!p.url.empty()) Ropen_url(p.url.c_str());
				return;
			}
			for (size_t i = 0; i < repos_.size(); ++i) {
				if (&repos_[i] == local) repo_index_ = i;
			}
			shown_pipeline_ = p.id;
			has_tree_ = false;
			show_repo_name();
			set_view(View::Pipelines);
		});
	};
	mr_filter_input_ = w("ci.mr.filter");
	mr_title_ = w("ci.mr.title");
	mr_hint_ = w("ci.mr.hint");
	mr_threads_ = w("ci.mr.threads");
	mr_open_ = w("ci.mr.open");
	mr_copy_ = w("ci.mr.copy");
	mr_ready_ = w("ci.mr.ready");
	mr_create_ = w("ci.mr.create");
	mr_new_ = w("ci.mr.new");
	mr_resolve_ = w("ci.mr.resolve");
	mr_send_ = w("ci.mr.send");
	mr_pipeline_ = w("ci.mr.pipeline");
	thread_open_ = w("ci.thread.open");
	thread_reply_ = w("ci.thread.reply");
	thread_send_ = w("ci.thread.send");
	agent_combo_ = w("ci.agent");
	count_ = w("ci.count");
	const float font_size = std::max(10.0f, app_.config().font_size - 1.0f);
	auto editor = [&](const char* box, bool read_only) {
		const Rid e = Rtext_editor_create(nullptr);
		Rtext_editor_set_read_only(e, read_only ? R_TRUE : R_FALSE);
		Rtext_editor_set_line_numbers(e, R_FALSE);
		Rtext_editor_set_completion(e, R_FALSE);
		if (app_.code_font() != R_INVALID_ID) Rtext_editor_set_font(e, app_.code_font(), font_size);
		Rwidget_add_child(w(box), e);
		Rslot_set_fill(e, 1.0f);
		return e;
	};
	log_ = editor("ci.log.box", true);
	Rtext_editor_set_line_numbers(log_, R_TRUE); // the level bars are drawn by the numbers
	Rwidget_set_event_callback(log_, &CiCenter::on_log_event, this);
	mr_conv_ = std::make_unique<session::Conversation>();
	mr_view_ = std::make_unique<session::ChatView>(Rfont_get_default(), app_.code_font(), app_.config().font_size);
	mr_text_ = mr_view_->widget();
	Rwidget_add_child(w("ci.mr.text.box"), mr_text_);
	Rslot_set_fill(mr_text_, 1.0f);
	mr_view_->set_conversation(mr_conv_.get());
	mr_view_->fold_steps = false;
	mr_view_->document = true;
	mr_view_->on_open_location = [this](const fs::path& path, int line, int column, int, bool) {
		app_.docs().open_at(path, { std::max(0, line - 1), std::max(0, column - 1) });
	};
	form_vars_ = editor("ci.form.vars.box", false);
	Rlist_view_set_virtual_items(tree_list_, 0, &CiCenter::item_text, this);
	Rwidget_set_event_callback(pipe_filter_input_, &CiCenter::on_pipe_filter_event, this);
	Rtext_input_set_changed_callback(pipe_filter_input_, &CiCenter::on_pipe_filter_changed, this);
	Rlist_view_set_selection_changed_callback(tree_list_, &CiCenter::on_tree_selected, this);
	Rlist_view_set_activated_callback(tree_list_, &CiCenter::on_tree_activated, this);
	Rlist_view_set_activated_callback(errors_list_, &CiCenter::on_error_activated, this);
	Rlist_view_set_selection_changed_callback(mr_threads_, &CiCenter::on_thread_selected, this);
	Rlist_view_set_activated_callback(mr_threads_, &CiCenter::on_thread_activated, this);
	Rlist_view_set_virtual_items(repo_list_, 0, &CiCenter::item_text, this);
	Rlist_view_set_activated_callback(repo_list_, &CiCenter::on_repo_activated, this);
	Rwidget_set_event_callback(repo_filter_, &CiCenter::on_repo_filter_event, this);
	Rtext_input_set_changed_callback(repo_filter_, &CiCenter::on_repo_filter_changed, this);
	Rtext_input_set_changed_callback(mr_filter_input_, &CiCenter::on_filter, this);
	Rbutton_set_clicked_callback(w("ci.muted"), &CiCenter::on_button, this);
	update_muted_pill();
	for (const Rid b : { scope_all_, scope_finished_, scope_branches_, mine_toggle_, tab_pipes_, tab_mrs_, tab_mine_, tab_review_, refresh_, run_, again_, retry_failed_, cancel_, open_, copy_, job_retry_, job_play_, job_send_,
			 job_open_, form_go_, form_cancel_, mr_open_, mr_copy_, mr_ready_, mr_create_, mr_new_, mr_resolve_, mr_send_, mr_pipeline_, thread_open_, thread_reply_, thread_send_, mr_tab_overview_, mr_tab_threads_, mr_tab_pipes_, mr_tab_changes_ }) {
		Rbutton_set_clicked_callback(b, &CiCenter::on_button, this);
	}
	modal_->on_open = [this] {
		// the teammates a draft can go to: Maestro (the session decides) first
		Rcombo_box_clear_items(agent_combo_);
		agent_ids_.clear();
		const team::Teammate& maestro = app_.team().maestro();
		agent_ids_.push_back(maestro.id);
		Rcombo_box_add_item(agent_combo_, std::format("{} {}", maestro.emoji, maestro.name).c_str());
		for (const team::Teammate& t : app_.team().members()) {
			if (t.orchestrator || !t.enabled) continue;
			agent_ids_.push_back(t.id);
			Rcombo_box_add_item(agent_combo_, std::format("{} {}{}", t.emoji, t.name, t.role.empty() ? std::string() : " \xC2\xB7 " + t.role).c_str());
		}
		Rcombo_box_set_selected(agent_combo_, 0);
		// Mod+Alt+I: straight into the repository filter (typing finds one)
		Rwidget_focus(repo_filter_);
		schedule_poll();
	};
	modal_->on_close = [this] {
		close_popover();
		log_timer_.cancel();
		show_repo_pick(false);
		schedule_poll();
	};
	return true;
}

void CiCenter::open(const std::string& view) {
	if (!build_modal()) return;
	View v = View::Pipelines;
	if (view == "mrs") v = View::Mrs;
	else if (view == "mine") v = View::Mine;
	else if (view == "review") v = View::Review;
	modal_->open();
	set_visible(form_, false);
	view_ = v;
	set_class(tab_pipes_, "active", v == View::Pipelines);
	set_class(tab_mrs_, "active", v == View::Mrs);
	set_class(tab_mine_, "active", v == View::Mine);
	set_class(tab_review_, "active", v == View::Review);
	set_visible(pipes_box_, v == View::Pipelines);
	set_visible(mrs_box_, v != View::Pipelines);
	if (v == View::Pipelines) load_pipelines();
	else show_mr_list();
	// the repositories read again each time (worktrees come and go); then what the view shows
	discover([this] {
		show_repo_name();
		// none picked yet (a folder above the repositories): the list waits for a choice
		if (repo_picking_) return;
		if (view_ == View::Pipelines) load_pipelines();
		else load_mrs();
	});
}

void CiCenter::set_view(View v) {
	view_ = v;
	set_class(tab_pipes_, "active", v == View::Pipelines);
	set_class(tab_mrs_, "active", v == View::Mrs);
	set_class(tab_mine_, "active", v == View::Mine);
	set_class(tab_review_, "active", v == View::Review);
	set_visible(pipes_box_, v == View::Pipelines);
	set_visible(mrs_box_, v != View::Pipelines);
	if (v == View::Pipelines) load_pipelines();
	else load_mrs();
}

void CiCenter::update_buttons() {
	if (root_ == R_INVALID_ID) return;
	const Repo* r = repo();
	const bool forge = r && r->remote.forge != Forge::None;
	const bool gh = forge && r->remote.forge == Forge::GitHub;
	const Node* n = selected_node();
	const bool tree = has_tree_;
	set_visible(run_, forge);
	set_visible(again_, tree && ci::terminal(tree_.status));
	set_visible(retry_failed_, tree && (tree_.status == Status::Failed || tree_.status == Status::Canceled));
	set_visible(cancel_, tree && ci::active(tree_.status));
	set_visible(open_, tree && !tree_.url.empty());
	set_visible(copy_, tree && !tree_.url.empty());
	const bool job = n && n->kind == Node::Kind::Job && n->id;
	set_visible(job_retry_, job && ci::terminal(n->status) && n->status != Status::Manual);
	set_visible(job_play_, job && !gh && n->status == Status::Manual);
	set_visible(job_send_, job && n->status == Status::Failed);
	set_visible(job_open_, n && (!n->url.empty() || (n->kind == Node::Kind::Bridge && !n->title.empty())) && n->kind != Node::Kind::Pipeline);
	ci::MergeRequest* mr = view_ != View::Pipelines ? selected_mr() : nullptr;
	const ci::Thread* t = mr ? selected_thread() : nullptr;
	set_visible(mr_open_, mr != nullptr);
	set_visible(mr_copy_, mr != nullptr);
	set_visible(mr_ready_, mr && mr->draft);
	set_visible(mr_resolve_, mr && mr->conflicts);
	set_visible(mr_send_, mr != nullptr);
	set_visible(mr_pipeline_, false); // its pipelines: the Pipelines tab
	set_visible(mr_new_, forge && view_ == View::Mrs);
	set_visible(mr_create_, forge && view_ == View::Mrs && !has_current_mr_ && !mrs_loading_ && r->branch != "HEAD" && !r->branch.empty() && r->branch != "main" &&
								r->branch != "master" && r->branch != "develop");
	set_visible(thread_open_, t && !t->path.empty());
	set_visible(thread_reply_, t != nullptr && !t->id.empty());
	set_visible(thread_send_, t != nullptr);
}

// ---------------------------------------------------------------------------
//  Callbacks
// ---------------------------------------------------------------------------

void CiCenter::on_button(Rid button, void* user_data) {
	auto* self = static_cast<CiCenter*>(user_data);
	post_ui([self, button] {
		auto& s = *self;
		if (button == s.scope_all_) s.set_scope("");
		else if (button == s.scope_finished_) s.set_scope("finished");
		else if (button == s.scope_branches_) s.set_scope("branches");
		else if (button == s.mine_toggle_) s.toggle_mine();
		else if (button == s.tab_pipes_) s.set_view(View::Pipelines);
		else if (button == s.tab_mrs_) s.set_view(View::Mrs);
		else if (button == s.tab_mine_) s.set_view(View::Mine);
		else if (button == s.tab_review_) s.set_view(View::Review);
		else if (button == find_widget(s.root_, "ci.muted")) s.open_muted_menu();
		else if (button == s.refresh_) s.discover([self] { self->select_repo(self->repo_index_); });
		else if (button == s.run_) s.run_pipeline_form();
		else if (button == s.form_cancel_) set_visible(s.form_, false);
		else if (button == s.form_go_) s.run_pipeline();
		else if (button == s.again_) s.action("again");
		else if (button == s.retry_failed_) s.action("retry_failed");
		else if (button == s.cancel_) s.action("cancel");
		else if (button == s.open_) s.action("open");
		else if (button == s.copy_) s.action("copy");
		else if (button == s.job_retry_) s.action("job.retry");
		else if (button == s.job_play_) s.action("job.play");
		else if (button == s.job_send_) s.action("job.send");
		else if (button == s.job_open_) s.action("job.open");
		else if (button == s.thread_open_) s.open_thread_file();
		else if (button == s.mr_tab_overview_) s.set_mr_tab(MrTab::Overview);
		else if (button == s.mr_tab_threads_) s.set_mr_tab(MrTab::Threads);
		else if (button == s.mr_tab_pipes_) s.set_mr_tab(MrTab::Pipelines);
		else if (button == s.mr_tab_changes_) s.set_mr_tab(MrTab::Changes);
		else if (button == s.mr_new_) s.test_action("mr.new");
		else {
			ci::MergeRequest* mr = s.selected_mr();
			if (!mr) {
				if (button == s.mr_create_) s.test_action("mr.create");
				return;
			}
			if (button == s.mr_open_) Ropen_url(mr->url.c_str());
			else if (button == s.mr_copy_) {
				Rclipboard_set_text(mr->url.c_str());
				s.app_.status("Copied: {}", mr->url);
			} else s.test_action(button == s.mr_ready_ ? "mr.ready" : button == s.mr_create_ ? "mr.create" : button == s.mr_resolve_ ? "mr.resolve" :
								 button == s.mr_send_ ? "mr.send" : button == s.mr_pipeline_ ? "mr.pipeline" : button == s.thread_reply_ ? "thread.reply" :
								 button == s.thread_send_ ? "thread.send" : "");
		}
	});
}

void CiCenter::test_select(int row) {
	if (view_ == View::Pipelines) {
		if (row >= 0 && static_cast<size_t>(row) < rows_.size()) {
			Rlist_view_set_selected(tree_list_, row);
			if (tree_view_) tree_view_->select(row);
			show_selected_node(true);
		}
	} else if (row >= 0 && static_cast<size_t>(row) < mr_rows_.size() && mr_rich_) {
		mr_rich_->select(row);
		show_mr(true);
	}
}

void CiCenter::test_action(const std::string& what) {
	const Repo* r = repo();
	ci::MergeRequest* mr = selected_mr();
	if (what.starts_with("job.") || what == "again" || what == "cancel" || what == "retry_failed" || what == "open" || what == "copy") {
		action(what);
		return;
	}
	if (what == "form") {
		run_pipeline_form();
		return;
	}
	// tests: an MR's tab ("mrtab:overview"), a popover's action ("pop:drill:deploy/trigger-api"), the keyboard on the list
	if (what.starts_with("mrtab:")) {
		const std::string t = what.substr(6);
		set_mr_tab(t == "threads" ? MrTab::Threads : t == "pipelines" ? MrTab::Pipelines : t == "changes" ? MrTab::Changes : MrTab::Overview);
		return;
	}
	if (what.starts_with("pop:")) {
		popover_action(-1, what.substr(4));
		return;
	}
	if (what.starts_with("change:")) {
		open_change(std::atoi(what.c_str() + 7));
		return;
	}
	// the pipelines list (tests): its scope, Mine, the filter, a row's button ("row:2:again")
	if (what.starts_with("scope:")) {
		set_scope(what.substr(6) == "all" ? std::string() : what.substr(6));
		return;
	}
	if (what == "mine") {
		toggle_mine();
		return;
	}
	if (what.starts_with("filter:")) {
		Rtext_input_set_text(pipe_filter_input_, what.substr(7).c_str());
		pipe_filter_ = what.substr(7);
		show_pipeline_rows();
		return;
	}
	if (what.starts_with("row:")) {
		const int row = std::atoi(what.c_str() + 4);
		const size_t colon = what.find(':', 4);
		if (colon != std::string::npos) pipeline_action(row, what.substr(colon + 1));
		else if (pipe_view_) pipe_view_->select(row, true);
		return;
	}
	if (what == "muted") {
		open_muted_menu();
		return;
	}
	if (what.starts_with("unmute:")) {
		set_muted(what.substr(7), false);
		return;
	}
	// tests: a thread card's inline reply ("reply:0:the text"), its Reply button
	if (what.starts_with("reply:")) {
		const int row = std::atoi(what.c_str() + 6);
		const size_t colon = what.find(':', 6);
		for (const auto& c : card_ctx_) {
			if (c->row == row && c->input != R_INVALID_ID) Rtext_input_set_text(c->input, colon == std::string::npos ? "" : what.substr(colon + 1).c_str());
		}
		thread_card_action(row, "reply");
		return;
	}
	if (what.starts_with("thread.sel:")) {
		Rlist_view_set_selected(mr_threads_, std::atoi(what.c_str() + 11));
		show_thread();
		return;
	}
	if (what == "mr.create" || what == "mr.new") {
		// the New Merge Request sheet (the old Draft MR button opens it with Draft on)
		new_mr(r ? r->dir : fs::path(), what == "mr.create");
		return;
	}
	if (what.starts_with("new:")) { // the sheet's own actions (tests): new:ai, new:create, new:preview...
		if (sheet_) sheet_->test_action(what.substr(4));
		return;
	}
	if (!mr) return;
	const Repo* local = repo_of_mr(*mr);
	const Repo* via = local ? local : r;
	if (!via) return;
	const Repo copy = *via;
	const bool gh = mr->forge == Forge::GitHub;
	const std::string project = mr->project ? std::to_string(mr->project) : ci::Remote{ Forge::GitLab, "", mr->project_path, "" }.encoded();
	if (what == "mr.ready") {
		std::vector<std::string> args;
		if (gh) {
			args = { "pr", "ready", std::to_string(mr->iid) };
			for (std::string& x : gh_repo(copy, mr->project_path)) args.push_back(std::move(x));
		} else {
			args = { "api", "-X", "PUT", std::format("projects/{}/merge_requests/{}", project, mr->iid), "-f", "title=" + without_draft(mr->title) };
		}
		run_cli(copy, std::move(args), std::format("Marking !{} ready", mr->iid), [this](bool ok, const std::string&) {
			if (ok) load_mrs();
		});
	} else if (what == "mr.pipeline") {
		if (!local) return;
		for (size_t i = 0; i < repos_.size(); ++i) {
			if (&repos_[i] == local) repo_index_ = i;
		}
		shown_pipeline_ = mr->pipeline_id;
		selected_path_.clear();
		show_repo_name();
		view_ = View::Pipelines;
		set_view(View::Pipelines);
	} else if (what == "mr.resolve") {
		if (!local) {
			app_.status("No local clone / worktree of {} in the workspace.", mr->project_path);
			return;
		}
		if (local->branch != mr->source) {
			app_.toast().show(Toast::Kind::Info, std::format("{} is on {}: check out {} there first.", local->name, local->branch, mr->source), {}, {}, 8.0);
			return;
		}
		const std::string target = mr->target;
		if (!confirm(app_.window(), "Resolve conflicts locally",
				std::format("In {} ({}):\n\n  git fetch origin {}\n  git merge origin/{}\n\nThen the conflicts open in the editor's resolver. Nothing is committed or pushed.", local->name, generic(local->dir), target, target)))
			return;
		const fs::path dir = local->dir;
		std::weak_ptr<bool> alive = alive_;
		app_.status("Merging origin/{} into {}\xE2\x80\xA6", target, mr->source);
		run_async_slow([this, alive, dir, target] {
			const ProcessResult f = Process::run({ "git", "-C", dir.string(), "fetch", "origin", target }, dir);
			ProcessResult m;
			if (f.started && f.exit_code == 0) m = Process::run({ "git", "-C", dir.string(), "merge", "--no-edit", "origin/" + target }, dir);
			post_ui([this, alive, dir, f, m, target] {
				const auto a = alive.lock();
				if (!a || !*a) return;
				if (!f.started || f.exit_code != 0) {
					app_.toast().show(Toast::Kind::Error, "git fetch failed: " + first_line(f.err, 160), {}, {}, 10.0);
					return;
				}
				if (m.exit_code == 0) {
					app_.toast().show(Toast::Kind::Info, std::format("Merged origin/{} without conflicts: commit / push when ready.", target), {}, {}, 8.0);
					app_.git().refresh();
					return;
				}
				if (modal_ && !modal_->pinned()) modal_->close();
				app_.git().resolve_in(dir);
			});
		});
	} else if (what == "mr.send" || what == "thread.send") {
		const ci::Thread* t = what == "thread.send" ? selected_thread() : nullptr;
		if (what == "thread.send" && !t) return;
		const fs::path dir = local ? local->dir : fs::path();
		std::string text;
		const std::string where = local ? std::format(" in `{}`", generic(local->dir)) : std::string();
		if (t) text = ci::context_mr(*mr, t) + std::format("\nAddress this review thread{}; say what you changed.", where);
		else if (mr->unresolved <= 0 && mr->conflicts) text = ci::context_conflicts(*mr, local ? generic(local->dir) : std::string()) +
			std::format("\nMerge `origin/{}` into `{}`{}, resolve the conflicts keeping both sides' intent, run the build. Do not push.", mr->target, mr->source, where);
		else {
			text = ci::context_mr(*mr) + std::format("\nAddress the unresolved review threads{}; for each one say what you changed.", where);
			if (mr->conflicts) text += std::format(" The branch also conflicts with `{}`.", mr->target);
			if (!mr->detailed) text += "\n(The threads were not read yet: mr_detail of the editor's MCP tools has them.)";
		}
		send_to_agent(text, dir.empty() ? (r ? r->dir : fs::path()) : dir);
	} else if (what == "thread.reply") {
		const ci::Thread* t = selected_thread();
		if (!t || t->id.empty()) return;
		// an inline reply (a thread card's field) goes as it is; else asked
		std::optional<std::string> body;
		if (!reply_text_.empty()) body = std::exchange(reply_text_, std::string());
		else body = prompt_text(app_.window(), "Reply", std::format("Reply to @{} on {}", t->notes.front().author, t->path.empty() ? std::string("the MR") : t->path), "");
		if (!body || trimmed(*body).empty()) return;
		std::vector<std::string> args;
		if (gh) {
			const std::string q = std::format("mutation {{ addPullRequestReviewThreadReply(input: {{pullRequestReviewThreadId: {}, body: {}}}) {{ comment {{ id }} }} }}", Json::quote(t->id), Json::quote(*body));
			args = { "api", "graphql", "-f", "query=" + q };
		} else {
			args = { "api", "-X", "POST", std::format("projects/{}/merge_requests/{}/discussions/{}/notes", project, mr->iid, t->id), "-f", "body=" + *body };
		}
		const size_t index = static_cast<size_t>(mr - mrs_.data());
		run_cli(copy, std::move(args), "Replying", [this, index](bool ok, const std::string&) {
			if (ok) load_mr_detail(index);
		});
	}
}

int CiCenter::on_pipe_filter_event(Rid, const REvent* event, void* user_data) {
	auto* self = static_cast<CiCenter*>(user_data);
	if (event->type != R_EVENT_KEY_DOWN) return R_FALSE;
	if (event->key == R_KEY_ENTER) {
		// Enter: that branch asked of the server (the filter alone only sees the pages read)
		std::string text = trimmed(self->pipe_filter_);
		if (!text.empty() && text.front() == '#') text.clear();
		post_ui([self, text] {
			if (text.find(' ') != std::string::npos) return;
			self->pipe_ref_ = text;
			self->load_pipelines();
		});
		return R_TRUE;
	}
	if (event->key == R_KEY_DOWN && self->pipe_view_) {
		self->pipe_view_->focus();
		return R_TRUE;
	}
	return R_FALSE;
}

void CiCenter::on_pipe_filter_changed(Rid, const char* text, void* user_data) {
	auto* self = static_cast<CiCenter*>(user_data);
	self->pipe_filter_ = text ? text : "";
	post_ui([self] {
		// the branch asked of the server goes when the filter is cleared
		if (self->pipe_filter_.empty() && !self->pipe_ref_.empty()) {
			self->pipe_ref_.clear();
			self->load_pipelines();
			return;
		}
		self->show_pipeline_rows();
	});
}

void CiCenter::on_tree_selected(Rid, int, void* user_data) {
	auto* self = static_cast<CiCenter*>(user_data);
	post_ui([self] { self->show_selected_node(false); });
}

void CiCenter::on_tree_activated(Rid, int index, void* user_data) {
	auto* self = static_cast<CiCenter*>(user_data);
	post_ui([self, index] {
		if (index < 0 || static_cast<size_t>(index) >= self->rows_.size()) return;
		const Row& row = self->rows_[static_cast<size_t>(index)];
		if (!row.has_children || row.node->kind == Node::Kind::Pipeline) return;
		self->folds_[row.node->path] = !row.open;
		self->selected_path_ = row.node->path;
		self->save_folds();
		self->refresh_tree_rows();
	});
}

void CiCenter::on_error_activated(Rid, int index, void* user_data) {
	auto* self = static_cast<CiCenter*>(user_data);
	if (index < 0) return;
	post_ui([self, index] { self->open_location(static_cast<size_t>(index)); });
}

void CiCenter::on_mr_selected(Rid, int, void* user_data) {
	auto* self = static_cast<CiCenter*>(user_data);
	post_ui([self] { self->show_mr(false); });
}

void CiCenter::on_thread_selected(Rid, int, void* user_data) {
	auto* self = static_cast<CiCenter*>(user_data);
	post_ui([self] { self->show_thread(); });
}

void CiCenter::on_thread_activated(Rid, int, void* user_data) {
	auto* self = static_cast<CiCenter*>(user_data);
	post_ui([self] { self->open_thread_file(); });
}

void CiCenter::on_filter(Rid, const char* text, void* user_data) {
	auto* self = static_cast<CiCenter*>(user_data);
	self->mr_filter_ = text ? text : "";
	self->show_mr_list();
}

// ---------------------------------------------------------------------------
//  Folds kept
// ---------------------------------------------------------------------------

// ---------------------------------------------------------------------------
//  The repository picker
// ---------------------------------------------------------------------------

std::string CiCenter::workspace_key() const { return generic(app_.workspace().current_root()); }

std::vector<std::string> CiCenter::recent_repos() const {
	std::vector<std::string> out;
	const auto j = Json::parse(read_file(files::config_dir() / "ci-repos.json"));
	if (!j || !j->is_object()) return out;
	for (const Json& d : (*j)[workspace_key()].items()) {
		if (d.is_string()) out.push_back(d.as_string());
	}
	return out;
}

void CiCenter::remember_repo(const Repo& r) {
	const fs::path file = files::config_dir() / "ci-repos.json";
	auto j = Json::parse(read_file(file));
	Json all = j && j->is_object() ? std::move(*j) : Json::object();
	std::vector<std::string> list = recent_repos();
	const std::string d = generic(r.dir);
	std::erase(list, d);
	list.insert(list.begin(), d);
	if (list.size() > 12) list.resize(12);
	Json arr = Json::array();
	for (const std::string& x : list) arr.push(Json(x));
	all.set(workspace_key(), std::move(arr));
	std::error_code error;
	fs::create_directories(files::config_dir(), error);
	files::write(file, all.dump());
}

void CiCenter::show_repo_name() {
	if (repo_filter_ == R_INVALID_ID) return;
	const Repo* r = repo();
	std::string label = r ? r->name : std::string("Repository\xE2\x80\xA6");
	if (r && r->remote.forge == Forge::None) label += "  \xC2\xB7 no GitLab / GitHub remote";
	Rtext_input_set_placeholder(repo_filter_, label.c_str());
	// beside the field (empty while it has the focus): which one, on what branch
	std::string beside;
	if (r && !repo_picking_) beside = r->branch.empty() ? r->name : std::format("{}  \xE2\x8E\x87 {}", r->name, r->branch);
	else if (!r && !repos_.empty()) beside = std::format("{} repositories: type to find one", repos_.size());
	set_text(branch_, beside);
}

void CiCenter::show_repo_pick(bool show) {
	repo_picking_ = show;
	set_visible(repo_pick_, show);
	if (!show) show_repo_name();
	if (!show && repo_filter_ != R_INVALID_ID) {
		filling_repo_ = true;
		Rtext_input_set_text(repo_filter_, "");
		filling_repo_ = false;
	}
}

void CiCenter::fill_repo_list() {
	if (repo_list_ == R_INVALID_ID) return;
	const char* raw = Rtext_input_get_text(repo_filter_);
	const std::string query = lower(trimmed(raw ? raw : ""));
	// '/' in the query: the path counts too (a worktree under ~/worktrees/<project>/...)
	const bool by_path = query.find('/') != std::string::npos;
	struct Hit {
		size_t index;
		int score;
	};
	std::vector<Hit> hits;
	for (size_t i = 0; i < repos_.size(); ++i) {
		if (query.empty()) {
			hits.push_back({ i, 0 });
			continue;
		}
		const std::string name = lower(repos_[i].name);
		int score = name.find(query) != std::string::npos ? 1000 - static_cast<int>(name.find(query)) : -1;
		if (score < 0) score = Palette::fuzzy_score(query, name);
		if (score < 0 && by_path) {
			const std::string path = lower(generic(repos_[i].dir));
			score = path.find(query) != std::string::npos ? 500 : Palette::fuzzy_score(query, path);
		}
		if (score >= 0) hits.push_back({ i, score - repos_[i].pin * 5 });
	}
	if (!query.empty()) std::stable_sort(hits.begin(), hits.end(), [](const Hit& a, const Hit& b) { return a.score > b.score; });
	repo_rows_.clear();
	repo_texts_.clear();
	static const char* const kPins[] = { "\xE2\x97\x86 session worktree", "\xE2\x97\x86 session", "recent", "" };
	for (const Hit& h : hits) {
		const Repo& r = repos_[h.index];
		std::string text = r.name;
		if (!r.branch.empty()) text += "  \xE2\x8E\x87 " + r.branch;
		// its status (git/status_engine): ahead / behind its upstream, changed files
		if (const gitstatus::SnapshotPtr snap = app_.git().repo_status(r.dir); snap && snap->ok) {
			if (snap->status.ahead > 0) text += " \xE2\x86\x91" + std::to_string(snap->status.ahead);
			if (snap->status.behind > 0) text += " \xE2\x86\x93" + std::to_string(snap->status.behind);
			if (const size_t n = snap->status.entries.size(); n > 0) text += std::format("  \xC2\xB7 {} change{}", n, n == 1 ? "" : "s");
		}
		if (r.remote.forge == Forge::GitLab) text += "  \xC2\xB7 GitLab";
		else if (r.remote.forge == Forge::GitHub) text += "  \xC2\xB7 GitHub";
		if (const char* pin = kPins[std::clamp(r.pin, 0, 3)]; *pin) text += std::string("  \xC2\xB7 ") + pin;
		repo_rows_.push_back(h.index);
		repo_texts_.push_back(std::move(text));
	}
	Rlist_view_set_virtual_items(repo_list_, static_cast<int>(repo_texts_.size()), &CiCenter::item_text, this);
	if (!repo_texts_.empty()) {
		int at = 0;
		for (size_t i = 0; query.empty() && i < repo_rows_.size(); ++i) {
			if (repo_rows_[i] == repo_index_) at = static_cast<int>(i);
		}
		Rlist_view_set_selected(repo_list_, at);
		Rlist_view_scroll_to_item(repo_list_, at);
	}
}

void CiCenter::move_repo(int delta) {
	if (!repo_picking_) {
		show_repo_pick(true);
		fill_repo_list();
		return;
	}
	const int count = static_cast<int>(repo_rows_.size());
	if (count == 0) return;
	const int index = std::clamp(Rlist_view_get_selected(repo_list_) + delta, 0, count - 1);
	Rlist_view_set_selected(repo_list_, index);
	Rlist_view_scroll_to_item(repo_list_, index);
}

void CiCenter::accept_repo() {
	const int i = Rlist_view_get_selected(repo_list_);
	if (!repo_picking_ || i < 0 || static_cast<size_t>(i) >= repo_rows_.size()) return;
	const size_t index = repo_rows_[static_cast<size_t>(i)];
	show_repo_pick(false);
	if (index >= repos_.size()) return;
	remember_repo(repos_[index]);
	select_repo(index);
}

int CiCenter::on_repo_filter_event(Rid, const REvent* event, void* user_data) {
	auto* self = static_cast<CiCenter*>(user_data);
	if (event->type != R_EVENT_KEY_DOWN) return R_FALSE;
	switch (event->key) {
	case R_KEY_UP: self->move_repo(-1); return R_TRUE;
	case R_KEY_DOWN: self->move_repo(+1); return R_TRUE;
	case R_KEY_PAGE_UP: self->move_repo(-10); return R_TRUE;
	case R_KEY_PAGE_DOWN: self->move_repo(+10); return R_TRUE;
	case R_KEY_ENTER:
	case R_KEY_KP_ENTER:
		if (!self->repo_picking_) return R_FALSE;
		post_ui([self] { self->accept_repo(); });
		return R_TRUE;
	case R_KEY_ESCAPE:
		// the list first; Esc again closes the modal
		if (!self->repo_picking_) return R_FALSE;
		self->show_repo_pick(false);
		return R_TRUE;
	default: return R_FALSE;
	}
}

void CiCenter::on_repo_filter_changed(Rid, const char*, void* user_data) {
	auto* self = static_cast<CiCenter*>(user_data);
	if (self->filling_repo_) return;
	if (!self->repo_picking_) self->show_repo_pick(true);
	self->fill_repo_list();
}

void CiCenter::on_repo_activated(Rid, int, void* user_data) {
	auto* self = static_cast<CiCenter*>(user_data);
	post_ui([self] { self->accept_repo(); });
}

void CiCenter::load_folds() {
	const std::string text = read_file(files::config_dir() / "ci-folds.json");
	if (auto j = Json::parse(text); j && j->is_object()) {
		for (const auto& [k, v] : j->members()) folds_[k] = v.as_bool();
	}
}

void CiCenter::save_folds() const {
	Json j = Json::object();
	// the newest ones are enough (paths of jobs come and go)
	size_t n = 0;
	for (const auto& [k, v] : folds_) {
		if (++n > 2000) break;
		j.set(k, v);
	}
	std::error_code error;
	fs::create_directories(files::config_dir(), error);
	files::write(files::config_dir() / "ci-folds.json", j.dump());
}

// ---------------------------------------------------------------------------
//  Claude's tools
// ---------------------------------------------------------------------------

namespace {

template <class F>
void off_ui(std::shared_ptr<bool> alive_owner, F work, std::function<void(std::string, bool)> done) {
	std::weak_ptr<bool> alive = alive_owner;
	run_async_slow([alive, work = std::move(work), done = std::move(done)]() mutable {
		bool error = false;
		std::string text = work(error);
		post_ui([alive, done = std::move(done), text = std::move(text), error] {
			const auto a = alive.lock();
			if (a && *a) done(text, error);
		});
	});
}

std::optional<CiCenter::Repo> tool_repo(const fs::path& dir, std::string& text) {
	auto r = read_repo(dir);
	if (!r) {
		text = std::format("{} is not in a git repository: pass path, a folder of the repository.", generic(dir));
		return std::nullopt;
	}
	if (r->remote.forge == Forge::None) {
		text = std::format("{}: its remote ({}) is not a GitLab / GitHub host glab or gh knows.", r->name, r->remote.url.empty() ? std::string("none") : r->remote.url);
		return std::nullopt;
	}
	return r;
}

} // namespace

void CiCenter::pipeline_status(const fs::path& dir, const std::string& ref, long long pipeline, std::function<void(std::string, bool)> done) {
	off_ui(alive_, [dir, ref, pipeline](bool& failed) -> std::string {
		std::string text;
		auto r = tool_repo(dir, text);
		if (!r) {
			failed = true;
			return text;
		}
		std::string error;
		long long id = pipeline;
		std::string listing;
		if (!id) {
			const std::string branch = ref.empty() ? (r->branch == "HEAD" ? std::string() : r->branch) : ref;
			const auto list = fetch_pipelines(*r, branch, {}, error);
			if (list.empty()) {
				failed = !error.empty();
				return error.empty() ? std::format("No pipeline on {} of {}.", branch, r->remote.path) : error;
			}
			id = list.front().id;
			listing = std::format("Recent pipelines of {} on {}:\n", r->remote.path, branch);
			for (size_t i = 0; i < list.size() && i < 6; ++i) listing += "  " + ci::verdict(list[i]) + std::format(" (created {})\n", list[i].created_at);
			listing += "\n";
		}
		const auto tree = fetch_tree(*r, id, 0, error);
		if (!tree) {
			failed = true;
			return error;
		}
		text = listing + ci::tree_text(*tree, 500);
		const auto failed_jobs = ci::failed_jobs(*tree);
		if (!failed_jobs.empty()) {
			text += "\nFailed jobs (job_log gives their log): ";
			for (size_t i = 0; i < failed_jobs.size() && i < 20; ++i)
				text += std::format("{}{} (job {}{})", i ? ", " : "", failed_jobs[i]->name, failed_jobs[i]->id,
					failed_jobs[i]->project && failed_jobs[i]->project != tree->project ? std::format(", project {}", failed_jobs[i]->project) : std::string());
			text += "\n";
		}
		return text;
	}, std::move(done));
}

void CiCenter::job_log(const fs::path& dir, long long job, long long project, int tail, const std::string& grep, std::function<void(std::string, bool)> done) {
	off_ui(alive_, [dir, job, project, tail, grep](bool& failed) -> std::string {
		std::string text;
		auto r = tool_repo(dir, text);
		if (!r) {
			failed = true;
			return text;
		}
		if (!job) {
			failed = true;
			return "job_log needs a job id (pipeline_status lists them).";
		}
		bool ok = false;
		std::string log = fetch_log(*r, job, project, ok);
		if (!ok) {
			failed = true;
			return log;
		}
		if (!grep.empty()) {
			const std::string needle = lower(grep);
			std::string kept;
			std::istringstream in(log);
			std::string line;
			while (std::getline(in, line)) {
				if (lower(line).find(needle) != std::string::npos) kept += line + "\n";
			}
			log = std::move(kept);
		}
		const size_t lines = static_cast<size_t>(std::clamp(tail <= 0 ? 200 : tail, 1, 3000));
		std::string out = ci::tail_lines(log, lines, 80000);
		std::string errors;
		size_t n = 0;
		for (const session::BuildError& e : session::parse_build_errors(log, 40)) {
			if (e.path.empty() || e.line <= 0) continue;
			errors += std::format("  {}:{}: {}\n", e.path, e.line, first_line(e.message, 200));
			if (++n >= 30) break;
		}
		if (!errors.empty()) out += "\nErrors found (file:line):\n" + errors;
		return out.empty() ? std::string("(empty log)") : out;
	}, std::move(done));
}

void CiCenter::mr_list(const fs::path& dir, const std::string& scope, std::function<void(std::string, bool)> done) {
	off_ui(alive_, [dir, scope](bool& failed) -> std::string {
		std::string text;
		auto r = tool_repo(dir, text);
		if (!r) {
			failed = true;
			return text;
		}
		std::string error;
		auto list = fetch_mrs(*r, scope.empty() ? "repo" : scope, error);
		if (!error.empty() && list.empty()) {
			failed = true;
			return error;
		}
		for (size_t i = 0; i < list.size() && i < 10; ++i) fetch_mr_detail(*r, list[i], error);
		text = std::format("{} open merge request(s) ({}):\n", list.size(), scope.empty() ? std::string("this repository") : scope);
		for (const ci::MergeRequest& m : list) text += "\n" + ci::mr_text(m, false, false);
		return text;
	}, std::move(done));
}

void CiCenter::mr_detail(const fs::path& dir, long long iid, bool threads, bool unresolved_only, std::function<void(std::string, bool)> done) {
	off_ui(alive_, [dir, iid, threads, unresolved_only](bool& failed) -> std::string {
		std::string text;
		auto r = tool_repo(dir, text);
		if (!r) {
			failed = true;
			return text;
		}
		std::string error;
		ci::MergeRequest mr;
		if (iid) {
			mr.forge = r->remote.forge;
			mr.iid = iid;
			mr.project_path = r->remote.path;
		} else {
			mr = fetch_branch_mr(*r, error);
			if (!mr.iid) {
				failed = !error.empty();
				return error.empty() ? std::format("No open merge request for the branch {} of {}.", r->branch, r->remote.path) : error;
			}
		}
		if (mr.project_path.empty()) mr.project_path = r->remote.path;
		if (!fetch_mr_detail(*r, mr, error)) {
			failed = true;
			return error;
		}
		return ci::mr_text(mr, threads, unresolved_only);
	}, std::move(done));
}

void CiCenter::mr_snapshot(const fs::path& dir, const std::string& scope, size_t detail,
	std::function<void(std::vector<ci::MergeRequest>, std::string)> done) {
	std::weak_ptr<bool> alive = alive_;
	run_async_slow([alive, dir, scope, detail, done = std::move(done)]() mutable {
		std::string error;
		auto r = tool_repo(dir, error);
		auto list = std::make_shared<std::vector<ci::MergeRequest>>();
		if (r) {
			*list = fetch_mrs(*r, scope.empty() ? "repo" : scope, error);
			for (size_t i = 0; i < list->size() && i < detail; ++i) {
				std::string e;
				ci::MergeRequest& mr = (*list)[i];
				if (mr.project_path.empty()) mr.project_path = r->remote.path;
				fetch_mr_detail(*r, mr, e);
			}
		}
		post_ui([alive, list, error, done = std::move(done)] {
			const auto a = alive.lock();
			if (a && *a) done(std::move(*list), error);
		});
	});
}

void CiCenter::post_mr_reply(const fs::path& dir, const std::string& project_path, long long iid, const std::string& thread, const std::string& body,
	std::function<void(bool, std::string)> done) {
	std::weak_ptr<bool> alive = alive_;
	run_async_slow([alive, dir, project_path, iid, thread, body, done = std::move(done)]() mutable {
		std::string error;
		bool ok = false;
		if (auto r = tool_repo(dir, error)) {
			std::vector<std::string> args;
			if (r->remote.forge == Forge::GitHub) {
				const std::string q = std::format("mutation {{ addPullRequestReviewThreadReply(input: {{pullRequestReviewThreadId: {}, body: {}}}) {{ comment {{ id }} }} }}",
					Json::quote(thread), Json::quote(body));
				args = { "api", "graphql", "-f", "query=" + q };
			} else {
				std::string project = project_path.empty() ? r->remote.encoded() : project_path;
				if (!project_path.empty()) {
					std::string enc;
					for (const char c : project_path) enc += c == '/' ? std::string("%2F") : std::string(1, c);
					project = enc;
				}
				args = { "api", "-X", "POST", std::format("projects/{}/merge_requests/{}/discussions/{}/notes", project, iid, thread), "-f", "body=" + body };
			}
			const ProcessResult pr = cli(*r, std::move(args));
			ok = pr.started && pr.exit_code == 0;
			if (!ok) error = pr.err.empty() ? pr.out : pr.err;
		}
		post_ui([alive, ok, error, done = std::move(done)] {
			const auto a = alive.lock();
			if (a && *a) done(ok, error);
		});
	});
}

// ---------------------------------------------------------------------------
//  Without a window: the background service (daemon/ci_fetch.hpp)
// ---------------------------------------------------------------------------

namespace ci_fetch {

RepoInfo repo_info(const fs::path& dir) {
	RepoInfo info;
	const auto r = read_repo(dir);
	if (!r) return info;
	info.dir = generic(r->dir);
	info.name = r->name;
	info.branch = r->branch;
	info.forge = r->remote.forge != Forge::None;
	return info;
}

std::vector<ci::MergeRequest> mr_snapshot(const fs::path& dir, const std::string& scope, size_t detail, std::string& error) {
	auto r = tool_repo(dir, error);
	if (!r) return {};
	auto list = fetch_mrs(*r, scope.empty() ? "repo" : scope, error);
	for (size_t i = 0; i < list.size() && i < detail; ++i) {
		std::string e;
		if (list[i].project_path.empty()) list[i].project_path = r->remote.path;
		fetch_mr_detail(*r, list[i], e);
	}
	return list;
}

std::optional<ci::Node> latest_pipeline(const fs::path& dir, std::string& error) {
	auto r = tool_repo(dir, error);
	if (!r || r->branch.empty() || r->branch == "HEAD") return std::nullopt;
	std::optional<Node> newest;
	if (r->remote.forge == Forge::GitLab) {
		auto j = gl_get(*r, std::format("projects/{}/pipelines?ref={}&per_page=1&order_by=id&sort=desc", r->remote.encoded(), url_param(r->branch)), &error);
		if (!j) return std::nullopt;
		auto list = ci::gl_pipelines(*j);
		if (list.empty()) return std::nullopt;
		newest = std::move(list.front());
	} else {
		std::vector<std::string> args{ "run", "list", "--branch", r->branch, "--limit", "1", "--json", kGhRunFields };
		for (std::string& a : gh_repo(*r)) args.push_back(std::move(a));
		auto j = gh_json(*r, std::move(args), &error);
		if (!j) return std::nullopt;
		auto list = ci::gh_runs(*j);
		if (list.empty()) return std::nullopt;
		newest = std::move(list.front());
	}
	// a failure: its jobs (which one failed is what a routine's prompt wants)
	if (newest->status == Status::Failed) {
		std::string e;
		if (auto tree = fetch_tree(*r, newest->id, newest->project, e)) {
			if (tree->url.empty()) tree->url = newest->url;
			if (tree->ref.empty()) tree->ref = newest->ref;
			newest = std::move(*tree);
		}
	}
	if (newest->ref.empty()) newest->ref = r->branch;
	error.clear();
	return newest;
}

std::string job_log_tail(const fs::path& dir, long long job, long long project, size_t lines, bool& ok) {
	ok = false;
	std::string text;
	auto r = tool_repo(dir, text);
	if (!r) return text;
	std::string log = fetch_log(*r, job, project, ok);
	return ok ? ci::tail_lines(log, lines, 60000) : log;
}

} // namespace ci_fetch

} // namespace ed
