#include "ci/ci_model.hpp"

#include "session/builds.hpp"

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <format>
#include <map>
#include <set>

namespace ed::ci {

namespace fs = std::filesystem;

namespace {

std::string lower(std::string_view s) {
	std::string out(s);
	std::transform(out.begin(), out.end(), out.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
	return out;
}

long long id_of(const Json& j) { return j.is_number() ? static_cast<long long>(j.as_number()) : j.is_string() ? std::atoll(j.as_string().c_str()) : 0; }

std::string trim(std::string_view s) {
	while (!s.empty() && (s.front() == ' ' || s.front() == '\t' || s.front() == '\r' || s.front() == '\n')) s.remove_prefix(1);
	while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r' || s.back() == '\n')) s.remove_suffix(1);
	return std::string(s);
}

double now_epoch() {
	using namespace std::chrono;
	return duration<double>(system_clock::now().time_since_epoch()).count();
}

double span(std::string_view from, std::string_view to) {
	const double a = iso_seconds(from);
	if (a <= 0) return 0.0;
	const double b = to.empty() ? now_epoch() : iso_seconds(to);
	return b > a ? b - a : 0.0;
}

bool host_in(const std::string& host, const std::vector<std::string>& hosts) {
	for (const std::string& h : hosts) {
		if (lower(h) == host) return true;
	}
	return false;
}

} // namespace

const char* forge_cli(Forge forge) { return forge == Forge::GitLab ? "glab" : forge == Forge::GitHub ? "gh" : ""; }

std::string Remote::encoded() const {
	std::string out;
	for (char c : path) {
		if (c == '/') out += "%2F";
		else if (c == '.' || c == '-' || c == '_' || c == '~' || std::isalnum(static_cast<unsigned char>(c))) out += c;
		else out += std::format("%{:02X}", static_cast<unsigned char>(c));
	}
	return out;
}

Remote parse_remote(std::string_view url, const std::vector<std::string>& gitlab_hosts, const std::vector<std::string>& github_hosts) {
	Remote r;
	r.url = trim(url);
	std::string_view u = r.url;
	std::string host, path;
	if (const size_t scheme = u.find("://"); scheme != std::string_view::npos) {
		std::string_view rest = u.substr(scheme + 3);
		const size_t slash = rest.find('/');
		std::string_view authority = rest.substr(0, slash);
		if (const size_t at = authority.rfind('@'); at != std::string_view::npos) authority.remove_prefix(at + 1);
		if (const size_t colon = authority.find(':'); colon != std::string_view::npos) authority = authority.substr(0, colon);
		host = std::string(authority);
		if (slash != std::string_view::npos) path = std::string(rest.substr(slash + 1));
	} else if (const size_t colon = u.find(':'); colon != std::string_view::npos && u.find('/') > colon) {
		// scp style: git@host:group/repo.git
		std::string_view authority = u.substr(0, colon);
		if (const size_t at = authority.rfind('@'); at != std::string_view::npos) authority.remove_prefix(at + 1);
		host = std::string(authority);
		path = std::string(u.substr(colon + 1));
	} else {
		return r; // a local path
	}
	while (!path.empty() && path.front() == '/') path.erase(0, 1);
	while (!path.empty() && path.back() == '/') path.pop_back();
	if (path.ends_with(".git")) path.resize(path.size() - 4);
	r.host = lower(host);
	r.path = path;
	if (r.host.empty() || r.path.empty()) return r;
	if (r.host == "github.com" || host_in(r.host, github_hosts)) r.forge = Forge::GitHub;
	else if (r.host == "gitlab.com" || host_in(r.host, gitlab_hosts)) r.forge = Forge::GitLab;
	else if (r.host.find("gitlab") != std::string::npos) r.forge = Forge::GitLab;
	else if (r.host.find("github") != std::string::npos) r.forge = Forge::GitHub;
	return r;
}

std::vector<std::string> config_hosts(std::string_view yaml) {
	std::vector<std::string> hosts;
	bool in_hosts = false;
	size_t child_indent = std::string::npos;
	size_t start = 0;
	while (start < yaml.size()) {
		size_t end = yaml.find('\n', start);
		if (end == std::string_view::npos) end = yaml.size();
		std::string_view line = yaml.substr(start, end - start);
		start = end + 1;
		if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
		const size_t indent = line.find_first_not_of(' ');
		if (indent == std::string_view::npos || line[indent] == '#') continue;
		if (indent == 0) {
			// gh's hosts.yml: "github.acme.io:" at the top; glab's config.yml: under "hosts:"
			in_hosts = line.starts_with("hosts:");
			if (!in_hosts && line.back() == ':' && line.find('.') != std::string_view::npos) hosts.push_back(std::string(line.substr(0, line.size() - 1)));
			child_indent = std::string::npos;
			continue;
		}
		if (!in_hosts) continue;
		if (child_indent == std::string::npos) child_indent = indent;
		if (indent != child_indent) continue;
		std::string_view key = line.substr(indent);
		const size_t colon = key.find(':');
		if (colon == std::string_view::npos) continue;
		key = key.substr(0, colon);
		if (key.size() >= 2 && (key.front() == '"' || key.front() == '\'')) key = key.substr(1, key.size() - 2);
		if (!key.empty()) hosts.push_back(std::string(key));
	}
	return hosts;
}

Status status_of(std::string_view status, std::string_view conclusion) {
	const std::string s = lower(status), c = lower(conclusion);
	if (s == "completed" || (!c.empty() && s.empty())) {
		if (c == "success" || c == "neutral") return Status::Success;
		if (c == "failure" || c == "timed_out" || c == "startup_failure" || c == "action_required") return Status::Failed;
		if (c == "cancelled" || c == "canceled") return Status::Canceled;
		if (c == "skipped" || c == "stale") return Status::Skipped;
		return Status::Unknown;
	}
	if (s == "success" || s == "passed") return Status::Success;
	if (s == "failed" || s == "failure") return Status::Failed;
	if (s == "running" || s == "in_progress") return Status::Running;
	if (s == "pending" || s == "queued" || s == "requested" || s == "preparing" || s == "waiting_for_resource") return Status::Pending;
	if (s == "created" || s == "new") return Status::Created;
	if (s == "waiting" || s == "waiting_for_callback") return Status::Waiting;
	if (s == "manual" || s == "blocked") return Status::Manual;
	if (s == "scheduled") return Status::Scheduled;
	if (s == "canceled" || s == "cancelled" || s == "canceling") return Status::Canceled;
	if (s == "skipped") return Status::Skipped;
	return Status::Unknown;
}

bool terminal(Status s) {
	return s == Status::Success || s == Status::Failed || s == Status::Canceled || s == Status::Skipped || s == Status::Manual;
}

bool active(Status s) { return s == Status::Created || s == Status::Pending || s == Status::Waiting || s == Status::Running; }

const char* glyph(Status s) {
	switch (s) {
	case Status::Success: return "\xE2\x9C\x93";   // ✓
	case Status::Failed: return "\xE2\x9C\x95";    // ✕
	case Status::Running: return "\xE2\x97\x90";   // ◐
	case Status::Pending:
	case Status::Created:
	case Status::Waiting: return "\xE2\x97\x8B";   // ○
	case Status::Manual: return "\xE2\x8F\xB8";    // ⏸
	case Status::Scheduled: return "\xE2\x8F\xB1"; // ⏱
	case Status::Canceled: return "\xE2\x8A\x98";  // ⊘
	case Status::Skipped: return "\xC2\xBB";       // »
	default: return "\xC2\xB7";
	}
}

const char* word(Status s) {
	switch (s) {
	case Status::Success: return "passed";
	case Status::Failed: return "failed";
	case Status::Running: return "running";
	case Status::Pending: return "pending";
	case Status::Created: return "created";
	case Status::Waiting: return "waiting";
	case Status::Manual: return "manual";
	case Status::Scheduled: return "scheduled";
	case Status::Canceled: return "canceled";
	case Status::Skipped: return "skipped";
	default: return "unknown";
	}
}

Status aggregate(const std::vector<Node>& children) {
	bool running = false, waiting = false, failed = false, manual = false, canceled = false, success = false, skipped = false, scheduled = false;
	for (const Node& c : children) {
		switch (c.status) {
		case Status::Running: running = true; break;
		case Status::Pending:
		case Status::Created:
		case Status::Waiting: waiting = true; break;
		case Status::Failed:
			if (c.allow_failure) success = true;
			else failed = true;
			break;
		case Status::Manual: manual = true; break;
		case Status::Scheduled: scheduled = true; break;
		case Status::Canceled: canceled = true; break;
		case Status::Success: success = true; break;
		case Status::Skipped: skipped = true; break;
		default: break;
		}
	}
	if (running) return Status::Running;
	if (failed && !waiting) return Status::Failed;
	if (waiting) return success || failed ? Status::Running : Status::Pending;
	if (failed) return Status::Failed;
	if (canceled) return Status::Canceled;
	if (manual) return Status::Manual;
	if (scheduled) return Status::Scheduled;
	if (success) return Status::Success;
	if (skipped) return Status::Skipped;
	return Status::Unknown;
}

void walk(const Node& node, const std::function<void(const Node&, int)>& visit, int depth) {
	visit(node, depth);
	for (const Node& c : node.children) walk(c, visit, depth + 1);
}

const Node* walk_find(const Node& root, const std::string& path) {
	if (path.empty()) return nullptr;
	if (root.path == path) return &root;
	for (const Node& c : root.children) {
		// only down the branch whose path leads there
		if (c.path == path) return &c;
		if (!c.path.empty() && path.size() > c.path.size() && path.starts_with(c.path) && path[c.path.size()] == '/') {
			if (const Node* n = walk_find(c, path)) return n;
		}
	}
	return nullptr;
}

const Node* find_job(const Node& root, long long id) {
	if ((root.kind == Node::Kind::Job || root.kind == Node::Kind::Bridge) && root.id == id) return &root;
	for (const Node& c : root.children) {
		if (const Node* n = find_job(c, id)) return n;
	}
	return nullptr;
}

std::vector<const Node*> failed_jobs(const Node& root) {
	std::vector<const Node*> out;
	walk(root, [&](const Node& n, int) {
		if (n.kind == Node::Kind::Job && n.status == Status::Failed && !n.allow_failure) out.push_back(&n);
	});
	return out;
}

bool default_open(const Node& node) {
	if (node.kind == Node::Kind::Pipeline) return true;
	if (node.kind == Node::Kind::Job) return false; // its steps (GitHub) only on demand
	return (node.status == Status::Failed && !node.allow_failure) || active(node.status);
}

size_t count_jobs(const Node& root) {
	size_t n = 0;
	walk(root, [&](const Node& x, int) { n += x.kind == Node::Kind::Job || x.kind == Node::Kind::Bridge; });
	return n;
}

// ---------------------------------------------------------------------------
//  GitLab
// ---------------------------------------------------------------------------

Node gl_pipeline(const Json& p, long long project) {
	Node n;
	n.kind = Node::Kind::Pipeline;
	n.id = id_of(p["id"]);
	n.project = project ? project : id_of(p["project_id"]);
	n.status = status_of(p["status"].as_string());
	n.ref = p["ref"].as_string();
	n.sha = p["sha"].as_string();
	n.source = p["source"].as_string();
	n.url = p["web_url"].as_string();
	n.created_at = p["created_at"].as_string();
	n.started_at = p["started_at"].as_string();
	n.finished_at = p["finished_at"].as_string();
	n.user = p["user"]["username"].as_string();
	n.user_name = p["user"]["name"].as_string();
	n.name = std::format("#{}", n.id);
	// the list has no duration nor start: never "now - created" (a pipeline of last month is not 1049h long)
	if (p["duration"].is_number()) n.duration = p["duration"].as_number();
	else if (!n.finished_at.empty() && !n.started_at.empty()) n.duration = span(n.started_at, n.finished_at);
	else if (active(n.status) && !n.started_at.empty()) n.duration = span(n.started_at, {});
	return n;
}

namespace {

// a GraphQL string literal
std::string gql_string(std::string_view s) {
	std::string out = "\"";
	for (char c : s) {
		if (c == '"' || c == '\\') out += '\\';
		if (c == '\n') {
			out += "\\n";
			continue;
		}
		out += c;
	}
	return out + "\"";
}

// "gid://gitlab/Ci::Pipeline/459483" -> 459483
long long gid_number(std::string_view gid) {
	const size_t slash = gid.find_last_of('/');
	return std::atoll(std::string(slash == std::string_view::npos ? gid : gid.substr(slash + 1)).c_str());
}

// detailedStatus.group: "success-with-warnings", "waiting-for-resource"...
Status group_status(std::string_view group, bool* warnings) {
	std::string g(group);
	std::replace(g.begin(), g.end(), '-', '_');
	if (g == "success_with_warnings") {
		if (warnings) *warnings = true;
		return Status::Success;
	}
	return status_of(g);
}

} // namespace

namespace {

constexpr const char* kPipelineFields = "id iid status ref sha source createdAt startedAt finishedAt duration path "
	"detailedStatus { group } user { username name } commit { title } "
	"stages { nodes { name detailedStatus { group } } }";
constexpr const char* kDownstreamFields = " downstream { nodes { id path detailedStatus { group } project { name fullPath } } }";

std::string pipeline_fields(bool downstream) { return std::string(kPipelineFields) + (downstream ? kDownstreamFields : ""); }

// one pipeline of GraphQL's list (its stages, its downstream pipelines as children of kind Pipeline)
Node gl_graphql_pipeline(const Json& p, std::string_view web) {
	Node n;
	n.kind = Node::Kind::Pipeline;
	n.id = gid_number(p["id"].as_string());
	n.name = std::format("#{}", n.id);
	n.status = group_status(p["detailedStatus"]["group"].as_string(), &n.warnings);
	if (n.status == Status::Unknown) n.status = status_of(p["status"].as_string());
	n.ref = p["ref"].as_string();
	n.sha = p["sha"].as_string();
	n.source = lower(p["source"].as_string());
	n.created_at = p["createdAt"].as_string();
	n.started_at = p["startedAt"].as_string();
	n.finished_at = p["finishedAt"].as_string();
	n.user = p["user"]["username"].as_string();
	n.user_name = p["user"]["name"].as_string();
	n.title = p["commit"]["title"].as_string();
	if (const std::string& path = p["path"].as_string(); !path.empty()) n.url = std::string(web) + path;
	if (p["duration"].is_number()) n.duration = p["duration"].as_number();
	else if (active(n.status) && !n.started_at.empty()) n.duration = span(n.started_at, {});
	for (const Json& st : p["stages"]["nodes"].items()) {
		Node stage;
		stage.kind = Node::Kind::Stage;
		stage.name = st["name"].as_string();
		stage.status = group_status(st["detailedStatus"]["group"].as_string(), &stage.warnings);
		n.children.push_back(std::move(stage));
	}
	for (const Json& d : p["downstream"]["nodes"].items()) {
		Node down;
		down.kind = Node::Kind::Pipeline;
		down.id = gid_number(d["id"].as_string());
		down.status = group_status(d["detailedStatus"]["group"].as_string(), &down.warnings);
		down.name = d["project"]["name"].as_string();
		down.title = d["project"]["fullPath"].as_string();
		if (down.name.empty()) down.name = std::format("#{}", down.id);
		if (const std::string& path = d["path"].as_string(); !path.empty()) down.url = std::string(web) + path;
		n.children.push_back(std::move(down));
	}
	return n;
}

std::string graphql_errors(const Json& j) {
	std::string error;
	for (const Json& e : j["errors"].items()) {
		if (!error.empty()) error += "\n";
		error += e["message"].as_string();
	}
	return error;
}

} // namespace

std::string gl_pipelines_query(std::string_view project_path, int first, std::string_view after, std::string_view scope, std::string_view ref, bool downstream) {
	std::string args = std::format("first: {}", first);
	if (!after.empty()) args += ", after: " + gql_string(after);
	if (scope == "finished") args += ", scope: FINISHED";
	else if (scope == "branches") args += ", scope: BRANCHES";
	if (!ref.empty()) args += ", ref: " + gql_string(ref);
	return std::format("{{ project(fullPath: {}) {{ pipelines({}) {{ pageInfo {{ endCursor hasNextPage }} nodes {{ {} }} }} }} }}",
		gql_string(project_path), args, pipeline_fields(downstream));
}

PipelinePage gl_pipelines_page(const Json& j, std::string_view web) {
	PipelinePage page;
	page.error = graphql_errors(j);
	const Json& pipes = j["data"]["project"]["pipelines"];
	page.cursor = pipes["pageInfo"]["endCursor"].as_string();
	page.more = pipes["pageInfo"]["hasNextPage"].as_bool();
	for (const Json& p : pipes["nodes"].items()) page.items.push_back(gl_graphql_pipeline(p, web));
	return page;
}

std::string gl_mr_pipelines_query(std::string_view project_path, long long iid, int first, bool downstream) {
	return std::format("{{ project(fullPath: {}) {{ mergeRequest(iid: \"{}\") {{ pipelines(first: {}) {{ nodes {{ {} }} }} }} }} }}", gql_string(project_path), iid, first,
		pipeline_fields(downstream));
}

std::vector<Node> gl_mr_pipelines(const Json& j, std::string_view web, std::string* error) {
	std::vector<Node> out;
	if (error) *error = graphql_errors(j);
	for (const Json& p : j["data"]["project"]["mergeRequest"]["pipelines"]["nodes"].items()) out.push_back(gl_graphql_pipeline(p, web));
	mark_latest(out);
	return out;
}

void sync_row(Node& row, const Node& tree) {
	if (tree.id != row.id) return;
	if (tree.status != Status::Unknown) row.status = tree.status;
	if (tree.duration > 0) row.duration = tree.duration;
	if (!tree.finished_at.empty()) row.finished_at = tree.finished_at;
	if (row.user_name.empty()) row.user_name = tree.user_name;
	if (row.user.empty()) row.user = tree.user;
	if (row.url.empty()) row.url = tree.url;
	std::vector<Node> children;
	for (const Node& stage : tree.children) {
		if (stage.kind != Node::Kind::Stage) continue;
		Node s;
		s.kind = Node::Kind::Stage;
		s.name = stage.name;
		s.status = stage.status;
		// a stage that passed with an allowed failure: GitLab's "!" (warnings)
		for (const Node& job : stage.children) s.warnings |= job.allow_failure && job.status == Status::Failed;
		s.warnings &= s.status == Status::Success;
		children.push_back(std::move(s));
	}
	for (const Node& stage : tree.children) {
		for (const Node& b : stage.children) {
			if (b.kind != Node::Kind::Bridge || b.down_id == 0) continue;
			Node d;
			d.kind = Node::Kind::Pipeline;
			d.id = b.down_id;
			d.project = b.down_project;
			d.name = b.name;
			d.status = b.status;
			d.url = b.title; // the downstream pipeline's page (expand keeps it there)
			children.push_back(std::move(d));
		}
	}
	// GitHub: no stages, the run's jobs are what its row shows
	if (children.empty()) {
		for (const Node& c : tree.children) {
			Node s;
			s.kind = Node::Kind::Stage;
			s.name = c.name;
			s.status = c.status;
			children.push_back(std::move(s));
		}
	}
	if (!children.empty()) row.children = std::move(children);
}

void mark_latest(std::vector<Node>& pipelines) {
	std::set<std::string> seen;
	for (Node& p : pipelines) p.latest = !p.ref.empty() && seen.insert(p.ref).second;
}

std::vector<Node> gl_pipelines(const Json& list, long long project) {
	std::vector<Node> out;
	if (list.is_object()) {
		out.push_back(gl_pipeline(list, project));
		return out;
	}
	for (const Json& p : list.items()) out.push_back(gl_pipeline(p, project));
	return out;
}

void gl_fill(Node& pipeline, const std::vector<Json>& job_pages, const std::vector<Json>& bridge_pages) {
	struct Item {
		Node node;
		long long order = 0;
	};
	std::map<std::string, Item> newest; // by name: a retried job shows its newest run
	std::map<std::string, long long> first; // stages in the order they run: the smallest job id of each (retried runs too)
	auto add = [&](const Json& j, bool bridge) {
		Node n;
		n.kind = bridge ? Node::Kind::Bridge : Node::Kind::Job;
		n.id = id_of(j["id"]);
		n.project = pipeline.project;
		n.name = j["name"].as_string();
		n.stage = j["stage"].as_string();
		n.status = status_of(j["status"].as_string());
		n.allow_failure = j["allow_failure"].as_bool();
		n.url = j["web_url"].as_string();
		n.ref = j["ref"].as_string();
		n.user = j["user"]["username"].as_string();
		n.failure_reason = j["failure_reason"].as_string();
		n.created_at = j["created_at"].as_string();
		n.started_at = j["started_at"].as_string();
		n.finished_at = j["finished_at"].as_string();
		n.duration = j["duration"].is_number() ? j["duration"].as_number() : (n.started_at.empty() ? 0.0 : span(n.started_at, n.finished_at));
		if (bridge) {
			const Json& d = j["downstream_pipeline"];
			if (d.is_object()) {
				n.down_id = id_of(d["id"]);
				n.down_project = id_of(d["project_id"]);
				if (n.url.empty()) n.url = d["web_url"].as_string();
				// the bridge's own status lags: the downstream pipeline's is the truth
				if (const Status s = status_of(d["status"].as_string()); s != Status::Unknown) n.status = s;
			}
		}
		if (auto [at, inserted] = first.emplace(n.stage, n.id); !inserted) at->second = std::min(at->second, n.id);
		const std::string key = (bridge ? "b:" : "j:") + n.stage + "\x01" + n.name;
		auto it = newest.find(key);
		if (it != newest.end() && it->second.node.id > n.id) return;
		const long long order = n.id;
		newest[key] = { std::move(n), order };
	};
	for (const Json& page : job_pages) {
		for (const Json& j : page.items()) add(j, false);
	}
	for (const Json& page : bridge_pages) {
		for (const Json& j : page.items()) add(j, true);
	}
	std::vector<std::pair<long long, std::string>> stages;
	for (const auto& [stage, order] : first) stages.emplace_back(order, stage);
	std::sort(stages.begin(), stages.end());
	pipeline.children.clear();
	for (const auto& [order, stage] : stages) {
		Node s;
		s.kind = Node::Kind::Stage;
		s.name = stage.empty() ? std::string("jobs") : stage;
		s.project = pipeline.project;
		s.path = pipeline.path.empty() ? s.name : pipeline.path + "/" + s.name;
		std::vector<Item*> items;
		for (auto& [key, item] : newest) {
			if (item.node.stage == stage) items.push_back(&item);
		}
		std::sort(items.begin(), items.end(), [](const Item* a, const Item* b) {
			if (a->node.name != b->node.name) return a->node.name < b->node.name;
			return a->order < b->order;
		});
		double longest = 0.0;
		for (Item* item : items) {
			item->node.path = s.path + "/" + item->node.name;
			longest = std::max(longest, item->node.duration);
			s.children.push_back(std::move(item->node));
		}
		s.status = aggregate(s.children);
		s.duration = longest;
		pipeline.children.push_back(std::move(s));
	}
}

namespace {

std::vector<Json> pages(const Api& api, const std::string& endpoint, size_t max_pages = 10) {
	std::vector<Json> out;
	for (size_t page = 1; page <= max_pages; ++page) {
		const std::string sep = endpoint.find('?') == std::string::npos ? "?" : "&";
		std::optional<Json> j = api(std::format("{}{}per_page=100&page={}", endpoint, sep, page));
		if (!j || !j->is_array()) break;
		const size_t n = j->size();
		out.push_back(std::move(*j));
		if (n < 100) break;
	}
	return out;
}

void expand(const Api& api, Node& pipeline, const std::string& project, int depth, int max_depth, std::set<std::pair<long long, long long>>& seen, size_t max_pipelines) {
	const std::string base = std::format("projects/{}/pipelines/{}", project, pipeline.id);
	gl_fill(pipeline, pages(api, base + "/jobs"), pages(api, base + "/bridges", 3));
	if (depth >= max_depth) return;
	for (Node& stage : pipeline.children) {
		for (Node& bridge : stage.children) {
			if (bridge.kind != Node::Kind::Bridge || bridge.down_id == 0) continue;
			const long long dproject = bridge.down_project ? bridge.down_project : pipeline.project;
			if (seen.size() >= max_pipelines || !seen.insert({ dproject, bridge.down_id }).second) continue;
			Node down;
			down.kind = Node::Kind::Pipeline;
			down.id = bridge.down_id;
			down.project = dproject;
			if (std::optional<Json> p = api(std::format("projects/{}/pipelines/{}", dproject, bridge.down_id)); p && p->is_object()) {
				down = gl_pipeline(*p, dproject);
				bridge.status = down.status;
				if (bridge.duration <= 0) bridge.duration = down.duration;
				bridge.title = down.url;
			}
			down.path = bridge.path;
			const std::string dp = dproject ? std::to_string(dproject) : project;
			expand(api, down, dp, depth + 1, max_depth, seen, max_pipelines);
			// the bridge holds the downstream's stages (one level less to open)
			bridge.down_project = dproject;
			bridge.ref = down.ref;
			bridge.children = std::move(down.children);
			if (bridge.status == Status::Unknown) bridge.status = aggregate(bridge.children);
		}
		stage.status = aggregate(stage.children);
	}
}

} // namespace

std::optional<Node> gl_tree(const Api& api, const std::string& project, long long pipeline, int max_depth, size_t max_pipelines) {
	std::optional<Json> p = api(std::format("projects/{}/pipelines/{}", project, pipeline));
	if (!p || !p->is_object()) return std::nullopt;
	Node root = gl_pipeline(*p);
	std::set<std::pair<long long, long long>> seen{ { root.project, root.id } };
	expand(api, root, project, 0, max_depth, seen, max_pipelines);
	return root;
}

// ---------------------------------------------------------------------------
//  GitHub
// ---------------------------------------------------------------------------

namespace {

Node gh_run_head(const Json& r) {
	Node n;
	n.kind = Node::Kind::Pipeline;
	n.id = id_of(r["databaseId"]);
	n.status = status_of(r["status"].as_string(), r["conclusion"].as_string());
	n.name = r["workflowName"].as_string();
	n.title = r["displayTitle"].as_string();
	n.ref = r["headBranch"].as_string();
	n.sha = r["headSha"].as_string();
	n.source = r["event"].as_string();
	n.url = r["url"].as_string();
	n.created_at = r["createdAt"].as_string();
	n.started_at = r["startedAt"].as_string_or(n.created_at);
	n.finished_at = terminal(n.status) ? r["updatedAt"].as_string() : std::string();
	n.duration = span(n.started_at, n.finished_at);
	return n;
}

} // namespace

std::vector<Node> gh_runs(const Json& list) {
	std::vector<Node> out;
	for (const Json& r : list.items()) out.push_back(gh_run_head(r));
	return out;
}

Node gh_run(const Json& view) {
	Node root = gh_run_head(view);
	for (const Json& j : view["jobs"].items()) {
		Node job;
		job.kind = Node::Kind::Job;
		job.id = id_of(j["databaseId"]);
		job.status = status_of(j["status"].as_string(), j["conclusion"].as_string());
		job.url = j["url"].as_string();
		job.started_at = j["startedAt"].as_string();
		job.finished_at = j["completedAt"].as_string();
		if (job.finished_at.starts_with("0001")) job.finished_at.clear();
		job.duration = span(job.started_at, job.finished_at);
		for (const Json& s : j["steps"].items()) {
			Node step;
			step.kind = Node::Kind::Step;
			step.name = s["name"].as_string();
			step.id = id_of(s["number"]);
			step.status = status_of(s["status"].as_string(), s["conclusion"].as_string());
			job.children.push_back(std::move(step));
		}
		// "build / test / unit": nested under "build", then "test"
		std::vector<std::string> parts;
		const std::string& full = j["name"].as_string();
		size_t start = 0;
		for (;;) {
			const size_t sep = full.find(" / ", start);
			parts.push_back(full.substr(start, sep == std::string::npos ? std::string::npos : sep - start));
			if (sep == std::string::npos) break;
			start = sep + 3;
		}
		Node* parent = &root;
		std::string path;
		for (size_t i = 0; i + 1 < parts.size(); ++i) {
			path += (path.empty() ? "" : "/") + parts[i];
			Node* found = nullptr;
			for (Node& c : parent->children) {
				if (c.kind == Node::Kind::Stage && c.name == parts[i]) found = &c;
			}
			if (!found) {
				Node g;
				g.kind = Node::Kind::Stage;
				g.name = parts[i];
				g.path = path;
				parent->children.push_back(std::move(g));
				found = &parent->children.back();
			}
			parent = found;
		}
		job.name = parts.back();
		job.path = path.empty() ? job.name : path + "/" + job.name;
		for (Node& step : job.children) step.path = job.path + "/" + step.name;
		parent->children.push_back(std::move(job));
	}
	// the groups' status and length from their jobs (deepest first)
	std::function<void(Node&)> settle = [&](Node& n) {
		for (Node& c : n.children) settle(c);
		if (n.kind == Node::Kind::Stage) {
			n.status = aggregate(n.children);
			for (const Node& c : n.children) n.duration = std::max(n.duration, c.duration);
		}
	};
	settle(root);
	return root;
}

// ---------------------------------------------------------------------------
//  Logs
// ---------------------------------------------------------------------------

std::string clean_trace(std::string_view trace) {
	// section_start:1700000000:step_script[collapsed=true]\r\x1b[0K and section_end:...\r\x1b[0K
	std::string text;
	text.reserve(trace.size());
	size_t i = 0;
	while (i < trace.size()) {
		if ((trace.compare(i, 14, "section_start:") == 0 || trace.compare(i, 12, "section_end:") == 0)) {
			size_t end = trace.find('\r', i);
			const size_t nl = trace.find('\n', i);
			if (end == std::string_view::npos || (nl != std::string_view::npos && nl < end)) end = nl;
			if (end == std::string_view::npos) break;
			i = end + (trace[end] == '\r' ? 1 : 0);
			// the \x1b[0K after it
			if (trace.compare(i, 4, "\x1b[0K") == 0) i += 4;
			continue;
		}
		text += trace[i++];
	}
	// "\r" redraws a line (progress): its last state
	std::string out;
	out.reserve(text.size());
	size_t start = 0;
	while (start < text.size()) {
		size_t end = text.find('\n', start);
		if (end == std::string::npos) end = text.size();
		std::string_view line(text.data() + start, end - start);
		while (!line.empty() && line.back() == '\r') line.remove_suffix(1);
		if (const size_t cr = line.rfind('\r'); cr != std::string_view::npos) line = line.substr(cr + 1);
		out.append(line);
		if (end < text.size()) out += '\n';
		start = end + 1;
	}
	return session::strip_ansi(out);
}

std::string tail_lines(std::string_view text, size_t lines, size_t bytes) {
	if (text.size() > bytes) {
		text = text.substr(text.size() - bytes);
		if (const size_t nl = text.find('\n'); nl != std::string_view::npos) text = text.substr(nl + 1);
	}
	// the start of the last `lines` lines (a final newline ends the last one)
	size_t at = text.size();
	if (at > 0 && text[at - 1] == '\n') --at;
	for (size_t n = 0; n < lines && at > 0; ++n) {
		const size_t nl = text.rfind('\n', at - 1);
		at = nl == std::string_view::npos ? 0 : nl;
		if (nl == std::string_view::npos) break;
	}
	if (at > 0 || (!text.empty() && text[0] == '\n')) ++at;
	return std::string(text.substr(std::min(at, text.size())));
}

// ---------------------------------------------------------------------------
//  Triggers
// ---------------------------------------------------------------------------

namespace {

// the command split into segments of words (quotes respected), at && || ; | and newlines
std::vector<std::vector<std::string>> segments(std::string_view command) {
	std::vector<std::vector<std::string>> out(1);
	std::string word;
	bool in_word = false;
	char quote = 0;
	auto end_word = [&] {
		if (in_word) out.back().push_back(word);
		word.clear();
		in_word = false;
	};
	for (size_t i = 0; i < command.size(); ++i) {
		const char c = command[i];
		if (quote) {
			if (c == quote) quote = 0;
			else if (c == '\\' && quote == '"' && i + 1 < command.size()) word += command[++i];
			else word += c;
			continue;
		}
		if (c == '\'' || c == '"') {
			quote = c;
			in_word = true;
			continue;
		}
		if (c == '\\' && i + 1 < command.size() && command[i + 1] == '\n') {
			++i;
			continue;
		}
		if (c == ' ' || c == '\t') {
			end_word();
			continue;
		}
		if (c == '\n' || c == ';' || c == '|' || c == '&') {
			end_word();
			if (!out.back().empty()) out.emplace_back();
			if ((c == '&' || c == '|') && i + 1 < command.size() && command[i + 1] == c) ++i;
			continue;
		}
		word += c;
		in_word = true;
	}
	end_word();
	if (out.back().empty()) out.pop_back();
	return out;
}

std::string program_name(std::string w) {
	std::replace(w.begin(), w.end(), '\\', '/');
	if (const size_t slash = w.rfind('/'); slash != std::string::npos) w = w.substr(slash + 1);
	w = lower(w);
	for (const char* ext : { ".exe", ".cmd", ".bat" }) {
		if (w.ends_with(ext)) w.resize(w.size() - std::string_view(ext).size());
	}
	return w;
}

std::string joined(const std::string& cwd, const std::string& dir) {
	if (dir.empty()) return cwd;
	std::string d = dir;
	if (d == "~" || d.starts_with("~/")) {
		const char* home = std::getenv(
#ifdef _WIN32
			"USERPROFILE"
#else
			"HOME"
#endif
		);
		if (home) d = std::string(home) + d.substr(1);
	}
	fs::path p(d);
	if (p.is_relative() && !cwd.empty()) p = fs::path(cwd) / p;
	return p.lexically_normal().generic_string();
}

// "-b x", "--branch x", "--branch=x"
std::string option(const std::vector<std::string>& w, size_t from, std::initializer_list<std::string_view> names) {
	for (size_t i = from; i < w.size(); ++i) {
		for (std::string_view n : names) {
			if (w[i] == n && i + 1 < w.size()) return w[i + 1];
			if (n.starts_with("--") && w[i].starts_with(std::string(n) + "=")) return w[i].substr(n.size() + 1);
		}
	}
	return {};
}

bool has(const std::vector<std::string>& w, size_t from, std::initializer_list<std::string_view> names) {
	for (size_t i = from; i < w.size(); ++i) {
		for (std::string_view n : names) {
			if (w[i] == n) return true;
		}
	}
	return false;
}

} // namespace

Trigger trigger_of(std::string_view command, const std::string& cwd) {
	Trigger found;
	std::string dir = cwd;
	for (std::vector<std::string> w : segments(command)) {
		// leading VAR=value, env, time, sudo
		while (!w.empty() && ((w.front().find('=') != std::string::npos && w.front().front() != '-') || w.front() == "env" || w.front() == "time" || w.front() == "sudo"))
			w.erase(w.begin());
		if (w.empty()) continue;
		const std::string prog = program_name(w[0]);
		if ((prog == "cd" || prog == "pushd") && w.size() >= 2) {
			dir = joined(dir, w[1]);
			continue;
		}
		if (prog == "git") {
			std::string here = dir;
			size_t i = 1;
			while (i < w.size() && w[i].starts_with("-")) {
				if (w[i] == "-C" && i + 1 < w.size()) {
					here = joined(here, w[i + 1]);
					i += 2;
				} else if (w[i] == "-c" && i + 1 < w.size()) i += 2;
				else ++i;
			}
			if (i >= w.size() || w[i] != "push") continue;
			if (has(w, i + 1, { "--tags", "--delete", "-d", "--dry-run", "-n", "--mirror" })) continue;
			Trigger t;
			t.kind = Trigger::Kind::Push;
			t.cwd = here;
			// git push [options] [remote [refspec]]
			std::vector<std::string> args;
			for (size_t j = i + 1; j < w.size(); ++j) {
				if (w[j].starts_with("-")) {
					if ((w[j] == "-o" || w[j] == "--push-option" || w[j] == "--repo") && j + 1 < w.size()) ++j;
					continue;
				}
				args.push_back(w[j]);
			}
			if (args.size() >= 2) {
				std::string ref = args[1];
				if (ref.starts_with("+")) ref.erase(0, 1);
				if (const size_t colon = ref.find(':'); colon != std::string::npos) ref = ref.substr(colon + 1);
				if (ref.starts_with("refs/heads/")) ref = ref.substr(11);
				if (ref != "HEAD" && !ref.starts_with("refs/tags/")) t.ref = ref;
			}
			found = t;
			continue;
		}
		if (prog == "glab" && w.size() >= 3) {
			const std::string& group = w[1];
			const std::string& verb = w[2];
			Trigger t;
			t.forge = Forge::GitLab;
			t.cwd = dir;
			if ((group == "ci" || group == "pipeline") && (verb == "run" || verb == "retry" || verb == "trigger" || verb == "run-trig")) {
				t.kind = verb == "run" || verb == "run-trig" ? Trigger::Kind::Run : Trigger::Kind::Retry;
				t.ref = option(w, 3, { "-b", "--branch" });
				found = t;
			} else if (group == "api" && has(w, 2, { "POST", "-XPOST" })) {
				for (size_t j = 2; j < w.size(); ++j) {
					const std::string& e = w[j];
					if (e.ends_with("/pipeline") || e.ends_with("/retry") || e.ends_with("/play") || e.find("/trigger/pipeline") != std::string::npos) {
						t.kind = e.ends_with("/pipeline") ? Trigger::Kind::Run : Trigger::Kind::Retry;
						found = t;
					}
				}
			}
			continue;
		}
		if (prog == "gh" && w.size() >= 3) {
			Trigger t;
			t.forge = Forge::GitHub;
			t.cwd = dir;
			if (w[1] == "workflow" && w[2] == "run") {
				t.kind = Trigger::Kind::Run;
				if (w.size() >= 4 && !w[3].starts_with("-")) t.workflow = w[3];
				t.ref = option(w, 3, { "-r", "--ref" });
				found = t;
			} else if (w[1] == "run" && w[2] == "rerun") {
				t.kind = Trigger::Kind::Retry;
				if (w.size() >= 4 && !w[3].starts_with("-")) t.id = std::atoll(w[3].c_str());
				found = t;
			}
		}
	}
	return found;
}

namespace {

// "…/-/pipelines/123", "…/pipelines/123/jobs", "…/actions/runs/123": the id after the marker
long long id_after(std::string_view text, std::string_view marker) {
	for (size_t at = text.find(marker); at != std::string_view::npos; at = text.find(marker, at + 1)) {
		size_t i = at + marker.size();
		long long id = 0;
		size_t digits = 0;
		while (i < text.size() && text[i] >= '0' && text[i] <= '9' && digits < 18) {
			id = id * 10 + (text[i] - '0');
			++i;
			++digits;
		}
		if (digits) return id;
	}
	return 0;
}

bool all_digits(std::string_view s) {
	return !s.empty() && s.size() < 19 && std::all_of(s.begin(), s.end(), [](char c) { return c >= '0' && c <= '9'; });
}

bool speaks_of_pipeline(std::string_view text) {
	const std::string t = lower(std::string(text));
	if (t.find("pipeline") != std::string::npos || t.find("pipe ") != std::string::npos || t.ends_with("pipe")) return true;
	// "CI", "the ci", "ci green": as a word
	for (size_t at = t.find("ci"); at != std::string::npos; at = t.find("ci", at + 1)) {
		const bool before = at == 0 || !std::isalnum(static_cast<unsigned char>(t[at - 1]));
		const bool after = at + 2 >= t.size() || !std::isalnum(static_cast<unsigned char>(t[at + 2]));
		if (before && after) return true;
	}
	return false;
}

} // namespace

Link link_of(std::string_view command, std::string_view description, const std::string& cwd) {
	Link found;
	auto take = [&](Link l) {
		// a later command of the line says more (an id, a ref) than an earlier one
		if (!found.found || l.id || (!found.id && !l.ref.empty())) found = std::move(l);
	};
	if (const Trigger t = trigger_of(command, cwd); t.kind != Trigger::Kind::None) {
		Link l;
		l.found = true;
		l.forge = t.forge;
		l.cwd = t.cwd;
		l.ref = t.ref;
		l.id = t.id;
		take(std::move(l));
	}
	std::string dir = cwd;
	for (std::vector<std::string> w : segments(command)) {
		// leading VAR=value, env, time, sudo, shell keywords, watch [-n N]
		for (bool stripped = true; stripped && !w.empty();) {
			stripped = false;
			const std::string& f = w.front();
			if ((f.find('=') != std::string::npos && f.front() != '-') || f == "env" || f == "time" || f == "sudo" || f == "do" || f == "then" ||
				f == "else" || f == "while" || f == "until" || f == "if" || f == "!" || f == "{" || f == "(" || f == "nohup" || f == "timeout") {
				w.erase(w.begin());
				// timeout 600 glab ...
				if (f == "timeout" && !w.empty() && !w.front().empty() && std::isdigit(static_cast<unsigned char>(w.front().front()))) w.erase(w.begin());
				stripped = true;
			} else if (program_name(f) == "watch") {
				w.erase(w.begin());
				while (!w.empty() && w.front().starts_with("-")) {
					const bool value = w.front() == "-n" || w.front() == "--interval";
					w.erase(w.begin());
					if (value && !w.empty()) w.erase(w.begin());
				}
				stripped = true;
			}
		}
		if (w.empty()) continue;
		// a pipeline's URL anywhere in the line (curl, open, echo)
		for (const std::string& word : w) {
			Link l;
			if (const long long id = id_after(word, "/-/pipelines/")) {
				l.forge = Forge::GitLab;
				l.id = id;
			} else if (const long long run = id_after(word, "/actions/runs/")) {
				l.forge = Forge::GitHub;
				l.id = run;
			} else continue;
			l.found = true;
			l.cwd = dir;
			take(std::move(l));
		}
		const std::string prog = program_name(w[0]);
		if ((prog == "cd" || prog == "pushd") && w.size() >= 2) {
			dir = joined(dir, w[1]);
			continue;
		}
		if (prog == "glab" && w.size() >= 2) {
			std::string here = dir;
			// glab -R group/repo ...: the repository given (still the cwd's forge)
			const std::string& group = w[1];
			Link l;
			l.forge = Forge::GitLab;
			l.cwd = here;
			if (group == "ci" || group == "pipeline" || group == "pipe") {
				l.found = true;
				l.ref = option(w, 2, { "-b", "--branch", "-r", "--ref" });
				if (const std::string id = option(w, 2, { "-p", "--pipeline-id", "--pipeline" }); all_digits(id)) l.id = std::atoll(id.c_str());
				// glab ci view|get|status <id>? (some versions take the pipeline id as an argument)
				if (!l.id && w.size() >= 4 && (w[2] == "get" || w[2] == "view" || w[2] == "status" || w[2] == "cancel") && all_digits(w[3]))
					l.id = std::atoll(w[3].c_str());
				take(std::move(l));
			} else if (group == "api") {
				for (size_t j = 2; j < w.size(); ++j) {
					if (w[j].find("/pipelines") == std::string::npos && w[j].find("/pipeline") == std::string::npos) continue;
					l.found = true;
					l.id = id_after(w[j], "/pipelines/");
					if (const size_t ref = w[j].find("ref="); ref != std::string::npos) {
						std::string r = w[j].substr(ref + 4);
						if (const size_t amp = r.find('&'); amp != std::string::npos) r.resize(amp);
						l.ref = r;
					}
					take(l);
				}
			}
			continue;
		}
		if (prog == "gh" && w.size() >= 3 && (w[1] == "run" || w[1] == "workflow")) {
			Link l;
			l.found = true;
			l.forge = Forge::GitHub;
			l.cwd = dir;
			l.ref = option(w, 3, { "-b", "--branch", "-r", "--ref" });
			if (w[1] == "run" && w.size() >= 4 && all_digits(w[3])) l.id = std::atoll(w[3].c_str());
			take(std::move(l));
		}
	}
	if (!found.found && speaks_of_pipeline(description)) {
		found.found = true;
		found.loose = true;
		found.cwd = dir;
	}
	return found;
}

Glance glance(const Node& p, size_t max_running, size_t max_downstream) {
	Glance g;
	g.id = p.id;
	g.status = p.status;
	g.ref = p.ref;
	g.url = p.url;
	g.duration = p.duration;
	g.started = iso_seconds(p.started_at.empty() ? p.created_at : p.started_at);
	auto item = [](const Node& n) {
		Glance::Item it;
		it.name = n.name;
		it.path = n.path;
		it.status = n.status;
		it.duration = n.duration;
		if (active(n.status)) it.started = iso_seconds(n.started_at);
		return it;
	};
	for (const Node& stage : p.children) {
		if (stage.kind == Node::Kind::Stage || stage.kind == Node::Kind::Job) g.stages.push_back(item(stage));
		for (const Node& b : stage.children) {
			if (b.kind != Node::Kind::Bridge || g.downstream.size() >= max_downstream) continue;
			Glance::Item it = item(b);
			walk(b, [&](const Node& n, int depth) {
				if (depth == 0 || (n.kind != Node::Kind::Job && n.kind != Node::Kind::Bridge)) return;
				if (n.kind == Node::Kind::Bridge && !n.children.empty()) return; // its jobs count
				++it.total;
				if (terminal(n.status)) ++it.done;
			});
			g.downstream.push_back(std::move(it));
		}
	}
	walk(p, [&](const Node& n, int) {
		if (n.kind != Node::Kind::Job) return;
		if (n.status == Status::Running) {
			if (g.running.size() < max_running) g.running.push_back(item(n));
			else ++g.more_running;
		}
	});
	for (const Node* f : failed_jobs(p)) g.failed.push_back(item(*f));
	if (!g.failed.empty()) g.log_path = g.failed.front().path;
	else if (!g.running.empty()) g.log_path = g.running.front().path;
	return g;
}

std::string Card::title() const {
	std::string t = g.id ? std::format("#{}", g.id) : std::string("pipeline");
	const std::string& ref = g.ref.empty() ? branch : g.ref;
	if (!ref.empty()) t += " \xC2\xB7 " + ref;
	if (!repo.empty()) t += " \xC2\xB7 " + repo;
	if (!host.empty()) t += " \xC2\xB7 " + host;
	return t;
}

std::string Card::state(double now_epoch) const {
	if (waiting || !g.id) return done ? "no pipeline found" : "waiting for its pipeline";
	std::string s = word(g.status);
	if (g.status == Status::Failed && !g.failed.empty()) {
		s += " in " + g.failed.front().name;
		if (g.failed.size() > 1) s += std::format(" (+{})", g.failed.size() - 1);
	}
	if (g.status == Status::Manual) s = "waiting for a manual job";
	const double d = active(g.status) && g.started > 0.0 && now_epoch > g.started ? now_epoch - g.started : g.duration;
	if (const std::string t = duration_text(d); !t.empty()) s += " \xC2\xB7 " + t;
	return s;
}

Json card_json(const Card& c) {
	auto items = [](const std::vector<Glance::Item>& list) {
		Json a = Json::array();
		for (const Glance::Item& it : list) {
			a.push(Json::object({ { "name", it.name }, { "path", it.path }, { "status", static_cast<double>(static_cast<int>(it.status)) },
				{ "duration", it.duration }, { "done", static_cast<double>(it.done) }, { "total", static_cast<double>(it.total) } }));
		}
		return a;
	};
	Json errors = Json::array();
	for (const std::string& e : c.errors) errors.push(Json(e));
	return Json::object({ { "key", c.key }, { "repo", c.repo }, { "host", c.host }, { "branch", c.branch }, { "who", c.who }, { "emoji", c.emoji },
		{ "done", c.done }, { "id", static_cast<double>(c.g.id) }, { "status", static_cast<double>(static_cast<int>(c.g.status)) },
		{ "ref", c.g.ref }, { "url", c.g.url }, { "duration", c.g.duration }, { "log", c.g.log_path },
		{ "stages", items(c.g.stages) }, { "downstream", items(c.g.downstream) }, { "failed", items(c.g.failed) }, { "errors", std::move(errors) } });
}

std::optional<Card> card_from(const Json& j) {
	if (!j.is_object() || j["key"].as_string().empty()) return std::nullopt;
	auto items = [](const Json& list) {
		std::vector<Glance::Item> out;
		for (const Json& x : list.items()) {
			Glance::Item it;
			it.name = x["name"].as_string();
			it.path = x["path"].as_string();
			const int s = x["status"].as_int();
			it.status = s >= 0 && s <= static_cast<int>(Status::Skipped) ? static_cast<Status>(s) : Status::Unknown;
			it.duration = x["duration"].as_number();
			it.done = static_cast<size_t>(std::max(0, x["done"].as_int()));
			it.total = static_cast<size_t>(std::max(0, x["total"].as_int()));
			out.push_back(std::move(it));
		}
		return out;
	};
	Card c;
	c.key = j["key"].as_string();
	c.repo = j["repo"].as_string();
	c.host = j["host"].as_string();
	c.branch = j["branch"].as_string();
	c.who = j["who"].as_string();
	c.emoji = j["emoji"].as_string();
	c.done = j["done"].as_bool();
	c.g.id = static_cast<long long>(j["id"].as_number());
	const int s = j["status"].as_int();
	c.g.status = s >= 0 && s <= static_cast<int>(Status::Skipped) ? static_cast<Status>(s) : Status::Unknown;
	c.g.ref = j["ref"].as_string();
	c.g.url = j["url"].as_string();
	c.g.duration = j["duration"].as_number();
	c.g.log_path = j["log"].as_string();
	c.g.stages = items(j["stages"]);
	c.g.downstream = items(j["downstream"]);
	c.g.failed = items(j["failed"]);
	for (const Json& e : j["errors"].items()) c.errors.push_back(e.as_string());
	return c;
}

// ---------------------------------------------------------------------------
//  Merge requests
// ---------------------------------------------------------------------------

namespace {

MergeRequest gl_mr(const Json& m) {
	MergeRequest mr;
	mr.forge = Forge::GitLab;
	mr.project = id_of(m["project_id"]);
	mr.iid = id_of(m["iid"]);
	mr.title = m["title"].as_string();
	mr.url = m["web_url"].as_string();
	mr.author = m["author"]["username"].as_string();
	mr.source = m["source_branch"].as_string();
	mr.target = m["target_branch"].as_string();
	mr.state = m["state"].as_string();
	mr.description = m["description"].as_string();
	mr.updated_at = m["updated_at"].as_string();
	mr.created_at = m["created_at"].as_string();
	for (const Json& r : m["reviewers"].items()) {
		if (const std::string& who = r["username"].as_string(); !who.empty()) mr.reviewers.push_back(who);
	}
	mr.draft = m["draft"].as_bool(m["work_in_progress"].as_bool());
	mr.conflicts = m["has_conflicts"].as_bool();
	// "group/repo!12"
	const std::string& full = m["references"]["full"].as_string();
	if (const size_t bang = full.rfind('!'); bang != std::string::npos) mr.project_path = full.substr(0, bang);
	if (mr.project_path.empty()) {
		// https://host/group/repo/-/merge_requests/12
		if (const size_t dash = mr.url.find("/-/"); dash != std::string::npos) {
			const size_t scheme = mr.url.find("://");
			const size_t slash = scheme == std::string::npos ? std::string::npos : mr.url.find('/', scheme + 3);
			if (slash != std::string::npos && slash < dash) mr.project_path = mr.url.substr(slash + 1, dash - slash - 1);
		}
	}
	if (m["blocking_discussions_resolved"].is_bool() && m["blocking_discussions_resolved"].as_bool()) mr.unresolved = 0;
	if (const Json& hp = m["head_pipeline"]; hp.is_object()) {
		mr.pipeline = status_of(hp["status"].as_string());
		mr.pipeline_id = id_of(hp["id"]);
	}
	return mr;
}

std::string login_of(const Json& author) { return author["login"].as_string_or(author["username"].as_string()); }

} // namespace

std::vector<MergeRequest> gl_mrs(const Json& list) {
	std::vector<MergeRequest> out;
	if (list.is_object()) out.push_back(gl_mr(list));
	for (const Json& m : list.items()) out.push_back(gl_mr(m));
	return out;
}

void gl_mr_detail(MergeRequest& mr, const Json& d) {
	if (!d.is_object()) return;
	std::vector<Thread> threads = std::move(mr.threads);
	std::vector<Change> changes = std::move(mr.changes);
	std::vector<Node> pipelines = std::move(mr.pipelines);
	std::vector<std::string> approved_by = std::move(mr.approved_by);
	const bool changes_read = mr.changes_read, pipelines_read = mr.pipelines_read;
	const int unresolved = mr.unresolved, approvals = mr.approvals, required = mr.approvals_required;
	mr = gl_mr(d);
	mr.threads = std::move(threads);
	mr.changes = std::move(changes);
	mr.pipelines = std::move(pipelines);
	mr.approved_by = std::move(approved_by);
	mr.changes_read = changes_read;
	mr.pipelines_read = pipelines_read;
	mr.unresolved = unresolved >= 0 ? unresolved : mr.unresolved;
	mr.approvals = approvals;
	mr.approvals_required = required;
	if (d["diverged_commits_count"].is_number()) mr.behind = d["diverged_commits_count"].as_int();
	const std::string& merge_status = d["detailed_merge_status"].as_string_or(d["merge_status"].as_string());
	if (merge_status == "conflict" || merge_status == "broken_status") mr.conflicts = true;
	mr.detailed = true;
}

void gl_approvals(MergeRequest& mr, const Json& a) {
	if (!a.is_object()) return;
	mr.approvals = static_cast<int>(a["approved_by"].size());
	mr.approved_by.clear();
	for (const Json& b : a["approved_by"].items()) {
		if (const std::string& who = b["user"]["username"].as_string(); !who.empty()) mr.approved_by.push_back(who);
	}
	if (a["approvals_required"].is_number()) mr.approvals_required = a["approvals_required"].as_int();
	else if (a["approvals_left"].is_number()) mr.approvals_required = mr.approvals + a["approvals_left"].as_int();
}

void gl_discussions(MergeRequest& mr, const std::vector<Json>& pages) {
	mr.threads.clear();
	int unresolved = 0;
	for (const Json& page : pages) {
		for (const Json& d : page.items()) {
			Thread t;
			t.id = d["id"].as_string();
			for (const Json& n : d["notes"].items()) {
				if (n["system"].as_bool()) continue;
				if (n["resolvable"].as_bool()) t.resolvable = true;
				if (t.notes.empty()) {
					const Json& pos = n["position"];
					if (pos.is_object()) {
						t.path = pos["new_path"].as_string_or(pos["old_path"].as_string());
						t.line = pos["new_line"].is_number() ? pos["new_line"].as_int() : pos["old_line"].as_int();
					}
					t.resolved = n["resolved"].as_bool();
				}
				t.notes.push_back({ n["author"]["username"].as_string(), n["body"].as_string(), n["created_at"].as_string() });
			}
			if (t.notes.empty()) continue;
			if (t.resolvable && !t.resolved) ++unresolved;
			mr.threads.push_back(std::move(t));
		}
	}
	mr.unresolved = unresolved;
}

namespace {

void count_lines(Change& c) {
	c.plus = c.minus = 0;
	size_t at = 0;
	while (at < c.diff.size()) {
		size_t end = c.diff.find('\n', at);
		if (end == std::string::npos) end = c.diff.size();
		const std::string_view line(c.diff.data() + at, end - at);
		if (line.starts_with("+") && !line.starts_with("+++")) ++c.plus;
		else if (line.starts_with("-") && !line.starts_with("---")) ++c.minus;
		at = end + 1;
	}
}

} // namespace

void gl_mr_changes(MergeRequest& mr, const std::vector<Json>& pages) {
	mr.changes.clear();
	constexpr size_t kKeep = 400000; // a file's diff kept (a generated file of megabytes: its start)
	for (const Json& page : pages) {
		const Json& list = page.is_object() ? page["changes"] : page;
		for (const Json& f : list.items()) {
			Change c;
			c.old_path = f["old_path"].as_string();
			c.new_path = f["new_path"].as_string();
			c.added = f["new_file"].as_bool();
			c.deleted = f["deleted_file"].as_bool();
			c.renamed = f["renamed_file"].as_bool();
			c.diff = f["diff"].as_string();
			if (c.diff.size() > kKeep) c.diff.resize(kKeep);
			count_lines(c);
			mr.changes.push_back(std::move(c));
		}
	}
	mr.changes_read = true;
}

std::vector<Change> split_diff(std::string_view text) {
	std::vector<Change> out;
	Change* cur = nullptr;
	bool hunks = false;
	size_t at = 0;
	while (at < text.size()) {
		size_t end = text.find('\n', at);
		if (end == std::string_view::npos) end = text.size();
		const std::string_view line = text.substr(at, end - at);
		at = end + 1;
		if (line.starts_with("diff --git ")) {
			out.emplace_back();
			cur = &out.back();
			hunks = false;
			// "diff --git a/x b/y"
			const std::string_view rest = line.substr(11);
			const size_t b = rest.find(" b/");
			if (rest.starts_with("a/") && b != std::string_view::npos) {
				cur->old_path = std::string(rest.substr(2, b - 2));
				cur->new_path = std::string(rest.substr(b + 3));
			}
			continue;
		}
		if (!cur) continue;
		if (!hunks) {
			if (line.starts_with("new file")) cur->added = true;
			else if (line.starts_with("deleted file")) cur->deleted = true;
			else if (line.starts_with("rename from ")) cur->renamed = true, cur->old_path = std::string(line.substr(12));
			else if (line.starts_with("rename to ")) cur->new_path = std::string(line.substr(10));
			else if (line.starts_with("--- a/")) cur->old_path = std::string(line.substr(6));
			else if (line.starts_with("+++ b/")) cur->new_path = std::string(line.substr(6));
			if (!line.starts_with("@@")) continue;
			hunks = true;
		}
		cur->diff.append(line);
		cur->diff += '\n';
	}
	for (Change& c : out) count_lines(c);
	return out;
}

std::string change_diff(const Change& c) {
	const std::string& o = c.old_path.empty() ? c.new_path : c.old_path;
	const std::string& n = c.new_path.empty() ? c.old_path : c.new_path;
	std::string out = std::format("diff --git a/{} b/{}\n", o, n);
	if (c.added) out += "new file mode 100644\n";
	if (c.deleted) out += "deleted file mode 100644\n";
	out += c.added ? std::string("--- /dev/null\n") : std::format("--- a/{}\n", o);
	out += c.deleted ? std::string("+++ /dev/null\n") : std::format("+++ b/{}\n", n);
	out += c.diff;
	if (!out.empty() && out.back() != '\n') out += '\n';
	return out;
}

std::vector<MergeRequest> gh_prs(const Json& list) {
	std::vector<MergeRequest> out;
	auto one = [&](const Json& p) {
		MergeRequest mr;
		mr.forge = Forge::GitHub;
		mr.iid = id_of(p["number"]);
		mr.title = p["title"].as_string();
		mr.url = p["url"].as_string();
		mr.author = login_of(p["author"]);
		mr.source = p["headRefName"].as_string();
		mr.target = p["baseRefName"].as_string();
		mr.state = lower(p["state"].as_string());
		mr.description = p["body"].as_string();
		mr.updated_at = p["updatedAt"].as_string();
		mr.draft = p["isDraft"].as_bool();
		mr.conflicts = p["mergeable"].as_string() == "CONFLICTING";
		mr.review = p["reviewDecision"].as_string();
		mr.project_path = p["repository"]["nameWithOwner"].as_string();
		if (mr.project_path.empty()) {
			// https://github.com/owner/repo/pull/12
			const size_t scheme = mr.url.find("://");
			const size_t a = scheme == std::string::npos ? std::string::npos : mr.url.find('/', scheme + 3);
			const size_t pull = mr.url.find("/pull/");
			if (a != std::string::npos && pull != std::string::npos && pull > a) mr.project_path = mr.url.substr(a + 1, pull - a - 1);
		}
		// approvals: the latest review of each reviewer
		if (p["latestReviews"].is_array() || p["reviews"].is_array()) {
			std::map<std::string, std::string> last;
			for (const Json& r : (p["latestReviews"].is_array() ? p["latestReviews"] : p["reviews"]).items()) last[login_of(r["author"])] = r["state"].as_string();
			int approved = 0;
			for (const auto& [who, state] : last) {
				if (state != "APPROVED") continue;
				++approved;
				mr.approved_by.push_back(who);
			}
			mr.approvals = approved;
		}
		if (p["statusCheckRollup"].is_array()) {
			std::vector<Node> checks;
			for (const Json& c : p["statusCheckRollup"].items()) {
				Node n;
				n.status = c.has("state") ? status_of(c["state"].as_string()) : status_of(c["status"].as_string(), c["conclusion"].as_string());
				checks.push_back(n);
			}
			mr.pipeline = aggregate(checks);
		}
		if (p["detailed"].as_bool() || p.has("body")) mr.detailed = p.has("body");
		out.push_back(std::move(mr));
	};
	if (list.is_object()) one(list);
	for (const Json& p : list.items()) one(p);
	return out;
}

std::string gh_threads_query(std::string_view owner, std::string_view repo, long long number) {
	return std::format(
		"query {{ repository(owner: {}, name: {}) {{ pullRequest(number: {}) {{ reviewThreads(first: 100) {{ nodes {{ id isResolved path line originalLine "
		"comments(first: 30) {{ nodes {{ author {{ login }} body createdAt }} }} }} }} }} }} }}",
		Json::quote(owner), Json::quote(repo), number);
}

void gh_threads(MergeRequest& mr, const Json& g) {
	mr.threads.clear();
	int unresolved = 0;
	for (const Json& t : g["data"]["repository"]["pullRequest"]["reviewThreads"]["nodes"].items()) {
		Thread th;
		th.id = t["id"].as_string();
		th.resolvable = true;
		th.resolved = t["isResolved"].as_bool();
		th.path = t["path"].as_string();
		th.line = t["line"].is_number() ? t["line"].as_int() : t["originalLine"].as_int();
		for (const Json& c : t["comments"]["nodes"].items()) th.notes.push_back({ login_of(c["author"]), c["body"].as_string(), c["createdAt"].as_string() });
		if (!th.resolved) ++unresolved;
		mr.threads.push_back(std::move(th));
	}
	mr.unresolved = unresolved;
}

std::string badges(const MergeRequest& mr) {
	std::vector<std::string> b;
	if (mr.draft) b.push_back("Draft");
	if (mr.approvals >= 0) {
		if (mr.approvals_required > 0) b.push_back(std::format("\xE2\x9C\x93 {}/{}", mr.approvals, mr.approvals_required));
		else if (mr.approvals > 0) b.push_back(std::format("\xE2\x9C\x93 {}", mr.approvals));
	}
	if (mr.review == "APPROVED") b.push_back("approved");
	else if (mr.review == "CHANGES_REQUESTED") b.push_back("changes requested");
	if (mr.unresolved > 0) b.push_back(std::format("\xF0\x9F\x92\xAC {}", mr.unresolved));
	if (mr.conflicts) b.push_back("\xE2\x9A\xA0 conflicts");
	if (mr.pipeline != Status::Unknown) b.push_back(std::format("{} pipeline", glyph(mr.pipeline)));
	if (mr.behind > 0) b.push_back(std::format("\xE2\x86\x93 {} behind", mr.behind));
	std::string out;
	for (const std::string& s : b) out += (out.empty() ? "" : " \xC2\xB7 ") + s;
	return out;
}

// ---------------------------------------------------------------------------
//  Words
// ---------------------------------------------------------------------------

std::string duration_text(double s) {
	if (s <= 0) return {};
	const long long t = static_cast<long long>(s + 0.5);
	if (t < 60) return std::format("{}s", t);
	if (t < 3600) return t % 60 ? std::format("{}m {}s", t / 60, t % 60) : std::format("{}m", t / 60);
	return std::format("{}h {}m", t / 3600, (t % 3600) / 60);
}

double iso_seconds(std::string_view iso) {
	// YYYY-MM-DDTHH:MM:SS[.fff](Z|+hh:mm|-hh:mm)
	if (iso.size() < 19 || iso[4] != '-' || iso[7] != '-' || (iso[10] != 'T' && iso[10] != ' ')) return 0.0;
	auto num = [&](size_t at, size_t n) {
		int v = 0;
		for (size_t i = at; i < at + n; ++i) {
			if (iso[i] < '0' || iso[i] > '9') return -1;
			v = v * 10 + (iso[i] - '0');
		}
		return v;
	};
	const int y = num(0, 4), mo = num(5, 2), d = num(8, 2), h = num(11, 2), mi = num(14, 2), se = num(17, 2);
	if (y < 1970 || mo < 1 || d < 1 || h < 0 || mi < 0 || se < 0) return 0.0;
	// days from civil (Howard Hinnant)
	const int yy = y - (mo <= 2);
	const int era = yy / 400;
	const unsigned yoe = static_cast<unsigned>(yy - era * 400);
	const unsigned doy = static_cast<unsigned>((153 * (mo + (mo > 2 ? -3 : 9)) + 2) / 5 + d - 1);
	const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
	const long long days = static_cast<long long>(era) * 146097 + static_cast<long long>(doe) - 719468;
	double t = static_cast<double>(days * 86400 + h * 3600 + mi * 60 + se);
	size_t i = 19;
	if (i < iso.size() && iso[i] == '.') {
		double f = 0.1;
		for (++i; i < iso.size() && iso[i] >= '0' && iso[i] <= '9'; ++i, f /= 10) t += (iso[i] - '0') * f;
	}
	if (i + 6 <= iso.size() && (iso[i] == '+' || iso[i] == '-')) {
		const int oh = num(i + 1, 2), om = num(i + 4, 2);
		if (oh >= 0 && om >= 0) t -= (iso[i] == '+' ? 1 : -1) * (oh * 3600 + om * 60);
	}
	return t;
}

std::string clock_text(double s) {
	if (s <= 0) return {};
	const long long t = static_cast<long long>(s + 0.5);
	return std::format("{:02}:{:02}:{:02}", t / 3600, (t % 3600) / 60, t % 60);
}

std::string ago(std::string_view iso, double now) {
	const double t = iso_seconds(iso);
	if (t <= 0) return {};
	const double s = std::max(0.0, now - t);
	if (s < 60) return "just now";
	if (s < 3600) return std::format("{}m ago", static_cast<int>(s / 60));
	if (s < 86400) return std::format("{}h ago", static_cast<int>(s / 3600));
	return std::format("{}d ago", static_cast<int>(s / 86400));
}

std::string verdict(const Node& p) {
	std::string what = p.kind == Node::Kind::Pipeline && !p.name.empty() && p.name.front() != '#' ? p.name : std::format("pipeline #{}", p.id);
	std::string text = std::format("{} {} {}", glyph(p.status), what, word(p.status));
	if (p.status == Status::Failed) {
		const auto failed = failed_jobs(p);
		if (!failed.empty()) {
			text += " in " + failed.front()->name;
			if (failed.size() > 1) text += std::format(" (+{})", failed.size() - 1);
		}
	} else if (p.status == Status::Manual) {
		text = std::format("{} {} waiting for a manual job", glyph(p.status), what);
	}
	if (const std::string d = duration_text(p.duration); !d.empty()) text += " \xC2\xB7 " + d;
	return text;
}

std::string tree_text(const Node& root, size_t max_lines) {
	std::string out;
	size_t lines = 0;
	walk(root, [&](const Node& n, int depth) {
		if (++lines > max_lines) return;
		std::string line(static_cast<size_t>(depth) * 2, ' ');
		const char* kind = n.kind == Node::Kind::Pipeline ? "pipeline" : n.kind == Node::Kind::Stage ? "stage" : n.kind == Node::Kind::Bridge ? "trigger" : n.kind == Node::Kind::Step ? "step" : "job";
		line += std::format("{} {} {}", word(n.status), kind, n.kind == Node::Kind::Pipeline ? verdict(n).substr(verdict(n).find(' ') + 1) : n.name);
		if (n.kind == Node::Kind::Job && n.id) line += std::format(" (job {})", n.id);
		if (n.kind == Node::Kind::Bridge && n.down_id) line += std::format(" (downstream pipeline {} of project {})", n.down_id, n.down_project);
		if (n.allow_failure && n.status == Status::Failed) line += " [allowed to fail]";
		if (!n.failure_reason.empty()) line += " [" + n.failure_reason + "]";
		if (n.kind != Node::Kind::Pipeline) {
			if (const std::string d = duration_text(n.duration); !d.empty()) line += " " + d;
		} else {
			if (!n.ref.empty()) line += " ref " + n.ref;
			if (!n.url.empty()) line += " " + n.url;
		}
		out += line + "\n";
	});
	if (lines > max_lines) out += std::format("\xE2\x80\xA6 {} more lines\n", lines - max_lines);
	return out;
}

std::string mr_text(const MergeRequest& mr, bool threads, bool unresolved_only) {
	std::string out = std::format("{} {}{}: {}\n", mr.forge == Forge::GitHub ? "PR" : "MR", mr.forge == Forge::GitHub ? "#" : "!", mr.iid, mr.title);
	out += std::format("{} -> {} · {} · by {}\n", mr.source, mr.target, mr.state, mr.author);
	if (const std::string b = badges(mr); !b.empty()) out += b + "\n";
	if (!mr.url.empty()) out += mr.url + "\n";
	if (!threads) return out;
	if (!mr.description.empty()) out += "\nDescription:\n" + tail_lines(mr.description, 60, 6000) + "\n";
	int shown = 0;
	for (const Thread& t : mr.threads) {
		if (unresolved_only && (!t.resolvable || t.resolved)) continue;
		++shown;
		out += std::format("\n[{}] {}{}\n", t.resolved ? "resolved" : t.resolvable ? "unresolved" : "comment", t.path.empty() ? std::string("(general)") : t.path,
			t.line ? std::format(":{}", t.line) : std::string());
		for (const Note& n : t.notes) out += std::format("  {} ({}): {}\n", n.author, n.time.substr(0, 16), tail_lines(n.body, 30, 3000));
	}
	if (shown == 0) out += unresolved_only ? "\nNo unresolved thread.\n" : "\nNo thread.\n";
	return out;
}

// ---------------------------------------------------------------------------
//  For an agent
// ---------------------------------------------------------------------------

namespace {

void thread_md(std::string& out, const Thread& t) {
	out += std::format("- **{}{}**{}\n", t.path.empty() ? std::string("general") : "`" + t.path, t.path.empty() ? std::string() : (t.line ? std::format(":{}`", t.line) : std::string("`")),
		t.resolved ? " (resolved)" : "");
	for (const Note& n : t.notes) {
		std::string body = trim(n.body);
		if (body.size() > 1500) body = body.substr(0, 1500) + "\xE2\x80\xA6";
		std::string quoted;
		size_t start = 0;
		while (start <= body.size()) {
			size_t end = body.find('\n', start);
			if (end == std::string::npos) end = body.size();
			quoted += "  > " + body.substr(start, end - start) + "\n";
			start = end + 1;
		}
		out += std::format("  - @{}:\n{}", n.author, quoted);
	}
}

std::string mr_head(const MergeRequest& mr) {
	const bool gh = mr.forge == Forge::GitHub;
	std::string out = std::format("**{} {}{}** {}\n", gh ? "PR" : "MR", gh ? "#" : "!", mr.iid, mr.title);
	if (!mr.url.empty()) out += mr.url + "\n";
	out += std::format("Branch `{}` \xE2\x86\x92 `{}`", mr.source, mr.target);
	if (const std::string b = badges(mr); !b.empty()) out += " \xC2\xB7 " + b;
	return out + "\n";
}

} // namespace

std::string context_mr(const MergeRequest& mr, const Thread* only) {
	std::string out = mr_head(mr);
	if (only) {
		out += "\nThe review thread to address:\n";
		thread_md(out, *only);
		return out;
	}
	int n = 0;
	std::string threads;
	for (const Thread& t : mr.threads) {
		if (!t.resolvable || t.resolved) continue;
		++n;
		thread_md(threads, t);
	}
	out += n ? std::format("\nUnresolved review threads ({}):\n", n) + threads : std::string("\nNo unresolved review thread.\n");
	return out;
}

std::string context_job(const Node& job, const Node& pipeline, std::string_view repo, std::string_view log_tail, const std::vector<std::string>& errors) {
	std::string out = std::format("**Failing CI job `{}`**{} in pipeline #{}", job.name, job.stage.empty() ? std::string() : std::format(" (stage `{}`)", job.stage), pipeline.id);
	if (!pipeline.ref.empty()) out += std::format(" on `{}`", pipeline.ref);
	out += "\n";
	if (!job.url.empty()) out += job.url + "\n";
	if (!repo.empty()) out += std::format("Repository: `{}`\n", repo);
	if (!job.failure_reason.empty()) out += "Failure reason: " + job.failure_reason + "\n";
	if (!errors.empty()) {
		out += "\nErrors found in the log:\n";
		for (size_t i = 0; i < errors.size() && i < 30; ++i) out += "- `" + errors[i] + "`\n";
	}
	if (!log_tail.empty()) out += "\nEnd of the log:\n```\n" + std::string(log_tail) + (log_tail.ends_with('\n') ? "" : "\n") + "```\n";
	return out;
}

std::string context_conflicts(const MergeRequest& mr, std::string_view repo_dir) {
	std::string out = mr_head(mr);
	out += std::format("\nThe branch `{}` has merge conflicts with `{}`.", mr.source, mr.target);
	if (!repo_dir.empty()) out += std::format(" Worktree: `{}`.", repo_dir);
	out += "\n";
	return out;
}

} // namespace ed::ci
