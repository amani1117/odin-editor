// Who of the team is active in a session now, and doing what: one row per teammate
// (the main session's face, Maestro, and each background teammate), for the chat's
// presence rows and the sidebar's TEAM. Pure code over session::Activity (unit tested).
#pragma once

#include "session/activity.hpp"
#include "team/teammate.hpp"

#include <string>
#include <vector>

namespace ed::team {

struct Presence {
	enum class State { Thinking, Writing, Working, WaitingOthers, WaitingYou, Done, Failed };
	const Teammate* who = nullptr;
	State state = State::Working;
	std::string text;   // "Maestro is thinking…", "Fixo is running go test · 40s"
	std::string task;   // the side task's tool_use_id / task_id ("" the main session)
	std::vector<const Teammate*> waiting_on; // WaitingOthers: whom
};

// `main` is who the session speaks as (Maestro, also for plain Claude); a background
// agent whose type is no teammate shows as Maestro's helper ("Maestro's agent: …").
std::vector<Presence> presence(const session::Activity& activity, const std::vector<Teammate>& team, const Teammate& main, double now);

// the ones that ended since `before` (finished / failed): for the hop or the shake
std::vector<Presence> ended(const session::Activity& activity, const std::vector<Teammate>& team, const Teammate& main,
	const std::vector<std::string>& running_before);

// ids of the side tasks running now
std::vector<std::string> running_ids(const session::Activity& activity);

} // namespace ed::team
