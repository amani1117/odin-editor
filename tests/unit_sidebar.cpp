// workspace/sidebar_layout (Settings › Sidebar: which panels show, their order) and the event
// log of LIVE AGENTS (panels/panel_model: every engine, its badge, sessions that are over).
#include "core/config.hpp"
#include "core/toml_edit.hpp"
#include "panels/panel_model.hpp"
#include "workspace/sidebar_layout.hpp"

#include <cstdio>
#include <filesystem>
#include <fstream>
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

using Ids = std::vector<std::string>;

void test_defaults() {
	using namespace ed::sidebar;
	const Ids d = default_order({ "panel.ci", "panel.jira" });
	// the built-in ones in the order they always had, the external ones before OUTLINE
	CHECK((d == Ids{ "team", "files", "workspaces", "ai", "live", "panel.ci", "panel.jira", "outline" }));
	CHECK(!builtin("places")); // SESSION PLACES lives in FILE EXPLORER
	CHECK(default_order({}).size() == builtin_panels().size());
	CHECK(builtin("live") && builtin("live")->title == "Live Bots");
	CHECK(!builtin("claude") && !builtin("panel.ci"));
	CHECK(external_id("ci") == "panel.ci");
	Layout none;
	CHECK(none.is_default());
	CHECK(none.arrange(d) == d); // nothing written: the default order
	for (const std::string& id : d) CHECK(!none.is_hidden(id));
}

void test_parse() {
	using namespace ed::sidebar;
	// blanks, spaces and repeats dropped; the older id of LIVE AGENTS renamed
	const Layout l = normalized({ " files", "", "panel.claude", "files", "team" }, { "outline", "outline", "claude", " " });
	CHECK((l.order == Ids{ "files", "live", "team" }));
	CHECK((l.hidden == Ids{ "outline", "live" }));
	CHECK(l.is_hidden("live") && l.is_hidden("outline") && !l.is_hidden("files"));
	CHECK(!l.is_default());
	CHECK(normalized({}, {}).is_default());
	// PLACES, a panel of older versions (now SESSION PLACES in FILE EXPLORER): dropped from both lists
	const Layout old = normalized({ "team", "places", "files" }, { "places" });
	CHECK((old.order == Ids{ "team", "files" }));
	CHECK(old.hidden.empty());
}

void test_order() {
	using namespace ed::sidebar;
	const Ids present = default_order({ "panel.ci" });
	// the ones named first as named; the others after the panel before them by default
	Layout l;
	l.order = { "outline", "files" };
	CHECK((l.arrange(present) == Ids{ "team", "outline", "files", "workspaces", "ai", "live", "panel.ci" }));
	// each unnamed one right after the panel before it by default, wherever that one went
	l.order = { "ai", "team" };
	CHECK((l.arrange(present) == Ids{ "ai", "live", "panel.ci", "outline", "team", "files", "workspaces" }));
	// the usual case: a full order saved, then a new external panel: after its neighbour (LIVE AGENTS)
	l.order = { "outline", "files", "live", "ai", "team" };
	CHECK((l.arrange(present) == Ids{ "outline", "files", "workspaces", "live", "panel.ci", "ai", "team" }));
	// a panel not there now (LIVE AGENTS off, a panel removed) is skipped but kept in the order
	l.order = { "panel.gone", "files", "team" };
	const Ids few = { "team", "files", "outline" };
	CHECK((l.arrange(few) == Ids{ "files", "outline", "team" }));
	// moving: the order written in full, unknown ids kept at the end
	CHECK(l.move(few, "outline", 0));
	CHECK((l.arrange(few) == Ids{ "outline", "files", "team" }));
	CHECK((l.order == Ids{ "outline", "files", "team", "panel.gone" }));
	CHECK(!l.move(few, "outline", 0));   // already there
	CHECK(!l.move(few, "missing", 1));   // not a panel there
	CHECK(l.move(few, "outline", 99));   // clamped to the end
	CHECK((l.arrange(few) == Ids{ "files", "team", "outline" }));
	// a move from the default order writes it out; to the same place changes nothing
	Layout d;
	CHECK(!d.move(present, "team", 0));
	CHECK(d.order.empty());
	CHECK(d.move(present, "team", 2));
	CHECK((d.arrange(present) == Ids{ "files", "workspaces", "team", "ai", "live", "panel.ci", "outline" }));
}

void test_hidden() {
	using namespace ed::sidebar;
	Layout l;
	CHECK(l.set_hidden("outline", true));
	CHECK(!l.set_hidden("outline", true)); // no change
	CHECK(l.is_hidden("outline"));
	CHECK(l.set_hidden("panel.unknown", true)); // unknown ids are kept too
	CHECK(l.set_hidden("outline", false));
	CHECK((l.hidden == Ids{ "panel.unknown" }));
	CHECK(!l.set_hidden("", true));
	// hidden panels keep their place in the order
	l.order = { "files", "team" };
	l.set_hidden("files", true);
	CHECK(l.arrange({ "team", "files" }).front() == "files");
}

