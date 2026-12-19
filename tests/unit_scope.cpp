// Unit tests of the search scope (workspace/search_scope: rules, matching, persistence, the scan
// that skips excluded folders, the selection's targets) and of the Odin Assistant's pure side
// (assistant/assistant_model: the prompt, the tools allowed by rule, the dangerous commands,
// open_git's repository).
#include "assistant/assistant_model.hpp"
#include "workspace/file_index.hpp"
#include "workspace/search_scope.hpp"
#include "workspace/scope_reach.hpp"
#include "features/index_search.hpp"

#include "core/files.hpp"

#include <algorithm>
#include <cstdio>
#include <filesystem>
#include <set>
#include <string>
#include <vector>

namespace {

int g_failures = 0;
int g_checks = 0;

#define CHECK(condition)                                                                       \
	do {                                                                                       \
		++g_checks;                                                                            \
		if (!(condition)) {                                                                    \
			++g_failures;                                                                      \
			std::fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #condition); \
		}                                                                                      \
	} while (0)

namespace fs = std::filesystem;
using ed::scope::SearchScope;
using ed::scope::State;

void test_rules() {
	SearchScope s;
	CHECK(!s.active());
	CHECK(s.in_scope("a/b.txt") && s.walk("a") && s.state("a") == State::In);
	CHECK(s.chip_text().empty());

	// exclude a folder: it and what is inside it, not its siblings nor a folder named alike
	s.exclude({ "infra" });
	CHECK(s.active());
	CHECK(!s.in_scope("infra") && !s.in_scope("infra/main.tf") && s.in_scope("infra-docs/x.md") && s.in_scope("api/x.go"));
	CHECK(!s.walk("infra") && s.walk("api") && s.walk(""));
	CHECK(s.state("infra") == State::Out && s.state("") == State::Partial && s.state("api") == State::In);
	CHECK(s.chip_text() == "Scope: 1 folder excluded");
	// including it again drops the rule (nothing left: inactive)
	s.include({ "infra/" });
	CHECK(!s.active());

	// only: everything else out; the ancestors of an included folder are walked, not in scope
	s.only({ "svc/apuracao-api", "apuracao-worker", "svc/apuracao-api/src" });
	CHECK(s.only_mode());
	CHECK(s.rules().size() == 3); // "" out, the two outermost in
	CHECK(s.in_scope("apuracao-worker/main.go") && s.in_scope("svc/apuracao-api/src/a.go"));
	CHECK(!s.in_scope("README.md") && !s.in_scope("svc/billing/x.go") && !s.in_scope("svc/top.txt"));
	CHECK(s.walk("svc") && s.walk("") && !s.walk("svc/billing") && !s.walk("billing"));
	CHECK(s.state("svc") == State::Partial && s.state("svc/billing") == State::Out && s.state("apuracao-worker") == State::In);
	CHECK(s.chip_text() == "Scope: 2 folders");
	CHECK(s.count_in({ "svc", "apuracao-worker", "billing", "infra" }) == 2);
	// a folder excluded inside an included one
	s.exclude({ "svc/apuracao-api/testdata" });
	CHECK(!s.in_scope("svc/apuracao-api/testdata/big.json") && s.in_scope("svc/apuracao-api/main.go"));
	CHECK(s.state("svc/apuracao-api") == State::Partial);
	CHECK(s.chip_text() == "Scope: 2 folders (1 excluded inside)");
	// excluding the last included one: "only" with nothing in it is "nothing searched", still a rule
	SearchScope one;
	one.only({ "a" });
	one.include({ "b" });
	CHECK(one.in_scope("b/x") && one.in_scope("a/x") && !one.in_scope("c/x"));
	// "only everything" is no scope
	one.only({ "" });
	CHECK(!one.active());

	// toggle (Space on a selection): all in -> all out, else all in
	SearchScope t;
	t.toggle({ "a", "b" });
	CHECK(!t.in_scope("a/x") && !t.in_scope("b/x"));
	t.include({ "a" });
	t.toggle({ "a", "b" }); // b is out: both in
	CHECK(t.in_scope("a/x") && t.in_scope("b/x") && !t.active());

	// paths are normalized
	CHECK(ed::scope::normalize("./a//b/") == "a/b");
	CHECK(ed::scope::normalize("a\\b") == "a/b");
	CHECK(ed::scope::is_under("a/b", "a") && !ed::scope::is_under("ab", "a") && ed::scope::is_under("x", ""));
}

void test_matching() {
	using ed::scope::match_folders;
	const std::vector<std::string> folders = { "apuracao-api", "apuracao-api/src", "apuracao-api/src/apuracao", "billing", "Apuração-Front",
		"svc", "svc/apuracao-worker", "svc/billing-worker", "infra", "infra/apuracao" };
	CHECK(ed::scope::fold("Apuração") == "apuracao");
	CHECK(ed::scope::fold("ÉÇÃÕü") == "ecaou");
	// a word: every folder whose name holds it, accents / case ignored, only the outermost
	const auto apuracao = match_folders(folders, "apuracao");
	CHECK((apuracao == std::vector<std::string>{ "Apuração-Front", "apuracao-api", "infra/apuracao", "svc/apuracao-worker" }));
	// an exact path wins
	CHECK((match_folders(folders, "apuracao-api/src") == std::vector<std::string>{ "apuracao-api/src" }));
	// a glob on the name; with a '/', on the path
	CHECK((match_folders(folders, "*-worker") == std::vector<std::string>{ "svc/apuracao-worker", "svc/billing-worker" }));
	CHECK((match_folders(folders, "svc/*") == std::vector<std::string>{ "svc/apuracao-worker", "svc/billing-worker" }));
	CHECK(ed::scope::glob_match("APU*", "apuracao-api") && !ed::scope::glob_match("api?", "api"));
	// a path part
	CHECK((match_folders(folders, "infra/apur") == std::vector<std::string>{ "infra/apuracao" }));
	CHECK(match_folders(folders, "nothing-like-it").empty());
	CHECK(match_folders(folders, "").empty());
}

void test_persistence(const fs::path& tmp) {
	SearchScope s;
	s.only({ "a", "b/c" });
	s.exclude({ "a/vendor" });
	const fs::path file = ed::scope::file_for(tmp / "config", "/Users/me/dev");
	CHECK(file.parent_path().filename() == "scope" && file.extension() == ".json");
	CHECK(file != ed::scope::file_for(tmp / "config", "/Users/me/other"));
	CHECK(ed::scope::save(file, s));
	const SearchScope back = ed::scope::load(file);
	CHECK(back == s);
	CHECK(back.in_scope("b/c/x") && !back.in_scope("a/vendor/x"));
	// everything searched: the file goes
	CHECK(ed::scope::save(file, SearchScope{}));
	std::error_code error;
	CHECK(!fs::exists(file, error));
	CHECK(!ed::scope::load(file).active());
	// garbage: no scope
	ed::files::write(file, "{not json");
	CHECK(!ed::scope::load(file).active());
	CHECK(!SearchScope::from_json("{\"rules\": 3}").has_value());
}

// the scan with the scope's skip, as Workspace::reindex runs it
std::vector<ed::IndexEntry> scan(const fs::path& root, const SearchScope& scope, const std::string& prefix = "", int depth = 0,
	const fs::path& folder = {}) {
	std::vector<ed::IndexEntry> all;
	std::vector<ed::file_index::ScanRoot> roots = { { folder.empty() ? root : folder, prefix, 0, "", depth } };
	size_t walked = 0;
	ed::file_index::scan(roots, 100000, &ed::file_index::skipped_dir,
		[&](std::string_view shown) {
			++walked;
			return scope.active() && !scope.walk(shown);
		},
		[&](std::vector<ed::IndexEntry>&& batch) {
			all.insert(all.end(), batch.begin(), batch.end());
			return true;
		});
	return all;
}

std::set<std::string> paths_of(const std::vector<ed::IndexEntry>& entries) {
	std::set<std::string> out;
	for (const auto& e : entries) out.insert(e.path);
	return out;
}

void test_index_filtering(const fs::path& tmp) {
	// a ~/dev of small repositories
	const fs::path dev = tmp / "dev";
	for (const char* repo : { "apuracao-api", "apuracao-worker", "billing", "infra", "web" }) {
		for (const char* f : { "README.md", "src/main.go", "src/pkg/util.go" }) {
			const fs::path p = dev / repo / f;
			fs::create_directories(p.parent_path());
			ed::files::write(p, "x");
		}
	}
	ed::files::write(dev / "notes.txt", "x");
	const auto everything = scan(dev, SearchScope{});
	CHECK(everything.size() == 5 * 6 + 1); // each: its row, README.md, src, src/main.go, src/pkg, src/pkg/util.go

	SearchScope only;
	only.only({ "apuracao-api", "apuracao-worker" });
	const auto narrowed = scan(dev, only);
	const std::set<std::string> got = paths_of(narrowed);
	// the excluded repositories: their row, nothing of what is inside them (never read)
	CHECK(got.count("billing") && got.count("infra") && got.count("web"));
	CHECK(!got.count("billing/README.md") && !got.count("infra/src") && !got.count("web/src/main.go"));
	CHECK(got.count("apuracao-api/src/pkg/util.go") && got.count("apuracao-worker/README.md"));
	CHECK(got.count("notes.txt")); // a file of the walked root: listed, out of scope
	CHECK(narrowed.size() == 2 * 6 + 3 + 1);
	// what is searched: the entries in scope
	size_t files = 0;
	for (const auto& e : narrowed) files += !e.is_dir && only.in_scope(e.path);
	CHECK(files == 2 * 3);

	// a folder back in: its subtree alone, as Workspace::scan_subtrees reads it, gives the same
	// entries as a full scan would (depth, paths)
	SearchScope wider = only;
	wider.include({ "billing" });
	const auto sub = scan(dev, wider, "billing/", 1, dev / "billing");
	const auto full = scan(dev, wider);
	std::set<std::string> full_billing;
	for (const auto& e : full) {
		if (e.path.starts_with("billing/")) full_billing.insert(e.path + "@" + std::to_string(e.depth));
	}
	std::set<std::string> sub_billing;
	for (const auto& e : sub) sub_billing.insert(e.path + "@" + std::to_string(e.depth));
	CHECK(!sub_billing.empty() && sub_billing == full_billing);
}

void test_selection() {
	using ed::scope::selection_targets;
	// nested ones folded into the outer one, each once, sorted
	CHECK((selection_targets({ "b", "a/x", "a", "b/", "c/d" }) == std::vector<std::string>{ "a", "b", "c/d" }));
	CHECK(selection_targets({}).empty());
	// a selection with the root: the root alone
	CHECK((selection_targets({ "a", "" }) == std::vector<std::string>{ "" }));
}

void test_assistant() {
	namespace as = ed::assistant;
	CHECK(as::is_assistant_key("odin-assistant-1") && !as::is_assistant_key("s-1"));
	as::PromptContext c;
	c.workspace = "/Users/me/dev";
	c.top_folders = 92;
	c.scope = "Scope: 3 folders";
	c.engine = "Claude Code";
	c.repos = { "apuracao-api (main)", "billing (feature/x)" };
	const std::string p = as::system_prompt(c);
	for (const char* needle : { "Odin Assistant", "/Users/me/dev", "92 folders", "Scope: 3 folders", "Claude Code", "billing (feature/x)",
			 "search_scope_set", "open_git", "open_view", "run_editor_command", "editor_commands", "editor_state", "mcp__odin__",
			 "filtra no file explorer só as pastas da apuração", "\"only\": [\"apuracao\"]", "abre o git merge da branch feature/x",
			 "\"view\": \"merge\", \"branch\": \"feature/x\"", "settings:<section>" })
		CHECK(p.find(needle) != std::string::npos);
	// no folder
	CHECK(as::system_prompt({}).find("(no folder open") != std::string::npos && as::system_prompt({}).find("open_workspace") != std::string::npos);
	// its own server's prefix named (the plugin's look-alikes are another, maybe older, copy)
	CHECK(p.find("mcp__odin-assistant__") != std::string::npos && std::string(as::kServerName) == "odin-assistant");

	// tools allowed by rule: Odin's that read / show, under either server name
	CHECK(as::odin_tool("mcp__odin__open_git") == "open_git" && as::odin_tool("mcp__plugin_odin_odin__editor_state") == "editor_state");
	CHECK(as::odin_tool("Bash").empty() && as::odin_tool("mcp__github__search").empty());
	CHECK(as::auto_allowed("mcp__odin__search_scope_get") && as::auto_allowed("mcp__plugin_odin_odin__open_view"));
	CHECK(!as::auto_allowed("mcp__odin__search_scope_set") && !as::auto_allowed("mcp__odin__run_editor_command") && !as::auto_allowed("Bash"));
	CHECK(!as::auto_allowed("mcp__evil__editor_state"));
	CHECK(as::odin_tool("mcp__odin-assistant__open_git") == "open_git" && as::auto_allowed("mcp__odin-assistant__open_workspace"));
	CHECK(!as::auto_allowed("mcp__odin-assistant__search_scope_set"));
	// the team's reads run; its changes too, because they ask the user themselves (the drawer's card with the diff)
	CHECK(as::auto_allowed("mcp__odin-assistant__team_list") && as::auto_allowed("mcp__odin-assistant__workflow_get") && as::auto_allowed("mcp__odin-assistant__engines_list"));
	CHECK(as::auto_allowed("mcp__odin-assistant__workflow_set") && as::auto_allowed("mcp__odin-assistant__teammate_set"));
	CHECK(as::asks_itself("mcp__odin-assistant__workflow_set") && as::asks_itself("mcp__odin__teammate_create") && !as::asks_itself("mcp__odin-assistant__team_list"));
	CHECK(as::asks_itself("mcp__odin-assistant__engine_mcp_add") && as::asks_itself("mcp__odin-assistant__engine_mcp_remove") && !as::asks_itself("mcp__odin-assistant__engine_setup_get"));
	CHECK(as::auto_allowed("mcp__odin-assistant__engine_setup_get") && std::find(as::view_names().begin(), as::view_names().end(), "engines") != as::view_names().end());
	{
		const std::string p = as::system_prompt({});
		CHECK(p.find("workflow_set") != std::string::npos && p.find("replace_agent") != std::string::npos && p.find("substitui o Revi pelo agy") != std::string::npos);
		CHECK(p.find("teammate_create") != std::string::npos && p.find("engines_list") != std::string::npos);
	}

	// the drawer's self-check: Odin's tools as the session reported them
	{
		using State = as::ToolCheck::State;
		std::vector<std::string> all = as::expected_tools();
		all.push_back("save_clip");
		// nothing reported yet / its server still connecting: no verdict
		CHECK(as::check_tools({}, false).state == State::Pending);
		CHECK(as::check_tools({ { "odin-assistant", "pending", "", {}, -1 } }, true).state == State::Pending);
		// connected with every tool: ok (its own server preferred to the plugin's)
		as::ToolCheck ok = as::check_tools({ { "plugin:odin:odin", "connected", "", { "editor_state" }, -1 }, { "odin-assistant", "connected", "", all, -1 } }, true);
		CHECK(ok.state == State::Ok && ok.server == "odin-assistant" && ok.missing.empty() && ok.text.empty());
		// an ACP engine names it "odin"
		CHECK(as::check_tools({ { "odin", "connected", "", all, -1 } }, true).state == State::Ok);
		// the bug: only the plugin's older server (editor_state, open_file, browser_open, mark_for_review, save_clip...)
		as::ToolCheck old = as::check_tools({ { "plugin:odin:odin", "connected", "", { "editor_state", "open_file", "browser_open", "mark_for_review", "save_clip" }, -1 } }, true);
		CHECK(old.state == State::Missing && old.server == "plugin:odin:odin");
		CHECK(std::find(old.missing.begin(), old.missing.end(), "open_git") != old.missing.end() &&
			std::find(old.missing.begin(), old.missing.end(), "editor_state") == old.missing.end());
		CHECK(old.text.find("open_git") != std::string::npos && old.text.starts_with("Odin tools unavailable"));
		// no Odin server at all, or a failed one
		as::ToolCheck none = as::check_tools({ { "github", "connected", "", { "search" }, -1 } }, true);
		CHECK(none.state == State::Missing && none.missing.size() == as::expected_tools().size() && none.server.empty());
		as::ToolCheck failed = as::check_tools({ { "odin-assistant", "failed", "spawn ENOENT", {}, -1 } }, true);
		CHECK(failed.state == State::Missing && failed.text.find("failed") != std::string::npos && failed.text.find("ENOENT") != std::string::npos);
		// connected, its tools not said yet (mcp_status with a count only): wait for the init line
		CHECK(as::check_tools({ { "odin-assistant", "connected", "", {}, -1 } }, true).state == State::Pending);
		CHECK(as::check_tools({ { "odin-assistant", "connected", "", {}, 0 } }, true).state == State::Missing);
	}

	// open_workspace / open_git with no folder open: the known workspaces by name
	{
		const std::vector<std::string> known = { "/Users/me/dev/apuracao", "/Users/me/dev/billing", "/Users/me/dev/billing-legacy", "/Users/me/work/Odin" };
		CHECK(as::pick_workspace(known, "billing").index == 1); // the exact name over the one that holds it
		CHECK(as::pick_workspace(known, "odin").index == 3);     // case ignored
		CHECK(as::pick_workspace(known, "apura").index == 0);    // a part of it
		const as::WorkspacePick several = as::pick_workspace(known, "bill");
		CHECK(several.index < 0 && several.choices.size() == 2 && several.error.find("2 workspaces") != std::string::npos);
		CHECK(as::pick_workspace(known, "work").index == 3); // a part of its path
		const as::WorkspacePick none = as::pick_workspace(known, "kiwi");
		CHECK(none.index < 0 && none.choices.empty() && none.error.find("kiwi") != std::string::npos);
		CHECK(as::pick_workspace(known, "").choices.size() == 4);
		// the workspace a repository belongs to: the deepest known folder that holds it
		const std::vector<std::string> roots = { "/Users/me/dev", "/Users/me/dev/apuracao", "/Users/me/dev/apuracao-x" };
		CHECK(as::workspace_of(roots, "/Users/me/dev/apuracao/api") == 1);
		CHECK(as::workspace_of(roots, "/Users/me/dev/apuracao") == 1);
		CHECK(as::workspace_of(roots, "/Users/me/dev/billing") == 0);
		CHECK(as::workspace_of(roots, "/Users/me/other/billing") == -1);
	}

	CHECK(as::dangerous_command("app.quit", "Quit") && as::dangerous_command("explorer.delete", "Delete File...") &&
		as::dangerous_command("git.discard_selected", "Git: Discard Selection") && as::dangerous_command("x", "Sign Out"));
	CHECK(!as::dangerous_command("view.wrap", "Toggle Word Wrap") && !as::dangerous_command("ci.show", "Pipelines & MRs..."));

	// open_git's repository
	std::vector<as::RepoCandidate> repos = { { "/dev/apuracao-api", "main", false, false }, { "/dev/billing", "feature/x", false, false },
		{ "/dev/billing-worker", "feature/x", false, false }, { "/dev/web", "develop", true, false } };
	auto pick = as::pick_repo(repos, "", "");
	CHECK(pick.index == -1 && pick.error.empty()); // the current one
	pick = as::pick_repo(repos, "billing", "");
	CHECK(pick.index == 1); // the exact name over "billing-worker"
	pick = as::pick_repo(repos, "", "feature/x");
	CHECK(pick.index == -1 && pick.choices.size() == 2 && !pick.error.empty()); // two have it checked out
	repos[2].busy = true; // one is in the middle of a merge
	pick = as::pick_repo(repos, "", "feature/x");
	CHECK(pick.index == 2);
	pick = as::pick_repo(repos, "billing", "feature/x");
	CHECK(pick.index == 2 || pick.index == 1);
	pick = as::pick_repo(repos, "", "develop");
	CHECK(pick.index == 3); // checked out
	repos[3].branch = "main"; // not checked out, but its local branch exists
	pick = as::pick_repo(repos, "", "develop");
	CHECK(pick.index == 3);
	repos[3].has_branch = false; // (has_branch is about the branch asked)
	pick = as::pick_repo(repos, "", "release/9");
	CHECK(pick.index == -1 && pick.error.find("release/9") != std::string::npos);
	pick = as::pick_repo(repos, "nope", "");
	CHECK(pick.index == -1 && pick.error.find("nope") != std::string::npos);

	CHECK(as::scope_card("only", { "apuracao" }, 3) == "Search scope: only 3 folders matching 'apuracao'");
	CHECK(as::scope_card("exclude", { "infra", "web" }, 1) == "Search scope: excluded 1 folder matching 'infra', 'web'");
	CHECK(as::scope_card("reset", {}, 0) == "Search scope: every folder again");
	CHECK(std::find(as::view_names().begin(), as::view_names().end(), "pipelines") != as::view_names().end());
}


// ---- the search scope as the sessions' reach (workspace/scope_reach) ----

void test_top_in_scope() {
	using ed::scope::top_in_scope;
	SearchScope s;
	// no rules: the roots themselves
	CHECK(top_in_scope(s, { "" }) == std::vector<std::string>{ "" });
	CHECK((top_in_scope(s, { "web", "api" }) == std::vector<std::string>{ "api", "web" }));
	// "only" three repositories of one root (~/dev): those three
	s.only({ "repoA", "repoB", "repoC" });
	CHECK((top_in_scope(s, { "" }) == std::vector<std::string>{ "repoA", "repoB", "repoC" }));
	// an include nested in another included folder collapses to the outermost
	s.include({ "repoA/src" });
	CHECK((top_in_scope(s, { "" }) == std::vector<std::string>{ "repoA", "repoB", "repoC" }));
	// an include inside an excluded parent counts
	SearchScope e;
	e.exclude({ "svc" });
	e.include({ "svc/billing" });
	CHECK((top_in_scope(e, { "" }) == std::vector<std::string>{ "" })); // the root is in scope: it holds everything
	SearchScope o;
	o.only({ "svc/billing", "web" });
	CHECK((top_in_scope(o, { "" }) == std::vector<std::string>{ "svc/billing", "web" }));
	// several roots: a root in scope is a top folder, an excluded root's included folders are
	SearchScope m;
	m.exclude({ "infra" });
	m.include({ "infra/modules" });
	CHECK((top_in_scope(m, { "api", "infra", "web" }) == std::vector<std::string>{ "api", "infra/modules", "web" }));
	// nothing included at all
	SearchScope none;
	none.set_rules({ { "", false } });
	CHECK(top_in_scope(none, { "" }).empty());
}

void test_excluded_folders() {
	using ed::scope::excluded_folders;
	SearchScope s;
	CHECK(excluded_folders(s, { "a", "b" }).empty());
	s.only({ "repoA", "repoB" });
	CHECK((excluded_folders(s, { "repoA", "repoB", "repoC", "repoD", "repoE" }) == std::vector<std::string>{ "repoC", "repoD", "repoE" }));
	// the parent of an included folder is not "excluded" (it holds one in scope); nested excluded collapse
	SearchScope e;
	e.exclude({ "svc", "infra", "infra/old" });
	e.include({ "svc/billing" });
	CHECK((excluded_folders(e, { "svc", "infra", "web", "infra/old", "" }) == std::vector<std::string>{ "infra" }));
}

void test_session_reach() {
	using ed::scope::Reach;
	using ed::scope::session_reach;
	const std::vector<std::string> tops = { "/dev/repoA", "/dev/repoB", "/dev/repoC" };
	CHECK(!session_reach({}, "/dev", "", true));
	// the workspace's root chosen (out of scope): the first top folder, the others beside it
	CHECK((*session_reach(tops, "/dev", "", true) == Reach{ "/dev/repoA", { "/dev/repoB", "/dev/repoC" } }));
	// the current file's folder wins
	CHECK((*session_reach(tops, "/dev", "/dev/repoC/src/x", true) == Reach{ "/dev/repoC", { "/dev/repoA", "/dev/repoB" } }));
	// a folder chosen inside one: kept
	CHECK((*session_reach(tops, "/dev/repoB/svc", "/dev/repoC", true) == Reach{ "/dev/repoB/svc", { "/dev/repoA", "/dev/repoC" } }));
	// a resumed session: its folder stays; the tops inside it are not extra folders
	CHECK((*session_reach(tops, "/dev", "", false) == Reach{ "/dev", {} }));
	CHECK((*session_reach(tops, "/dev/repoA", "", false) == Reach{ "/dev/repoA", { "/dev/repoB", "/dev/repoC" } }));
	// a folder named alike is not inside
	CHECK((*session_reach({ "/dev/api" }, "/dev/api-v2", "", false) == Reach{ "/dev/api-v2", { "/dev/api" } }));
}

void test_enforcement() {
	using ed::Json;
	using ed::scope::out_of_scope;
	using ed::scope::scope_denial;
	using ed::scope::tool_paths;
	const ed::WorkspaceRoots one({ fs::path("/dev") });
	SearchScope s;
	// no scope: nothing denied
	CHECK(!scope_denial(s, one, "Read", Json::object({ { "file_path", "/dev/repoD/a.go" } }), "/dev/repoA"));
	s.only({ "repoA", "repoB" });
	auto deny = [&](const char* tool, Json input, const char* cwd = "/dev/repoA") { return scope_denial(s, one, tool, input, cwd); };
	// in scope
	CHECK(!deny("Read", Json::object({ { "file_path", "/dev/repoA/main.go" } })));
	CHECK(!deny("Edit", Json::object({ { "file_path", "main.go" } })));
	CHECK(!deny("Grep", Json::object({ { "pattern", "foo" } }))); // no path: the session's folder
	CHECK(!deny("Glob", Json::object({ { "pattern", "**/*.go" } })));
	CHECK(!deny("Read", Json::object({ { "file_path", "/etc/hosts" } }))); // outside the workspace: not the scope's business
	CHECK(!deny("Bash", Json::object({ { "command", "cat /dev/repoD/x" } }))); // Bash: never
	// out of scope
	const auto r = deny("Read", Json::object({ { "file_path", "/dev/repoD/src/a.go" } }));
	CHECK(r && *r == "outside the workspace's search scope (/dev/repoD); change it in the Explorer");
	CHECK(deny("Write", Json::object({ { "file_path", "../repoE/x.txt" } })));
	CHECK(deny("NotebookEdit", Json::object({ { "notebook_path", "/dev/repoD/n.ipynb" } })));
	CHECK(deny("LS", Json::object({ { "path", "/dev/repoD" } })));
	CHECK(deny("Grep", Json::object({ { "pattern", "x" }, { "path", "/dev/repoD/src" } })));
	CHECK(deny("Glob", Json::object({ { "pattern", "/dev/repoD/**/*.ts" } })));
	CHECK(deny("Delete", Json::object({ { "file_path", "/dev/repoD/a" } }))); // an ACP agent's tool, mapped
	CHECK(deny("Read", Json::object({ { "file_path", "/dev/repoA-old/a" } }))); // a sibling named alike is out
	// the parent of the included folders: read / listed, not searched as a whole
	CHECK(!deny("LS", Json::object({ { "path", "/dev" } })));
	const auto p = deny("Grep", Json::object({ { "pattern", "x" }, { "path", "/dev" } }));
	CHECK(p && p->starts_with("outside the workspace's search scope (/dev: it holds excluded folders"));
	CHECK(deny("Glob", Json::object({ { "pattern", "**/*.go" }, { "path", "/dev" } })));
	CHECK(deny("Read", Json::object({ { "file_path", "/dev/README.md" } }))); // a file of the root, out of scope
	// an excluded folder inside an included one
	s.exclude({ "repoA/testdata" });
	const auto t = deny("Read", Json::object({ { "file_path", "/dev/repoA/testdata/big/x.json" } }));
	CHECK(t && t->find("(/dev/repoA/testdata)") != std::string::npos);
	// several roots: index paths start with the root's name
	const ed::WorkspaceRoots two({ fs::path("/src/api"), fs::path("/src/web") });
	SearchScope m;
	m.exclude({ "web" });
	CHECK(out_of_scope(m, two, "/src/web/app.ts", false) == std::optional<std::string>("/src/web"));
	CHECK(!out_of_scope(m, two, "/src/api/main.go", false));
	// tool_paths: relative against cwd, '~', an absolute glob's folder
	const auto g = tool_paths("Glob", Json::object({ { "pattern", "/dev/x/*/y/**" }, { "path", "sub" } }), "/dev/repoA");
	CHECK(g.size() == 2 && g[0].path == "/dev/repoA/sub" && g[0].searching && g[1].path == "/dev/x");
	CHECK(tool_paths("Read", Json::object({ { "file_path", "./a/../b.txt" } }), "/w")[0].path == "/w/b.txt");
}

void test_workspace_map(const fs::path& tmp) {
	const fs::path dev = tmp / "map";
	std::error_code ec;
	fs::create_directories(dev / "api", ec);
	fs::create_directories(dev / "web", ec);
	fs::create_directories(dev / "lib", ec);
	fs::create_directories(dev / "tool", ec);
	fs::create_directories(dev / "bare", ec);
	ed::files::write(dev / "api" / "README.md", "[![build](x)](y)\n\n# Payments API\n\nHandles payments. And more.\n");
	ed::files::write(dev / "web" / "README.md", "# web\n\nThe customer-facing **web** app. Built with Vite.\n");
	ed::files::write(dev / "lib" / "package.json", R"({"name": "@acme/lib", "description": "Shared helpers"})");
	ed::files::write(dev / "tool" / "go.mod", "module github.com/acme/tool\n\ngo 1.22\n");
	CHECK(ed::scope::folder_about((dev / "api").generic_string()) == "Payments API");
	CHECK(ed::scope::folder_about((dev / "web").generic_string()) == "The customer-facing web app.");
	CHECK(ed::scope::folder_about((dev / "lib").generic_string()) == "@acme/lib (npm): Shared helpers");
	CHECK(ed::scope::folder_about((dev / "tool").generic_string()) == "github.com/acme/tool (Go)");
	CHECK(ed::scope::folder_about((dev / "bare").generic_string()).empty());
	CHECK(ed::scope::workspace_map({}, { "/x" }).empty());
	const std::string map = ed::scope::workspace_map({ { "/dev/api", "Payments API" }, { "/dev/bare", "" } }, { "/dev/old", "/dev/infra" });
	CHECK(map.starts_with("## Workspace\n"));
	CHECK(map.find("- /dev/api: Payments API\n") != std::string::npos && map.find("- /dev/bare\n") != std::string::npos);
	CHECK(map.find("Out of scope, do not search or read (in /dev): old, infra (2 folders)") != std::string::npos);
	CHECK(map.find("`search`") != std::string::npos && map.find("`find_files`") != std::string::npos);
	// at most `cap` folders
	std::vector<ed::scope::MapFolder> many;
	for (int i = 0; i < 45; ++i) many.push_back({ "/dev/r" + std::to_string(i), "" });
	const std::string capped = ed::scope::workspace_map(many, {});
	CHECK(capped.find("- +5 more") != std::string::npos && capped.find("/dev/r40") == std::string::npos);
	CHECK(capped.size() < 2000);
}

void test_index_search(const fs::path& tmp) {
	namespace is = ed::index_search;
	const fs::path root = tmp / "idx";
	std::error_code ec;
	fs::create_directories(root / "src", ec);
	ed::files::write(root / "src" / "a.go", "package a\n\nfunc Hello() {\n\treturn\n}\n\nfunc HelloWorld() {}\n");
	ed::files::write(root / "src" / "b.ts", "export const hello = 1;\n");
	ed::files::write(root / "bin.dat", std::string("hello\0\x01", 7));
	std::vector<is::File> files = { { "src/a.go", "src/a.go", root / "src" / "a.go" }, { "src/b.ts", "src/b.ts", root / "src" / "b.ts" },
		{ "bin.dat", "bin.dat", root / "bin.dat" } };
	is::Query q;
	q.text = "hello";
	std::string out = is::grep(files, q);
	CHECK(out.starts_with("3 matches in 2 files\n"));
	CHECK(out.find("src/a.go:3: func Hello() {\n") != std::string::npos);
	CHECK(out.find("src/a.go-4- return\n") != std::string::npos); // context, indentation dropped
	CHECK(out.find("src/b.ts:1: export const hello = 1;") != std::string::npos);
	CHECK(out.find("bin.dat") == std::string::npos); // binary skipped
	// case, regex, glob, path, the cap
	q.match_case = true;
	CHECK(is::grep(files, q).starts_with("1 match in 1 file"));
	q.match_case = false;
	q.regex = true;
	q.text = "func \\w+World";
	CHECK(is::grep(files, q).starts_with("1 match in 1 file\nsrc/a.go-6-"));
	q.regex = false;
	q.text = "hello";
	q.glob = "*.ts";
	CHECK(is::grep(files, q).starts_with("1 match in 1 file"));
	q.glob.clear();
	q.under = "nothing";
	CHECK(is::grep(files, q).starts_with("No match for hello"));
	q.under.clear();
	q.max_results = 1;
	q.context = 0;
	out = is::grep(files, q);
	CHECK(out.starts_with("3 matches in 2 files, 1 shown. 2 more matches, narrow the query"));
	q.text = "(";
	q.regex = true;
	CHECK(is::grep(files, q).starts_with("Bad regular expression"));
	// file names, fuzzy: the file name worth more
	auto score = [](std::string_view query, std::string_view candidate) -> int {
		size_t at = 0;
		for (char c : query) {
			at = candidate.find(c, at);
			if (at == std::string_view::npos) return -1;
			++at;
		}
		return 100 - static_cast<int>(candidate.size());
	};
	const std::string found = is::find_files(files, "bts", 10, score);
	CHECK(found.starts_with("1 file matches\nsrc/b.ts\n"));
	CHECK(is::find_files(files, "zzz", 10, score).starts_with("No file"));
}

} // namespace

int main() {
	const fs::path tmp = fs::temp_directory_path() / ("odin_scope_test_" + std::to_string(std::rand()));
	std::error_code error;
	fs::remove_all(tmp, error);
	fs::create_directories(tmp, error);
	test_rules();
	test_matching();
	test_persistence(tmp);
	test_index_filtering(tmp);
	test_selection();
	test_assistant();
	test_top_in_scope();
	test_excluded_folders();
	test_session_reach();
	test_enforcement();
	test_workspace_map(tmp);
	test_index_search(tmp);
	fs::remove_all(tmp, error);
	std::printf("%d checks, %d failures\n", g_checks, g_failures);
	return g_failures == 0 ? 0 : 1;
}
