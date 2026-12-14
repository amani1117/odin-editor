#include "browser/browser.hpp"

#include "app/editor_app.hpp"
#include "browser/cdp.hpp"
#include "browser/chrome.hpp"
#include "browser/frames.hpp"
#include "browser/inspect.hpp"
#include "browser/resolver.hpp"
#include "browser/viewport.hpp"
#include "session/agent_view.hpp"
#include "session/attachments.hpp"
#include "session/sessions.hpp"
#include "core/files.hpp"
#include "core/toast.hpp"
#include "editor/document_manager.hpp"
#include "remote/host.hpp"
#include "remote/ports_ui.hpp"
#include "remote/remote_ui.hpp"
#include "workspace/workspace.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <format>
#include <mutex>
#include <set>

namespace ed::browser {

namespace {

double now() { return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count(); }
double wall() { return std::chrono::duration<double>(std::chrono::system_clock::now().time_since_epoch()).count(); }

#ifdef __APPLE__
constexpr Ruint kMod = R_MOD_SUPER;
#else
constexpr Ruint kMod = R_MOD_CTRL;
#endif

constexpr size_t kMaxConsole = 300, kMaxNetwork = 200;

struct Device {
	const char* name;
	int width, height; // 0: the view's size
	bool mobile;
};
constexpr Device kDevices[] = { { "Desktop", 0, 0, false }, { "Tablet", 820, 1180, true }, { "Mobile", 390, 844, true } };
constexpr float kZooms[] = { 0.5f, 0.67f, 0.75f, 0.9f, 1.0f, 1.1f, 1.25f, 1.5f, 2.0f };

std::string shorten(const std::string& s, size_t n) {
	if (s.size() <= n) return s;
	size_t cut = n;
	while (cut > 0 && (static_cast<unsigned char>(s[cut]) & 0xC0) == 0x80) --cut;
	return s.substr(0, cut) + "\xE2\x80\xA6";
}

int cdp_modifiers(Ruint m) { return ((m & R_MOD_ALT) ? 1 : 0) | ((m & R_MOD_CTRL) ? 2 : 0) | ((m & R_MOD_SUPER) ? 4 : 0) | ((m & R_MOD_SHIFT) ? 8 : 0); }

struct KeyInfo {
	const char* key;
	const char* code;
	int vk;
	const char* text;
};
// the keys that are not text: what DevTools' Input.dispatchKeyEvent needs for them
const KeyInfo* special_key(RKey key) {
	static const KeyInfo kEnter{ "Enter", "Enter", 13, "\r" }, kTab{ "Tab", "Tab", 9, nullptr }, kBack{ "Backspace", "Backspace", 8, nullptr },
		kEsc{ "Escape", "Escape", 27, nullptr }, kDel{ "Delete", "Delete", 46, nullptr }, kLeft{ "ArrowLeft", "ArrowLeft", 37, nullptr },
		kUp{ "ArrowUp", "ArrowUp", 38, nullptr }, kRight{ "ArrowRight", "ArrowRight", 39, nullptr }, kDown{ "ArrowDown", "ArrowDown", 40, nullptr },
		kHome{ "Home", "Home", 36, nullptr }, kEnd{ "End", "End", 35, nullptr }, kPgUp{ "PageUp", "PageUp", 33, nullptr },
		kPgDn{ "PageDown", "PageDown", 34, nullptr }, kIns{ "Insert", "Insert", 45, nullptr };
	switch (key) {
	case R_KEY_ENTER:
	case R_KEY_KP_ENTER: return &kEnter;
	case R_KEY_TAB: return &kTab;
	case R_KEY_BACKSPACE: return &kBack;
	case R_KEY_ESCAPE: return &kEsc;
	case R_KEY_DELETE: return &kDel;
	case R_KEY_LEFT: return &kLeft;
	case R_KEY_UP: return &kUp;
	case R_KEY_RIGHT: return &kRight;
	case R_KEY_DOWN: return &kDown;
	case R_KEY_HOME: return &kHome;
	case R_KEY_END: return &kEnd;
	case R_KEY_PAGE_UP: return &kPgUp;
	case R_KEY_PAGE_DOWN: return &kPgDn;
	case R_KEY_INSERT: return &kIns;
	default: return nullptr;
	}
}

std::string utf8(Ruint cp) {
	std::string out;
	if (cp < 0x80) out.push_back(static_cast<char>(cp));
	else if (cp < 0x800) {
		out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
		out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
	} else if (cp < 0x10000) {
		out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
		out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
		out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
	} else {
		out.push_back(static_cast<char>(0xF0 | (cp >> 18)));
		out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
		out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
		out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
	}
	return out;
}

Json text_reply(const std::string& text, bool error = false) { return Json::object({ { "text", text }, { "is_error", error } }); }

bool is_error_level(const std::string& level) { return level == "error" || level == "exception" || level == "network"; }

} // namespace

// ---------------------------------------------------------------------------
//  Settings
// ---------------------------------------------------------------------------

void BrowserSettings::load() {
	std::string text;
	if (!files::read(files::config_dir() / "browser.json", text)) return;
	const auto v = Json::parse(text);
	if (!v || !v->is_object()) return;
	links = link_mode_from((*v)["links"].as_string());
	agents_control = (*v)["agents_control"].as_bool(false);
	reload_on_save = (*v)["reload_on_save"].as_bool(false);
	notify_errors = (*v)["notify_errors"].as_bool(false);
	chrome = (*v)["chrome"].as_string();
	history.clear();
	for (const Json& h : (*v)["history"].items())
		if (h.is_string()) history.push_back(h.as_string());
}

void BrowserSettings::save() const {
	Json h = Json::array();
	for (const std::string& u : history) h.push(u);
	const Json v = Json::object({ { "links", link_mode_name(links) }, { "agents_control", agents_control }, { "reload_on_save", reload_on_save },
		{ "notify_errors", notify_errors }, { "chrome", chrome }, { "history", std::move(h) } });
	std::error_code ec;
	fs::create_directories(files::config_dir(), ec);
	files::write(files::config_dir() / "browser.json", v.dump());
}

void BrowserSettings::remember(const std::string& url) {
	if (url.empty() || url.starts_with("about:") || url.starts_with("data:")) return;
	std::erase(history, url);
	history.insert(history.begin(), url);
	if (history.size() > 200) history.resize(200);
}

// ---------------------------------------------------------------------------
//  A tab
// ---------------------------------------------------------------------------

struct Browser::Pipes {
	std::mutex mutex;
	std::map<std::string, std::weak_ptr<FramePipe>> by_session;
	std::shared_ptr<FramePipe> find(const std::string& session) {
		std::lock_guard lock(mutex);
		const auto it = by_session.find(session);
		return it == by_session.end() ? nullptr : it->second.lock();
	}
	void set(const std::string& session, const std::shared_ptr<FramePipe>& pipe) {
		std::lock_guard lock(mutex);
		if (!session.empty()) by_session[session] = pipe;
	}
	void erase(const std::string& session) {
		std::lock_guard lock(mutex);
		by_session.erase(session);
	}
	void clear() {
		std::lock_guard lock(mutex);
		by_session.clear();
	}
};

struct Browser::Tab {
	~Tab();
	uint64_t id = 0;   // Raven's callbacks get it (registry())
	Browser* owner = nullptr;
	std::string session;                // the Claude session it belongs to ("" none)
	std::string target_id, cdp_session; // the page in Chrome, its protocol session
	bool attaching = false;
	std::string pending_url;
	// widgets
	Rid root = R_INVALID_ID, view = R_INVALID_ID, url_input = R_INVALID_ID, back = R_INVALID_ID, forward = R_INVALID_ID, reload = R_INVALID_ID,
		pick = R_INVALID_ID, errors = R_INVALID_ID, device_button = R_INVALID_ID, zoom_button = R_INVALID_ID, session_button = R_INVALID_ID,
		external = R_INVALID_ID, menu_button = R_INVALID_ID, suggest_box = R_INVALID_ID, suggest = R_INVALID_ID, empty = R_INVALID_ID,
		empty_title = R_INVALID_ID, empty_text = R_INVALID_ID, download = R_INVALID_ID, retry = R_INVALID_ID;
	// the page
	std::string url, title;
	bool loading = false, can_back = false, can_forward = false;
	std::vector<Json> history_entries;
	int history_index = 0;
	// the picture
	Rid texture = R_INVALID_ID;
	std::shared_ptr<FramePipe> pipe;                      // frames decoded off the UI thread
	bool streaming = false;
	float view_w = 0, view_h = 0;
	float rect_x = 0, rect_y = 0, rect_w = 0, rect_h = 0; // where the page is painted in the view
	double css_w = 0, css_h = 0;                          // the page's viewport (CSS pixels)
	std::string applied;                                  // the metrics last sent
	int frame_w = 0, frame_h = 0;                         // the texture's size (device pixels)
	std::vector<int> acks;                                // frames consumed, not acknowledged yet
	double acked_at = 0;                                  // the last acknowledgement (the pace)
	Timer ack_timer;
	Timer idle_timer;                                     // the lossless picture once the page rests
	double shot_at = -1e9, shot_gap = 1.0;                // the last one asked for, the least time to the next
	int shot_cast = -1;                                   // the screencast frames shown then
	Timer held_timer;                                     // a frame held for a late picture: shown anyway
	Timer hide_timer;                                     // a tab out of sight lets its texture go
	double input_at = 0;                                  // the last mouse / key in the view
	double streamed_at = 0;                               // the screencast (re)started then,
	int received_then = 0;                                // the pipe had received that many screencast frames
	bool cast_retried = false;                            // (none since: asked once more)
	int filter = -1;                                      // the texture's RFilterType
	float dsf = 1.0f;                                     // the page's device scale factor (sent with the size)
	int device = 0;
	float zoom = 1.0f;
	Timer resize_timer;
	// input
	bool picker = false;
	const char* pressed = "none";
	int clicks = 1;
	bool move_in_flight = false;
	std::optional<Json> move_pending;
	double cursor_at = 0;
	bool cursor_busy = false;
	RCursor cursor = R_CURSOR_ARROW;
	std::vector<std::string> suggestions;
	bool setting_url = false;
	// what the page said
	std::deque<ConsoleEntry> console;
	std::deque<NetworkFailure> network;
	std::map<std::string, Json> requests; // requestId -> {method, url, type}
	int page_load = 0;
	double agent_busy_at = 0;   // when its session's agent last worked
	bool reload_after_agent = false;
	int notified_load = -1;
	std::map<std::string, std::shared_ptr<SourceMap>> maps; // script URL -> its map (null: none)
	std::map<std::string, std::vector<size_t>> map_waiting; // script URL -> console entries waiting for it
	size_t console_base = 0;    // index of console.front() since the tab opened
	std::shared_ptr<bool> alive = std::make_shared<bool>(true);

	int errors_now() const {
		int n = 0;
		for (const ConsoleEntry& e : console)
			if (e.page_load == page_load && is_error_level(e.level) && e.level != "network") ++n;
		return n;
	}
	int failures_now() const {
		int n = 0;
		for (const NetworkFailure& f : network)
			if (f.page_load == page_load) ++n;
		return n;
	}
};

// a tab ends on the UI thread (the last TabPtr is never let go elsewhere): Raven's objects with it
Browser::Tab::~Tab() {
	registry().erase(id);
	if (pipe) pipe->close();
	if (texture != R_INVALID_ID && Ris_initialized() && Rtexture_is_valid(texture)) Rtexture_destroy(texture);
}

std::map<uint64_t, std::weak_ptr<Browser::Tab>>& Browser::registry() {
	static std::map<uint64_t, std::weak_ptr<Tab>> tabs;
	return tabs;
}

Browser::TabPtr Browser::tab_of(void* user_data) {
	const auto id = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(user_data));
	const auto it = registry().find(id);
	if (it == registry().end()) return nullptr;
	TabPtr t = it->second.lock();
	return t && *t->alive && t->owner && !t->owner->shut_down_ ? t : nullptr;
}

Browser::Browser(EditorApp& app) : Module(app), pipes_(std::make_shared<Pipes>()) {}

Browser::~Browser() {
	if (!shut_down_) shutdown();
}

void Browser::init() {
	settings_.load();
	set_link_handler([this](const std::string& url, bool mod) { return route(url, mod); });
	auto& c = app_.commands();
	c.add("browser.open", "Browser: Open...", "", [this] { open({}, {}, true); });
	c.add("browser.open_session", "Browser: Open Browser for This Session", "", [this] {
		session::AgentView* v = app_.sessions().focus_view();
		if (!v) {
			app_.status("Open an AI session first: its browser goes with it.");
			return;
		}
		open({}, v->key(), true);
	});
	c.add("browser.pick", "Browser: Pick an Element for the Agent (Mod+Shift+C in the page)", "", [this] {
		if (TabPtr t = active_tab()) set_picker(t, !t->picker);
		else app_.status("Open a browser tab first (Browser: Open...).");
	});
	c.add("browser.reload", "Browser: Reload", "", [this] {
		if (TabPtr t = active_tab()) send(t, "Page.reload", Json::object({ { "ignoreCache", false } }));
	});
	c.add("browser.send_errors", "Browser: Send Console Errors to the Session", "", [this] {
		if (TabPtr t = active_tab()) send_errors(t);
	});
}

void Browser::shutdown() {
	if (shut_down_) return;
	shut_down_ = true;
	set_link_handler(nullptr);
	tick_.cancel();
	reload_timer_.cancel();
	restart_timer_.cancel();
	for (auto& t : tabs_) {
		*t->alive = false;
		if (t->pipe) t->pipe->close(); // no decode runs past this (Raven's decoder ends with Rshutdown)
		// the widgets go with the window (Rshutdown), after the tabs: they must not call back (they
		// would find no tab by their number anyway)
		if (Ris_initialized() && t->root != R_INVALID_ID && Rwidget_is_valid(t->root)) Rwidget_set_destroy_callback(t->root, nullptr, nullptr);
		if (Ris_initialized() && t->view != R_INVALID_ID && Rwidget_is_valid(t->view)) {
			Rcustom_set_paint_callback(t->view, nullptr, nullptr);
			Rwidget_set_event_callback(t->view, nullptr, nullptr);
		}
	}
	tabs_.clear();
	stop_chrome();
	if (starting_) starting_->cancel(); // a browser still starting ends where it is
	// what was posted to the UI thread meanwhile (it runs during Rshutdown) finds nothing alive
	*alive_ = false;
	alive_ = std::make_shared<bool>(false);
	// the browsers being ended: a bounded wait, so that none outlives the editor
	ChromeProcess::wait_stopped(4000);
}

