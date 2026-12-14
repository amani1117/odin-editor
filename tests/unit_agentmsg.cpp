// Agent-to-agent messages and per-teammate queues (src/agentmsg, docs/flows.md "Agent messages &
// queues"): the queue store (ordering, priority, controls, `after`, concurrency), its crash-safe
// persistence; the router (a running session vs the queue, held messages, replies and the report as
// the reply, the inbox), its loop protection (depth, budget, ping-pong, rate, self); the MCP tools'
// contracts; and cross-engine for real: a Claude-shaped session messages a Codex-shaped (ACP)
// teammate through the MCP tool, the queue starts it through flow's orchestrator, its report comes
// back into the Claude session; then a Gemini-shaped one gets a queued task (tests/fakes/fake_flow_agent.py).
#include "agentmsg/agent_queue.hpp"
#include "agentmsg/agentmsg_tools.hpp"
#include "agentmsg/messages.hpp"
#include "session/agent_protocol.hpp"
#include "core/files.hpp"
#include "core/process.hpp"
#include "engine/acp_protocol.hpp"
#include "flow/flow_model.hpp"
#include "flow/orchestrator.hpp"
#include "mcp/mcp_server.hpp"

#include <chrono>
#include <cstdio>
#include <deque>
#include <format>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <thread>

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
using namespace ed;
using namespace ed::agentmsg;

std::string read(const fs::path& p) {
	std::string s;
	files::read(p, s);
	return s;
}

bool contains(const std::string& hay, const std::string& needle) { return hay.find(needle) != std::string::npos; }

std::vector<std::string> ids_of(const QueueStore& s, const std::string& who) {
	std::vector<std::string> out;
	if (const QueueFile* q = s.find_queue(who))
		for (const auto& i : q->items) out.push_back(i.id);
	return out;
}

QueueItem task(const std::string& owner, const std::string& what, Priority p = Priority::Normal) {
	QueueItem i;
	i.owner = owner;
	i.from = "maestro";
	i.task = what;
	i.priority = p;
	i.created = 1000;
	return i;
}

// ---------------------------------------------------------------------------
//  The queue store
// ---------------------------------------------------------------------------

void test_store(const fs::path& dir) {
	const fs::path qd = dir / "store";
	{
		QueueStore s(qd);
		s.load(100);
		const std::string a = s.enqueue(task("revi", "a")).id;
		const std::string b = s.enqueue(task("revi", "b")).id;
		const std::string c = s.enqueue(task("revi", "c", Priority::High)).id;   // before a and b
		const std::string d = s.enqueue(task("revi", "d", Priority::Low)).id;    // last
		const std::string e = s.enqueue(task("revi", "e", Priority::Urgent)).id; // first
		const std::string f = s.enqueue(task("revi", "f", Priority::High)).id;   // after c (FIFO among equals)
		CHECK((ids_of(s, "revi") == std::vector<std::string>{ e, c, f, a, b, d }));
		CHECK(a == "q1" && f == "q6");
		// concurrency 1: only the first runs
		CHECK((s.runnable(1) == std::vector<std::string>{ e }));
		CHECK((s.runnable(2) == std::vector<std::string>{ e, c }));
		// a running one is never overtaken by a new urgent one
		s.find(e)->state = ItemState::Running;
		const std::string g = s.enqueue(task("revi", "g", Priority::Urgent)).id;
		CHECK(ids_of(s, "revi")[0] == e && ids_of(s, "revi")[1] == g);
		CHECK(s.runnable(1).empty());
		CHECK((s.runnable(2) == std::vector<std::string>{ g }));
		// reorder (the drag): b to the top of what waits
		std::string error;
		CHECK(s.reorder(b, 1, error));
		CHECK(ids_of(s, "revi")[1] == b);
		// pause: skipped; resume: back
		CHECK(s.pause(b, error));
		CHECK((s.runnable(2) == std::vector<std::string>{ g }));
		CHECK(!s.pause(e, error) && contains(error, "running"));
		CHECK(s.resume(b, error));
		// cancel, archive
		ItemState was = ItemState::Queued;
		CHECK(s.cancel(d, was, error) && was == ItemState::Queued && s.find(d)->state == ItemState::Cancelled);
		CHECK(!s.cancel(d, was, error));
		CHECK(s.archive(d, error) && s.find(d)->archived);
		CHECK(!s.archive(a, error)); // not finished
		CHECK(s.pending("revi") == 6); // e (running) g b c f a; d cancelled
		// reassign: to fixo's queue with a note; never a running one
		CHECK(s.reassign(f, "fixo", error) && s.find(f)->owner == "fixo" && s.find(f)->note == "reassigned from revi");
		CHECK(!s.reassign(e, "fixo", error) && contains(error, "running"));
		CHECK((ids_of(s, "fixo") == std::vector<std::string>{ f }));
		// a paused queue starts nothing
		s.set_queue_paused("fixo", true);
		for (const auto& id : s.runnable(1)) CHECK(id != f);
		s.set_queue_paused("fixo", false);
		// `after`: waits for its item, fails when that one failed
		QueueItem h = task("testa", "h");
		h.after = a;
		const std::string hid = s.enqueue(h).id;
		{
			const auto r = s.runnable(1);
			CHECK(std::find(r.begin(), r.end(), hid) == r.end());
		}
		s.find(a)->state = ItemState::Done;
		{
			const auto r = s.runnable(1);
			CHECK(std::find(r.begin(), r.end(), hid) != r.end());
		}
		s.find(a)->state = ItemState::Failed;
		std::vector<std::string> blocked;
		s.runnable(1, &blocked);
		CHECK((blocked == std::vector<std::string>{ hid }));
		s.find(a)->state = ItemState::Queued;
		s.find(e)->state = ItemState::Running;
		CHECK(s.save("revi") && s.save("testa") && s.save("fixo"));
	}
	// persistence: the same order, states, notes; a running one comes back paused (its session is gone)
	{
		QueueStore s(qd);
		s.load(200);
		const auto ids = ids_of(s, "revi");
		CHECK(ids.size() == 6 && ids[0] == "q5" && ids[1] == "q2" && ids[2] == "q7"); // e, b (dragged up), g
		CHECK(s.find("q5")->state == ItemState::Paused && contains(s.find("q5")->note, "interrupted"));
		CHECK(s.find("q4")->archived && s.find("q4")->state == ItemState::Cancelled);
		CHECK(s.find("q6")->owner == "fixo");
		CHECK(s.find("q8")->after == "q1");
		CHECK(s.next_id() == "q9");
		// crash-safety: a write that died half way (a stray temporary file) changes nothing
		files::write(qd / "revi.json.tmp", "{\"teammate\": \"revi\", \"items\": [ {\"id\": \"q1");
		std::error_code ec;
		CHECK(!fs::exists(qd / "fixo.json.tmp", ec));
		QueueStore again(qd);
		again.load(300);
		CHECK(ids_of(again, "revi").size() == 6);
		// a corrupt file is set aside (never deleted), the other queues load
		files::write(qd / "testa.json", "{ not json");
		QueueStore third(qd);
		third.load(400);
		CHECK(third.find_queue("testa") == nullptr && third.find_queue("revi") != nullptr);
		CHECK(fs::exists(qd / "testa.json.corrupt-400", ec));
		CHECK(contains(third.last_error(), "testa.json"));
	}
	// write_atomic: the new content or the old, never a mix; no temporary left behind
	{
		std::string error;
		const fs::path f = dir / "atomic.json";
		CHECK(write_atomic(f, "one", error) && read(f) == "one");
		CHECK(write_atomic(f, "two", error) && read(f) == "two");
		std::error_code ec;
		CHECK(!fs::exists(dir / "atomic.json.tmp", ec));
		// a folder in the way of the rename: it fails, the old file stays
		const fs::path g = dir / "blocked";
		fs::create_directories(g / "x", ec);
		CHECK(!write_atomic(g, "data", error) && !error.empty());
		CHECK(fs::is_directory(g, ec));
	}
	CHECK(file_stem("odin:revi") == "odin_revi" && file_stem("../x") == "_.._x");
	CHECK(priority_from("HIGH") == Priority::High && !priority_from("asap") && priority_from("") == Priority::Normal);
}

