#include "core/power.hpp"

#include "core/raven.hpp"

#include <algorithm>
#include <chrono>
#include <map>
#include <set>
#include <time.h>

#if defined(__APPLE__)
#include <IOKit/IOMessage.h>
#include <IOKit/pwr_mgt/IOPMLib.h>
#include <dispatch/dispatch.h>
#elif defined(_WIN32)
#include <windows.h>
#else
#include <csignal>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

namespace ed::power {

double wall_now() { return std::chrono::duration<double>(std::chrono::system_clock::now().time_since_epoch()).count(); }

double awake_now() {
#if defined(__APPLE__)
	return static_cast<double>(clock_gettime_nsec_np(CLOCK_UPTIME_RAW)) * 1e-9;
#elif defined(_WIN32)
	ULONGLONG t = 0; // 100 ns units, without the time asleep
	QueryUnbiasedInterruptTime(&t);
	return static_cast<double>(t) * 1e-7;
#else
	timespec ts{};
	clock_gettime(CLOCK_MONOTONIC, &ts); // without the time suspended (CLOCK_BOOTTIME has it)
	return static_cast<double>(ts.tv_sec) + static_cast<double>(ts.tv_nsec) * 1e-9;
#endif
}

namespace {

double clock_now() { return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count(); }

struct State {
	Keeper keeper;
	std::set<std::string> busy;
	std::function<void()> on_changed;
	Timer grace_timer;
#if defined(__APPLE__)
	IOPMAssertionID assertion = kIOPMNullAssertionID;
#elif defined(_WIN32)
	bool asserted = false;
#else
	pid_t inhibitor = 0;
#endif
};

// never destroyed: the app's last frames may still call in
State& state() {
	static State* s = new State();
	return *s;
}

void system_hold(bool hold) {
	State& s = state();
#if defined(__APPLE__)
	if (hold && s.assertion == kIOPMNullAssertionID) {
		IOPMAssertionCreateWithName(kIOPMAssertPreventUserIdleSystemSleep, kIOPMAssertionLevelOn,
			CFSTR("Odin: an AI session is working"), &s.assertion);
	} else if (!hold && s.assertion != kIOPMNullAssertionID) {
		IOPMAssertionRelease(s.assertion);
		s.assertion = kIOPMNullAssertionID;
	}
#elif defined(_WIN32)
	// the UI thread calls in: ES_CONTINUOUS keeps the state on it until reset
	if (hold && !s.asserted) {
		SetThreadExecutionState(ES_CONTINUOUS | ES_SYSTEM_REQUIRED);
		s.asserted = true;
	} else if (!hold && s.asserted) {
		SetThreadExecutionState(ES_CONTINUOUS);
		s.asserted = false;
	}
#else
	if (hold && s.inhibitor <= 0) {
		const pid_t pid = fork();
		if (pid == 0) {
			// no systemd: the child just ends (nothing held, nothing breaks)
			execlp("systemd-inhibit", "systemd-inhibit", "--what=idle:sleep", "--who=Odin", "--why=an AI session is working",
				"--mode=block", "sleep", "infinity", static_cast<char*>(nullptr));
			_exit(127);
		}
		s.inhibitor = pid > 0 ? pid : 0;
	} else if (!hold && s.inhibitor > 0) {
		kill(s.inhibitor, SIGTERM);
		waitpid(s.inhibitor, nullptr, 0);
		s.inhibitor = 0;
	}
#endif
}

void apply(bool changed) {
	State& s = state();
	if (changed) {
		system_hold(s.keeper.held);
		if (s.on_changed) s.on_changed();
	}
	// waiting out the grace: one timer, not a poll
	if (s.keeper.held && s.keeper.busy == 0 && s.keeper.release_at > 0.0) {
		if (!s.grace_timer.active()) {
			const double wait = std::max(0.5, s.keeper.release_at - clock_now());
			s.grace_timer.start(wait, false, [] { apply(state().keeper.tick(clock_now())); });
		}
	} else {
		s.grace_timer.cancel();
	}
}

} // namespace

void set_enabled(bool enabled) {
	State& s = state();
	s.keeper.enabled = enabled;
	apply(s.keeper.update(s.busy.size(), clock_now()));
}

bool enabled() { return state().keeper.enabled; }

void set_busy(const std::string& key, bool busy) {
	State& s = state();
	const bool changed = busy ? s.busy.insert(key).second : s.busy.erase(key) > 0;
	if (!changed) return;
	apply(s.keeper.update(s.busy.size(), clock_now()));
}

bool holding() { return state().keeper.held; }

void set_on_changed(std::function<void()> callback) { state().on_changed = std::move(callback); }

void set_grace(double seconds) { state().keeper.grace = std::max(0.0, seconds); }

void release_idle() {
	State& s = state();
	if (!s.keeper.held || !s.busy.empty()) return;
	s.keeper.held = false;
	s.keeper.release_at = 0.0;
	apply(true);
}

void shutdown() {
	State& s = state();
	s.grace_timer.cancel();
	s.on_changed = nullptr;
	s.keeper.enabled = false; // the sessions closing after this hold nothing again
	s.busy.clear();
	s.keeper.held = false;
	s.keeper.release_at = 0.0;
	system_hold(false);
}

// ---- waking up ----------------------------------------------------------------------------

namespace {

struct Wake {
	std::map<int, std::function<void()>> listeners;
	int next = 1;
	bool registered = false;
#if defined(__APPLE__)
	io_connect_t root = 0;
	IONotificationPortRef port = nullptr;
	io_object_t notifier = 0;
#endif
};

Wake& wake() {
	static Wake* w = new Wake();
	return *w;
}

[[maybe_unused]] void woke() {
	// a copy: a listener may remove itself
	const auto listeners = wake().listeners;
	for (const auto& [id, callback] : listeners) {
		if (callback) callback();
	}
}

#if defined(__APPLE__)
void power_callback(void*, io_service_t, natural_t type, void* argument) {
	switch (type) {
	case kIOMessageCanSystemSleep:
	case kIOMessageSystemWillSleep:
		// never in the way of a sleep
		IOAllowPowerChange(wake().root, reinterpret_cast<intptr_t>(argument));
		break;
	case kIOMessageSystemHasPoweredOn:
		post_ui([] { woke(); });
		break;
	default:
		break;
	}
}
#endif

void register_wake() {
	Wake& w = wake();
	if (w.registered) return;
	w.registered = true;
#if defined(__APPLE__)
	w.root = IORegisterForSystemPower(nullptr, &w.port, &power_callback, &w.notifier);
	if (w.root == 0) return;
	IONotificationPortSetDispatchQueue(w.port, dispatch_get_global_queue(DISPATCH_QUEUE_PRIORITY_DEFAULT, 0));
#endif
}

} // namespace

int add_wake_listener(std::function<void()> callback) {
	register_wake();
	Wake& w = wake();
	const int id = w.next++;
	w.listeners[id] = std::move(callback);
	return id;
}

void remove_wake_listener(int id) { wake().listeners.erase(id); }

bool has_wake_events() {
#if defined(__APPLE__)
	register_wake();
	return wake().root != 0;
#else
	return false;
#endif
}

} // namespace ed::power