// ---------------------------------------------------------------------------
//  Chrome
// ---------------------------------------------------------------------------

void Browser::ensure_started() {
	if (state_ == State::Starting || state_ == State::Ready) return;
	state_ = State::Starting;
	failure_.clear();
	for (auto& t : tabs_) update_toolbar(*t);
	auto chrome = std::make_shared<ChromeProcess>();
	auto cdp = std::make_shared<CdpClient>();
	starting_ = chrome;
	std::weak_ptr<bool> alive = alive_;
	const std::string configured = settings_.chrome;
	// Chrome renders at the screen's pixels: its frames are drawn texel for pixel (see browser/viewport.hpp)
	const float scale = chrome_scale_ = page_scale();
	run_async([this, alive, chrome, cdp, configured, scale] {
		std::string error, url;
		const auto found = find_chrome(configured);
		if (!found) error = "notfound";
		else {
			const fs::path profile = files::config_dir() / "browser-profile";
			url = chrome->start(*found, profile, error, scale);
			// another editor holds that profile: one of this process's own (removed when it ends)
			if (url.empty() && !chrome->cancelled()) {
				error.clear();
				chrome->remove_profile = true;
				url = chrome->start(*found, files::config_dir() / std::format("browser-profile-{}", static_cast<long long>(std::chrono::steady_clock::now().time_since_epoch().count() % 100000)), error, scale);
			}
			if (!url.empty() && !cdp->connect(url, error)) url.clear();
		}
		// the editor is closing (or closed): this browser ends here, never left behind
		if (alive.expired() || chrome->cancelled()) {
			cdp->close();
			chrome->stop();
			return;
		}
		post_ui([this, alive, chrome, cdp, url, error] {
			if (alive.expired()) {
				cdp->close();
				chrome->stop_later(0);
				return;
			}
			if (starting_ == chrome) starting_.reset();
			cdp_ = cdp;
			holder_chrome_ = chrome;
			on_started(url, error);
		});
	});
}

void Browser::on_started(const std::string& ws_url, const std::string& error) {
	if (ws_url.empty()) {
		state_ = State::Failed;
		failure_ = error;
		cdp_.reset();
		if (holder_chrome_) holder_chrome_->stop_later(0);
		holder_chrome_.reset();
		for (auto& t : tabs_) update_toolbar(*t);
		return;
	}
	state_ = State::Ready;
	std::weak_ptr<bool> alive = alive_;
	// (the socket's thread: it reaches the frames' pipes, nothing of the Browser but what it posts)
	cdp_->on_event([this, alive, pipes = pipes_](const std::string& method, const Json& params, const std::string& session) {
		if (method == "Page.screencastFrame") {
			// decoded on a worker, shown and acknowledged on the UI thread (browser/frames.hpp)
			if (auto pipe = pipes->find(session)) pipe->push_frame(params["data"].as_string(), params["sessionId"].as_int());
			return;
		}
		post_ui([this, alive, method, params, session] {
			if (!alive.expired()) on_event(method, params, session);
		});
	});
	cdp_->on_closed([this, alive, client = cdp_.get()] {
		post_ui([this, alive, client] {
			if (alive.expired() || state_ != State::Ready || cdp_.get() != client) return;
			state_ = State::Failed;
			failure_ = "The browser closed.";
			for (auto& t : tabs_) {
				set_session(t, {});
				t->target_id.clear();
				t->streaming = false;
				update_toolbar(*t);
			}
		});
	});
	cdp_->send("Target.setDiscoverTargets", Json::object({ { "discover", true } }));
	for (auto& t : tabs_) attach(t);
}

void Browser::stop_chrome() {
	// no frame reaches a tab any more; then the socket (its reader joined: it only hands frames
	// over, so that is at once), then the browser, on a thread of its own: closed by itself
	// (Browser.close), else ended (its whole process tree), the UI thread never waiting for it
	pipes_->clear();
	for (auto& t : tabs_) {
		if (t->pipe) t->pipe->reset();
		t->acks.clear();
		t->streaming = false;
	}
	if (cdp_) {
		cdp_->send("Browser.close");
		cdp_->close();
		cdp_.reset();
	}
	if (holder_chrome_) {
		auto chrome = holder_chrome_;
		holder_chrome_.reset();
		chrome->stop_later();
	}
	state_ = State::Off;
}

void Browser::set_session(const TabPtr& tab, const std::string& cdp_session) {
	if (!tab->cdp_session.empty()) pipes_->erase(tab->cdp_session);
	tab->cdp_session = cdp_session;
	if (tab->pipe) tab->pipe->reset();
	tab->acks.clear();
	if (!cdp_session.empty() && tab->pipe) pipes_->set(cdp_session, tab->pipe);
}

void Browser::attach(const TabPtr& tab) {
	if (!cdp_ || state_ != State::Ready || !tab->cdp_session.empty() || tab->attaching) return;
	tab->attaching = true;
	std::weak_ptr<Tab> weak = tab;
	std::weak_ptr<bool> alive = alive_;
	auto attach_to = [this, weak, alive](const std::string& target) {
		cdp_->send("Target.attachToTarget", Json::object({ { "targetId", target }, { "flatten", true } }),
			[this, weak, alive, target](const Json& result, const std::string& error) {
				const std::string session = result["sessionId"].as_string();
				post_ui([this, weak, alive, target, session, error] {
					TabPtr t = weak.lock();
					if (alive.expired() || !t) return;
					t->attaching = false;
					if (session.empty()) {
						app_.status("Browser: {}", error);
						return;
					}
					t->target_id = target;
					set_session(t, session);
					for (const char* domain : { "Page.enable", "Runtime.enable", "Network.enable", "Log.enable", "DOM.enable", "Overlay.enable" })
						send(t, domain);
					send(t, "Page.setInterceptFileChooserDialog", Json::object({ { "enabled", false } }));
					t->applied.clear();
					apply_viewport(t);
					if (!t->pending_url.empty()) {
						const std::string url = t->pending_url;
						t->pending_url.clear();
						navigate(t, url);
					}
					if (shown(*t)) set_streaming(t, true);
					update_toolbar(*t);
				});
			});
	};
	if (!tab->target_id.empty()) return attach_to(tab->target_id);
	cdp_->send("Target.createTarget", Json::object({ { "url", "about:blank" } }), [this, weak, alive, attach_to](const Json& result, const std::string& error) {
		const std::string target = result["targetId"].as_string();
		post_ui([this, weak, alive, target, error, attach_to] {
			TabPtr t = weak.lock();
			if (alive.expired() || !t) return;
			if (target.empty()) {
				t->attaching = false;
				app_.status("Browser: cannot open a page ({})", error);
				return;
			}
			attach_to(target);
		});
	});
}

void Browser::send(const TabPtr& tab, const std::string& method, Json params, std::function<void(const Json&, const std::string&)> reply) {
	if (!cdp_ || !tab || tab->cdp_session.empty()) {
		if (reply) reply(Json::object(), "the page is not ready");
		return;
	}
	cdp_->send(method, std::move(params), std::move(reply), tab->cdp_session);
}

Browser::TabPtr Browser::tab_of_session(const std::string& session) const {
	for (const auto& t : tabs_)
		if (!session.empty() && t->cdp_session == session) return t;
	return nullptr;
}

Browser::TabPtr Browser::tab_of_target(const std::string& target) const {
	for (const auto& t : tabs_)
		if (!target.empty() && t->target_id == target) return t;
	return nullptr;
}

// A picture (or acks) waits in the tab's pipe: the newest picture is uploaded (the texture updated
// in place when its size did not change), the frames consumed are acknowledged at the display's
// pace (Chrome sends the next one then: nothing queues anywhere).
void Browser::frame_ready(uint64_t id) {
	TabPtr t = tab_of(reinterpret_cast<void*>(static_cast<uintptr_t>(id)));
	if (!t || !t->pipe) return;
	FramePipe::Out out = t->pipe->take();
	if (out.frame && t->streaming) {
		// the decoder's own buffer goes to the texture as it is when nothing else needs it (the
		// pipe keeps a lossless picture a moment, to recognize Chrome's copy of it): no copy
		if (out.frame.use_count() == 1 && out.frame->owned && t->texture != R_INVALID_ID && Rtexture_is_valid(t->texture) &&
			out.frame->w == t->frame_w && out.frame->h == t->frame_h) {
			auto frame = std::const_pointer_cast<Frame>(out.frame);
			t->hide_timer.cancel();
			Rtexture_update_owned(t->texture, frame->owned.release(), frame->w, frame->h);
			if (t->view != R_INVALID_ID) Rwidget_invalidate(t->view);
		} else show_frame(*t, *out.frame);
		if (out.cast) {
			// the page moved: its lossless picture once it rests (JPEG blurs thin lines and colored
			// text); a page that never rests long (a caret blinking) gets them less and less often
			std::weak_ptr<Tab> weak = t;
			t->idle_timer.start(std::max(0.25, t->shot_at + t->shot_gap - now()), false, [this, weak] {
				if (TabPtr x = weak.lock()) refine(x);
			});
		}
	}
	if (out.hold && !t->held_timer.active()) {
		// a frame came while a picture is taken: shown anyway when the picture is late
		std::weak_ptr<Tab> weak = t;
		t->held_timer.start(0.1, false, [weak] {
			if (TabPtr x = weak.lock(); x && x->pipe) x->pipe->release_held();
		});
	}
	t->acks.insert(t->acks.end(), out.acks.begin(), out.acks.end());
	flush_acks(t);
}

void Browser::flush_acks(const TabPtr& t) {
	if (t->acks.empty() || t->cdp_session.empty()) return;
	// the display's rate while the page is being used (the window in front, a click, the wheel or
	// a key in it in the last 2 s: scrolling, typing), 30 frames a second when it is only looked
	// at, 15 when the editor is not the application in front: each frame costs Chrome a capture
	// and a JPEG, and the editor a decode, so an animation left on screen costs a fraction of it
	const bool active = app_.window() != R_INVALID_ID && Rwindow_is_active(app_.window());
	const bool used = active && now() - t->input_at < 2.0;
	const double interval = 1.0 / (used ? 60.0 : active ? 30.0 : 15.0);
	// one acknowledgement per interval (Chrome keeps a few frames in flight: each one acknowledged
	// lets one more come, so acknowledging them together would let them all come at once)
	const double wait = t->acked_at + interval - now();
	if (wait <= 0.001) {
		t->acked_at = now();
		send(t, "Page.screencastFrameAck", Json::object({ { "sessionId", t->acks.front() } }));
		t->acks.erase(t->acks.begin());
		if (t->acks.empty()) return;
	}
	std::weak_ptr<Tab> weak = t;
	if (!t->ack_timer.active()) t->ack_timer.start(std::max(0.001, t->acked_at + interval - now()), false, [this, weak] {
		if (TabPtr x = weak.lock()) flush_acks(x);
	});
}

void Browser::show_frame(Tab& t, const Frame& f) {
	t.hide_timer.cancel();
	if (t.texture != R_INVALID_ID && Rtexture_is_valid(t.texture) && f.w == t.frame_w && f.h == t.frame_h) {
		Rtexture_update(t.texture, f.pixels(), f.w, f.h); // in place
	} else {
		free_texture(t);
		t.texture = Rtexture_create_from_pixels(f.pixels(), f.w, f.h);
		t.filter = -1;
	}
	t.frame_w = f.w;
	t.frame_h = f.h;
	if (t.view != R_INVALID_ID) Rwidget_invalidate(t.view);
}

void Browser::free_texture(Tab& t) {
	if (t.texture != R_INVALID_ID && Rtexture_is_valid(t.texture)) Rtexture_destroy(t.texture);
	t.texture = R_INVALID_ID;
	t.frame_w = t.frame_h = 0;
	t.filter = -1;
}

