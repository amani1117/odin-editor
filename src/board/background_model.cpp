#include "board/background_model.hpp"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <fstream>
#include <format>
#include <set>

namespace ed::board {

const char* kind_icon(BgItem::Kind k) {
	switch (k) {
	case BgItem::Kind::Shell: return "\xE2\x8C\xA8";        // ⌨
	case BgItem::Kind::Agent: return "\xE2\x9C\xA6";        // ✦
	case BgItem::Kind::Task: return "\xE2\x97\x86";         // ◆
	case BgItem::Kind::Build: return "\xF0\x9F\x94\xA8";    // 🔨
	case BgItem::Kind::Pipeline: return "\xE2\x9F\xB3";     // ⟳
	case BgItem::Kind::Run: return "\xE2\x96\xB6";          // ▶
	case BgItem::Kind::Routine: return "\xE2\x9A\x99";      // ⚙
	case BgItem::Kind::Pause: return "\xE2\x8F\xB8";        // ⏸
	case BgItem::Kind::Cloud: return "\xE2\x98\x81";        // ☁
	case BgItem::Kind::Session: return "\xE2\x9C\xA6";      // ✦
	case BgItem::Kind::Job: return "\xE2\xA4\x93";          // ⤓
	}
	return "\xC2\xB7";
}

const char* kind_word(BgItem::Kind k) {
	switch (k) {
	case BgItem::Kind::Shell: return "shell";
	case BgItem::Kind::Agent: return "agent";
	case BgItem::Kind::Task: return "task";
	case BgItem::Kind::Build: return "build";
	case BgItem::Kind::Pipeline: return "pipeline";
	case BgItem::Kind::Run: return "run";
	case BgItem::Kind::Routine: return "routine";
	case BgItem::Kind::Pause: return "usage limit";
	case BgItem::Kind::Cloud: return "cloud session";
	case BgItem::Kind::Session: return "main agent";
	case BgItem::Kind::Job: return "job";
	}
	return "";
}

std::string last_line(std::string_view out, size_t max) {
	// from the end: the first line with something visible in it
	size_t end = out.size();
	while (end > 0) {
		const size_t nl = out.rfind('\n', end - 1);
		const size_t start = nl == std::string_view::npos ? 0 : nl + 1;
		std::string_view line = out.substr(start, end - start);
		// a progress bar redraws itself with \r: what is shown is after the last one
		if (const size_t cr = line.find_last_of('\r'); cr != std::string_view::npos && cr + 1 < line.size()) line = line.substr(cr + 1);
		std::string clean;
		for (size_t i = 0; i < line.size(); ++i) {
			const char c = line[i];
			if (c == '\x1b') {
				// CSI ... final byte, OSC ... BEL / ST
				if (i + 1 < line.size() && line[i + 1] == '[') {
					i += 2;
					while (i < line.size() && !(line[i] >= '@' && line[i] <= '~')) ++i;
				} else if (i + 1 < line.size() && line[i + 1] == ']') {
					while (i < line.size() && line[i] != '\a' && !(line[i] == '\x1b' && i + 1 < line.size() && line[i + 1] == '\\')) ++i;
				} else {
					++i;
				}
				continue;
			}
			if (c == '\r') continue;
			clean += c == '\t' ? ' ' : c;
		}
		const size_t a = clean.find_first_not_of(' ');
		if (a != std::string::npos) {
			clean = clean.substr(a, clean.find_last_not_of(' ') - a + 1);
			if (clean.size() > max) {
				size_t n = max;
				while (n > 0 && (static_cast<unsigned char>(clean[n]) & 0xC0) == 0x80) --n;
				clean = clean.substr(0, n) + "\xE2\x80\xA6";
			}
			return clean;
		}
		if (nl == std::string_view::npos) break;
		end = nl;
	}
	return {};
}

std::string file_tail(const fs::path& path, size_t max) {
	std::error_code error;
	const uintmax_t size = fs::file_size(path, error);
	if (error) return {};
	std::ifstream in(path, std::ios::binary);
	if (!in) return {};
	const uintmax_t from = size > max ? size - max : 0;
	in.seekg(static_cast<std::streamoff>(from));
	std::string out(static_cast<size_t>(size - from), '\0');
	in.read(out.data(), static_cast<std::streamsize>(out.size()));
	out.resize(static_cast<size_t>(in.gcount()));
	if (from > 0) {
		if (const size_t nl = out.find('\n'); nl != std::string::npos) out.erase(0, nl + 1);
	}
	return out;
}

void sort_items(std::vector<BgItem>& items) {
	// the groups keep the order of their first row; sessions before the editor's own groups
	std::vector<std::string> order;
	for (const BgItem& i : items) {
		if (std::find(order.begin(), order.end(), i.group) == order.end()) order.push_back(i.group);
	}
	// Claude's sessions first (their background shells and agents), then the cloud, then the rest
	auto tier = [](const std::string& g) {
		return g == "cloud" ? 1 : g == "builds" ? 2 : g == "ci" ? 3 : g == "run" ? 4 : g == "routines" ? 5 : 0;
	};
	std::stable_sort(order.begin(), order.end(), [&](const std::string& a, const std::string& b) { return tier(a) < tier(b); });
	auto rank = [&](const std::string& g) { return static_cast<size_t>(std::find(order.begin(), order.end(), g) - order.begin()); };
	std::stable_sort(items.begin(), items.end(), [&](const BgItem& a, const BgItem& b) {
		if (a.group != b.group) return rank(a.group) < rank(b.group);
		// what needs the user first, what ended last
		auto weight = [](const BgItem& i) { return i.state == BgItem::State::Running ? 1 : active(i) ? 0 : 2; };
		if (weight(a) != weight(b)) return weight(a) < weight(b);
		if (weight(a) == 2) return a.ended > b.ended;
		if (a.kind != b.kind) return static_cast<int>(a.kind) < static_cast<int>(b.kind);
		return a.since > 0 && b.since > 0 ? a.since < b.since : false; // the oldest first
	});
}

bool active(const BgItem& i) { return i.state != BgItem::State::Done && i.state != BgItem::State::Failed && i.state != BgItem::State::Stopped; }

int exit_code_in(std::string_view text) {
	std::string lower(text);
	for (char& c : lower) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
	for (std::string_view key : { std::string_view("exit code"), std::string_view("exited with code"), std::string_view("exit status") }) {
		size_t at = lower.find(key);
		if (at == std::string::npos) continue;
		at += key.size();
		while (at < lower.size() && (lower[at] == ' ' || lower[at] == ':')) ++at;
		size_t end = at;
		while (end < lower.size() && std::isdigit(static_cast<unsigned char>(lower[end]))) ++end;
		if (end > at) return std::atoi(lower.substr(at, end - at).c_str());
	}
	return -1;
}

bool retained(double ended, double now) { return ended <= 0.0 || now - ended <= kKeepEnded; }

bool is_agent(const BgItem& i) {
	switch (i.kind) {
	case BgItem::Kind::Agent:
	case BgItem::Kind::Session:
	case BgItem::Kind::Routine:
	case BgItem::Kind::Pause:
	case BgItem::Kind::Cloud: return true;
	default: return false;
	}
}

BgItem::State task_state(session::SideTask::State state, bool asking, bool stalled) {
	switch (state) {
	case session::SideTask::State::Done: return BgItem::State::Done;
	case session::SideTask::State::Failed: return BgItem::State::Failed;
	case session::SideTask::State::Stopped:
	case session::SideTask::State::Unknown: return BgItem::State::Stopped;
	case session::SideTask::State::Running: break;
	}
	if (asking) return BgItem::State::Permission;
	if (stalled) return BgItem::State::Stalled;
	return BgItem::State::Running;
}

namespace {

std::string first_line(std::string_view text, size_t max = 160) {
	const size_t nl = text.find('\n');
	std::string out(text.substr(0, nl));
	if (out.size() > max) {
		size_t n = max;
		while (n > 0 && (static_cast<unsigned char>(out[n]) & 0xC0) == 0x80) --n;
		out = out.substr(0, n) + "\xE2\x80\xA6";
	}
	return out;
}

constexpr std::string_view kWaitPrefix = "Waiting for your permission: ";

} // namespace

std::string current_line(const BgItem& i) {
	if (!active(i)) {
		// how it ended: its report's first line, else its last step
		if (!i.report.empty()) return first_line(i.report);
		return i.last_line;
	}
	std::string doing = i.last_line;
	// a permission answered: what it asked is no longer what it does
	if (i.state != BgItem::State::Permission && doing.starts_with(kWaitPrefix)) doing = doing.substr(kWaitPrefix.size());
	if (i.state == BgItem::State::Permission && !doing.starts_with("Waiting")) doing = doing.empty() ? std::string("Waiting for your permission") : "Waiting for your permission: " + doing;
	return doing;
}

Layout arrange(std::vector<BgItem> items) {
	Layout out;
	std::vector<BgItem> shells;
	for (BgItem& i : items) {
		if (is_agent(i)) out.agents.push_back({ std::move(i), {} });
		else if (i.kind == BgItem::Kind::Shell && !i.session_key.empty()) shells.push_back(std::move(i));
		else out.jobs.push_back(std::move(i));
	}
	auto owner = [&](const BgItem& shell) -> AgentCard* {
		for (AgentCard& c : out.agents) {
			const BgItem& a = c.agent;
			if (a.session_key != shell.session_key) continue;
			if (!shell.parent.empty()) {
				if (a.kind == BgItem::Kind::Agent &&
					(shell.parent == a.tool_use_id || shell.parent == a.task_id || shell.parent == a.agent_id))
					return &c;
			} else if (a.kind == BgItem::Kind::Session || (a.kind == BgItem::Kind::Routine && !a.session_key.empty())) {
				return &c; // the main agent's own
			}
		}
		return nullptr;
	};
	for (BgItem& s : shells) {
		if (AgentCard* c = owner(s)) c->shells.push_back(std::move(s));
		else out.jobs.push_back(std::move(s));
	}
	auto weight = [](const BgItem& i) {
		switch (i.state) {
		case BgItem::State::Permission:
		case BgItem::State::Stalled: return 0;
		case BgItem::State::Running: return 1;
		case BgItem::State::Paused: return 2;
		default: return 3;
		}
	};
	std::stable_sort(out.agents.begin(), out.agents.end(), [&](const AgentCard& x, const AgentCard& y) {
		const BgItem& a = x.agent;
		const BgItem& b = y.agent;
		if (weight(a) != weight(b)) return weight(a) < weight(b);
		if (weight(a) == 3) return a.ended > b.ended;
		return a.since > 0 && b.since > 0 ? a.since < b.since : false;
	});
	for (AgentCard& c : out.agents) {
		std::stable_sort(c.shells.begin(), c.shells.end(), [](const BgItem& a, const BgItem& b) {
			if (active(a) != active(b)) return active(a);
			return a.since < b.since;
		});
		const BgItem& a = c.agent;
		if (!active(a)) ++out.finished;
		else if (a.state == BgItem::State::Paused) ++out.paused;
		else {
			++out.working;
			if (a.state == BgItem::State::Permission || a.state == BgItem::State::Stalled) ++out.waiting;
		}
	}
	sort_items(out.jobs);
	for (const BgItem& j : out.jobs) out.jobs_running += active(j) ? 1 : 0;
	return out;
}

std::string status_label(const Layout& l) {
	std::string s;
	if (l.working) s = std::format("\xE2\x9A\x99 {} bot{} working", l.working, l.working == 1 ? "" : "s");
	if (l.paused) s += std::format("{}{} paused", s.empty() ? "\xE2\x8F\xB8 " : " \xC2\xB7 ", l.paused);
	if (l.jobs_running) s += std::format("{}{} job{}", s.empty() ? "\xE2\x9A\x99 " : " \xC2\xB7 ", l.jobs_running, l.jobs_running == 1 ? "" : "s");
	return s;
}

std::string status_tooltip(const Layout& l) {
	std::string s;
	for (const AgentCard& c : l.agents) {
		const BgItem& a = c.agent;
		if (!active(a)) continue;
		if (!s.empty()) s += '\n';
		s += std::format("{} \xC2\xB7 {}", a.who.empty() ? std::string("Agent") : a.who, first_line(a.name, 70));
		if (a.state == BgItem::State::Permission) s += " (waiting for you)";
		else if (a.state == BgItem::State::Stalled) s += " (stalled)";
		else if (a.state == BgItem::State::Paused) s += " (paused)";
	}
	if (l.jobs_running) s += std::format("{}{} other job{}", s.empty() ? "" : "\n", l.jobs_running, l.jobs_running == 1 ? "" : "s");
	if (!s.empty()) s += "\nClick: the Background panel (Mod+Alt+G)";
	return s;
}

void session_items(const session::Activity& act, const SessionInfo& ses, const std::function<Face(const std::string&)>& face_of, double now,
	std::vector<BgItem>& out, std::vector<EndWatchSeen>* seen) {
	BgItem base;
	base.group = ses.key;
	base.session_key = ses.key;
	base.group_title = ses.title.empty() ? std::string("New session") : ses.title;
	base.project = ses.project;
	base.badge = ses.badge;
	base.who = ses.who.empty() ? std::string("Agent") : ses.who;
	base.emoji = ses.emoji;
	base.mascot = ses.mascot;
	base.color = ses.color;
	std::set<std::string> ids;
	for (const session::SideTask& t : act.tasks()) {
		const std::string id = ses.key + ":" + (t.tool_use_id.empty() ? t.task_id : t.tool_use_id);
		if (!ids.insert(id).second) continue;
		const bool agent = t.kind == session::SideTask::Kind::Agent;
		// a foreground shell is the main agent's step, not side work
		if (!agent && !t.background) continue;
		BgItem i = base;
		i.id = id;
		i.kind = agent ? BgItem::Kind::Agent : t.kind == session::SideTask::Kind::Bash ? BgItem::Kind::Shell : BgItem::Kind::Task;
		i.name = !t.description.empty() ? t.description : !t.command.empty() ? session::compact_step(t.command) : std::string(agent ? "Agent" : "Background task");
		i.tool_use_id = t.tool_use_id;
		i.task_id = t.task_id;
		i.agent_id = t.agent_id;
		i.agent_type = t.agent_type;
		i.output_file = t.output_file;
		i.parent = t.parent;
		i.target = t.command;
		i.since = t.started > 0.0 ? t.started : now;
		i.tokens = t.tokens;
		i.tool_uses = t.tool_uses;
		if (agent) {
			const Face f = face_of ? face_of(t.agent_type) : Face{};
			i.who = !f.who.empty() ? f.who : t.agent_type.empty() ? std::string("agent") : t.agent_type;
			i.emoji = f.emoji;
			i.mascot = f.mascot;
			i.color = f.color;
			i.steps = t.steps;
			i.files = t.files;
			i.message = t.last_text;
			i.report = t.report.empty() ? t.summary : t.report;
		}
		const bool asking = !t.agent_id.empty() && ses.asking.count(t.agent_id);
		i.state = task_state(t.state, asking, ses.stalled);
		if (agent && t.background && seen) {
			EndWatchSeen e;
			e.id = id;
			e.name = i.name;
			e.who = i.who;
			e.emoji = i.emoji;
			e.mascot = i.mascot;
			e.color = i.color;
			e.group_title = base.group_title;
			e.session_key = ses.key;
			e.state = t.state == session::SideTask::State::Running ? EndWatchSeen::State::Running
				: t.state == session::SideTask::State::Done		  ? EndWatchSeen::State::Done
				: t.state == session::SideTask::State::Failed	  ? EndWatchSeen::State::Failed
																  : EndWatchSeen::State::Stopped;
			seen->push_back(e);
		}
		if (!active(i)) {
			// what ended a little while ago stays in view, with how it ended (a shell of the main turn's
			// foreground or an agent whose end is unknown: not news)
			if ((!agent && !t.background) || t.ended <= 0.0 || !retained(t.ended, now)) continue;
			i.ended = t.ended;
			i.exit_code = exit_code_in(t.summary);
		}
		if (i.kind == BgItem::Kind::Shell && !i.output_file.empty() && !i.output_file.starts_with("ssh:") && i.output_file.find("://") == std::string::npos)
			i.last_line = last_line(file_tail(i.output_file, 8192));
		if (i.last_line.empty()) {
			if (!active(i)) i.last_line = first_line(t.summary, 200);
			else if (!t.doing.empty()) i.last_line = t.doing;
			else if (i.kind == BgItem::Kind::Shell) i.last_line = first_line(t.command, 160);
			else if (agent) i.last_line = "Starting\xE2\x80\xA6";
		}
		out.push_back(std::move(i));
	}
	// the main agent, working where nobody looks (another session in front, a routine's run)
	if (act.phase() != session::Activity::Phase::Idle && (ses.routine || !ses.focused) && !ses.mirrored) {
		BgItem i = base;
		i.id = ses.key + (ses.routine ? ":routine" : ":main");
		i.kind = ses.routine ? BgItem::Kind::Routine : BgItem::Kind::Session;
		i.name = base.group_title;
		i.since = act.turn_since() > 0.0 ? act.turn_since() : now;
		i.last_line = act.label(now);
		if (act.phase() == session::Activity::Phase::Permission) i.state = BgItem::State::Permission;
		else if (ses.stalled) i.state = BgItem::State::Stalled;
		if (act.plan_current()) i.message = act.plan_line();
		out.push_back(std::move(i));
	}
	// paused by a usage limit, waiting to go on
	if (ses.paused) {
		BgItem i = base;
		i.id = ses.key + ":pause";
		i.kind = BgItem::Kind::Pause;
		i.state = BgItem::State::Paused;
		i.name = base.group_title;
		i.paused_until = ses.resume_at;
		i.since = now - static_cast<double>(std::max<int64_t>(0, ses.paused_for));
		i.last_line = ses.resume_label.empty() ? std::string("Waiting for the usage limit to reset") : "Usage limit \xC2\xB7 " + ses.resume_label;
		out.push_back(std::move(i));
	}
	// cloud / remote background sessions the CLI reports (read-only)
	for (const session::CloudSession& c : act.cloud()) {
		BgItem i = base;
		i.id = ses.key + ":cloud:" + c.id;
		i.kind = BgItem::Kind::Cloud;
		i.who = "Cloud";
		i.emoji = "\xE2\x98\x81";
		i.name = c.title.empty() ? "Cloud session " + c.id : c.title;
		i.task_id = c.id;
		i.since = c.since;
		i.last_line = c.status + (c.detail.empty() ? std::string() : (c.status.empty() ? "" : " \xC2\xB7 ") + first_line(c.detail, 160));
		const std::string& st = c.status;
		if (st == "completed" || st == "done" || st == "succeeded") i.state = BgItem::State::Done;
		else if (st == "failed" || st == "error") i.state = BgItem::State::Failed;
		else if (st == "cancelled" || st == "stopped" || st == "archived") i.state = BgItem::State::Stopped;
		if (!active(i)) {
			i.ended = c.updated;
			if (!retained(c.updated, now)) continue;
		}
		out.push_back(std::move(i));
	}
}

std::vector<EndWatch::Ending> EndWatch::update(const std::vector<Seen>& now) {
	std::vector<Ending> out;
	std::map<std::string, Seen> running;
	for (const Seen& s : now) {
		if (s.state == Seen::State::Running) {
			running[s.id] = s;
			continue;
		}
		if (!primed_ || !running_.count(s.id)) continue;
		if (s.state == Seen::State::Stopped) continue; // the user stopped it: no news
		out.push_back({ s, s.state == Seen::State::Failed });
	}
	running_ = std::move(running);
	primed_ = true;
	return out;
}

} // namespace ed::board