// ---------------------------------------------------------------------------
//  The router with a scripted host
// ---------------------------------------------------------------------------

struct ScriptHost : Router::Host {
	std::map<std::string, std::vector<Live>> live; // teammate -> its sessions
	std::vector<std::pair<std::string, std::string>> delivered; // session, text
	std::vector<std::pair<std::string, std::string>> started;   // item, prompt
	std::vector<std::string> stopped;
	std::map<std::string, std::string> trigger; // session -> the id its last turn carries
	std::map<std::string, std::string> run_session;
	std::set<std::string> team = { "maestro", "revi", "fixo", "testa", "gemi" };
	std::vector<std::string> asked;
	bool allow = false;
	std::function<void(bool)> pending_answer;
	int64_t clock = 10000;
	int runs = 0;
	std::vector<Live> live_sessions(const std::string& t) override { return live[t]; }
	bool deliver(const std::string& s, const std::string& text) override {
		delivered.push_back({ s, text });
		trigger[s] = trigger_in(text);
		for (auto& [who, l] : live) {
			(void)who;
			for (auto& x : l) {
				if (x.session == s) x.idle = false; // it works on it now
			}
		}
		return true;
	}
	bool known(const std::string& t) override { return team.count(t) > 0; }
	std::string roster() override { return "maestro, revi, fixo, testa, gemi"; }
	std::string name_of(const std::string& t) override {
		std::string n = t;
		if (!n.empty()) n[0] = static_cast<char>(std::toupper(static_cast<unsigned char>(n[0])));
		return n;
	}
	std::string start(const QueueItem& item, const std::string& prompt, std::string&) override {
		started.push_back({ item.id, prompt });
		return std::format("r{}", ++runs);
	}
	void stop(const QueueItem& item) override { stopped.push_back(item.id); }
	std::string session_of_run(const std::string& run) override { return run_session.count(run) ? run_session[run] : std::string(); }
	std::optional<std::string> trigger_of(const std::string& s) override {
		if (!trigger.count(s)) return std::nullopt;
		return trigger[s];
	}
	void ask_more(const std::string& thread, const std::string& why, std::function<void(bool)> answer) override {
		asked.push_back(thread + ": " + why);
		pending_answer = answer;
	}
	int64_t now() override { return clock; }
	void idle(const std::string& session, bool on) {
		for (auto& [who, l] : live) {
			(void)who;
			for (auto& x : l) {
				if (x.session == session) x.idle = on;
			}
		}
	}
};