void Browser::on_event(const std::string& method, const Json& params, const std::string& session) {
	if (session.empty()) {
		if (method == "Target.targetInfoChanged") {
			const Json& info = params["targetInfo"];
			if (TabPtr t = tab_of_target(info["targetId"].as_string())) {
				t->title = info["title"].as_string();
				if (!info["url"].as_string().empty()) t->url = info["url"].as_string();
				update_title(*t);
				update_toolbar(*t);
			}
		} else if (method == "Target.targetCreated") {
			// a page the tab opened (target=_blank, window.open): a tab of its own, of the same session
			const Json& info = params["targetInfo"];
			if (info["type"].as_string() != "page") return;
			TabPtr opener = tab_of_target(info["openerId"].as_string());
			if (!opener || tab_of_target(info["targetId"].as_string())) return;
			TabPtr t = create_tab(opener->session);
			if (!t) return;
			t->target_id = info["targetId"].as_string();
			show(*t);
			attach(t);
		} else if (method == "Target.targetDestroyed" || method == "Target.detachedFromTarget") {
			const std::string target = params["targetId"].as_string();
			if (TabPtr t = tab_of_target(target)) {
				set_session(t, {});
				t->target_id.clear();
				t->streaming = false;
			}
		}
		return;
	}
	TabPtr t = tab_of_session(session);
	if (!t) return;
	if (method == "Page.frameNavigated") {
		const Json& frame = params["frame"];
		if (!frame["parentId"].as_string().empty()) return;
		t->url = frame["url"].as_string();
		++t->page_load;
		t->requests.clear();
		settings_.remember(t->url);
		send(t, "Page.getNavigationHistory", Json::object(), [this, weak = std::weak_ptr<Tab>(t), alive = std::weak_ptr<bool>(alive_)](const Json& r, const std::string&) {
			post_ui([this, weak, alive, r] {
				TabPtr tab = weak.lock();
				if (alive.expired() || !tab) return;
				tab->history_entries = r["entries"].items();
				tab->history_index = r["currentIndex"].as_int();
				tab->can_back = tab->history_index > 0;
				tab->can_forward = tab->history_index + 1 < static_cast<int>(tab->history_entries.size());
				update_toolbar(*tab);
			});
		});
		update_toolbar(*t);
		update_strips();
	} else if (method == "Page.navigatedWithinDocument") {
		t->url = params["url"].as_string();
		update_toolbar(*t);
	} else if (method == "Page.frameStartedLoading") {
		t->loading = true;
		update_toolbar(*t);
	} else if (method == "Page.frameStoppedLoading" || method == "Page.loadEventFired") {
		t->loading = false;
		if (method == "Page.loadEventFired") {
			// a reload while (or right after) the session's agent worked: its edits did it (the dev server)
			t->reload_after_agent = !t->session.empty() && now() - t->agent_busy_at < 120.0;
			if (t->reload_after_agent) {
				const int load = t->page_load;
				std::weak_ptr<Tab> weak = t;
				// the errors of the reloaded page, a moment after it loaded
				reload_timer_.start(2.5, false, [this, weak, load] {
					TabPtr tab = weak.lock();
					if (!tab || tab->page_load != load || tab->notified_load == load) return;
					const int errors = tab->errors_now(), failures = tab->failures_now();
					if (errors + failures == 0) return;
					tab->notified_load = load;
					update_strips();
					if (settings_.notify_errors) {
						app_.toast().show(Toast::Kind::Error,
							std::format("The page reloaded after the agent's edits with {} console error{}{}", errors, errors == 1 ? "" : "s",
								failures ? std::format(" and {} failed request{}", failures, failures == 1 ? "" : "s") : std::string()),
							"Send to Session", [this, weak] {
								if (TabPtr x = weak.lock()) send_errors(x);
							},
							10.0);
					}
				});
			}
		}
		update_toolbar(*t);
	} else if (method == "Runtime.consoleAPICalled" || method == "Runtime.exceptionThrown" || method == "Log.entryAdded") {
		if (auto entry = console_entry(method, params)) {
			// a failed request shows as a console line too: counted once, as a failed request
			if (entry->level != "network") add_console(t, std::move(*entry));
		}
	} else if (method == "Network.requestWillBeSent") {
		const Json& req = params["request"];
		if (t->requests.size() > 2000) t->requests.clear();
		t->requests[params["requestId"].as_string()] = Json::object({ { "method", req["method"].as_string() }, { "url", req["url"].as_string() }, { "type", params["type"].as_string() } });
	} else if (method == "Network.responseReceived") {
		const Json& r = params["response"];
		const int status = r["status"].as_int();
		// a page without a favicon is not a failure worth telling
		if (status >= 400 && !r["url"].as_string().ends_with("/favicon.ico")) {
			const Json& req = t->requests[params["requestId"].as_string()];
			NetworkFailure f{ req["method"].as_string_or("GET"), r["url"].as_string(), std::format("{} {}", status, r["statusText"].as_string()), status,
				params["type"].as_string(), wall(), t->page_load };
			t->network.push_back(std::move(f));
			if (t->network.size() > kMaxNetwork) t->network.pop_front();
			update_strips();
		}
	} else if (method == "Network.loadingFailed") {
		if (params["canceled"].as_bool()) return;
		const Json& req = t->requests[params["requestId"].as_string()];
		NetworkFailure f{ req["method"].as_string_or("GET"), req["url"].as_string(), params["errorText"].as_string(), 0, params["type"].as_string(), wall(), t->page_load };
		if (f.url.empty() || f.url.starts_with("data:") || f.url.ends_with("/favicon.ico")) return;
		t->network.push_back(std::move(f));
		if (t->network.size() > kMaxNetwork) t->network.pop_front();
		update_strips();
	} else if (method == "Overlay.inspectNodeRequested") {
		picked(t, params["backendNodeId"].as_int());
	} else if (method == "Page.javascriptDialogOpening") {
		app_.status("Page {}: {}", params["type"].as_string(), params["message"].as_string());
		send(t, "Page.handleJavaScriptDialog", Json::object({ { "accept", params["type"].as_string() != "beforeunload" || true } }));
	}
}

// ---------------------------------------------------------------------------
//  Tabs
// ---------------------------------------------------------------------------

Browser::TabPtr Browser::create_tab(const std::string& session) {
	if (shut_down_) return nullptr;
	auto tab = std::make_shared<Tab>();
	tab->id = next_tab_id_++;
	tab->owner = this;
	tab->session = session;
	registry()[tab->id] = tab;
	FrameHooks hooks;
	hooks.decode = [](std::string_view base64, Frame& out) {
		auto bytes = session::base64_decode(base64);
		int w = 0, h = 0;
		uint8_t* pixels = bytes ? Rimage_decode(bytes->data(), bytes->size(), &w, &h) : nullptr;
		if (!pixels) return false;
		out.owned = std::unique_ptr<uint8_t, void (*)(uint8_t*)>(pixels, [](uint8_t* p) { Rpixels_free(p); }); // (no copy: see show_frame)
		out.w = w;
		out.h = h;
		return true;
	};
	hooks.run = [](std::function<void()> task) { run_async(std::move(task)); };
	hooks.ready = [this, alive = std::weak_ptr<bool>(alive_), id = tab->id] {
		post_ui([this, alive, id] {
			if (!alive.expired()) frame_ready(id);
		});
	};
	hooks.clock = [] { return now(); };
	tab->pipe = std::make_shared<FramePipe>(std::move(hooks));
	build_tab(*tab);
	if (tab->root == R_INVALID_ID) return nullptr;
	tabs_.push_back(tab);
	const DocumentManager& docs = app_.docs();
	const Rid tabs = docs.pane(docs.active_pane()).tabs;
	Rtab_view_add_tab(tabs, "Browser", tab->root);
	Rtab_view_set_tab_icon_text(tabs, tab->root, "\xF0\x9F\x8C\x90", 0.25f, 0.55f, 0.95f, 1.0f);
	if (!tick_.active()) tick_.start(0.5, true, [this] { tick(); });
	ensure_started();
	if (state_ == State::Ready) attach(tab);
	update_toolbar(*tab);
	update_title(*tab);
	update_strips();
	return tab;
}

void Browser::build_tab(Tab& tab) {
	const std::string xml = files::generic(app_.ui_dir() / "panels" / "browser.xml");
	tab.root = Rwidget_create_from_xml_file(xml.c_str());
	if (tab.root == R_INVALID_ID) return;
	const Rid r = tab.root;
	tab.url_input = find_widget(r, "browser.url");
	tab.back = find_widget(r, "browser.back");
	tab.forward = find_widget(r, "browser.forward");
	tab.reload = find_widget(r, "browser.reload");
	tab.pick = find_widget(r, "browser.pick");
	tab.errors = find_widget(r, "browser.errors");
	tab.device_button = find_widget(r, "browser.device");
	tab.zoom_button = find_widget(r, "browser.zoom");
	tab.session_button = find_widget(r, "browser.session");
	tab.external = find_widget(r, "browser.external");
	tab.menu_button = find_widget(r, "browser.menu");
	tab.suggest_box = find_widget(r, "browser.suggest.box");
	tab.suggest = find_widget(r, "browser.suggest");
	tab.empty = find_widget(r, "browser.empty");
	tab.empty_title = find_widget(r, "browser.empty.title");
	tab.empty_text = find_widget(r, "browser.empty.text");
	tab.download = find_widget(r, "browser.download");
	tab.retry = find_widget(r, "browser.retry");

	// Raven's callbacks get the tab's number, never a pointer: a tab gone (or the editor closing)
	// is found no more, and nothing happens, whatever the order things end in
	void* key = reinterpret_cast<void*>(static_cast<uintptr_t>(tab.id));
	tab.view = Rwidget_create(R_WIDGET_CUSTOM);
	Rwidget_set_focusable(tab.view, R_TRUE);
	Rcustom_set_paint_callback(tab.view, &Browser::on_paint, key);
	Rwidget_set_event_callback(tab.view, &Browser::on_view_event, key);
	Rwidget_add_child(find_widget(r, "browser.body"), tab.view);
	Rslot_set_fill(tab.view, 1.0f);
	Rwidget_set_destroy_callback(tab.root, &Browser::on_root_destroyed, key);

	auto click = [key](Rid button, RButtonClickedCallback cb) {
		if (button != R_INVALID_ID) Rbutton_set_clicked_callback(button, cb, key);
	};
#define TAB_OF(u)                \
	TabPtr t = Browser::tab_of(u); \
	if (!t) return;              \
	Browser* self = t->owner
	click(tab.back, [](Rid, void* u) {
		TAB_OF(u);
		self->send(t, "Page.goBack");
		if (t->history_index > 0)
			self->send(t, "Page.navigateToHistoryEntry", Json::object({ { "entryId", t->history_entries[static_cast<size_t>(t->history_index - 1)]["id"].as_int() } }));
	});
	click(tab.forward, [](Rid, void* u) {
		TAB_OF(u);
		if (t->history_index + 1 < static_cast<int>(t->history_entries.size()))
			self->send(t, "Page.navigateToHistoryEntry", Json::object({ { "entryId", t->history_entries[static_cast<size_t>(t->history_index + 1)]["id"].as_int() } }));
	});
	click(tab.reload, [](Rid, void* u) {
		TAB_OF(u);
		if (self->state_ == State::Failed) return self->ensure_started();
		self->send(t, "Page.reload", Json::object({ { "ignoreCache", (Rwindow_get_modifiers(self->app_.window()) & R_MOD_SHIFT) != 0 } }));
	});
	click(tab.pick, [](Rid, void* u) {
		TAB_OF(u);
		self->set_picker(t, !t->picker);
	});
	click(tab.errors, [](Rid, void* u) {
		TAB_OF(u);
		self->send_errors(t);
	});
	click(tab.device_button, [](Rid, void* u) {
		TAB_OF(u);
		self->open_device_menu(*t);
	});
	click(tab.zoom_button, [](Rid, void* u) {
		TAB_OF(u);
		self->menu_actions_.clear();
		if (self->menu_ != R_INVALID_ID && Rwidget_is_valid(self->menu_)) Rwidget_destroy(self->menu_);
		self->menu_ = Rwidget_create(R_WIDGET_MENU);
		std::weak_ptr<Tab> weak = t;
		for (float z : kZooms) {
			const Rid item = Rmenu_add_item(self->menu_, std::format("{:.0f}%", z * 100.0f).c_str());
			Rmenu_item_set_checkable(item, R_TRUE);
			Rmenu_item_set_checked(item, std::fabs(t->zoom - z) < 0.01f ? R_TRUE : R_FALSE);
			self->menu_actions_.push_back([self, weak, z] {
				if (TabPtr x = weak.lock()) {
					x->zoom = z;
					self->apply_viewport(x);
					self->update_toolbar(*x);
				}
			});
			Rwidget_set_user_handle(item, reinterpret_cast<void*>(self->menu_actions_.size() - 1));
			Rmenu_item_set_clicked_callback(item, [](Rid it, void* b) {
				auto* br = static_cast<Browser*>(b);
				const auto i = reinterpret_cast<uintptr_t>(Rwidget_get_user_handle(it));
				if (i < br->menu_actions_.size()) post_ui(br->menu_actions_[i]);
			}, self);
		}
		float x = 0, y = 0, w = 0, h = 0;
		Rwidget_get_rect(t->zoom_button, &x, &y, &w, &h);
		Rmenu_open(self->menu_, self->app_.window(), x, y + h);
	});
	click(tab.session_button, [](Rid, void* u) {
		TAB_OF(u);
		if (session::AgentView* v = self->session_view(*t)) {
			v->show();
			v->focus_composer();
		}
	});
	click(tab.external, [](Rid, void* u) {
		TAB_OF(u);
		(void)self;
		if (is_web_url(t->url)) Ropen_url(t->url.c_str());
	});
	click(tab.menu_button, [](Rid, void* u) {
		TAB_OF(u);
		self->open_menu(*t);
	});
	click(tab.download, [](Rid, void*) { Ropen_url(kChromeDownloadUrl); });
	click(tab.retry, [](Rid, void* u) {
		TAB_OF(u);
		self->ensure_started();
	});
	if (tab.url_input != R_INVALID_ID) {
		Rtext_input_set_committed_callback(tab.url_input, [](Rid, const char*, void* u) {
			TAB_OF(u);
			self->url_committed(*t);
		}, key);
		Rtext_input_set_changed_callback(tab.url_input, [](Rid, const char* text, void* u) {
			TAB_OF(u);
			self->url_changed(*t, text ? text : "");
		}, key);
	}
	if (tab.suggest != R_INVALID_ID) {
		Rlist_view_set_activated_callback(tab.suggest, [](Rid, int index, void* u) {
			TAB_OF(u);
			if (index < 0 || static_cast<size_t>(index) >= t->suggestions.size()) return;
			const std::string url = t->suggestions[static_cast<size_t>(index)];
			set_visible(t->suggest_box, false);
			self->navigate(t, url);
			Rwidget_focus(t->view);
		}, key);
	}
#undef TAB_OF
}

void Browser::on_root_destroyed(Rid, void* user_data) {
	TabPtr tab = tab_of(user_data);
	if (!tab) return; // gone already (or the editor is closing: Browser::shutdown ended the tabs)
	tab->root = R_INVALID_ID;
	tab->view = R_INVALID_ID;
	tab->url_input = R_INVALID_ID;
	Browser* self = tab->owner;
	const uint64_t id = tab->id;
	// (inside Raven's freeing of the widgets: the rest after it)
	std::weak_ptr<bool> alive = self->alive_;
	post_ui([self, id, alive] {
		if (!alive.expired()) self->forget(id);
	});
}

