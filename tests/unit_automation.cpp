// Approval rules, the "Waiting for you" inbox and routines: the logic (no window, no process).
#include "session/approval_rules.hpp"
#include "core/files.hpp"
#include "core/json.hpp"
#include "inbox/inbox_model.hpp"
#include "routines/routine_model.hpp"

#include <ctime>

#include <cstdio>
#include <filesystem>
#include <string>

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

namespace fs = std::filesystem;
using namespace ed;
using namespace ed::session;

fs::path temp_dir(const char* name) {
	const fs::path dir = fs::temp_directory_path() / (std::string("ce-auto-") + name);
	std::error_code ec;
	fs::remove_all(dir, ec);
	fs::create_directories(dir, ec);
	return dir;
}

std::tm local_tm(std::time_t t) {
	std::tm out{};
#ifdef _WIN32
	localtime_s(&out, &t);
#else
	localtime_r(&t, &out);
#endif
	return out;
}

Json bash(const char* command) { return Json::object({ { "command", command } }); }

void test_rules() {
	std::string tool, spec;
	CHECK(parse_rule("Bash(go test:*)", tool, spec) && tool == "Bash" && spec == "go test:*");
	CHECK(parse_rule("Edit", tool, spec) && tool == "Edit" && spec.empty());
	CHECK(!parse_rule("not a rule)", tool, spec));
	CHECK(!parse_rule("", tool, spec));

	CHECK(spec_matches("Bash", "go test:*", bash("go test ./..."), {}));
	CHECK(spec_matches("Bash", "go test:*", bash("go test"), {}));
	CHECK(!spec_matches("Bash", "go test:*", bash("go testx"), {}));
	CHECK(spec_matches("Bash", "go test:*", bash("cd svc && go test ./... -run X"), {}));
	CHECK(!spec_matches("Bash", "go test:*", bash("go test ./... && rm -rf build"), {}));
	CHECK(spec_matches("Bash", "npm run build", bash("npm run build"), {}));
	CHECK(!spec_matches("Bash", "npm run build", bash("npm run build -- --watch"), {}));
	CHECK(spec_matches("Bash", "mvn * verify", bash("mvn -q verify"), {}));
	CHECK(spec_matches("WebFetch", "domain:example.com", Json::object({ { "url", "https://docs.example.com/x" } }), {}));
	CHECK(!spec_matches("WebFetch", "domain:example.com", Json::object({ { "url", "https://example.org/" } }), {}));
	// an absolute path of the platform: "/w/proj" has no drive on Windows, so it is not absolute there
#ifdef _WIN32
	const std::string w = "C:/w/proj";
#else
	const std::string w = "/w/proj";
#endif
	const fs::path root = w;
	CHECK(spec_matches("Edit", "src/**", Json::object({ { "file_path", w + "/src/a/b.go" } }), root));
	CHECK(!spec_matches("Edit", "src/**", Json::object({ { "file_path", w + "/docs/a.md" } }), root));
	CHECK(spec_matches("Edit", "src/*.go", Json::object({ { "file_path", w + "/src/main.go" } }), root));
	CHECK(!spec_matches("Edit", "src/*.go", Json::object({ { "file_path", w + "/src/x/main.go" } }), root));

	const auto parts = command_parts("cd a && go test './x;y' | tee out; echo \"a && b\"");
	CHECK(parts.size() == 4);
	CHECK(parts.size() > 1 && parts[1] == "go test './x;y'");

	// the user's workflow: never allowed by a rule
	CHECK(dangerous_command("git reset --hard HEAD~1"));
	CHECK(dangerous_command("git push --force origin main"));
	CHECK(dangerous_command("git push -f"));
	CHECK(dangerous_command("git push --force-with-lease"));
	CHECK(dangerous_command("git push origin --delete feature/x"));
	CHECK(dangerous_command("git clean -fdx"));
	CHECK(dangerous_command("git branch -D old"));
	CHECK(dangerous_command("git checkout -- ."));
	CHECK(dangerous_command("rm -rf /"));
	CHECK(dangerous_command("sudo make install"));
	CHECK(!dangerous_command("git push"));
	CHECK(!dangerous_command("git push -u origin feature/x"));
	CHECK(!dangerous_command("git status"));
	CHECK(!dangerous_command("rm -rf build"));

	std::vector<ApprovalRule> rules;
	ApprovalRule allow_git;
	allow_git.tool = "Bash";
	allow_git.spec = "git:*";
	rules.push_back(allow_git);
	ApprovalAsk ask;
	ask.tool = "Bash";
	ask.cwd = "/w/proj";
	ask.input = bash("git status");
	CHECK(decide(rules, ask) == ApprovalRule::Decision::Allow);
	ask.input = bash("git push --force");
	CHECK(!decide(rules, ask).has_value()); // a rule never allows it: the user is asked
	ApprovalRule deny;
	deny.tool = "Bash";
	deny.spec = "git commit:*";
	deny.decision = ApprovalRule::Decision::Deny;
	rules.push_back(deny);
	ask.input = bash("git commit -m x");
	CHECK(decide(rules, ask) == ApprovalRule::Decision::Deny); // a deny wins
	// project and teammate conditions
	ApprovalRule scoped;
	scoped.tool = "Edit";
	scoped.project = "/w/proj";
	scoped.teammate = "fixo";
	ApprovalAsk edit;
	edit.tool = "Edit";
	edit.cwd = "/w/proj/svc";
	edit.teammate = "Fixo";
	edit.input = Json::object({ { "file_path", "/w/proj/svc/a.go" } });
	CHECK(rule_matches(scoped, edit));
	edit.teammate = "revi";
	CHECK(!rule_matches(scoped, edit));
	edit.teammate = "fixo";
	edit.cwd = "/w/other";
	CHECK(!rule_matches(scoped, edit));
	ApprovalAsk question;
	question.tool = "AskUserQuestion";
	ApprovalRule any;
	any.tool = "AskUserQuestion";
	CHECK(!decide({ any }, question).has_value());

	// global / session bypass: allows normal tools, keeps Deny rules, questions and dangerous Bash asking
	ApprovalAsk bypass_ask;
	bypass_ask.tool = "Bash";
	bypass_ask.cwd = "/w/proj";
	bypass_ask.input = bash("tail -n 20 /tmp/a.log");
	CHECK(bypass_allows(bypass_ask));
	CHECK(decide({}, bypass_ask, true) == ApprovalRule::Decision::Allow);
	bypass_ask.input = bash("git commit -m x");
	CHECK(decide(rules, bypass_ask, true) == ApprovalRule::Decision::Deny); // explicit deny still wins
	bypass_ask.input = bash("git reset --hard HEAD~1");
	CHECK(!bypass_allows(bypass_ask));
	CHECK(!decide({}, bypass_ask, true).has_value()); // destructive commands still ask
	CHECK(!bypass_allows(question));
	CHECK(!decide({}, question, true).has_value());

	CHECK(suggest_rule("Bash", bash("cd svc && go test ./... -run X"), {}) == "Bash(go test:*)");
	CHECK(suggest_rule("Bash", bash("npm run build -- --prod"), {}) == "Bash(npm run build:*)");
	CHECK(suggest_rule("Bash", bash("./mvnw -q verify"), {}) == "Bash(./mvnw:*)");
	CHECK(suggest_rule("Edit", Json::object({ { "file_path", "/w/proj/src/app/main.go" } }), "/w/proj") == "Edit(src/app/**)");
	CHECK(suggest_rule("WebFetch", Json::object({ { "url", "https://pkg.go.dev/fmt" } }), {}) == "WebFetch(domain:pkg.go.dev)");

	// saved and read back
	const fs::path dir = temp_dir("rules");
	CHECK(save_rules(dir / "approval-rules.json", rules));
	const auto back = load_rules(dir / "approval-rules.json");
	CHECK(back.size() == 2);
	CHECK(back.size() == 2 && back[1].decision == ApprovalRule::Decision::Deny && back[1].text() == "Bash(git commit:*)");

	// Claude Code's project file: merged, other keys kept, a backup
	const fs::path proj = dir / "proj";
	fs::create_directories(proj / ".claude");
	files::write(proj / ".claude" / "settings.local.json", R"J({"model":"opus","permissions":{"allow":["Bash(ls:*)"],"deny":["Read(.env)"]}})J");
	std::string error;
	CHECK(add_local_allow(proj, "Bash(go test:*)", error));
	CHECK(add_local_allow(proj, "Bash(go test:*)", error)); // once
	std::string text;
	files::read(proj / ".claude" / "settings.local.json", text);
	const auto json = Json::parse(text);
	CHECK(json && (*json)["model"].as_string() == "opus");
	CHECK(json && (*json)["permissions"]["allow"].size() == 2);
	CHECK(json && (*json)["permissions"]["deny"].size() == 1);
	CHECK(fs::exists(proj / ".claude" / "settings.local.json.bak"));
	files::write(proj / ".claude" / "settings.local.json", "{ broken");
	CHECK(!add_local_allow(proj, "Bash(x:*)", error));
	files::read(proj / ".claude" / "settings.local.json", text);
	CHECK(text == "{ broken"); // left alone
	CHECK(add_local_allow(dir / "fresh", "Edit", error));
	CHECK(fs::exists(dir / "fresh" / ".claude" / "settings.local.json"));
}