void test_routing(const fs::path& dir) {
	ScriptHost h;
	Router r(h, dir / "routing");
	r.load();
	std::string error;
	h.live["maestro"] = { { "s-maestro", true } };
	h.live["revi"] = { { "s-revi", true } };
	// 1. a running, idle session: delivered at once, the sender named, how to answer
	auto sent = r.send("s-maestro", "maestro", "revi", "Is the export streaming?", { "src/export.go" }, true, "/repo", "default", error);
	CHECK(sent && sent->route == "session" && sent->session == "s-revi" && sent->id == "m1");
	CHECK(h.delivered.size() == 1 && h.delivered[0].first == "s-revi");
	CHECK(contains(h.delivered[0].second, "\xE2\x9C\x89 Message m1 from Maestro (maestro)") && contains(h.delivered[0].second, "- src/export.go") &&
		contains(h.delivered[0].second, "message_id \"m1\""));
	CHECK(r.message("m1")->state == MsgState::Delivered && r.message("m1")->thread == "m1" && r.message("m1")->depth == 0);
	// its inbox: m1 waits for a reply
	CHECK(contains(r.inbox_text("revi", "s-revi"), "m1 from maestro") && contains(r.inbox_text("revi", "s-revi"), "[waits for your reply]"));
	// 2. the answer goes back into the sender's session (idle): a turn, marked as a reply
	auto rep = r.reply("s-revi", "revi", "m1", "Yes, 500 rows at a time.", error);
	CHECK(rep && rep->route == "session" && rep->session == "s-maestro");
	CHECK(h.delivered.back().first == "s-maestro" && contains(h.delivered.back().second, "\xE2\x86\xA9 Reply m2 from Revi (revi) to your message m1"));
	CHECK(r.message("m1")->state == MsgState::Replied && r.message("m1")->reply == "m2" && r.message("m2")->depth == 1 && r.message("m2")->thread == "m1");
	CHECK(!contains(r.inbox_text("revi", "s-revi"), "[waits for your reply]"));
	CHECK(!r.reply("s-fixo", "fixo", "m1", "me too", error) && contains(error, "not to you"));
	CHECK(!r.reply("s-revi", "revi", "m99", "x", error) && contains(error, "No message m99"));
	// 3. a busy session: held, delivered when its turn ends
	h.idle("s-revi", false);
	sent = r.send("s-maestro", "maestro", "revi", "One more thing", {}, false, "/repo", "default", error);
	CHECK(sent && sent->route == "held" && r.message(sent->id)->state == MsgState::Held);
	const size_t before = h.delivered.size();
	r.pump();
	CHECK(h.delivered.size() == before);
	h.idle("s-revi", true);
	r.pump();
	CHECK(h.delivered.size() == before + 1 && h.delivered.back().first == "s-revi" && r.message(sent->id)->state == MsgState::Delivered);
	// two held for one session: one turn each, in order
	h.idle("s-revi", false);
	auto x1 = r.send("s-maestro", "maestro", "revi", "first", {}, false, "/repo", "default", error);
	auto x2 = r.send("s-maestro", "maestro", "revi", "second", {}, false, "/repo", "default", error);
	h.idle("s-revi", true);
	r.pump();
	CHECK(r.message(x1->id)->state == MsgState::Delivered && r.message(x2->id)->state == MsgState::Held);
	h.idle("s-revi", true);
	r.pump();
	CHECK(r.message(x2->id)->state == MsgState::Delivered);
	// a held message whose session ended: the queue takes it
	h.idle("s-revi", false);
	auto x3 = r.send("s-maestro", "maestro", "revi", "third", {}, false, "/repo", "default", error);
	h.live["revi"].clear();
	r.pump();
	CHECK(r.message(x3->id)->state != MsgState::Held && !r.message(x3->id)->item.empty());
	// 4. no running session: queued; the queue starts it (the delegation path) with the message as prompt
	h.started.clear();
	sent = r.send("s-maestro", "maestro", "fixo", "Fix the date format in orders.go", {}, true, "/repo", "acceptEdits", error);
	CHECK(sent && sent->route == "queued" && !sent->item.empty());
	CHECK(h.started.size() == 1 && h.started[0].first == sent->item && contains(h.started[0].second, "\xE2\x9C\x89 Message " + sent->id + " from Maestro"));
	const QueueItem* it = r.store().find(sent->item);
	CHECK(it && it->state == ItemState::Running && it->owner == "fixo" && it->from == "maestro" && it->message == sent->id && it->cwd == "/repo" && it->mode == "acceptEdits");
	// its session once the delegation has one: the message is delivered there
	h.run_session[it->run] = "s-fixo-1";
	r.pump();
	CHECK(r.message(sent->id)->to_session == "s-fixo-1" && r.message(sent->id)->state == MsgState::Delivered && r.store().find(sent->item)->session == "s-fixo-1");
	// it ends without calling reply: its report is the answer, back in Maestro's session
	h.idle("s-maestro", true);
	r.finished(it->run, "## Summary\nFixed it.\nSTATUS: READY", false, false, {});
	CHECK(r.store().find(sent->item)->state == ItemState::Done && contains(r.store().find(sent->item)->result, "Fixed it"));
	const Message* auto_reply = r.message(r.message(sent->id)->reply);
	CHECK(auto_reply && auto_reply->from == "fixo" && auto_reply->to == "maestro" && auto_reply->note == "its final report");
	CHECK(h.delivered.back().first == "s-maestro" && contains(h.delivered.back().second, "Fixed it"));
	// a failed task: its message failed, no reply
	sent = r.send("s-maestro", "maestro", "testa", "Run the suite", {}, true, "/repo", "default", error);
	const std::string trun = r.store().find(sent->item)->run;
	r.finished(trun, "", true, false, "the tests could not start");
	CHECK(r.message(sent->id)->state == MsgState::Failed && r.message(sent->id)->note == "the tests could not start" && r.message(sent->id)->reply.empty());
	CHECK(r.store().find(sent->item)->state == ItemState::Failed);
	// retry (resume) puts it and its message back in line
	CHECK(r.resume(sent->item, error) && r.message(sent->id)->state != MsgState::Failed);
	// 5. errors that record nothing
	CHECK(!r.send("s-maestro", "maestro", "nobody", "hi", {}, false, "/repo", "default", error) && contains(error, "No bot \"nobody\"") && contains(error, "revi"));
	CHECK(!r.send("s-maestro", "maestro", "maestro", "hi", {}, false, "/repo", "default", error) && contains(error, "yourself"));
	CHECK(!r.send("s-maestro", "maestro", "revi", "", {}, false, "/repo", "default", error));
	// the messages are kept: another router reads them back (a held one comes back queued)
	Router again(h, dir / "routing");
	again.load();
	CHECK(again.message("m1") && again.message("m1")->state == MsgState::Replied && again.message("m2")->reply_to == "m1");
	CHECK(again.messages().size() == r.messages().size());
}