void Browser::forget(uint64_t id) {
	const auto it = std::find_if(tabs_.begin(), tabs_.end(), [id](const TabPtr& t) { return t->id == id; });
	if (it == tabs_.end()) return;
	TabPtr t = *it;
	*t->alive = false;
	// no frame for it any more, nothing decoded; its page closed; its timers and texture go with it
	if (!t->cdp_session.empty()) pipes_->erase(t->cdp_session);
	if (t->pipe) t->pipe->close();
	if (t->streaming && cdp_ && !t->cdp_session.empty()) cdp_->send("Page.stopScreencast", Json::object(), {}, t->cdp_session);
	if (cdp_ && !t->target_id.empty()) cdp_->send("Target.closeTarget", Json::object({ { "targetId", t->target_id } }));
	free_texture(*t);
	t->idle_timer.cancel();
	t->ack_timer.cancel();
	t->held_timer.cancel();
	t->hide_timer.cancel();
	t->resize_timer.cancel();
	const std::string session = t->session;
	tabs_.erase(it);
	if (!session.empty())
		if (session::AgentView* v = app_.sessions().session_view(session)) update_strip(*v, session);
	// the last tab gone: the browser goes too (nothing runs while no page is open)
	if (tabs_.empty()) {
		tick_.cancel();
		stop_chrome();
	}
}

bool Browser::shown(const Tab& tab) const {
	if (tab.root == R_INVALID_ID) return false;
	for (int i = 0; i < DocumentManager::kPanes; ++i) {
		const Rid tabs = app_.docs().pane(i).tabs;
		if (i == 1 && !app_.docs().split_visible()) continue;
		const int active = Rtab_view_get_active(tabs);
		if (active >= 0 && Rtab_view_get_tab(tabs, active) == tab.root) return true;
	}
	return false;
}

void Browser::show(const Tab& tab) {
	app_.docs().show_tab(tab.root);
}

Browser::TabPtr Browser::active_tab() const {
	TabPtr any;
	for (const auto& t : tabs_) {
		if (t->view != R_INVALID_ID && Rwidget_is_focused(t->view)) return t;
		if (shown(*t) && !any) any = t;
	}
	return any;
}

Browser::TabPtr Browser::tab_for(const std::string& session) const {
	if (!session.empty())
		for (const auto& t : tabs_)
			if (t->session == session) return t;
	if (TabPtr t = active_tab()) return t;
	return tabs_.empty() ? nullptr : tabs_.back();
}

std::string Browser::forwarded(const std::string& url) const {
	// a remote workspace: its localhost is the remote's, reached through the forwarded ports
	if (!files::is_remote(app_.workspace().current_root())) return url;
	const int port = local_port(url);
	if (port <= 0) return url;
	std::vector<std::pair<int, int>> forwards;
	for (const auto& f : app_.remote().ports().forwards()) forwards.emplace_back(f.remote_port, f.local_port);
	std::string out = rewrite_forwarded(url, forwards);
	if (out == url) {
		std::string error;
		if (app_.remote().ports().forward(port, 0, error, true)) {
			forwards.clear();
			for (const auto& f : app_.remote().ports().forwards()) forwards.emplace_back(f.remote_port, f.local_port);
			out = rewrite_forwarded(url, forwards);
		}
	}
	return out;
}

void Browser::open(const std::string& url, const std::string& session, bool focus) {
	TabPtr tab;
	if (!session.empty()) {
		for (const auto& t : tabs_)
			if (t->session == session) tab = t;
	} else if (!url.empty()) {
		// a link: the tab in front takes it, else a new one
		tab = active_tab();
	}
	if (!tab) tab = create_tab(session);
	if (!tab) return;
	if (focus) show(*tab);
	if (!url.empty()) navigate(tab, url);
	else if (tab->url.empty() || tab->url == "about:blank") {
		// a new tab: the URL field takes the keyboard, the last page as a start
		if (!settings_.history.empty() && tab->pending_url.empty()) {
			const std::string last = settings_.history.front();
			Rtext_input_set_text(tab->url_input, last.c_str());
			Rtext_input_select_all(tab->url_input);
		}
		if (focus) Rwidget_focus(tab->url_input);
	}
	update_strips();
}

void Browser::navigate(const TabPtr& tab, std::string url) {
	url = forwarded(normalize_typed_url(url));
	tab->url = url;
	update_toolbar(*tab);
	if (tab->cdp_session.empty()) {
		tab->pending_url = url;
		if (state_ != State::Ready) ensure_started();
		return;
	}
	send(tab, "Page.navigate", Json::object({ { "url", url } }), [this, weak = std::weak_ptr<Tab>(tab), alive = std::weak_ptr<bool>(alive_)](const Json& r, const std::string& error) {
		const std::string text = !error.empty() ? error : r["errorText"].as_string();
		if (text.empty()) return;
		post_ui([this, alive, weak, text] {
			if (!alive.expired()) app_.status("Browser: {}", text);
		});
	});
	settings_.remember(url);
	settings_.save();
	if (tab->view != R_INVALID_ID) Rwidget_focus(tab->view);
}

void Browser::update_title(Tab& tab) {
	if (tab.root == R_INVALID_ID) return;
	std::string title = !tab.title.empty() && tab.title != tab.url ? tab.title : tab.url;
	if (title.empty() || title == "about:blank") title = "Browser";
	title = shorten(title, 28);
	for (int i = 0; i < DocumentManager::kPanes; ++i) {
		const Rid tabs = app_.docs().pane(i).tabs;
		if (Rtab_view_find_tab(tabs, tab.root) >= 0) Rtab_view_set_tab_title(tabs, tab.root, title.c_str());
	}
}

void Browser::update_toolbar(Tab& tab) {
	if (tab.root == R_INVALID_ID) return;
	if (!tab.setting_url && tab.url_input != R_INVALID_ID && !Rwidget_is_focused(tab.url_input)) {
		tab.setting_url = true;
		Rtext_input_set_text(tab.url_input, tab.url == "about:blank" ? "" : tab.url.c_str());
		tab.setting_url = false;
	}
	Rwidget_set_enabled(tab.back, tab.can_back ? R_TRUE : R_FALSE);
	Rwidget_set_enabled(tab.forward, tab.can_forward ? R_TRUE : R_FALSE);
	set_class(tab.pick, "active", tab.picker);
	Rbutton_set_text(tab.pick, tab.picker ? "\xE2\x8C\x96 Picking\xE2\x80\xA6" : "\xE2\x8C\x96 Pick");
	Rbutton_set_text(tab.device_button, kDevices[tab.device].name);
	Rbutton_set_text(tab.zoom_button, std::format("{:.0f}%", tab.zoom * 100.0f).c_str());
	const int errors = tab.errors_now(), failures = tab.failures_now();
	set_visible(tab.errors, errors + failures > 0);
	if (errors + failures > 0) {
		std::string label = "\xE2\x9A\xA0 " + std::to_string(errors + failures);
		Rbutton_set_text(tab.errors, label.c_str());
		Rwidget_set_tooltip(tab.errors, std::format("{} console error{} · {} failed request{} — click to send them to {}", errors, errors == 1 ? "" : "s", failures,
			failures == 1 ? "" : "s", tab.session.empty() ? "the AI session in front" : "this tab's AI session").c_str());
	}
	set_visible(tab.session_button, !tab.session.empty());
	if (!tab.session.empty()) {
		std::string name = "session";
		if (session::AgentView* v = session_view(tab)) {
			(void)v;
			name = "AI session";
		}
		Rbutton_set_text(tab.session_button, ("\xE2\x9C\xA6 " + name).c_str());
	}
	const bool failed = state_ == State::Failed;
	set_visible(tab.empty, failed);
	if (failed) {
		const bool notfound = failure_ == "notfound";
		set_text(tab.empty_title, notfound ? "Chrome, Edge or Chromium is needed" : "The browser could not start");
		set_text(tab.empty_text, notfound ? "The embedded browser drives a Chromium-based browser installed on this computer (it runs hidden, with its own profile). "
											"Install Google Chrome, Microsoft Edge, Chromium or Brave, then try again. Nothing is downloaded by the editor."
										  : failure_);
		set_visible(tab.download, notfound);
	}
	if (tab.view != R_INVALID_ID) Rwidget_invalidate(tab.view);
}

void Browser::tick() {
	if (tabs_.empty()) {
		tick_.cancel();
		return;
	}
	for (const auto& t : tabs_) {
		// frames only for the tab in front
		const bool visible = shown(*t);
		if (visible != t->streaming && !t->cdp_session.empty()) set_streaming(t, visible);
		// no frame at all since the screencast started: Chrome did not count the page as in front
		// (headless, several pages): once more
		if (t->streaming && !t->cast_retried && t->pipe && now() - t->streamed_at > 2.0 && t->pipe->stats().frames == t->received_then) {
			t->cast_retried = true;
			set_streaming(t, false);
			set_streaming(t, true);
			t->cast_retried = true;
			t->hide_timer.cancel();
		}
		// when the session's agent works (its edits make the dev server reload the page)
		if (!t->session.empty())
			if (session::AgentView* v = app_.sessions().session_view(t->session); v && v->busy()) t->agent_busy_at = now();
	}
	update_strips();
	// ODIN_BROWSER_STATS=1: each tab's frames on stderr every 5 s (measurements)
	static const bool stats = std::getenv("ODIN_BROWSER_STATS") != nullptr;
	if (stats && static_cast<int>(now() * 2) % 10 == 0) test("stats");
	if (state_ == State::Ready && chrome_scale_ > 0 && std::fabs(page_scale() - chrome_scale_) > 0.01f) {
		if (!restart_timer_.active()) restart_timer_.start(1.0, false, [this] {
			if (state_ == State::Ready && std::fabs(page_scale() - chrome_scale_) > 0.01f) restart_chrome();
		});
	} else restart_timer_.cancel();
}

void Browser::layout_view(Tab& tab, float width, float height) {
	tab.view_w = width;
	tab.view_h = height;
	const Device& d = kDevices[tab.device];
	const float dsf = chrome_scale_ > 0 ? chrome_scale_ : page_scale();
	const Viewport v = fit_viewport(width, height, d.width, d.height, tab.zoom, dsf / window_scale());
	tab.rect_x = v.rect_x;
	tab.rect_y = v.rect_y;
	tab.rect_w = v.rect_w;
	tab.rect_h = v.rect_h;
	tab.css_w = v.css_w;
	tab.css_h = v.css_h;
	// the page is told only when what it is told changes (each time it lays itself out again and
	// the frames restart: told over and over, the page shakes)
	if (v.key(tab.device, dsf) == tab.applied || v.css_w < 50 || v.css_h < 50) return;
	// a resize settles before the page is told
	std::weak_ptr<Tab> weak;
	for (const auto& t : tabs_)
		if (t.get() == &tab) weak = t;
	tab.resize_timer.start(tab.applied.empty() ? 0.01 : 0.12, false, [this, weak] {
		if (TabPtr t = weak.lock()) apply_viewport(t);
	});
}

void Browser::apply_viewport(const TabPtr& tab) {
	if (tab->view_w <= 0 || tab->cdp_session.empty()) return;
	// the rect / CSS size for the current view, zoom and device (no new schedule from here)
	const Device& d = kDevices[tab->device];
	// the page renders at Chrome's own scale, always (another deviceScaleFactor makes Chrome resample,
	// and its screenshots then crop the screencast's frames); a zoom or a device scale the picture
	const float dsf = chrome_scale_ > 0 ? chrome_scale_ : page_scale();
	const Viewport v = fit_viewport(tab->view_w, tab->view_h, d.width, d.height, tab->zoom, dsf / window_scale());
	tab->rect_x = v.rect_x;
	tab->rect_y = v.rect_y;
	tab->rect_w = v.rect_w;
	tab->rect_h = v.rect_h;
	tab->css_w = v.css_w;
	tab->css_h = v.css_h;
	tab->resize_timer.cancel();
	const std::string key = v.key(tab->device, dsf);
	if (key == tab->applied || v.css_w < 50 || v.css_h < 50) return;
	tab->applied = key;
	tab->dsf = dsf;
	if (tab->pipe) tab->pipe->set_viewport(tab->css_w, tab->css_h);
	send(tab, "Emulation.setDeviceMetricsOverride",
		Json::object({ { "width", static_cast<int>(tab->css_w) }, { "height", static_cast<int>(tab->css_h) }, { "deviceScaleFactor", dsf },
			{ "mobile", kDevices[tab->device].mobile } }));
	send(tab, "Emulation.setTouchEmulationEnabled", Json::object({ { "enabled", kDevices[tab->device].mobile } }));
	if (tab->streaming) {
		tab->streaming = false;
		send(tab, "Page.stopScreencast");
		set_streaming(tab, true);
	}
}

void Browser::set_streaming(const TabPtr& tab, bool on) {
	if (tab->streaming == on || tab->cdp_session.empty()) return;
	tab->streaming = on;
	tab->idle_timer.cancel();
	tab->held_timer.cancel();
	tab->ack_timer.cancel();
	tab->acks.clear();
	if (tab->pipe) tab->pipe->reset(); // what was on its way is of the screencast before
	if (!on) {
		send(tab, "Page.stopScreencast");
		// out of sight a while: its picture's memory goes (the next frame comes when it is shown)
		std::weak_ptr<Tab> weak = tab;
		tab->hide_timer.start(5.0, false, [this, weak] {
			if (TabPtr t = weak.lock(); t && !t->streaming) free_texture(*t);
		});
		return;
	}
	tab->hide_timer.cancel();
	tab->streamed_at = now();
	tab->received_then = tab->pipe ? tab->pipe->stats().frames : 0;
	tab->cast_retried = false;
	// headless Chrome sends the frames of the page in front only (another tab's page may be)
	if (cdp_ && !tab->target_id.empty()) cdp_->send("Target.activateTarget", Json::object({ { "targetId", tab->target_id } }));
	// frames of the page's own pixels (never shrunk: maxWidth / maxHeight are its size at its scale)
	send(tab, "Page.startScreencast",
		Json::object({ { "format", "jpeg" }, { "quality", 90 }, { "maxWidth", static_cast<int>(std::ceil(tab->css_w * tab->dsf)) },
			{ "maxHeight", static_cast<int>(std::ceil(tab->css_h * tab->dsf)) }, { "everyNthFrame", 1 } }));
	// a page that does not change sends no frame: its picture now, once
	tab->shot_cast = -1;
	refine(tab);
}

