#include "core/raven.hpp"

#include "core/crash.hpp"

#include <algorithm>
#include <condition_variable>
#include <cstdio>
#include <deque>
#include <exception>
#include <memory>
#include <mutex>
#include <thread>

namespace ed {

namespace {

void run_boxed(void* user_data) {
	std::unique_ptr<std::function<void()>> task(static_cast<std::function<void()>*>(user_data));
	crash::guarded("UI task", *task);
}

// A fixed set of detached threads over a queue. Never destroyed (a worker may still be in a
// child process at exit; the process ends them).
class Pool {
public:
	explicit Pool(unsigned threads) : threads_(threads) {}
	void push(std::function<void()> task) {
		{
			std::lock_guard lock(mutex_);
			queue_.push_back(std::move(task));
			if (started_ < threads_ && idle_ == 0) {
				++started_;
				std::thread([this] { work(); }).detach();
			}
		}
		cv_.notify_one();
	}

private:
	void work() {
		for (;;) {
			std::function<void()> task;
			{
				std::unique_lock lock(mutex_);
				++idle_;
				cv_.wait(lock, [this] { return !queue_.empty(); });
				--idle_;
				task = std::move(queue_.front());
				queue_.pop_front();
			}
			// an exception would end the process (std::terminate): logged and reported instead, the
			// worker goes on with the next task
			crash::guarded("worker thread", task);
		}
	}
	const unsigned threads_;
	unsigned started_ = 0, idle_ = 0;
	std::mutex mutex_;
	std::condition_variable cv_;
	std::deque<std::function<void()>> queue_;
};

Pool& general_pool() {
	static Pool* pool = new Pool(std::clamp(std::thread::hardware_concurrency(), 4u, 8u));
	return *pool;
}

Pool& slow_pool() {
	static Pool* pool = new Pool(3);
	return *pool;
}

} // namespace

void post_ui(std::function<void()> task) {
	Rtask_post(run_boxed, new std::function<void()>(std::move(task)));
}

void run_async(std::function<void()> task) {
	if (task) general_pool().push(std::move(task));
}

void run_async_slow(std::function<void()> task) {
	if (task) slow_pool().push(std::move(task));
}

void Timer::start(double seconds, bool repeat, std::function<void()> callback) {
	cancel();
	callback_ = std::move(callback);
	repeat_ = repeat;
	id_ = Rtimer_create(seconds, repeat ? R_TRUE : R_FALSE, &Timer::fire, this);
}

void Timer::cancel() {
	if (id_ != R_INVALID_ID && Ris_initialized() && Rtimer_is_valid(id_)) Rtimer_destroy(id_);
	id_ = R_INVALID_ID;
}

bool Timer::active() const { return id_ != R_INVALID_ID && Rtimer_is_valid(id_); }

void Timer::fire(Rid timer, void* user_data) {
	auto* self = static_cast<Timer*>(user_data);
	(void)timer;
	if (!self->repeat_) self->id_ = R_INVALID_ID;
	// the callback may restart or destroy the timer: call a copy
	auto callback = self->callback_;
	crash::guarded("timer", callback);
}

Rid find_widget(Rid scope, const char* name) {
	Rid widget = Rwidget_find(scope, name);
	if (widget == R_INVALID_ID) std::fprintf(stderr, "workspace.xml: no widget named \"%s\"\n", name);
	return widget;
}

void set_text(Rid label, std::string_view text) {
	if (label == R_INVALID_ID) return;
	std::string copy(text);
	// a label, or a button showing text (the same helper serves both)
	if (Rwidget_get_type(label) == R_WIDGET_BUTTON) Rbutton_set_text(label, copy.c_str());
	else Rlabel_set_text(label, copy.c_str());
}

void set_visible(Rid widget, bool visible) {
	if (widget != R_INVALID_ID) Rwidget_set_visibility(widget, visible ? R_VISIBLE : R_COLLAPSED);
}

void set_class(Rid widget, const char* style_class, bool on) {
	if (widget == R_INVALID_ID) return;
	if (on) Rwidget_add_class(widget, style_class);
	else Rwidget_remove_class(widget, style_class);
}

} // namespace ed