void test_queue_running(const fs::path& dir) {
	ScriptHost h;
	Router r(h, dir / "running");
	r.load();
	std::string error;
	// one at a time per teammate; FIFO; a high one goes before the normal ones still waiting
	const std::string a = r.queue_task("", "user", "revi", "a", Priority::Normal, {}, "/repo", "default", error);
	const std::string b = r.queue_task("", "user", "revi", "b", Priority::Normal, {}, "/repo", "default", error);
	const std::string c = r.queue_task("", "user", "revi", "c", Priority::High, {}, "/repo", "default", error);
	CHECK(h.started.size() == 1 && h.started[0].first == a && contains(h.started[0].second, "\xE2\x98\xB0 Task " + a + " from User"));
	r.finished(r.store().find(a)->run, "done a\nSTATUS: READY", false, false, {});
	CHECK(h.started.size() == 2 && h.started[1].first == c);
	// cancel a running one: its session is stopped
	CHECK(r.cancel(c, error) && h.stopped.size() == 1 && h.stopped[0] == c);
	r.finished(r.store().find(c)->run, "", false, true, "stopped");
	CHECK(r.store().find(c)->state == ItemState::Cancelled);
	CHECK(h.started.size() == 3 && h.started[2].first == b);
	// `after`: waits for the one it names
	const std::string d = r.queue_task("", "user", "fixo", "d", Priority::Normal, b, "/repo", "default", error);
	CHECK(r.store().find(d)->state == ItemState::Queued);
	r.finished(r.store().find(b)->run, "ok\nSTATUS: READY", false, false, {});
	CHECK(r.store().find(d)->state == ItemState::Running);
	CHECK(r.queue_task("", "user", "fixo", "e", Priority::Normal, "q99", "/repo", "default", error).empty() && contains(error, "q99"));
	// concurrency 2: two at once
	Limits l;
	l.concurrency = 2;
	r.set_limits(l);
	const std::string f = r.queue_task("", "user", "testa", "f", Priority::Normal, {}, "/repo", "default", error);
	const std::string g = r.queue_task("", "user", "testa", "g", Priority::Normal, {}, "/repo", "default", error);
	const std::string k = r.queue_task("", "user", "testa", "k", Priority::Normal, {}, "/repo", "default", error);
	CHECK(r.store().find(f)->state == ItemState::Running && r.store().find(g)->state == ItemState::Running && r.store().find(k)->state == ItemState::Queued);
	// a paused queue: nothing new
	r.pause_queue("testa", true);
	r.finished(r.store().find(f)->run, "ok\nSTATUS: READY", false, false, {});
	CHECK(r.store().find(k)->state == ItemState::Queued);
	r.pause_queue("testa", false);
	CHECK(r.store().find(k)->state == ItemState::Running);
	// reassign a queued message: it goes with its task
	h.live.clear();
	r.pause_queue("gemi", true);
	auto sent = r.send("s-maestro", "maestro", "gemi", "translate the README", {}, false, "/repo", "default", error);
	CHECK(sent && sent->route == "queued");
	CHECK(r.reassign(sent->item, "fixo", error) && r.message(sent->id)->to == "fixo" && r.store().find(sent->item)->owner == "fixo");
	CHECK(!r.reassign(sent->item, "nobody", error));
	// queue_status
	const std::string st = r.status_text("revi");
	CHECK(contains(st, "Revi (revi)") && contains(st, a + " [done]") && contains(st, c + " [cancelled, high]"));
	CHECK(contains(r.status_text({}), "Testa (testa)"));
}

void test_loops(const fs::path& dir) {
	ScriptHost h;
	Router r(h, dir / "loops");
	Limits l;
	l.max_depth = 3;
	l.per_thread = 30;
	l.per_minute = 100;
	l.ping_pong = 6;
	r.set_limits(l);
	r.load();
	std::string error;
	for (const char* t : { "maestro", "revi", "fixo", "testa", "gemi" }) h.live[t] = { { std::string("s-") + t, true } };
	// depth: maestro -> revi -> fixo -> testa -> gemi: each sends from the session handling the last message
	auto m1 = r.send("s-maestro", "maestro", "revi", "hop 0", {}, false, "/r", "", error);
	auto m2 = r.send("s-revi", "revi", "fixo", "hop 1", {}, false, "/r", "", error);
	auto m3 = r.send("s-fixo", "fixo", "testa", "hop 2", {}, false, "/r", "", error);
	auto m4 = r.send("s-testa", "testa", "gemi", "hop 3", {}, false, "/r", "", error);
	CHECK(m1 && m2 && m3 && m4);
	CHECK(r.message(m4->id)->depth == 3 && r.message(m4->id)->thread == m1->id);
	h.idle("s-gemi", true);
	CHECK(!r.send("s-gemi", "gemi", "maestro", "hop 4", {}, false, "/r", "", error) && contains(error, "Too deep"));
	CHECK(h.asked.empty()); // depth is not asked: it stops there
	// a queue_task from deep inside the chain is refused too
	CHECK(r.queue_task("s-gemi", "gemi", "fixo", "more", Priority::Normal, {}, "/r", "", error).empty() && contains(error, "Too deep"));
	// the user speaks in a session (its last turn carries no message): a new conversation
	h.trigger["s-gemi"] = "";
	h.trigger.erase("s-gemi");
	Router fresh(h, dir / "loops2");
	fresh.set_limits(l);
	fresh.load();
	auto n1 = fresh.send("s-gemi", "gemi", "maestro", "new topic", {}, false, "/r", "", error);
	CHECK(n1 && fresh.message(n1->id)->depth == 0 && fresh.message(n1->id)->thread == n1->id);
	// ping-pong: revi and fixo answering each other, on and on
	ScriptHost p;
	Router pp(p, dir / "pingpong");
	Limits deep = l;
	deep.max_depth = 100;
	pp.set_limits(deep);
	pp.load();
	p.live["revi"] = { { "s-revi", true } };
	p.live["fixo"] = { { "s-fixo", true } };
	auto first = pp.send("s-revi", "revi", "fixo", "ping", {}, true, "/r", "", error);
	CHECK(first);
	std::string last = first->id;
	int sent = 1;
	bool stopped = false;
	for (int i = 0; i < 20 && !stopped; ++i) {
		const std::string who = i % 2 == 0 ? "fixo" : "revi";
		p.idle("s-revi", true);
		p.idle("s-fixo", true);
		auto rr = pp.reply("s-" + who, who, last, "pong " + std::to_string(i), error);
		if (!rr) {
			stopped = true;
			break;
		}
		last = rr->id;
		++sent;
		// they also send new messages in the same thread (each a reply chain)
	}
	CHECK(stopped && contains(error, "ping-pong"));
	CHECK(sent == l.ping_pong);
	CHECK(p.asked.size() == 1); // replies ask the user too
	// a plain ping-pong of new messages: the user is asked, "go on" lets them continue
	ScriptHost q;
	Router qq(q, dir / "pingpong2");
	Limits l2 = l;
	l2.max_depth = 100;
	qq.set_limits(l2);
	qq.load();
	q.live["revi"] = { { "s-revi", true } };
	q.live["fixo"] = { { "s-fixo", true } };
	int ok = 0;
	std::string err2;
	for (int i = 0; i < 12; ++i) {
		const bool even = i % 2 == 0;
		q.idle("s-revi", true);
		q.idle("s-fixo", true);
		if (qq.send(even ? "s-revi" : "s-fixo", even ? "revi" : "fixo", even ? "fixo" : "revi", "back and forth", {}, false, "/r", "", err2)) ++ok;
		else break;
	}
	CHECK(ok == l2.ping_pong && contains(err2, "ping-pong") && contains(err2, "The user was asked"));
	CHECK(q.asked.size() == 1 && q.pending_answer);
	// blocked messages are recorded (the thread card shows them), not delivered
	size_t blocked = 0;
	for (const auto& [id, m] : qq.messages()) blocked += m.state == MsgState::Blocked;
	CHECK(blocked == 1);
	// asked once per thread while the card waits
	CHECK(!qq.send("s-revi", "revi", "fixo", "again", {}, false, "/r", "", err2) && q.asked.size() == 1);
	q.pending_answer(true);
	CHECK(qq.send("s-revi", "revi", "fixo", "now it may go on", {}, false, "/r", "", err2).has_value());
	// budget per conversation: past it, asked; declined: still blocked
	ScriptHost b;
	Router bb(b, dir / "budget");
	Limits l3 = l2;
	l3.per_thread = 4;
	l3.ping_pong = 100;
	bb.set_limits(l3);
	bb.load();
	for (const char* t : { "maestro", "revi", "fixo", "testa" }) b.live[t] = { { std::string("s-") + t, true } };
	const char* ring[] = { "maestro", "revi", "fixo", "testa" };
	int okb = 0;
	for (int i = 0; i < 8; ++i) {
		for (auto& [who, l4] : b.live) {
			(void)who;
			for (auto& x : l4) x.idle = true;
		}
		if (bb.send(std::string("s-") + ring[i % 4], ring[i % 4], ring[(i + 1) % 4], "pass it on", {}, false, "/r", "", err2)) ++okb;
		else break;
	}
	CHECK(okb == 4 && contains(err2, "budget of 4"));
	CHECK(b.asked.size() == 1);
	b.pending_answer(false);
	CHECK(!bb.send("s-maestro", "maestro", "revi", "x", {}, false, "/r", "", err2));
	CHECK(bb.allowance(bb.messages().begin()->second.thread) == 0);
	// rate: per teammate a minute
	ScriptHost rt;
	Router rr2(rt, dir / "rate");
	Limits l5;
	l5.per_minute = 3;
	rr2.set_limits(l5);
	rr2.load();
	rt.live["revi"] = { { "s-revi", true } };
	int okr = 0;
	for (int i = 0; i < 5; ++i) {
		rt.idle("s-revi", true);
		if (rr2.send("", "maestro", "revi", std::format("n{}", i), {}, false, "/r", "", err2)) ++okr;
	}
	CHECK(okr == 3 && contains(err2, "Rate limit"));
	rt.clock += 61;
	CHECK(rr2.send("", "maestro", "revi", "later", {}, false, "/r", "", err2).has_value());
	// trigger_in
	CHECK(trigger_in("\xE2\x9C\x89 Message m12 from Revi (revi) \xE2\x80\x94 thread m3\nhi") == "m12");
	CHECK(trigger_in("You are one step...\n## Your task\n\xE2\x98\xB0 Task q7 from Maestro (your queue)") == "q7");
	CHECK(trigger_in("just the user") == "");
}