void test_inbox() {
	using namespace ed::inbox;
	const fs::path dir = temp_dir("inbox");
	Store store;
	Item a;
	a.id = "draft:fixo:1";
	a.kind = "draft";
	a.title = "Reply to @ana";
	a.body = "Done: `x` removed.";
	a.time = 100;
	a.data = Json::object({ { "type", "mr_reply" }, { "iid", 13 } });
	CHECK(store.add(a));
	a.title = "Reply to @ana (2)";
	CHECK(store.add(a)); // the same id: replaced
	CHECK(store.items().size() == 1 && store.items()[0].title == "Reply to @ana (2)");
	Item b;
	b.id = "pipeline:/w/p:7";
	b.kind = "pipeline";
	b.time = 200;
	CHECK(store.add(b));
	CHECK(store.save(dir / "inbox.json"));
	Store back;
	CHECK(back.load(dir / "inbox.json"));
	CHECK(back.items().size() == 2);
	CHECK(back.find("draft:fixo:1") && back.find("draft:fixo:1")->data["iid"].as_int() == 13);
	back.dismiss("pipeline:/w/p:7", 300);
	CHECK(!back.find("pipeline:/w/p:7"));
	CHECK(!back.add(b)); // dismissed: not again
	back.save(dir / "inbox.json");
	Store again;
	again.load(dir / "inbox.json");
	CHECK(again.dismissed("pipeline:/w/p:7"));
	again.prune(300 + 31 * 24 * 3600);
	CHECK(!again.dismissed("pipeline:/w/p:7")); // forgotten after a month
	std::vector<Item> list;
	Item r;
	r.kind = "result";
	r.time = 500;
	Item p;
	p.kind = "permission";
	p.time = 1;
	Item d;
	d.kind = "draft";
	d.time = 50;
	list = { r, d, p };
	sort_items(list);
	CHECK(list[0].kind == "permission" && list[1].kind == "draft" && list[2].kind == "result");
}

