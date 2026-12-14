// A scripted engine for tests: no process, no wire format. Its session hands out the events
// it was given (on start and per turn), synchronously, through on_events.
#pragma once

#include "engine/engine.hpp"

#include <deque>

namespace ed::test {

class FakeEngineSession : public engine::EngineSession {
public:
	std::vector<engine::Event> on_start;               // sent when the session starts
	std::deque<std::vector<engine::Event>> turns;      // one batch per send()
	std::vector<std::string> sent;                     // what was sent
	std::vector<std::string> answered;                 // request ids answered
	bool started = false, stopped = false, interrupted = false;

	bool start(const engine::StartParams&) override {
		started = true;
		if (on_events && !on_start.empty()) on_events(on_start);
		return true;
	}
	bool running() const override { return started && !stopped; }
	void stop() override { stopped = true; }
	void send(const std::string& text, const std::vector<session::ImageAttachment>&) override {
		sent.push_back(text);
		if (turns.empty() || !on_events) return;
		auto batch = std::move(turns.front());
		turns.pop_front();
		on_events(std::move(batch));
	}
	void interrupt() override { interrupted = true; }
	void set_model(const std::string&) override {}
	void set_permission_mode(const std::string&) override {}
	void answer_permission(const std::string& request_id, bool, bool, const std::string&, const std::string&, const std::string&) override {
		answered.push_back(request_id);
	}
	void answer_questions(const std::string& request_id, const std::string&, const std::vector<std::pair<std::string, std::string>>&) override {
		answered.push_back(request_id);
	}
};

} // namespace ed::test