// ---------------------------------------------------------------------------
//  The MCP tools' contracts
// ---------------------------------------------------------------------------

void test_mcp() {
	const Json tools = mcp::Server::tools();
	std::map<std::string, const Json*> by;
	for (const Json& t : tools["tools"].items()) by[t["name"].as_string()] = &t;
	for (std::string_view n : kToolNames) CHECK(by.count(std::string(n)));
	auto required = [&](const char* tool) {
		std::set<std::string> out;
		for (const Json& r : (*by[tool])["inputSchema"]["required"].items()) out.insert(r.as_string());
		return out;
	};
	if (by.count("message_agent")) {
		CHECK((required("message_agent") == std::set<std::string>{ "to", "text" }));
		CHECK((*by["message_agent"])["inputSchema"]["properties"]["files"]["type"].as_string() == "array");
		CHECK((*by["message_agent"])["inputSchema"]["properties"]["expect_reply"]["type"].as_string() == "boolean");
		CHECK(!(*by["message_agent"])["annotations"]["readOnlyHint"].as_bool(true));
	}
	if (by.count("reply")) CHECK((required("reply") == std::set<std::string>{ "message_id", "text" }));
	if (by.count("queue_task")) {
		CHECK((required("queue_task") == std::set<std::string>{ "to", "task" }));
		CHECK((*by["queue_task"])["inputSchema"]["properties"]["priority"]["enum"].size() == 4);
		CHECK((*by["queue_task"])["inputSchema"]["properties"]["after"]["type"].as_string() == "string");
	}
	if (by.count("inbox_agent")) CHECK(required("inbox_agent").empty() && (*by["inbox_agent"])["annotations"]["readOnlyHint"].as_bool());
	if (by.count("queue_status")) CHECK((*by["queue_status"])["annotations"]["readOnlyHint"].as_bool());
	// a call goes to the editor with the caller's session and folder; its text comes back
	struct Link : mcp::EditorLink {
		std::vector<std::pair<std::string, Json>> calls;
		std::optional<Json> call(const std::string& method, const Json& params, std::string&) override {
			calls.push_back({ method, params });
			return Json::object({ { "text", "Sent m1 to Revi" }, { "is_error", false } });
		}
	} link;
	mcp::Server server(link, "sess-1", "/work");
	const auto out = server.handle(R"({"jsonrpc":"2.0","id":3,"method":"tools/call","params":{"name":"message_agent","arguments":{"to":"revi","text":"hi","expect_reply":true}}})");
	const auto j = out ? Json::parse(*out) : std::nullopt;
	CHECK(j && (*j)["result"]["content"][0]["text"].as_string() == "Sent m1 to Revi" && !(*j)["result"]["isError"].as_bool());
	CHECK(link.calls.size() == 1 && link.calls[0].first == "message_agent" && link.calls[0].second["session"].as_string() == "sess-1" &&
		link.calls[0].second["cwd"].as_string() == "/work" && link.calls[0].second["expect_reply"].as_bool());
	for (const char* t : { "reply", "inbox_agent", "queue_task", "queue_status" }) {
		const auto o = server.handle(std::format(R"({{"jsonrpc":"2.0","id":4,"method":"tools/call","params":{{"name":"{}","arguments":{{}}}}}})", t));
		CHECK(o && link.calls.back().first == t);
	}
	const auto unknown = server.handle(R"({"jsonrpc":"2.0","id":5,"method":"tools/call","params":{"name":"message_agents","arguments":{}}})");
	CHECK(unknown && contains(*unknown, "Unknown tool"));
}