void test_routines() {
	using namespace ed::routines;
	const char* toml = R"T(# mine
[[routine]]
name = "Pipeline doctor"
teammate = "Fixo"
trigger = "pipeline_failed"
filter = "feature/*"
prompt = "Pipeline {{pipeline.url}} failed in {{failed.job}} \"x\""  # a comment
mode = "draft"
max_per_hour = 2
cooldown_min = 5
dedupe = "{{pipeline.id}}"
enabled = true

[[routine]]
name = "Weekly"
trigger = "schedule"
when = "mon 09:00"
prompt = """
Line one
Line two"""
mode = "run"

[[routine]]
name = "no prompt"
trigger = "schedule"
)T";
	auto list = parse(toml, "/u/routines.toml", false);
	CHECK(list.size() == 2);
	if (list.size() == 2) {
		CHECK(list[0].teammate == "fixo" && list[0].enabled && list[0].max_per_hour == 2 && list[0].cooldown_min == 5);
		CHECK(list[0].prompt == "Pipeline {{pipeline.url}} failed in {{failed.job}} \"x\"");
		CHECK(list[1].prompt == "Line one\nLine two");
		CHECK(!list[1].enabled && list[1].mode == "run");
		CHECK(list[1].key() == "/u/routines.toml#Weekly");
		// written and read back the same
		const auto again = parse(serialize(list), "/u/routines.toml", false);
		CHECK(again.size() == 2 && again[0].prompt == list[0].prompt && again[1].prompt == list[1].prompt && again[0].filter == "feature/*");
	}
	CHECK(expand("a {{x}} b {{y|none}} {{z}}", { { "x", "1" } }) == "a 1 b none ");
	CHECK(glob_match("feature/*", "feature/ISSUE-1"));
	CHECK(!glob_match("feature/*", "main"));
	CHECK(glob_match("", "anything"));

	Routine r = list.empty() ? Routine{} : list[0];
	CHECK(wants(r, "pipeline_failed", { { "pipeline.ref", "feature/x" } }));
	CHECK(!wants(r, "pipeline_failed", { { "pipeline.ref", "main" } }));
	CHECK(!wants(r, "pipeline_passed", { { "pipeline.ref", "feature/x" } }));
	r.enabled = false;
	CHECK(!wants(r, "pipeline_failed", { { "pipeline.ref", "feature/x" } }));

	// schedules
	auto s = parse_schedule("mon 09:00");
	CHECK(s && s->days == 2 && s->hour == 9);
	CHECK(parse_schedule("weekdays 18:30") && parse_schedule("weekdays 18:30")->days == 0x3e);
	CHECK(parse_schedule("mon-wed 08:00") && parse_schedule("mon-wed 08:00")->days == 0x0e);
	CHECK(parse_schedule("every 30m") && parse_schedule("every 30m")->every_minutes == 30);
	CHECK(parse_schedule("every 2h") && parse_schedule("every 2h")->every_minutes == 120);
	CHECK(!parse_schedule("every 1m")); // too often
	CHECK(!parse_schedule("someday 25:00"));
	CHECK(!parse_schedule(""));
	if (s) {
		std::tm base{};
		base.tm_year = 2026 - 1900;
		base.tm_mon = 10;
		base.tm_mday = 25; // Wednesday 25 Nov 2026
		base.tm_hour = 12;
		base.tm_isdst = -1;
		const int64_t wed = static_cast<int64_t>(std::mktime(&base));
		const int64_t next = next_due(*s, wed);
		const std::time_t nt = static_cast<std::time_t>(next);
		const std::tm n = local_tm(nt);
		CHECK(n.tm_wday == 1 && n.tm_hour == 9 && n.tm_min == 0 && n.tm_mday == 30);
		const int64_t last = last_due(*s, wed);
		const std::time_t lt = static_cast<std::time_t>(last);
		const std::tm l = local_tm(lt);
		CHECK(l.tm_wday == 1 && l.tm_mday == 23);
		CHECK(next_due(*parse_schedule("every 30m"), 1000) == 1800);
	}

	// limits
	RunLog log;
	Routine lim = list.empty() ? Routine{} : list[0];
	CHECK(log.check(lim, "42", 1000, false).empty());
	log.started(lim, "42", 1000);
	CHECK(log.check(lim, "42", 5000, false).starts_with("already ran"));
	CHECK(log.check(lim, "43", 1100, false) == "cooldown");
	CHECK(log.check(lim, "43", 1400, false).empty());
	log.started(lim, "43", 1400);
	CHECK(log.check(lim, "44", 1800, false) == "2 runs in the last hour");
	CHECK(log.check(lim, "44", 5000, false).empty());
	CHECK(log.check(lim, "45", 5000, true) == "running");
	CHECK(templates().size() == 4);
	for (const Routine& t : templates()) CHECK(!t.enabled && known_trigger(t.trigger));
}

} // namespace

int main() {
	test_rules();
	test_inbox();
	test_routines();
	std::printf("%d checks, %d failures\n", g_checks, g_failures);
	return g_failures == 0 ? 0 : 1;
}