// The page's lossless picture (PNG: JPEG blurs thin lines and colored text, its color at half
// resolution): once per rest, only when a frame was shown since the last one, and never more
// often than shot_gap (doubled while the page keeps changing a little: a caret blinking).
void Browser::refine(const TabPtr& tab) {
	tab->idle_timer.cancel();
	if (!tab->streaming || tab->cdp_session.empty() || !tab->pipe) return;
	const int cast = tab->pipe->cast_frames();
	if (cast == tab->shot_cast) return; // nothing changed since the last one
	const int shot = tab->pipe->begin_shot();
	if (shot == 0) return; // one on its way
	const double t = now();
	tab->shot_gap = t - tab->shot_at > 5.0 ? 1.0 : std::min(4.0, tab->shot_gap * 2.0);
	tab->shot_at = t;
	tab->shot_cast = cast;
	std::weak_ptr<FramePipe> pipe = tab->pipe;
	send(tab, "Page.captureScreenshot", Json::object({ { "format", "png" }, { "optimizeForSpeed", true } }), [pipe, shot](const Json& r, const std::string&) {
		// (no picture: the frame held meanwhile is shown)
		if (auto p = pipe.lock()) p->push_shot(r["data"].as_string(), shot);
	});
}

float Browser::window_scale() const { return app_.window() != R_INVALID_ID ? Rwindow_get_scale(app_.window()) : 1.0f; }

float Browser::page_scale() const { return device_scale(window_scale(), Rget_ui_scale()); }

void Browser::restart_chrome() {
	// the pages open again at the new scale (their URL; what a form held is lost)
	for (auto& t : tabs_) {
		if (t->pending_url.empty()) t->pending_url = t->url;
		t->idle_timer.cancel();
		t->held_timer.cancel();
		t->ack_timer.cancel();
		t->target_id.clear();
		set_session(t, {});
		t->attaching = false;
		t->streaming = false;
		t->applied.clear();
	}
	stop_chrome();
	ensure_started();
}

// ---------------------------------------------------------------------------
//  The view: painting and input
// ---------------------------------------------------------------------------

void Browser::on_paint(Rid, RPainter* painter, float width, float height, void* user_data) {
	if (TabPtr tab = tab_of(user_data)) tab->owner->paint(*tab, painter, width, height);
}

void Browser::paint(Tab& tab, RPainter* painter, float width, float height) {
	if (std::fabs(width - tab.view_w) > 0.5f || std::fabs(height - tab.view_h) > 0.5f || tab.applied.empty()) layout_view(tab, width, height);
	// the tab painted: it is in front (the tick stops frames once it is not)
	if (!tab.streaming && !tab.cdp_session.empty()) {
		for (const auto& t : tabs_)
			if (t.get() == &tab) post_ui([this, weak = std::weak_ptr<Tab>(t)] {
				if (TabPtr x = weak.lock(); x && shown(*x)) set_streaming(x, true);
			});
	}
	if (kDevices[tab.device].width != 0) Rdraw_rect(painter, 0, 0, width, height, 0, 0.5f, 0.5f, 0.5f, 0.10f);
	if (tab.texture != R_INVALID_ID && Rtexture_is_valid(tab.texture)) {
		if (kDevices[tab.device].width != 0) Rdraw_rect(painter, tab.rect_x - 1, tab.rect_y - 1, tab.rect_w + 2, tab.rect_h + 2, 4, 0.5f, 0.5f, 0.5f, 0.35f);
		// rendered for these very pixels: texel for pixel, nothing resampled (else a zoom or a device: scaled)
		const bool native = tab.device == 0 && std::fabs(tab.zoom - 1.0f) < 0.001f && frame_native(tab.frame_w, tab.frame_h, tab.css_w, tab.css_h, tab.dsf) &&
			std::fabs(tab.rect_w * window_scale() - tab.css_w * tab.dsf) <= 1.0f;
		const FrameFilter f = frame_filter(native, tab.frame_w, tab.frame_h, tab.rect_w, tab.rect_h, window_scale());
		const int filter = f == FrameFilter::Pixels ? R_FILTER_NEAREST : f == FrameFilter::Mipmap ? R_FILTER_MIPMAP : R_FILTER_LINEAR;
		if (filter != tab.filter) {
			Rtexture_set_filter(tab.texture, static_cast<RFilterType>(filter));
			tab.filter = filter;
		}
		if (native) Rdraw_image_pixels(painter, tab.texture, tab.rect_x, tab.rect_y, 1, 1, 1, 1);
		else Rdraw_image(painter, tab.texture, tab.rect_x, tab.rect_y, tab.rect_w, tab.rect_h, 1, 1, 1, 1);
	} else if (state_ != State::Failed) {
		Rdraw_rect(painter, tab.rect_x, tab.rect_y, tab.rect_w, tab.rect_h, 0, 1, 1, 1, 1);
		const char* text = state_ == State::Starting ? "Starting the browser\xE2\x80\xA6" : tab.url.empty() ? "Type a URL above (localhost:4200)" : "Loading\xE2\x80\xA6";
		Rdraw_text(painter, R_INVALID_ID, 13.0f, tab.rect_x + 20, tab.rect_y + 20, text, 0.45f, 0.45f, 0.48f, 1.0f);
	}
	if (tab.loading) Rdraw_rect(painter, 0, 0, width * 0.35f, 2.0f, 0, 0.25f, 0.55f, 0.95f, 0.9f);
	if (tab.picker) Rdraw_rect(painter, 0, 0, width, 2.0f, 0, 0.95f, 0.55f, 0.15f, 0.9f);
}

int Browser::on_view_event(Rid, const REvent* event, void* user_data) {
	TabPtr tab = tab_of(user_data);
	if (!tab || !event) return R_FALSE;
	if (event->type != R_EVENT_MOUSE_MOVE || std::string_view(tab->pressed) != "none") tab->input_at = now();
	return tab->owner->handle(*tab, *event) ? R_TRUE : R_FALSE;
}

bool Browser::to_page(const Tab& tab, float x, float y, double& px, double& py) const {
	if (tab.rect_w <= 0 || tab.rect_h <= 0) return false;
	px = (x - tab.rect_x) * tab.css_w / tab.rect_w;
	py = (y - tab.rect_y) * tab.css_h / tab.rect_h;
	return px >= 0 && py >= 0 && px <= tab.css_w && py <= tab.css_h;
}

void Browser::mouse(Tab& tab, const char* type, const REvent& event, const char* button, int clicks) {
	double x = 0, y = 0;
	const bool inside = to_page(tab, event.local_x, event.local_y, x, y);
	if (!inside && std::string_view(type) == "mousePressed") return;
	x = std::clamp(x, 0.0, tab.css_w);
	y = std::clamp(y, 0.0, tab.css_h);
	TabPtr t;
	for (const auto& p : tabs_)
		if (p.get() == &tab) t = p;
	if (!t) return;
	const int buttons = std::string_view(tab.pressed) == "left" ? 1 : std::string_view(tab.pressed) == "right" ? 2 : std::string_view(tab.pressed) == "middle" ? 4 : 0;
	Json params = Json::object({ { "type", type }, { "x", x }, { "y", y }, { "modifiers", cdp_modifiers(event.modifiers) }, { "button", button },
		{ "buttons", buttons }, { "clickCount", clicks } });
	if (std::string_view(type) == "mouseMoved") {
		// one move in flight at a time: the newest waits, the ones between are dropped
		if (tab.move_in_flight) {
			tab.move_pending = std::move(params);
			return;
		}
		tab.move_in_flight = true;
		std::weak_ptr<Tab> weak = t;
		std::weak_ptr<bool> alive = alive_;
		std::function<void(const Json&, const std::string&)> done;
		done = [this, weak, alive](const Json&, const std::string&) {
			post_ui([this, weak, alive] {
				TabPtr x = weak.lock();
				if (alive.expired() || !x) return;
				x->move_in_flight = false;
				if (x->move_pending) {
					Json next = std::move(*x->move_pending);
					x->move_pending.reset();
					x->move_in_flight = true;
					send(x, "Input.dispatchMouseEvent", std::move(next), [weak, alive](const Json&, const std::string&) {
						post_ui([weak, alive] {
							if (TabPtr y = weak.lock(); y && !alive.expired()) y->move_in_flight = false;
						});
					});
				}
			});
		};
		send(t, "Input.dispatchMouseEvent", std::move(params), done);
		if (!tab.picker) query_cursor(t, x, y);
		return;
	}
	send(t, "Input.dispatchMouseEvent", std::move(params));
}

void Browser::query_cursor(const TabPtr& tab, double x, double y) {
	if (tab->cursor_busy || now() - tab->cursor_at < 0.12) return;
	tab->cursor_busy = true;
	tab->cursor_at = now();
	const std::string expr = std::format("(() => {{ const e = document.elementFromPoint({}, {}); return e ? getComputedStyle(e).cursor : ''; }})()", x, y);
	std::weak_ptr<Tab> weak = tab;
	std::weak_ptr<bool> alive = alive_;
	send(tab, "Runtime.evaluate", Json::object({ { "expression", expr }, { "returnByValue", true } }), [weak, alive](const Json& r, const std::string&) {
		const std::string cursor = r["result"]["value"].as_string();
		post_ui([weak, alive, cursor] {
			TabPtr t = weak.lock();
			if (alive.expired() || !t) return;
			t->cursor_busy = false;
			const RCursor c = cursor == "pointer" ? R_CURSOR_HAND : cursor == "text" ? R_CURSOR_IBEAM : cursor == "crosshair" ? R_CURSOR_CROSSHAIR
				: cursor == "move" || cursor == "grab" ? R_CURSOR_MOVE : cursor == "not-allowed" ? R_CURSOR_NOT_ALLOWED : R_CURSOR_ARROW;
			if (c != t->cursor && t->view != R_INVALID_ID) {
				t->cursor = c;
				Rwidget_set_cursor(t->view, c);
			}
		});
	});
}

bool Browser::handle(Tab& tab, const REvent& event) {
	switch (event.type) {
	case R_EVENT_MOUSE_DOWN: {
		Rwidget_focus(tab.view);
		set_visible(tab.suggest_box, false);
		const char* button = event.button == R_MOUSE_RIGHT ? "right" : event.button == R_MOUSE_MIDDLE ? "middle" : "left";
		tab.pressed = button;
		tab.clicks = std::max(1, event.clicks);
		mouse(tab, "mousePressed", event, button, tab.clicks);
		return true;
	}
	case R_EVENT_MOUSE_UP: {
		const char* button = tab.pressed;
		tab.pressed = "none";
		if (std::string_view(button) == "none") return false;
		mouse(tab, "mouseReleased", event, button, tab.clicks);
		return true;
	}
	case R_EVENT_MOUSE_MOVE: mouse(tab, "mouseMoved", event, tab.pressed, 0); return true;
	case R_EVENT_MOUSE_WHEEL: {
		double x = 0, y = 0;
		to_page(tab, event.local_x, event.local_y, x, y);
		const double unit = event.wheel_precise ? 1.0 : 100.0 / 48.0;
		const double scale = tab.css_w / std::max(1.0f, tab.rect_w);
		double dx = -event.wheel_x * 48.0 * unit * scale, dy = -event.wheel_y * 48.0 * unit * scale;
		if ((event.modifiers & R_MOD_SHIFT) && dx == 0) std::swap(dx, dy);
		for (const auto& p : tabs_)
			if (p.get() == &tab)
				send(p, "Input.dispatchMouseEvent",
					Json::object({ { "type", "mouseWheel" }, { "x", std::clamp(x, 0.0, tab.css_w) }, { "y", std::clamp(y, 0.0, tab.css_h) }, { "deltaX", dx }, { "deltaY", dy },
						{ "modifiers", cdp_modifiers(event.modifiers) } }));
		return true;
	}
	case R_EVENT_KEY_DOWN:
	case R_EVENT_TEXT: return handle_key(tab, event);
	case R_EVENT_KEY_UP: return special_key(event.key) != nullptr;
	default: return false;
	}
}