// ---------------------------------------------------------------------------
//  Cross-engine for real: fake engines behind flow's orchestrator
// ---------------------------------------------------------------------------

std::string python() {
	std::string p = Process::which("python3");
	if (p.empty()) p = Process::which("python");
	if (!p.empty() && Process::run({ p, "-c", "print(42)" }, fs::temp_directory_path()).out.find("42") == std::string::npos) p.clear();
	return p;
}

struct Proc {
	std::unique_ptr<Process> process;
	std::mutex mutex;
	std::vector<std::string> lines;
	std::string partial;
	bool exited = false, acp = false, busy = false, judged = true, turn_ended = false;
	engine::acp::Client client;
	session::Conversation chat;
	std::function<void(flow::LaunchResult)> done; // a delegation waiting for its verdict
	std::string teammate, engine;
};

// sessions on the fake engines: flow's Host (delegations) and the router's (messages, queues)
struct FakeWorld : flow::Host, Router::Host {
	std::string py;
	fs::path log, state;
	std::map<std::string, std::shared_ptr<Proc>> procs; // session key -> process
	std::map<std::string, std::string> node_key;        // a delegation node -> its session
	std::map<std::string, std::string> engines = { { "maestro", "claude" }, { "revi", "codex" }, { "gemi", "gemini" } };
	flow::Orchestrator* orch = nullptr;
	Router* router = nullptr;
	std::deque<std::function<void()>> posted; // the UI thread's queue
	int keys = 0;
	int64_t clock = 50000;

	std::shared_ptr<Proc> spawn(const std::string& key, const std::string& engine, const std::string& cwd) {
		auto p = std::make_shared<Proc>();
		p->acp = engine != "claude";
		p->engine = engine;
		std::vector<std::string> argv = { py, (fs::path(FAKES_DIR) / "fake_flow_agent.py").string() };
		if (p->acp) argv.push_back("--acp");
		std::weak_ptr<Proc> weak = p;
		p->process = Process::spawn(
			argv, fs::path(cwd),
			[weak](std::string_view chunk) {
				auto s = weak.lock();
				if (!s) return;
				std::lock_guard lock(s->mutex);
				for (char c : chunk) {
					if (c == '\n') {
						s->lines.push_back(std::move(s->partial));
						s->partial.clear();
					} else if (c != '\r') s->partial += c;
				}
			},
			[weak](int) {
				if (auto s = weak.lock()) {
					std::lock_guard lock(s->mutex);
					s->exited = true;
				}
			},
			{ "FAKE_FLOW_LOG=" + log.string(), "FAKE_FLOW_STATE=" + state.string() }, [](std::string_view) {});
		if (!p->process) return nullptr;
		if (p->acp) {
			engine::acp::Options o;
			o.cwd = cwd;
			engine::acp::Out out;
			p->client.begin(o, out);
			for (const auto& s : out.send) p->process->write(s);
		}
		procs[key] = p;
		return p;
	}
	void send(Proc& p, const std::string& text) {
		p.busy = true;
		p.turn_ended = false;
		p.chat.add_user(text);
		p.chat.activity().begin_turn();
		if (p.acp) {
			engine::acp::Out out;
			p.client.prompt(text, {}, out);
			for (const auto& s : out.send) p.process->write(s);
		} else p.process->write(session::user_message_line(text) + "\n");
	}
	// ---- flow::Host ----
	std::string launch(const flow::LaunchRequest& r, std::function<void(const std::string&)>, std::function<void(flow::LaunchResult)> done) override {
		const std::string key = std::format("{}-{}", r.teammate, ++keys);
		auto p = spawn(key, r.engine.empty() ? std::string("claude") : r.engine, r.cwd);
		if (!p) {
			flow::LaunchResult res;
			res.failed = true;
			res.error = "could not start";
			done(res);
			return {};
		}
		p->teammate = r.teammate;
		p->done = done;
		p->judged = false;
		node_key[r.node_id] = key;
		send(*p, r.prompt);
		return key;
	}
	void cancel(const std::string& node) override {
		auto it = node_key.find(node);
		if (it == node_key.end()) return;
		auto p = procs[it->second];
		if (p->judged) return;
		p->judged = true;
		flow::LaunchResult r;
		r.stopped = true;
		p->done(r);
	}
	void approve(const std::string&, const std::string&, const std::string&, const std::vector<std::string>&, std::function<void(std::string)> a) override { a("Continue"); }
	void choose(const flow::Choice&, std::function<void(int)> pick) override { pick(0); }
	void make_worktree(const std::string&, const std::string&, std::function<void(std::string, std::string, std::string)> done) override { done({}, {}, "no"); }
	void diff_worktree(const std::string&, const std::string&, std::function<void(std::string, std::vector<std::string>, std::string)> done) override { done({}, {}, "no"); }
	void apply_patch(const std::string&, const std::string&, std::function<void(std::string)> done) override { done("no"); }
	void remove_worktree(const std::string&, const std::string&) override {}
	int64_t now() override { return clock++; }
	// ---- Router::Host ----
	std::vector<Live> live_sessions(const std::string& teammate) override {
		std::vector<Live> out;
		for (auto& [key, p] : procs) {
			if (p->teammate != teammate || p->exited) continue;
			out.push_back({ key, !p->busy && p->judged });
		}
		return out;
	}
	bool deliver(const std::string& session, const std::string& text) override {
		auto it = procs.find(session);
		if (it == procs.end()) return false;
		send(*it->second, text);
		return true;
	}
	bool known(const std::string& t) override { return engines.count(t) > 0; }
	std::string name_of(const std::string& t) override { return t == "maestro" ? "Maestro" : t == "revi" ? "Revi" : t == "gemi" ? "Gemi" : t; }
	std::string start(const QueueItem& item, const std::string& prompt, std::string& error) override {
		flow::DelegateArgs a;
		a.caller = item.from_session;
		a.teammate = item.owner;
		a.engine = item.engine.empty() ? engines[item.owner] : item.engine;
		a.task = prompt;
		a.cwd = item.cwd;
		const std::string id = orch->delegate(a, error);
		if (id.empty()) return {};
		orch->when_done(id, [this, id](const flow::Delegation& d) {
			const flow::Outcome o = d.outcome;
			posted.push_back([this, id, o] {
				router->finished(id, o.report, o.state != flow::NodeState::Done && o.state != flow::NodeState::Stopped, o.state == flow::NodeState::Stopped, o.note);
			});
		});
		return id;
	}
	void stop(const QueueItem& item) override { orch->cancel_delegation(item.run); }
	std::string session_of_run(const std::string& run) override {
		const flow::Delegation* d = orch->delegation(run);
		return d ? d->callee : std::string();
	}
	std::optional<std::string> trigger_of(const std::string& session) override {
		auto it = procs.find(session);
		if (it == procs.end()) return std::nullopt;
		const auto& blocks = it->second->chat.blocks();
		for (size_t i = blocks.size(); i-- > 0;) {
			if (blocks[i].kind == session::Block::Kind::User) {
				const std::string id = trigger_in(blocks[i].text);
				return id.empty() ? std::nullopt : std::optional<std::string>(id);
			}
		}
		return std::nullopt;
	}
	// reads what the fakes wrote; a delegated session's turn judged as flow does; the posted callbacks run
	void pump() {
		for (auto& [key, p] : procs) {
			std::vector<std::string> lines;
			{
				std::lock_guard lock(p->mutex);
				lines.swap(p->lines);
			}
			for (const std::string& l : lines) {
				if (p->acp) {
					engine::acp::Out out;
					p->client.receive(l, out);
					for (const auto& s : out.send) p->process->write(s);
					for (const auto& e : out.events) p->chat.apply(e);
				} else p->chat.apply_line(l);
			}
			if (p->chat.take_turn_finished()) {
				p->busy = false;
				p->turn_ended = true;
			}
			if (!p->judged && p->turn_ended) {
				std::string report;
				for (size_t i = p->chat.size(); i-- > 0;) {
					const auto& b = p->chat.blocks()[i];
					if (b.kind == session::Block::Kind::User) break;
					if (b.kind == session::Block::Kind::Text && b.agent.empty()) report = b.text + (report.empty() ? "" : "\n" + report);
				}
				p->judged = true;
				flow::LaunchResult r;
				r.report = report;
				r.failed = flow::status_word(report).empty();
				p->done(r);
			}
		}
		while (!posted.empty()) {
			auto fn = std::move(posted.front());
			posted.pop_front();
			fn();
		}
		if (router) router->pump();
	}
	void wait_until(const std::function<bool()>& cond, int seconds = 30) {
		const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(seconds);
		while (!cond() && std::chrono::steady_clock::now() < until) {
			pump();
			std::this_thread::sleep_for(std::chrono::milliseconds(5));
		}
	}
	~FakeWorld() override {
		for (auto& [k, p] : procs) {
			(void)k;
			if (p->process) p->process->terminate();
		}
	}
};

