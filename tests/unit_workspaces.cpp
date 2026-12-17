// WORKSPACES (src/workspace/workspace_list): the workspaces of a window. Default names
// "Workspace N" (the smallest N free), renames, adding / removing workspaces and folders, which
// workspace a session belongs to (its own, its folder's, the active one for older records), the
// session tabs of each, the row's lines, workspaces.json read back, and the name a .ced-workspace
// file keeps.
#include "workspace/workspace_list.hpp"
#include "workspace/workspace_roots.hpp"

#include <cstdio>
#include <string>
#include <vector>

namespace {

int g_failures = 0;
int g_checks = 0;

#define CHECK(condition)                                                    \
	do {                                                                    \
		++g_checks;                                                         \
		if (!(condition)) {                                                 \
			++g_failures;                                                   \
			std::printf("FAILED %s:%d: %s\n", __FILE__, __LINE__, #condition); \
		}                                                                   \
	} while (0)

using namespace ed;
using Strings = std::vector<std::string>;

void test_names() {
	CHECK(wslist::default_name({}) == "Workspace 1");
	CHECK(wslist::default_name({ "Workspace 1", "Workspace 2" }) == "Workspace 3");
	CHECK(wslist::default_name({ "Workspace 1", "Workspace 3" }) == "Workspace 2");
	CHECK(wslist::default_name({ "Workspace 2", "Payments" }) == "Workspace 1");
	CHECK(wslist::default_number("Workspace 12") == 12);
	CHECK(wslist::default_number("Workspace 0") == 0 && wslist::default_number("Workspace 01") == 0);
	CHECK(wslist::default_number("Workspace x") == 0 && wslist::default_number("Payments") == 0 && wslist::default_number("Workspace ") == 0);
	CHECK(wslist::clean_name("  Payments\tAPI \n") == "Payments API");
	CHECK(wslist::clean_name("   ").empty());
	CHECK(wslist::clean_name(std::string(100, 'x')).size() == 60);
	// cut on a character, never inside one
	std::string accents;
	for (int i = 0; i < 40; ++i) accents += "\xC3\xA9"; // é
	const std::string cut = wslist::clean_name(accents);
	CHECK(cut.size() == 60 && (static_cast<unsigned char>(cut.back()) & 0xC0) == 0x80);
}

void test_list_ops() {
	wslist::List list;
	const std::string a = wslist::add(list, { "/src/api/" }, 1000);
	const std::string b = wslist::add(list, { "/src/web", "/src/web", "/docs" }, 1000);
	const std::string c = wslist::add(list, {}, 1000);
	CHECK(a != b && b != c && a != c && a.starts_with("w"));
	CHECK(list.find(a)->name == "Workspace 1" && list.find(b)->name == "Workspace 2" && list.find(c)->name == "Workspace 3");
	CHECK(list.find(a)->roots == Strings{ "/src/api" });               // trailing '/' out
	CHECK((list.find(b)->roots == Strings{ "/src/web", "/docs" }));    // twice: once
	CHECK(list.active.empty());                                        // add never switches
	list.active = b;

	// the smallest free N: Workspace 1 closed, the next one made is "Workspace 1" again
	CHECK(wslist::remove(list, a));
	CHECK(list.active == b);
	const std::string d = wslist::add(list, { "/x" }, 2000);
	CHECK(list.find(d)->name == "Workspace 1");

	// rename; "" gives a default name back (its own when still free)
	CHECK(wslist::rename(list, b, "  Payments  "));
	CHECK(list.find(b)->name == "Payments" && list.find(b)->custom);
	CHECK(wslist::rename(list, b, ""));
	CHECK(!list.find(b)->custom && list.find(b)->name == "Workspace 2");
	CHECK(wslist::rename(list, c, "Workspace 1")); // the user may type a default-looking name
	CHECK(wslist::rename(list, c, ""));
	CHECK(list.find(c)->name == "Workspace 3"); // "Workspace 1" is another's: the smallest free one
	CHECK(!wslist::rename(list, "nope", "x"));

	// folders
	CHECK(wslist::add_root(list, d, "/y"));
	CHECK(!wslist::add_root(list, d, "/y/"));
	CHECK((list.find(d)->roots == Strings{ "/x", "/y" }));
	CHECK(wslist::remove_root(list, d, 0));
	CHECK(!wslist::remove_root(list, d, 0)); // its last folder stays
	CHECK(list.find(d)->roots == Strings{ "/y" });

	// the active one closed: the next (else the previous) becomes active; none left: ""
	list.active = d; // the last one
	CHECK(wslist::remove(list, d));
	CHECK(!list.active.empty() && list.find(list.active));
	while (!list.items.empty()) wslist::remove(list, list.items.front().id);
	CHECK(list.active.empty());
	CHECK(!wslist::remove(list, "nope"));
}

void test_paths() {
	CHECK(wslist::path_in("/src/api", "/src/api"));
	CHECK(wslist::path_in("/src/api", "/src/api/lib/x"));
	CHECK(wslist::path_in("/src/api/", "/src/api/lib"));
	CHECK(!wslist::path_in("/src/api", "/src/apis"));
	CHECK(!wslist::path_in("/src/api", "/src"));
	CHECK(wslist::path_in("/", "/anything"));
	CHECK(wslist::path_in("C:\\work", "C:/work/x"));
	CHECK(wslist::same_roots({ "/a/", "/b" }, { "/a", "/b" }));
	CHECK(!wslist::same_roots({ "/a", "/b" }, { "/b", "/a" }));
}

void test_assignment() {
	wslist::List list;
	const std::string api = wslist::add(list, { "/src/api" }, 1);
	const std::string mono = wslist::add(list, { "/src/mono" }, 1);
	const std::string lib = wslist::add(list, { "/src/mono/packages/lib" }, 1);
	const std::string empty = wslist::add(list, {}, 1);
	list.active = api;

	// the deepest folder holding it
	CHECK(wslist::owner_of(list, "/src/mono/packages/lib/src", "") == lib);
	CHECK(wslist::owner_of(list, "/src/mono/apps/web", "") == mono);
	CHECK(wslist::owner_of(list, "/elsewhere", "").empty());
	// a project of a monorepo: the repository one of its folders is in
	const wslist::ReposOf repos = [](const wslist::Entry& e) {
		return e.roots == Strings{ "/src/api" } ? Strings{ "/src" } : Strings{};
	};
	CHECK(wslist::owner_of(list, "/src/tools", "/src", repos) == api);
	CHECK(wslist::owner_of(list, "/src/tools", "/other", repos).empty());
	// a tie: the active one
	const std::string api2 = wslist::add(list, { "/src/api" }, 1);
	CHECK(wslist::owner_of(list, "/src/api/x", "") == api);
	list.active = api2;
	CHECK(wslist::owner_of(list, "/src/api/x", "") == api2);
	CHECK(wslist::with_roots(list, { "/src/api" }) == api2);
	list.active = api;
	CHECK(wslist::with_roots(list, { "/src/api/" }) == api);
	CHECK(wslist::with_roots(list, { "/nope" }).empty());

	// a record that names its workspace: that one, while it exists
	auto as = wslist::assign(list, mono, "/src/api/x", "");
	CHECK(as.id == mono && as.why == wslist::Why::Named);
	// an older record (no workspace): its folder's
	as = wslist::assign(list, "", "/src/mono/packages/lib", "");
	CHECK(as.id == lib && as.why == wslist::Why::Folder);
	// its workspace was closed: its folder's again
	as = wslist::assign(list, "w-gone", "/src/mono/x", "");
	CHECK(as.id == mono && as.why == wslist::Why::Folder);
	// from nowhere the workspaces know: the active one
	as = wslist::assign(list, "", "/far/away", "/far");
	CHECK(as.id == api && as.why == wslist::Why::Active);
	list.active = empty;
	CHECK(wslist::assign(list, "", "/far/away", "").id == empty);
}

void test_sessions() {
	wslist::List list;
	const std::string a = wslist::add(list, { "/a" }, 1);
	const std::string b = wslist::add(list, { "/b" }, 1);
	wslist::add_session(list, a, "k1");
	wslist::add_session(list, a, "k2");
	wslist::add_session(list, a, "k1"); // again: last, once
	CHECK((list.find(a)->sessions == Strings{ "k2", "k1" }));
	list.find(a)->front = "k2";
	// a session belongs to one workspace: moved
	wslist::add_session(list, b, "k2");
	CHECK(list.find(a)->sessions == Strings{ "k1" } && list.find(a)->front.empty());
	CHECK(list.find(b)->sessions == Strings{ "k2" });
	wslist::remove_session(list, "k1");
	CHECK(list.find(a)->sessions.empty());
	wslist::add_session(list, "nope", "k3"); // no such workspace: nothing
	CHECK(list.find(b)->sessions == Strings{ "k2" });
}

void test_lines() {
	wslist::Entry e;
	CHECK(wslist::folders_line(e) == "No folder");
	e.roots = { "/src/api/" };
	CHECK(wslist::folders_line(e) == "api");
	e.roots = { "/src/api", "/src/web" };
	CHECK(wslist::folders_line(e) == "api + 1 folder");
	e.roots = { "/src/api", "/src/web", "/docs" };
	CHECK(wslist::folders_line(e) == "api + 2 folders");
	wslist::Activity a;
	CHECK(wslist::sessions_line(a).empty());
	a.sessions = 1;
	CHECK(wslist::sessions_line(a) == "1 session");
	a.sessions = 3;
	a.working = 2;
	CHECK(wslist::sessions_line(a) == "3 sessions \xC2\xB7 working");
	a.waiting = 1;
	CHECK(wslist::sessions_line(a) == "3 sessions \xC2\xB7 needs you");
}

void test_persistence() {
	wslist::List list;
	const std::string a = wslist::add(list, { "/src/api", "/src/web" }, 1765960000123);
	const std::string b = wslist::add(list, { "ssh://box/srv/app" }, 1765960000123);
	wslist::rename(list, b, "Prod box");
	list.find(a)->file = "/src/all.ced-workspace";
	wslist::add_session(list, a, "1765960000-1");
	wslist::add_session(list, a, "h-abc");
	list.find(a)->front = "h-abc";
	list.active = b;
	const auto back = wslist::parse(wslist::to_json(list).dump());
	CHECK(back && *back == list);

	CHECK(!wslist::parse("not json"));
	CHECK(!wslist::parse("{\"active\":\"x\"}"));
	CHECK(!wslist::parse("{\"workspaces\":{}}"));
	// an entry without an id is dropped; a duplicate id too; the active one gone: the first
	const auto partial = wslist::parse(R"({"active":"gone","workspaces":[{"name":"x"},{"id":"w1","roots":["/a/"]},{"id":"w1"},
		{"id":"w2","name":"","custom":true,"sessions":["k","k",3],"front":"other"}]})");
	CHECK(partial && partial->items.size() == 2 && partial->active == "w1");
	CHECK(partial && partial->items[0].roots == Strings{ "/a" } && partial->items[0].name == "Workspace 1");
	CHECK(partial && partial->items[1].name == "Workspace 2" && !partial->items[1].custom);
	CHECK(partial && partial->items[1].sessions == Strings{ "k" } && partial->items[1].front.empty());
	const auto none = wslist::parse(R"({"workspaces":[]})");
	CHECK(none && none->items.empty() && none->active.empty());
}

void test_workspace_file_name() {
	const auto f = WorkspaceFile::parse(R"({"name":"Payments","folders":[{"path":"api"},{"path":"/abs/web","name":"front"}]})", "/w");
	CHECK(f && f->name == "Payments" && f->folders.size() == 2 && f->names[1] == "front");
	const auto again = WorkspaceFile::parse(f->to_text("/w"), "/w");
	CHECK(again && again->name == "Payments" && again->folders == f->folders);
	// none: none written (files stay as they were)
	WorkspaceFile plain = *f;
	plain.name.clear();
	CHECK(plain.to_text("/w").find("\"name\":\"Payments\"") == std::string::npos);
	const auto old = WorkspaceFile::parse(R"({"folders":[{"path":"api"}]})", "/w");
	CHECK(old && old->name.empty());
}

} // namespace

int main() {
	test_names();
	test_list_ops();
	test_paths();
	test_assignment();
	test_sessions();
	test_lines();
	test_persistence();
	test_workspace_file_name();
	std::printf("%d checks, %d failures\n", g_checks, g_failures);
	return g_failures == 0 ? 0 : 1;
}