bool Browser::handle_key(Tab& tab, const REvent& event) {
	TabPtr t;
	for (const auto& p : tabs_)
		if (p.get() == &tab) t = p;
	if (!t) return false;
	const Ruint m = event.modifiers;
	const bool mod = (m & kMod) != 0, shift = (m & R_MOD_SHIFT) != 0;
	if (event.type == R_EVENT_TEXT) {
		if (event.codepoint < 0x20 || event.codepoint == 0x7F || (event.codepoint >= 0xF700 && event.codepoint <= 0xF8FF)) return true;
		if (mod || (m & R_MOD_CTRL)) return true;
		const std::string ch = utf8(event.codepoint);
		const int vk = event.codepoint < 128 && std::isalnum(static_cast<int>(event.codepoint)) ? std::toupper(static_cast<int>(event.codepoint)) : 0;
		send(t, "Input.dispatchKeyEvent", Json::object({ { "type", "keyDown" }, { "text", ch }, { "unmodifiedText", ch }, { "key", ch }, { "windowsVirtualKeyCode", vk },
			{ "modifiers", cdp_modifiers(m) } }));
		send(t, "Input.dispatchKeyEvent", Json::object({ { "type", "keyUp" }, { "key", ch }, { "windowsVirtualKeyCode", vk }, { "modifiers", cdp_modifiers(m) } }));
		return true;
	}
	// the browser's own keys
	if (mod && shift && event.key == R_KEY_C) {
		set_picker(t, !t->picker);
		return true;
	}
	if (event.key == R_KEY_ESCAPE && t->picker) {
		set_picker(t, false);
		return true;
	}
	if ((mod && event.key == R_KEY_R) || event.key == R_KEY_F5) {
		send(t, "Page.reload", Json::object({ { "ignoreCache", shift } }));
		return true;
	}
	if (mod && event.key == R_KEY_L) {
		Rwidget_focus(t->url_input);
		Rtext_input_select_all(t->url_input);
		return true;
	}
	if (mod && (event.key == R_KEY_LEFT_BRACKET || event.key == R_KEY_RIGHT_BRACKET)) {
		const int to = t->history_index + (event.key == R_KEY_LEFT_BRACKET ? -1 : 1);
		if (to >= 0 && to < static_cast<int>(t->history_entries.size()))
			send(t, "Page.navigateToHistoryEntry", Json::object({ { "entryId", t->history_entries[static_cast<size_t>(to)]["id"].as_int() } }));
		return true;
	}
	if (mod && (event.key == R_KEY_EQUAL || event.key == R_KEY_MINUS || event.key == R_KEY_0)) {
		float z = 1.0f;
		if (event.key != R_KEY_0) {
			const float* begin = std::begin(kZooms);
			const float* at = std::min_element(begin, std::end(kZooms), [&](float a, float b) { return std::fabs(a - t->zoom) < std::fabs(b - t->zoom); });
			const long i = std::clamp<long>((at - begin) + (event.key == R_KEY_EQUAL ? 1 : -1), 0, static_cast<long>(std::size(kZooms)) - 1);
			z = kZooms[i];
		}
		t->zoom = z;
		apply_viewport(t);
		update_toolbar(*t);
		return true;
	}
	// editing commands: the page's own clipboard is not the system's
	if (mod && !shift && event.key == R_KEY_V) {
		if (const char* text = Rclipboard_get_text(); text && *text) send(t, "Input.insertText", Json::object({ { "text", text } }));
		return true;
	}
	if (mod && (event.key == R_KEY_C || event.key == R_KEY_X)) {
		const bool cut = event.key == R_KEY_X;
		std::weak_ptr<Tab> weak = t;
		std::weak_ptr<bool> alive = alive_;
		send(t, "Runtime.evaluate",
			Json::object({ { "expression", "(() => { const a = document.activeElement; if (a && (a.tagName === 'INPUT' || a.tagName === 'TEXTAREA')) return a.value.substring(a.selectionStart, a.selectionEnd); return String(getSelection()); })()" },
				{ "returnByValue", true } }),
			[this, weak, alive, cut](const Json& r, const std::string&) {
				const std::string text = r["result"]["value"].as_string();
				post_ui([this, weak, alive, cut, text] {
					TabPtr x = weak.lock();
					if (alive.expired() || !x) return;
					if (!text.empty()) Rclipboard_set_text(text.c_str());
					if (cut) send(x, "Input.dispatchKeyEvent", Json::object({ { "type", "rawKeyDown" }, { "key", "Delete" }, { "code", "Delete" }, { "windowsVirtualKeyCode", 46 }, { "commands", Json::array({ "delete" }) } }));
				});
			});
		return true;
	}
	if (mod && (event.key == R_KEY_A || event.key == R_KEY_Z)) {
		const char* command = event.key == R_KEY_A ? "selectAll" : shift ? "redo" : "undo";
		const char* key = event.key == R_KEY_A ? "a" : "z";
		send(t, "Input.dispatchKeyEvent", Json::object({ { "type", "rawKeyDown" }, { "key", key }, { "code", event.key == R_KEY_A ? "KeyA" : "KeyZ" },
			{ "windowsVirtualKeyCode", static_cast<int>(event.key) }, { "modifiers", cdp_modifiers(m) }, { "commands", Json::array({ command }) } }));
		send(t, "Input.dispatchKeyEvent", Json::object({ { "type", "keyUp" }, { "key", key }, { "windowsVirtualKeyCode", static_cast<int>(event.key) }, { "modifiers", cdp_modifiers(m) } }));
		return true;
	}
	// the editor's shortcuts (Mod+W, Mod+P...) stay the editor's
	if (mod) return false;
	if (const KeyInfo* k = special_key(event.key)) {
		Json down = Json::object({ { "type", k->text ? "keyDown" : "rawKeyDown" }, { "key", k->key }, { "code", k->code }, { "windowsVirtualKeyCode", k->vk },
			{ "modifiers", cdp_modifiers(m) } });
		if (k->text) down.set("text", k->text);
		send(t, "Input.dispatchKeyEvent", std::move(down));
		send(t, "Input.dispatchKeyEvent", Json::object({ { "type", "keyUp" }, { "key", k->key }, { "code", k->code }, { "windowsVirtualKeyCode", k->vk }, { "modifiers", cdp_modifiers(m) } }));
		return true;
	}
	// Ctrl / Alt with a letter (not text): the page sees the key
	if ((m & (R_MOD_CTRL | R_MOD_ALT)) && event.key >= R_KEY_A && event.key <= R_KEY_Z) {
		const std::string key(1, static_cast<char>('a' + (event.key - R_KEY_A)));
		send(t, "Input.dispatchKeyEvent", Json::object({ { "type", "rawKeyDown" }, { "key", key }, { "code", "Key" + std::string(1, static_cast<char>(event.key)) },
			{ "windowsVirtualKeyCode", static_cast<int>(event.key) }, { "modifiers", cdp_modifiers(m) } }));
		send(t, "Input.dispatchKeyEvent", Json::object({ { "type", "keyUp" }, { "key", key }, { "windowsVirtualKeyCode", static_cast<int>(event.key) }, { "modifiers", cdp_modifiers(m) } }));
		return true;
	}
	// printable keys come as text (R_EVENT_TEXT): taken here so no shortcut fires
	return event.key != R_KEY_UNKNOWN && event.key < R_KEY_ESCAPE;
}

// ---------------------------------------------------------------------------
//  The toolbar
// ---------------------------------------------------------------------------

void Browser::url_committed(Tab& tab) {
	const char* text = Rtext_input_get_text(tab.url_input);
	set_visible(tab.suggest_box, false);
	for (const auto& t : tabs_)
		if (t.get() == &tab) navigate(t, text ? text : "");
}

void Browser::url_changed(Tab& tab, const std::string& text) {
	if (tab.setting_url || tab.suggest == R_INVALID_ID) return;
	tab.suggestions = complete_url(settings_.history, text, 8);
	if (!tab.suggestions.empty() && tab.suggestions.front() == text) tab.suggestions.clear();
	Rlist_view_clear_items(tab.suggest);
	for (const std::string& s : tab.suggestions) Rlist_view_add_item(tab.suggest, s.c_str());
	set_visible(tab.suggest_box, !tab.suggestions.empty());
}

void Browser::open_device_menu(Tab& tab) {
	menu_actions_.clear();
	if (menu_ != R_INVALID_ID && Rwidget_is_valid(menu_)) Rwidget_destroy(menu_);
	menu_ = Rwidget_create(R_WIDGET_MENU);
	std::weak_ptr<Tab> weak;
	for (const auto& t : tabs_)
		if (t.get() == &tab) weak = t;
	for (int i = 0; i < static_cast<int>(std::size(kDevices)); ++i) {
		const Device& d = kDevices[i];
		const std::string label = d.width ? std::format("{}  ({}×{})", d.name, d.width, d.height) : std::string(d.name) + "  (fits the tab)";
		const Rid item = Rmenu_add_item(menu_, label.c_str());
		Rmenu_item_set_checkable(item, R_TRUE);
		Rmenu_item_set_checked(item, tab.device == i ? R_TRUE : R_FALSE);
		menu_actions_.push_back([this, weak, i] {
			if (TabPtr t = weak.lock()) {
				t->device = i;
				apply_viewport(t);
				update_toolbar(*t);
			}
		});
		Rwidget_set_user_handle(item, reinterpret_cast<void*>(menu_actions_.size() - 1));
		Rmenu_item_set_clicked_callback(item, [](Rid it, void* b) {
			auto* br = static_cast<Browser*>(b);
			const auto idx = reinterpret_cast<uintptr_t>(Rwidget_get_user_handle(it));
			if (idx < br->menu_actions_.size()) post_ui(br->menu_actions_[idx]);
		}, this);
	}
	float x = 0, y = 0, w = 0, h = 0;
	Rwidget_get_rect(tab.device_button, &x, &y, &w, &h);
	Rmenu_open(menu_, app_.window(), x, y + h);
}

void Browser::open_menu(Tab& tab) {
	menu_actions_.clear();
	if (menu_ != R_INVALID_ID && Rwidget_is_valid(menu_)) Rwidget_destroy(menu_);
	menu_ = Rwidget_create(R_WIDGET_MENU);
	std::weak_ptr<Tab> weak;
	for (const auto& t : tabs_)
		if (t.get() == &tab) weak = t;
	auto add = [this](const std::string& text, bool checked, bool checkable, std::function<void()> action) {
		const Rid item = Rmenu_add_item(menu_, text.c_str());
		if (checkable) {
			Rmenu_item_set_checkable(item, R_TRUE);
			Rmenu_item_set_checked(item, checked ? R_TRUE : R_FALSE);
		}
		menu_actions_.push_back(std::move(action));
		Rwidget_set_user_handle(item, reinterpret_cast<void*>(menu_actions_.size() - 1));
		Rmenu_item_set_clicked_callback(item, [](Rid it, void* b) {
			auto* br = static_cast<Browser*>(b);
			const auto idx = reinterpret_cast<uintptr_t>(Rwidget_get_user_handle(it));
			if (idx < br->menu_actions_.size()) post_ui(br->menu_actions_[idx]);
		}, this);
	};
	session::AgentView* front = app_.sessions().focus_view();
	if (front && front->key() != tab.session)
		add("Link to the AI Session in Front", false, false, [this, weak, key = front->key()] {
			if (TabPtr t = weak.lock()) {
				t->session = key;
				update_toolbar(*t);
				update_strips();
			}
		});
	if (!tab.session.empty())
		add("Unlink from Its AI Session", false, false, [this, weak] {
			if (TabPtr t = weak.lock()) {
				const std::string old = t->session;
				t->session.clear();
				update_toolbar(*t);
				if (session::AgentView* v = app_.sessions().session_view(old)) update_strip(*v, old);
			}
		});
	add("Send Console Errors to the Session", false, false, [this, weak] {
		if (TabPtr t = weak.lock()) send_errors(t);
	});
	Rmenu_add_separator(menu_);
	add("Open Links in: Automatic (localhost here, others outside)", settings_.links == LinkMode::Auto, true, [this] {
		settings_.links = LinkMode::Auto;
		settings_.save();
	});
	add("Open Links in: Embedded Browser", settings_.links == LinkMode::Internal, true, [this] {
		settings_.links = LinkMode::Internal;
		settings_.save();
	});
	add("Open Links in: System Browser", settings_.links == LinkMode::External, true, [this] {
		settings_.links = LinkMode::External;
		settings_.save();
	});
	Rmenu_add_separator(menu_);
	add("Reload on Save", settings_.reload_on_save, true, [this] {
		settings_.reload_on_save = !settings_.reload_on_save;
		settings_.save();
	});
	add("Notify About Errors After the Agent's Edits", settings_.notify_errors, true, [this] {
		settings_.notify_errors = !settings_.notify_errors;
		settings_.save();
	});
	add("Let Agents Control the Browser (click, type)", settings_.agents_control, true, [this] {
		settings_.agents_control = !settings_.agents_control;
		settings_.save();
		app_.status(settings_.agents_control ? "Agents may click and type in the browser (browser_click, browser_type)." : "Agents may only look at the browser and navigate.");
	});
	Rmenu_add_separator(menu_);
	add("Clear Console and Requests", false, false, [this, weak] {
		if (TabPtr t = weak.lock()) {
			t->console.clear();
			t->network.clear();
			update_toolbar(*t);
			update_strips();
		}
	});
	add("Clear Browsing History", false, false, [this] {
		settings_.history.clear();
		settings_.save();
	});
	float x = 0, y = 0, w = 0, h = 0;
	Rwidget_get_rect(tab.menu_button, &x, &y, &w, &h);
	Rmenu_open(menu_, app_.window(), x + w - 300, y + h);
}

// ---------------------------------------------------------------------------
//  The picker
// ---------------------------------------------------------------------------

void Browser::set_picker(const TabPtr& tab, bool on) {
	tab->picker = on;
	if (on) {
		send(tab, "Overlay.hideHighlight");
		send(tab, "Overlay.setInspectMode", Json::object({ { "mode", "searchForNode" }, { "highlightConfig", highlight_config() } }));
		if (tab->view != R_INVALID_ID) {
			Rwidget_set_cursor(tab->view, R_CURSOR_CROSSHAIR);
			Rwidget_focus(tab->view);
		}
		app_.status("Pick an element: click it in the page (Esc cancels).");
	} else {
		send(tab, "Overlay.setInspectMode", Json::object({ { "mode", "none" }, { "highlightConfig", highlight_config() } }));
		if (tab->view != R_INVALID_ID) Rwidget_set_cursor(tab->view, R_CURSOR_ARROW);
		tab->cursor = R_CURSOR_ARROW;
	}
	update_toolbar(*tab);
}

void Browser::picked(const TabPtr& tab, int backend_node) {
	set_picker(tab, false);
	// the element stays highlighted in the page (and in the screenshot the composer gets)
	send(tab, "Overlay.highlightNode", Json::object({ { "backendNodeId", backend_node }, { "highlightConfig", highlight_config() } }));
	app_.status("Reading the element\xE2\x80\xA6");
	std::weak_ptr<Tab> weak = tab;
	std::weak_ptr<bool> alive = alive_;
	inspect_node(cdp_, tab->cdp_session, Json::object({ { "backendNodeId", backend_node } }), true, [this, weak, alive](std::optional<PickedElement> e, std::string error) {
		post_ui([this, weak, alive, e = std::move(e), error]() mutable {
			TabPtr t = weak.lock();
			if (alive.expired() || !t) return;
			if (!e) {
				app_.status("Browser: {}", error);
				return;
			}
			deliver_pick(t, std::move(*e));
		});
	});
}

session::AgentView* Browser::session_view(const Tab& tab) const {
	if (!tab.session.empty())
		if (session::AgentView* v = app_.sessions().session_view(tab.session); v && v->valid()) return v;
	return nullptr;
}

std::vector<std::string> Browser::source_roots(const Tab& tab) const {
	std::vector<std::string> roots;
	if (session::AgentView* v = session_view(tab)) roots.push_back(files::generic(v->session().cwd()));
	else if (session::AgentView* f = app_.sessions().focus_view()) roots.push_back(files::generic(f->session().cwd()));
	for (const auto& r : app_.workspace().roots().list()) {
		const std::string p = files::generic(r.path);
		// a root inside another one is searched with it
		bool inside = false;
		for (const std::string& q : roots) inside = inside || p == q || p.starts_with(q + "/");
		if (!inside) roots.push_back(p);
	}
	std::erase_if(roots, [](const std::string& r) { return r.empty(); });
	return roots;
}