// the MCP link of the test: the tools land on the router (as the editor's handlers do)
struct RouterLink : mcp::EditorLink {
	Router* router = nullptr;
	std::map<std::string, std::string> who; // session -> teammate
	std::optional<Json> call(const std::string& method, const Json& params, std::string& error) override {
		const std::string session = params["session"].as_string();
		const std::string me = who[session];
		const std::string cwd = params["cwd"].as_string();
		if (method == "message_agent") {
			std::vector<std::string> f;
			for (const Json& x : params["files"].items()) f.push_back(x.as_string());
			const auto s = router->send(session, me, params["to"].as_string(), params["text"].as_string(), f, params["expect_reply"].as_bool(false), cwd, "default", error);
			if (!s) return Json::object({ { "text", error }, { "is_error", true } });
			return Json::object({ { "text", "Sent " + s->id + " (" + s->route + ")" }, { "id", s->id } });
		}
		if (method == "reply") {
			const auto s = router->reply(session, me, params["message_id"].as_string(), params["text"].as_string(), error);
			if (!s) return Json::object({ { "text", error }, { "is_error", true } });
			return Json::object({ { "text", "Answered as " + s->id + " (" + s->route + ")" } });
		}
		if (method == "queue_task") {
			const std::string id = router->queue_task(session, me, params["to"].as_string(), params["task"].as_string(),
				priority_from(params["priority"].as_string()).value_or(Priority::Normal), params["after"].as_string(), cwd, "default", error);
			if (id.empty()) return Json::object({ { "text", error }, { "is_error", true } });
			return Json::object({ { "text", "Queued " + id } });
		}
		if (method == "inbox_agent") return Json::object({ { "text", router->inbox_text(me, session) } });
		if (method == "queue_status") return Json::object({ { "text", router->status_text(params["teammate"].as_string()) } });
		error = "unexpected " + method;
		return std::nullopt;
	}
};

