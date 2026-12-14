// Where a session's events are handed over (engine.hpp's set_event_dispatcher): the UI thread
// unless a process with no window (the background service) gives its own loop.
#include "engine/engine.hpp"

#include "core/raven.hpp"

#include <mutex>

namespace ed::engine {

namespace {

std::mutex g_mutex;
std::function<void(std::function<void()>)> g_dispatch;

} // namespace

void set_event_dispatcher(std::function<void(std::function<void()>)> dispatch) {
	std::lock_guard lock(g_mutex);
	g_dispatch = std::move(dispatch);
}

void post_events(std::function<void()> task) {
	std::function<void(std::function<void()>)> dispatch;
	{
		std::lock_guard lock(g_mutex);
		dispatch = g_dispatch;
	}
	if (dispatch) dispatch(std::move(task));
	else post_ui(std::move(task));
}

} // namespace ed::engine
