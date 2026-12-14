#include "team/presence.hpp"

#include <algorithm>
#include <format>

namespace ed::team {

namespace {

using session::Activity;
using session::SideTask;

std::string task_key(const SideTask& t) { return t.tool_use_id.empty() ? t.task_id : t.tool_use_id; }

const Teammate& owner(const SideTask& t, const std::vector<Teammate>& team, const Teammate& main) {
	if (const Teammate* m = match_agent(team, t.agent_type)) return *m;
	return main;
}

std::string with_time(std::string text, double since, double now) {
	if (since > 0.0 && now - since >= 1.0) text += " \xC2\xB7 " + Activity::elapsed(now - since);
	return text;
}

} // namespace

std::vector<std::string> running_ids(const session::Activity& activity) {
	std::vector<std::string> out;
	for (const SideTask& t : activity.tasks()) {
		if (t.state == SideTask::State::Running) out.push_back(task_key(t));
	}
	return out;
}

std::vector<Presence> presence(const session::Activity& activity, const std::vector<Teammate>& team, const Teammate& main, double now) {
	std::vector<Presence> out;
	// the side work first: whom the main one may be waiting on
	std::vector<Presence> side;
	std::vector<const Teammate*> helpers;
	for (const SideTask& t : activity.tasks()) {
		if (t.state != SideTask::State::Running) continue;
		const Teammate& who = owner(t, team, main);
		Presence p;
		p.who = &who;
		p.task = task_key(t);
		if (t.kind == SideTask::Kind::Bash) {
			p.state = Presence::State::Working;
			const std::string what = t.description.empty() ? t.command : t.description;
			p.text = with_time(std::format("{} is running {}", who.name, what), t.started, now);
		} else {
			const bool thinking = t.doing == "Thinking" || t.doing.empty();
			p.state = thinking ? Presence::State::Thinking : Presence::State::Working;
			std::string what = t.doing.empty() ? t.description : t.doing;
			if (&who == &main && !t.description.empty()) what = t.description + (t.doing.empty() ? "" : " \xC2\xB7 " + t.doing);
			p.text = with_time(thinking ? std::format("{} is thinking\xE2\x80\xA6", who.name) + (t.description.empty() ? "" : " (" + t.description + ")")
										: std::format("{} \xC2\xB7 {}", who.name, what),
				t.doing_since > 0.0 ? t.doing_since : t.started, now);
		}
		if (std::find(helpers.begin(), helpers.end(), &who) == helpers.end()) helpers.push_back(&who);
		side.push_back(std::move(p));
	}
	// the main session
	const double since = activity.phase_since();
	Presence m;
	m.who = &main;
	switch (activity.phase()) {
	case Activity::Phase::Thinking:
		m.state = Presence::State::Thinking;
		m.text = with_time(std::format("{} is thinking\xE2\x80\xA6", main.name), since, now);
		break;
	case Activity::Phase::Writing:
		m.state = Presence::State::Writing;
		m.text = std::format("{} is writing\xE2\x80\xA6", main.name);
		break;
	case Activity::Phase::Working:
		m.state = Presence::State::Thinking;
		m.text = with_time(std::format("{} is working\xE2\x80\xA6", main.name), since, now);
		break;
	case Activity::Phase::Tool: {
		m.state = Presence::State::Working;
		std::string step = activity.label(now);
		// "Running Bash: x · 12s" from the activity: said by its owner
		m.text = std::format("{} \xC2\xB7 {}", main.name, step);
		break;
	}
	case Activity::Phase::Permission:
		m.state = Presence::State::WaitingYou;
		m.text = activity.tool() == "AskUserQuestion" ? std::format("{} is asking you", main.name) : std::format("{} needs you", main.name);
		break;
	case Activity::Phase::Idle:
		if (!side.empty()) {
			m.state = Presence::State::WaitingOthers;
			std::vector<const Teammate*> others;
			for (const Teammate* h : helpers) {
				if (h != &main) others.push_back(h);
			}
			m.waiting_on = others;
			std::string names;
			for (size_t i = 0; i < others.size(); ++i) names += (i == 0 ? "" : i + 1 == others.size() ? " and " : ", ") + others[i]->name;
			m.text = others.empty() ? std::format("{} is waiting for its background work", main.name)
									: std::format("{} is waiting for {}", main.name, names);
		} else {
			return out; // nobody is active
		}
		break;
	}
	out.push_back(std::move(m));
	for (auto& p : side) out.push_back(std::move(p));
	return out;
}

std::vector<Presence> ended(const session::Activity& activity, const std::vector<Teammate>& team, const Teammate& main,
	const std::vector<std::string>& running_before) {
	std::vector<Presence> out;
	for (const SideTask& t : activity.tasks()) {
		if (t.state == SideTask::State::Running) continue;
		if (std::find(running_before.begin(), running_before.end(), task_key(t)) == running_before.end()) continue;
		Presence p;
		p.who = &owner(t, team, main);
		p.task = task_key(t);
		p.state = t.state == SideTask::State::Failed ? Presence::State::Failed : Presence::State::Done;
		p.text = std::format("{} {}", p.who->name, p.state == Presence::State::Failed ? "failed" : "is done");
		out.push_back(std::move(p));
	}
	return out;
}

} // namespace ed::team