void test_cross_engine(const fs::path& dir) {
	const std::string py = python();
	if (py.empty()) {
		std::printf("(no python: the fake engines are not run)\n");
		return;
	}
	const fs::path repo = dir / "work";
	std::error_code ec;
	fs::create_directories(repo, ec);
	fs::create_directories(dir / "fstate", ec);
	FakeWorld w;
	w.py = py;
	w.log = dir / "fake.log";
	w.state = dir / "fstate";
	flow::Orchestrator orch(w, dir / "graphs");
	Router router(w, dir / "xqueues");
	router.load();
	w.orch = &orch;
	w.router = &router;
	// Maestro's own session: Claude Code (the fake stream-json one), running and idle
	auto maestro = w.spawn("claude-maestro", "claude", files::generic(repo));
	CHECK(maestro != nullptr);
	if (!maestro) return;
	maestro->teammate = "maestro";
	w.send(*maestro, "Hello [status:READY]");
	w.wait_until([&] { return !maestro->busy; });
	RouterLink link;
	link.router = &router;
	link.who["claude-maestro"] = "maestro";
	mcp::Server server(link, "claude-maestro", files::generic(repo));
	// 1. Claude -> Codex: no Revi session runs, so the queue starts one on ITS engine (ACP) through flow
	auto out = server.handle(R"({"jsonrpc":"2.0","id":1,"method":"tools/call","params":{"name":"message_agent","arguments":{"to":"revi","text":"Review the export [write:review.md:ok] [status:APPROVED]","expect_reply":true}}})");
	const auto j = out ? Json::parse(*out) : std::nullopt;
	CHECK(j && contains((*j)["result"]["content"][0]["text"].as_string(), "Sent m1 (queued)"));
	const Message* m1 = router.message("m1");
	CHECK(m1 && m1->state != MsgState::Blocked && !m1->item.empty());
	// the report comes back into Maestro's Claude session as the reply (it never called `reply`)
	w.wait_until([&] { return router.message("m1") && !router.message("m1")->reply.empty() && router.message(router.message("m1")->reply)->state == MsgState::Delivered; }, 40);
	w.wait_until([&] { return !maestro->busy; });
	const QueueItem* item = router.store().find(router.message("m1")->item);
	CHECK(item && item->state == ItemState::Done && item->owner == "revi" && !item->session.empty());
	CHECK(read(repo / "review.md") == "ok\n");
	const std::string log = read(w.log);
	CHECK(contains(log, "\"mode\": \"acp\"") && contains(log, "Message m1 from Maestro"));
	CHECK(contains(log, "\"mode\": \"claude\"") && contains(log, "Reply m2 from Revi (revi) to your message m1") && contains(log, "STATUS: APPROVED"));
	const flow::Graph* g = orch.graph("claude-maestro");
	CHECK(g && g->nodes.size() >= 2 && g->nodes[1].engine == "codex" && g->nodes[1].teammate == "revi");
	// 2. Revi's session still runs (ACP): a second message goes straight into it, no new session
	const size_t sessions = w.procs.size();
	const std::string revi_session = item->session;
	out = server.handle(R"({"jsonrpc":"2.0","id":2,"method":"tools/call","params":{"name":"message_agent","arguments":{"to":"revi","text":"And the import? [status:READY]","expect_reply":true}}})");
	const auto j2 = out ? Json::parse(*out) : std::nullopt;
	CHECK(j2 && contains((*j2)["result"]["content"][0]["text"].as_string(), "(session)"));
	CHECK(w.procs.size() == sessions);
	w.wait_until([&] { return !w.procs[revi_session]->busy; });
	// Revi answers with the tool, from its own session (the reply's route: Maestro's session)
	mcp::Server revi_server(link, revi_session, files::generic(repo));
	link.who[revi_session] = "revi";
	const auto m3 = router.message("m3");
	CHECK(m3 && m3->to_session == revi_session && m3->state == MsgState::Delivered);
	out = revi_server.handle(R"({"jsonrpc":"2.0","id":3,"method":"tools/call","params":{"name":"reply","arguments":{"message_id":"m3","text":"The import is fine. [status:READY]"}}})");
	const auto j3 = out ? Json::parse(*out) : std::nullopt;
	CHECK(j3 && contains((*j3)["result"]["content"][0]["text"].as_string(), "(session)"));
	w.wait_until([&] { return !maestro->busy; });
	CHECK(contains(read(w.log), "The import is fine"));
	// 3. Codex -> Gemini: a queued task from Revi's session starts on Gemini's engine (ACP), its depth one hop deeper
	out = revi_server.handle(R"({"jsonrpc":"2.0","id":4,"method":"tools/call","params":{"name":"queue_task","arguments":{"to":"gemi","task":"Translate the summary [status:READY]","priority":"high"}}})");
	const auto j4 = out ? Json::parse(*out) : std::nullopt;
	const std::string qtext = j4 ? (*j4)["result"]["content"][0]["text"].as_string() : std::string();
	CHECK(contains(qtext, "Queued q"));
	const std::string qid = qtext.substr(qtext.find('q'));
	w.wait_until([&] { return router.store().find(qid) && finished(router.store().find(qid)->state); }, 40);
	const QueueItem* gq = router.store().find(qid);
	CHECK(gq && gq->state == ItemState::Done && gq->owner == "gemi" && gq->from == "revi" && gq->depth >= 1 && gq->thread == "m1");
	CHECK(contains(read(w.log), "Task " + qid + " from Revi"));
	bool gemini_ran = false;
	for (const auto& [k, p] : w.procs) gemini_ran = gemini_ran || (p->teammate == "gemi" && p->engine == "gemini");
	CHECK(gemini_ran);
	// 4. inbox and status through the tools
	out = revi_server.handle(R"({"jsonrpc":"2.0","id":5,"method":"tools/call","params":{"name":"inbox_agent","arguments":{}}})");
	CHECK(out && contains(*out, "m3 from maestro"));
	out = server.handle(R"({"jsonrpc":"2.0","id":6,"method":"tools/call","params":{"name":"queue_status","arguments":{"teammate":"gemi"}}})");
	CHECK(out && contains(*out, qid + " [done, high] from revi"));
	std::printf("cross-engine: %zu sessions on the fake engines (Claude stream-json, Codex and Gemini over ACP)\n", w.procs.size());
}

} // namespace

int main() {
	const fs::path dir = fs::temp_directory_path() / "odin_agentmsg_tests";
	std::error_code error;
	fs::remove_all(dir, error);
	fs::create_directories(dir, error);
	test_store(dir);
	test_routing(dir);
	test_queue_running(dir);
	test_loops(dir);
	test_mcp();
	test_cross_engine(dir);
	fs::remove_all(dir, error);
	std::printf("%d checks, %d failures\n", g_checks, g_failures);
	return g_failures == 0 ? 0 : 1;
}