void test_config_round_trip(const std::filesystem::path& dir) {
	// what Settings writes ([sidebar] order / hidden through toml_edit) is what the editor reads
	std::string text = "# mine\n[editor]\ntab_size = 2\n";
	text = ed::toml_edit::set(text, "sidebar", "order", ed::toml_edit::string_array({ "files", "team", "panel.x" }));
	text = ed::toml_edit::set(text, "sidebar", "hidden", ed::toml_edit::string_array({ "outline" }));
	CHECK(text.find("# mine") != std::string::npos);
	const std::filesystem::path file = dir / "editor.toml";
	{
		std::ofstream out(file, std::ios::binary);
		out << text;
	}
	ed::Config c;
	c.load_file(file);
	CHECK((c.sidebar_order == Ids{ "files", "team", "panel.x" }));
	CHECK((c.sidebar_hidden == Ids{ "outline" }));
	CHECK(c.tab_size == 2);
	// reset: both lists empty again
	text = ed::toml_edit::set(text, "sidebar", "order", ed::toml_edit::string_array({}));
	text = ed::toml_edit::set(text, "sidebar", "hidden", ed::toml_edit::string_array({}));
	{
		std::ofstream out(file, std::ios::binary);
		out << text;
	}
	ed::Config fresh;
	fresh.load_file(file);
	CHECK(fresh.sidebar_order.empty() && fresh.sidebar_hidden.empty());
	CHECK(ed::sidebar::normalized(fresh.sidebar_order, fresh.sidebar_hidden).is_default());
}

void test_live_agents() {
	using namespace ed::panels;
	CHECK(parse_utc("1970-01-01T00:00:00Z") == 0);
	CHECK(parse_utc("2026-12-10T08:30:00Z") == 1796891400LL);
	CHECK(parse_utc("t1") == -1 && parse_utc("2026-13-10T08:30:00Z") == -1);
	// the plugin's hooks (no engine: Claude Code) and the editor's own sessions on other engines
	const char* log = "{\"session\":\"a\",\"cwd\":\"/w/a\",\"event\":\"Stop\",\"time\":\"2026-12-10T08:00:00Z\",\"message\":\"\"}\n"
					  "{\"session\":\"b\",\"cwd\":\"/w/b\",\"event\":\"Notification\",\"time\":\"2026-12-10T09:00:00Z\",\"message\":\"needs you\",\"engine\":\"codex\",\"source\":\"editor\"}\n"
					  "{\"session\":\"c\",\"cwd\":\"/w/c\",\"event\":\"Stop\",\"time\":\"2026-12-01T09:00:00Z\",\"message\":\"\",\"engine\":\"kiro\"}\n"
					  "{\"session\":\"d\",\"cwd\":\"/w/d\",\"event\":\"Stop\",\"time\":\"t9\",\"message\":\"\"}\n";
	const PanelState all = claude_events_panel(log);
	CHECK(all.items.size() == 4 && all.title == "Live Bots");
	CHECK(all.items[0].id == "b" && all.items[0].badge == "codex" && all.items[0].state == ItemState::Attention);
	for (const Item& i : all.items) {
		if (i.id == "a" || i.id == "d") CHECK(i.badge == "claude");
		if (i.id == "c") CHECK(i.badge == "kiro");
	}
	// twelve hours: the session of a week ago is over; a time that cannot be read is kept
	const long long now = parse_utc("2026-12-10T10:00:00Z");
	const PanelState live = claude_events_panel(log, 50, now, 12 * 3600);
	CHECK(live.items.size() == 3);
	for (const Item& i : live.items) CHECK(i.id != "c");
	// a waiting session without a message: engine-neutral words
	const PanelState w = claude_events_panel("{\"session\":\"x\",\"cwd\":\"/w/x\",\"event\":\"Notification\",\"time\":\"\",\"message\":\"\"}\n");
	CHECK(w.items.size() == 1 && w.items[0].message == "Waiting for you");
}

} // namespace

int main() {
	const std::filesystem::path dir = std::filesystem::temp_directory_path() / "odin-unit-sidebar";
	std::error_code error;
	std::filesystem::remove_all(dir, error);
	std::filesystem::create_directories(dir, error);
	test_defaults();
	test_parse();
	test_order();
	test_hidden();
	test_config_round_trip(dir);
	test_live_agents();
	std::filesystem::remove_all(dir, error);
	std::printf("%d checks, %d failures\n", g_checks, g_failures);
	return g_failures == 0 ? 0 : 1;
}