void Browser::deliver_pick(const TabPtr& tab, PickedElement element) {
	// the workspace through each root's Host (a remote workspace is searched where its files are)
	WorkspaceIo io;
	io.search = [](const std::string& root, const std::string& query, bool regex, const std::string& include, std::function<void(std::vector<WorkspaceHit>)> done) {
		const remote::Located at = remote::host_for(fs::path(root));
		if (!at.host) return done({});
		remote::SearchQuery q;
		q.root = at.path;
		q.query = query;
		q.options = SearchOptions{ true, false, regex };
		q.include = include;
		q.max_hits = 200;
		q.max_file_size = 2u * 1024u * 1024u;
		auto hits = std::make_shared<std::vector<WorkspaceHit>>();
		auto mutex = std::make_shared<std::mutex>();
		at.host->search(std::move(q),
			[hits, mutex, root](std::vector<text_search::FileHits>&& batch) {
				std::lock_guard lock(*mutex);
				for (auto& f : batch)
					for (auto& h : f.hits) hits->push_back({ root + "/" + f.path, h.line + 1, h.preview });
			},
			[hits, mutex, done](remote::Result<remote::SearchSummary>) {
				std::vector<WorkspaceHit> out;
				{
					std::lock_guard lock(*mutex);
					out = std::move(*hits);
				}
				done(std::move(out));
			});
	};
	io.read = [](const std::string& path, std::function<void(std::optional<std::string>)> done) {
		const remote::Located at = remote::host_for(fs::path(path));
		if (!at.host) return done(std::nullopt);
		at.host->read(at.path, [done](remote::Result<remote::FileData> r) { done(r.ok() ? std::optional<std::string>(std::move(r.value.data)) : std::nullopt); });
	};
	const std::vector<std::string> roots = source_roots(*tab);
	std::weak_ptr<Tab> weak = tab;
	std::weak_ptr<bool> alive = alive_;
	auto shared = std::make_shared<PickedElement>(std::move(element));
	resolve_sources(*shared, source_candidates(*shared), roots, std::move(io), [this, weak, alive, shared, roots](std::vector<SourceCandidate> candidates) {
		post_ui([this, weak, alive, shared, roots, candidates = std::move(candidates)] {
			TabPtr t = weak.lock();
			if (alive.expired() || !t) return;
			const std::string label = chip_label(*shared, candidates);
			const std::string md = context_markdown(*shared, candidates, roots.empty() ? std::string() : roots.front());
			session::AgentView* v = session_view(*t);
			if (!v) v = app_.sessions().focus_view();
			if (!v) {
				Rclipboard_set_text(md.c_str());
				app_.status("{}: no AI session is open; the element's details are on the clipboard.", label);
				return;
			}
			v->attach_context(label, md, shared->screenshot_png);
			v->show();
			v->focus_composer();
			app_.status("{} is in the session's composer: say what to change and press Enter.", label);
		});
	});
}

// ---------------------------------------------------------------------------
//  Console, network, the session's strip
// ---------------------------------------------------------------------------

void Browser::add_console(const TabPtr& tab, ConsoleEntry entry) {
	entry.time = wall();
	entry.page_load = tab->page_load;
	const bool error = is_error_level(entry.level);
	tab->console.push_back(std::move(entry));
	if (tab->console.size() > kMaxConsole) {
		tab->console.pop_front();
		++tab->console_base;
	}
	if (error) {
		map_source(tab, tab->console_base + tab->console.size() - 1);
		update_toolbar(*tab);
		update_strips();
	}
}

// an error's bundled location -> its source (the script's source map, fetched by the page itself)
void Browser::map_source(const TabPtr& tab, size_t index) {
	if (index < tab->console_base) return;
	ConsoleEntry& e = tab->console[index - tab->console_base];
	if (e.url.empty() || e.line <= 0 || !is_web_url(e.url)) return;
	const std::string script = e.url;
	if (const auto it = tab->maps.find(script); it != tab->maps.end()) {
		if (it->second)
			if (auto p = it->second->lookup(e.line, std::max(0, e.column - 1))) e.source = std::format("{}:{}:{}", normalize_source_path(p->source), p->line, p->column + 1);
		return;
	}
	auto& waiting = tab->map_waiting[script];
	waiting.push_back(index);
	if (waiting.size() > 1) return; // already on its way
	const std::string expr = std::format(R"JS((async () => {{
  const script = await (await fetch({})).text();
  const m = /\/\/[#@] sourceMappingURL=(\S+)\s*$/.exec(script.slice(-4000));
  if (!m) return '';
  const url = new URL(m[1], {}).href;
  if (url.startsWith('data:')) return await (await fetch(url)).text();
  const r = await fetch(url);
  return r.ok ? await r.text() : '';
}})())JS",
		js_string(script), js_string(script));
	std::weak_ptr<Tab> weak = tab;
	std::weak_ptr<bool> alive = alive_;
	send(tab, "Runtime.evaluate", Json::object({ { "expression", expr }, { "awaitPromise", true }, { "returnByValue", true } }), [this, weak, alive, script](const Json& r, const std::string&) {
		std::shared_ptr<SourceMap> map;
		if (auto parsed = SourceMap::parse(r["result"]["value"].as_string())) map = std::make_shared<SourceMap>(std::move(*parsed));
		post_ui([this, weak, alive, script, map] {
			TabPtr t = weak.lock();
			if (alive.expired() || !t) return;
			t->maps[script] = map;
			const std::vector<size_t> waiting = std::move(t->map_waiting[script]);
			t->map_waiting.erase(script);
			for (size_t i : waiting) map_source(t, i);
			update_strips();
		});
	});
}

std::string Browser::errors_text(const Tab& tab) const {
	std::vector<ConsoleEntry> console;
	for (const ConsoleEntry& e : tab.console)
		if (e.page_load == tab.page_load && is_error_level(e.level)) console.push_back(e);
	std::vector<NetworkFailure> network;
	for (const NetworkFailure& f : tab.network)
		if (f.page_load == tab.page_load) network.push_back(f);
	return errors_markdown(console, network, tab.url);
}

void Browser::send_errors(const TabPtr& tab) {
	if (tab->errors_now() + tab->failures_now() == 0) {
		app_.status("No console errors or failed requests on this page.");
		return;
	}
	session::AgentView* v = session_view(*tab);
	if (!v) v = app_.sessions().focus_view();
	const std::string md = errors_text(*tab);
	if (!v) {
		Rclipboard_set_text(md.c_str());
		app_.status("No AI session is open: the errors are on the clipboard.");
		return;
	}
	const int n = tab->errors_now(), f = tab->failures_now();
	v->attach_context(std::format("\xE2\x9A\xA0 {} error{}{}", n, n == 1 ? "" : "s", f ? std::format(" \xC2\xB7 {} request{}", f, f == 1 ? "" : "s") : std::string()), md, {});
	v->show();
	v->focus_composer();
}

void Browser::update_strips() {
	std::set<std::string> sessions;
	for (const auto& t : tabs_)
		if (!t->session.empty()) sessions.insert(t->session);
	for (const std::string& s : sessions)
		if (session::AgentView* v = app_.sessions().session_view(s); v && v->valid()) update_strip(*v, s);
}

void Browser::update_strip(session::AgentView& view, const std::string& session) {
	const Rid root = view.root();
	if (root == R_INVALID_ID) return;
	const Rid chip = Rwidget_find(root, "agent.browser.chip");
	const Rid strip = Rwidget_find(root, "agent.browser.strip");
	TabPtr tab;
	for (const auto& t : tabs_)
		if (t->session == session) tab = t;
	if (chip != R_INVALID_ID) {
		set_visible(chip, tab != nullptr);
		if (tab) {
			std::string host = tab->url;
			if (const size_t s = host.find("://"); s != std::string::npos) host = host.substr(s + 3);
			if (const size_t s = host.find('/'); s != std::string::npos) host = host.substr(0, s);
			if (host.empty()) host = "browser";
			Rbutton_set_text(chip, ("\xF0\x9F\x8C\x90 " + shorten(host, 24)).c_str());
			if (!Rwidget_get_user_handle(chip)) {
				Rwidget_set_user_handle(chip, this);
				Rbutton_set_clicked_callback(chip, [](Rid button, void* u) {
					auto* self = static_cast<Browser*>(u);
					// the session whose chip it is: the view holding the button
					for (const auto& t : self->tabs_) {
						session::AgentView* v = self->session_view(*t);
						if (v && Rwidget_find(v->root(), "agent.browser.chip") == button) {
							self->show(*t);
							return;
						}
					}
				}, this);
			}
		}
	}
	if (strip == R_INVALID_ID) return;
	const int errors = tab ? tab->errors_now() : 0, failures = tab ? tab->failures_now() : 0;
	const bool show_strip = tab && errors + failures > 0;
	set_visible(strip, show_strip);
	if (!show_strip) return;
	const std::string key = std::format("{}|{}|{}|{}", errors, failures, tab->notified_load == tab->page_load, tab->url);
	const char* name = Rwidget_get_name(strip);
	(void)name;
	if (Rwidget_get_child_count(strip) > 0 && Rwidget_get_tooltip(strip) && key == Rwidget_get_tooltip(strip)) return;
	Rwidget_set_tooltip(strip, key.c_str());
	Rwidget_clear_children(strip);
	std::string text = "\xE2\x9A\xA0 ";
	if (errors) text += std::format("{} console error{}", errors, errors == 1 ? "" : "s");
	if (errors && failures) text += " \xC2\xB7 ";
	if (failures) text += std::format("{} failed request{}", failures, failures == 1 ? "" : "s");
	if (tab->notified_load == tab->page_load) text += "  \xE2\x80\x94  after the agent's edits";
	// wraps in a narrow chat (never wider than the composer)
	const std::string xml = std::format(R"xml(<WrapBox Spacing="6">
		<Border Class="chip-red" Padding="8,2" Slot.VAlign="Center"><Label FontSize="11" Class="t-red" Wrap="false">{}</Label></Border>
		<Button Name="strip.attach" Style="Flat" Tooltip="Attach the errors (message, stack, source file:line) to the next message">Attach to Message</Button>
		<Button Name="strip.show" Style="Flat" Tooltip="Show the browser tab">Show Page</Button>
	</WrapBox>)xml",
		text);
	const Rid row = Rwidget_create_from_xml(xml.c_str(), xml.size());
	if (row == R_INVALID_ID) return;
	Rwidget_add_child(strip, row);
	Rwidget_set_user_handle(row, reinterpret_cast<void*>(tab.get()));
	auto find_tab = [](Browser* self, Rid button) -> TabPtr {
		const Rid row = Rwidget_get_parent(button);
		void* handle = row != R_INVALID_ID ? Rwidget_get_user_handle(row) : nullptr;
		for (const auto& t : self->tabs_)
			if (t.get() == handle) return t;
		return nullptr;
	};
	(void)find_tab;
	Rbutton_set_clicked_callback(find_widget(row, "strip.attach"), [](Rid button, void* u) {
		auto* self = static_cast<Browser*>(u);
		void* handle = Rwidget_get_user_handle(Rwidget_get_parent(button));
		for (const auto& t : self->tabs_)
			if (t.get() == handle) {
				TabPtr keep = t;
				post_ui([self, keep] { self->send_errors(keep); });
			}
	}, this);
	Rbutton_set_clicked_callback(find_widget(row, "strip.show"), [](Rid button, void* u) {
		auto* self = static_cast<Browser*>(u);
		void* handle = Rwidget_get_user_handle(Rwidget_get_parent(button));
		for (const auto& t : self->tabs_)
			if (t.get() == handle) self->show(*t);
	}, this);
}

// ---------------------------------------------------------------------------
//  Links, Run targets, saves
// ---------------------------------------------------------------------------

bool Browser::route(const std::string& url, bool mod_click) {
	if (route_link(url, settings_.links, mod_click) != LinkTarget::Internal) return false;
	// a link of a session's chat goes to that session's browser when it has one
	std::string session;
	if (session::AgentView* v = app_.sessions().focus_view()) {
		for (const auto& t : tabs_)
			if (t->session == v->key()) session = v->key();
	}
	open(url, session, true);
	return true;
}

void Browser::run_output(const std::string& target, std::string_view line, bool remote) {
	const std::string url = dev_server_url(line);
	if (url.empty()) return;
	// once per run: the same URL again within ten minutes is the same run talking
	auto& offered = offered_[target];
	if (offered.first == url && now() - offered.second < 600.0) return;
	offered = { url, now() };
	(void)remote; // a remote's URL is mapped to its forwarded port when it opens (navigate)
	app_.toast().show(Toast::Kind::Info, std::format("{} serves {}", target, url), "Open in Browser", [this, url] {
		std::string session;
		if (session::AgentView* v = app_.sessions().focus_view()) session = v->key();
		open(url, session, true);
	}, 12.0);
}

void Browser::file_saved() {
	if (!settings_.reload_on_save) return;
	std::weak_ptr<bool> alive = alive_;
	reload_timer_.start(0.3, false, [this, alive] {
		if (alive.expired()) return;
		for (const auto& t : tabs_)
			if (!t->cdp_session.empty()) send(t, "Page.reload", Json::object({ { "ignoreCache", false } }));
	});
}

// ---------------------------------------------------------------------------
//  The agents' tools (MCP browser_*)
// ---------------------------------------------------------------------------

std::string Browser::resolve_session(const Json& params) const {
	return app_.sessions().resolve_session(params["session"].as_string(), fs::path(params["cwd"].as_string()));
}

Browser::TabPtr Browser::tool_tab(const Json& params) const { return tab_for(resolve_session(params)); }

void Browser::tool_open(const Json& params, std::function<void(Json)> reply) {
	const std::string url = params["url"].as_string();
	if (url.empty()) return reply(text_reply("browser_open needs a url.", true));
	const std::string session = resolve_session(params);
	open(url, session, false);
	TabPtr t = tab_for(session);
	if (!t) return reply(text_reply("Could not open a browser tab.", true));
	if (state_ == State::Failed) return reply(text_reply(failure_ == "notfound" ? "No Chrome / Edge / Chromium is installed: the embedded browser cannot run." : failure_, true));
	// answers once the page loaded (or after a while)
	auto replied = std::make_shared<bool>(false);
	auto timer = std::make_shared<Timer>();
	std::weak_ptr<Tab> weak = t;
	auto poll = std::make_shared<std::function<void(int)>>();
	*poll = [weak, reply, replied, timer, poll](int tries) {
		TabPtr tab = weak.lock();
		if (*replied) return;
		if (!tab) {
			*replied = true;
			post_ui([poll] { *poll = nullptr; });
			return reply(text_reply("The browser tab was closed.", true));
		}
		const bool ready = !tab->cdp_session.empty() && !tab->loading && tab->pending_url.empty();
		if ((ready && tries > 2) || tries > 40) {
			*replied = true;
			post_ui([poll] { *poll = nullptr; }); // (the timer and this function held each other)
			const int errors = tab->errors_now(), failures = tab->failures_now();
			reply(text_reply(std::format("Opened {} — title \"{}\"{}. {} console error{}, {} failed request{} on this page{}", tab->url, tab->title,
				tries > 40 ? " (still loading)" : "", errors, errors == 1 ? "" : "s", failures, failures == 1 ? "" : "s",
				errors + failures ? " (browser_console / browser_network_errors show them)." : ".")));
			return;
		}
		timer->start(0.25, false, [poll, tries] { (*poll)(tries + 1); });
	};
	(*poll)(0);
}

void Browser::tool(const std::string& method, const Json& params, std::function<void(Json)> reply) {
	if (method == "browser_open") return tool_open(params, std::move(reply));
	TabPtr t = tool_tab(params);
	if (!t) return reply(text_reply("No browser tab is open: call browser_open with the page's URL first.", true));
	if (t->cdp_session.empty()) return reply(text_reply("The browser tab is not ready yet (the browser is starting); try again in a moment.", true));
	std::weak_ptr<bool> alive = alive_;
	auto on_ui = [alive, reply](Json result) {
		post_ui([alive, reply, result = std::move(result)] {
			if (!alive.expired()) reply(result);
		});
	};
	if (method == "browser_reload") {
		send(t, "Page.reload", Json::object({ { "ignoreCache", params["ignore_cache"].as_bool() } }));
		return reply(text_reply("Reloading " + t->url));
	}
	if (method == "browser_screenshot") {
		Json p = Json::object({ { "format", "png" }, { "captureBeyondViewport", params["full_page"].as_bool() } });
		const std::string selector = params["selector"].as_string();
		// (a reply runs on the socket's thread: what touches the tab goes back to the UI thread)
		auto take = [this, weak = std::weak_ptr<Tab>(t), alive, on_ui](Json p) {
			post_ui([this, weak, alive, on_ui, p = std::move(p)]() mutable {
				TabPtr x = weak.lock();
				if (alive.expired() || !x) return on_ui(text_reply("The browser tab was closed.", true));
				send(x, "Page.captureScreenshot", std::move(p), [on_ui, url = x->url](const Json& r, const std::string& error) {
					if (!error.empty()) return on_ui(text_reply("Screenshot failed: " + error, true));
					on_ui(Json::object({ { "image", r["data"].as_string() }, { "mime", "image/png" }, { "text", "Screenshot of " + url } }));
				});
			});
		};
		if (selector.empty()) return take(std::move(p));
		const std::string expr = "(() => { const e = document.querySelector(" + js_string(selector) +
			"); if (!e) return null; e.scrollIntoView({block: 'center'}); const r = e.getBoundingClientRect(); return {x: r.x + scrollX, y: r.y + scrollY, width: r.width, height: r.height}; })()";
		send(t, "Runtime.evaluate", Json::object({ { "expression", expr }, { "returnByValue", true } }), [take, on_ui, selector, p](const Json& r, const std::string&) mutable {
			const Json& box = r["result"]["value"];
			if (!box.is_object()) return on_ui(text_reply("No element matches " + selector, true));
			p.set("clip", Json::object({ { "x", box["x"].as_number() }, { "y", box["y"].as_number() }, { "width", std::max(1.0, box["width"].as_number()) },
							   { "height", std::max(1.0, box["height"].as_number()) }, { "scale", 1 } }));
			take(std::move(p));
		});
		return;
	}
	if (method == "browser_console") {
		const int limit = std::clamp(params["limit"].as_int(50), 1, 300);
		const std::string level = params["level"].as_string(); // "error" (errors only) / "" all
		std::string out = std::format("Console of {} (newest last):\n", t->url);
		std::vector<const ConsoleEntry*> shown;
		for (auto it = t->console.rbegin(); it != t->console.rend() && static_cast<int>(shown.size()) < limit; ++it) {
			if (level == "error" && !is_error_level(it->level)) continue;
			if (params["current_page"].as_bool(true) && it->page_load != t->page_load) continue;
			shown.push_back(&*it);
		}
		std::reverse(shown.begin(), shown.end());
		for (const ConsoleEntry* e : shown) {
			out += std::format("[{}] {}", e->level, e->text);
			if (!e->source.empty()) out += "  (at " + e->source + ")";
			else if (!e->url.empty()) out += std::format("  ({}:{}:{})", e->url, e->line, e->column);
			out += "\n";
			if (is_error_level(e->level) && !e->stack.empty()) out += e->stack.substr(0, 600) + "\n";
		}
		if (shown.empty()) out += "(nothing)\n";
		return reply(text_reply(out));
	}
	if (method == "browser_network_errors") {
		std::string out = std::format("Failed requests of {}:\n", t->url);
		int n = 0;
		for (const NetworkFailure& f : t->network) {
			if (params["current_page"].as_bool(true) && f.page_load != t->page_load) continue;
			out += std::format("{} {} -> {}{}\n", f.method, f.url, f.error, f.type.empty() ? "" : " (" + f.type + ")");
			++n;
		}
		if (n == 0) out += "(none)\n";
		return reply(text_reply(out));
	}
	if (method == "browser_dom_query") {
		const std::string selector = params["selector"].as_string();
		if (selector.empty()) return reply(text_reply("browser_dom_query needs a selector.", true));
		send(t, "Runtime.evaluate", Json::object({ { "expression", dom_query_expression(selector, params["limit"].as_int(10)) }, { "returnByValue", true } }),
			[on_ui](const Json& r, const std::string& error) {
				if (!error.empty()) return on_ui(text_reply(error, true));
				const Json& v = r["result"]["value"];
				if (v["error"].is_string()) return on_ui(text_reply("Bad selector: " + v["error"].as_string(), true));
				on_ui(text_reply(v.dump()));
			});
		return;
	}
	if (method == "browser_click" || method == "browser_type") {
		if (!settings_.agents_control)
			return reply(text_reply("The user has not let agents control the browser (the browser tab's ⋯ menu: \"Let Agents Control the Browser\"). "
									"Ask them to click / type, or to turn it on.",
				true));
		const std::string selector = params["selector"].as_string();
		const std::string expr = "(() => { const e = document.querySelector(" + js_string(selector) +
			"); if (!e) return null; e.scrollIntoView({block: 'center'}); const r = e.getBoundingClientRect(); return {x: r.x + r.width / 2, y: r.y + r.height / 2}; })()";
		const bool click = method == "browser_click";
		const std::string text = params["text"].as_string();
		send(t, "Runtime.evaluate", Json::object({ { "expression", expr }, { "returnByValue", true } }),
			[this, weak = std::weak_ptr<Tab>(t), alive, on_ui, selector, click, text](const Json& r, const std::string&) {
				const Json p = r["result"]["value"];
				if (!p.is_object()) return on_ui(text_reply("No element matches " + selector, true));
				post_ui([this, weak, alive, on_ui, selector, click, text, p] {
					TabPtr t = weak.lock();
					if (alive.expired() || !t) return on_ui(text_reply("The browser tab was closed.", true));
					const double x = p["x"].as_number(), y = p["y"].as_number();
					for (const char* type : { "mousePressed", "mouseReleased" })
						send(t, "Input.dispatchMouseEvent", Json::object({ { "type", type }, { "x", x }, { "y", y }, { "button", "left" }, { "clickCount", 1 } }));
					if (!click) send(t, "Input.insertText", Json::object({ { "text", text } }));
					on_ui(text_reply(click ? "Clicked " + selector : "Typed into " + selector));
				});
			});
		return;
	}
	reply(text_reply("Unknown browser tool: " + method, true));
}

// ---------------------------------------------------------------------------
//  Tests and screenshots (EDITOR_RUN browser:...)
// ---------------------------------------------------------------------------

void Browser::test(const std::string& command) {
	const size_t colon = command.find(':');
	const std::string what = command.substr(0, colon), arg = colon == std::string::npos ? std::string() : command.substr(colon + 1);
	if (what == "open") open(arg, {}, true);
	else if (what == "session") { // the page for the session in front
		session::AgentView* v = app_.sessions().focus_view();
		open(arg, v ? v->key() : std::string(), true);
	} else if (what == "picker") {
		if (TabPtr t = active_tab()) set_picker(t, true);
	} else if (what == "pick") { // the element `arg` matches, through the picker's pipeline (as a click on it would)
		TabPtr t = active_tab();
		if (!t || t->cdp_session.empty()) return;
		set_picker(t, false);
		std::weak_ptr<Tab> weak = t;
		std::weak_ptr<bool> alive = alive_;
		send(t, "Runtime.evaluate", Json::object({ { "expression", "document.querySelector(" + js_string(arg) + ")" } }), [this, weak, alive](const Json& r, const std::string&) {
			const std::string id = r["result"]["objectId"].as_string();
			if (id.empty()) return;
			post_ui([this, weak, alive, id] {
				TabPtr x = weak.lock();
				if (alive.expired() || !x) return;
				send(x, "Overlay.highlightNode", Json::object({ { "objectId", id }, { "highlightConfig", highlight_config() } }));
				inspect_node(cdp_, x->cdp_session, Json::object({ { "objectId", id } }), true, [this, weak, alive](std::optional<PickedElement> e, std::string error) {
					post_ui([this, weak, alive, e = std::move(e), error]() mutable {
						TabPtr y = weak.lock();
						if (alive.expired() || !y) return;
						if (!e) return app_.status("Browser: {}", error);
						deliver_pick(y, std::move(*e));
					});
				});
			});
		});
	} else if (what == "hover") { // the picker over the element `arg` matches
		TabPtr t = active_tab();
		if (!t) return;
		if (!t->picker) set_picker(t, true);
		const std::string expr = "(() => { const e = document.querySelector(" + js_string(arg) + "); if (!e) return null; const r = e.getBoundingClientRect(); return {x: r.x + r.width / 2, y: r.y + r.height / 2}; })()";
		send(t, "Runtime.evaluate", Json::object({ { "expression", expr }, { "returnByValue", true } }),
			[this, weak = std::weak_ptr<Tab>(t), alive = std::weak_ptr<bool>(alive_)](const Json& r, const std::string&) {
				const Json p = r["result"]["value"];
				if (!p.is_object()) return;
				post_ui([this, weak, alive, p] {
					if (TabPtr x = weak.lock(); x && !alive.expired())
						send(x, "Input.dispatchMouseEvent", Json::object({ { "type", "mouseMoved" }, { "x", p["x"].as_number() }, { "y", p["y"].as_number() } }));
				});
			});
	} else if (what == "device") {
		if (TabPtr t = active_tab()) {
			t->device = arg == "mobile" ? 2 : arg == "tablet" ? 1 : 0;
			apply_viewport(t);
			update_toolbar(*t);
		}
	} else if (what == "errors") {
		if (TabPtr t = active_tab()) send_errors(t);
	} else if (what == "close") { // the tab in front closed, as its ✕ does (close:shot: right after asking for its picture)
		if (TabPtr t = active_tab()) {
			if (arg == "shot") {
				t->shot_cast = -1;
				refine(t);
			}
			app_.docs().close_tab(t->root);
		}
	} else if (what == "closeall") {
		std::vector<Rid> roots;
		for (const auto& t : tabs_) roots.push_back(t->root);
		for (Rid r : roots)
			if (r != R_INVALID_ID) app_.docs().close_tab(r);
	} else if (what == "stats") { // the frames of each tab on stderr
		for (const auto& t : tabs_) {
			const FramePipe::Stats st = t->pipe ? t->pipe->stats() : FramePipe::Stats{};
			std::fprintf(stderr, "[browser-stats] tab %llu received %d decoded %d dropped %d echoes %d delivered %d max_decoding %d held %zu bytes texture %dx%d\n",
				static_cast<unsigned long long>(t->id), st.received, st.decoded, st.dropped, st.echoes, st.delivered, st.max_decoding, t->pipe ? t->pipe->held_bytes() : 0,
				t->frame_w, t->frame_h);
		}
	} else if (what == "probe") { // the geometry on stderr, the page's own PNG (the reference) in `arg`
		TabPtr t = active_tab();
		if (!t) return;
		const float scale = app_.window() != R_INVALID_ID ? Rwindow_get_scale(app_.window()) : 1.0f;
		float vx = 0, vy = 0, vw = 0, vh = 0;
		if (t->view != R_INVALID_ID) Rwidget_get_rect(t->view, &vx, &vy, &vw, &vh);
		std::fprintf(stderr, "[browser-probe] at %.3f,%.3f scale %.3f view %.2fx%.2f rect %.2f,%.2f %.2fx%.2f css %.0fx%.0f frame %dx%d\n", vx, vy, scale, t->view_w,
			t->view_h, t->rect_x, t->rect_y, t->rect_w, t->rect_h, t->css_w, t->css_h, t->frame_w, t->frame_h);
		send(t, "Page.captureScreenshot", Json::object({ { "format", "png" } }), [arg](const Json& r, const std::string&) {
			if (auto bytes = session::base64_decode(r["data"].as_string()))
				if (FILE* f = std::fopen(arg.c_str(), "wb")) {
					std::fwrite(bytes->data(), 1, bytes->size(), f);
					std::fclose(f);
				}
		});
	}
}

} // namespace ed::browser
