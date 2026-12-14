// The embedded browser (docs/features.md, "Browser"): a headless Chrome / Edge / Chromium driven
// through the DevTools protocol and drawn by Raven in a document tab (its screencast frames in a
// texture; the mouse, the wheel and the keys sent back as input events). No native child window.
//
// A browser tab can belong to a Claude session ("Open Browser for This Session"): the session's
// header shows a chip, its composer a strip with the page's console errors and failed requests
// (attached to the next message in one click), the element picker's chips go to its composer,
// and its MCP browser_* tools act on that tab. Errors that appear after the agent's edits reload
// the page are surfaced in the strip (and a notification when Settings › Browser asks for it).
//
// Chrome starts with the first tab and ends with the last one (and with the editor): one browser
// process for all tabs, its own profile in <config>/browser-profile, never the user's. Frames
// stream only while a tab is in front; a static page costs nothing. A frame is decoded on a worker
// (browser/frames.hpp), only the newest one, and acknowledged (Chrome then sends the next) at the
// display's rate at most, 30 per second when the tab is not the one used: a moving page never
// costs more than the screen shows.
//
// Lifetime: Raven's callbacks get a tab's number, never a pointer (a tab found no more: nothing
// happens), the socket's thread only reaches the frames' pipes, a tab ends on the UI thread, and
// Chrome ends on a thread of its own (closing a tab or the editor never waits for it).
#pragma once

#include "app/module.hpp"
#include "browser/links.hpp"
#include "browser/picker.hpp"
#include "core/json.hpp"
#include "core/raven.hpp"

#include <Raven.h>

#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <vector>

namespace ed::session {
class AgentView;
}

namespace ed::browser {

class CdpClient;
class ChromeProcess;
class FramePipe;
struct Frame;

// <config>/browser.json
struct BrowserSettings {
	LinkMode links = LinkMode::Auto;   // Open links in: auto (local inside), internal, external
	bool agents_control = false;       // agents may click / type (browser_click, browser_type)
	bool reload_on_save = false;       // a saved file reloads the pages
	bool notify_errors = false;        // a notification when errors appear after the agent's edits
	std::string chrome;                // a browser executable chosen by hand ("" looked for)
	std::vector<std::string> history;  // newest first
	void load();
	void save() const;
	void remember(const std::string& url);
};

class Browser : public Module {
public:
	explicit Browser(EditorApp& app);
	~Browser() override;
	void init() override;
	void shutdown() override;

	BrowserSettings& settings() { return settings_; }
	// a tab at `url` (a session's own tab reused when `session` is given); "" keeps its page
	void open(const std::string& url, const std::string& session = {}, bool focus = true);
	// the links of the chat and the editor (browser/links: route_link); true when taken here
	bool route(const std::string& url, bool mod_click);
	// a line a Run target printed: "Local: http://localhost:4200" offers to open it (once per run)
	void run_output(const std::string& target, std::string_view line, bool remote);
	// a file was saved (reload on save)
	void file_saved();
	// the MCP tools browser_* (src/app/editor_bridge); `reply` gets {"text", "is_error"} / an image
	void tool(const std::string& method, const Json& params, std::function<void(Json)> reply);
	// EDITOR_RUN browser:open:URL, browser:pick:SELECTOR, browser:picker, browser:device:mobile...
	void test(const std::string& command);

private:
	struct Tab;
	struct Pipes;
	using TabPtr = std::shared_ptr<Tab>;
	enum class State { Off, Starting, Ready, Failed };

	BrowserSettings settings_;
	State state_ = State::Off;
	std::string failure_;
	std::shared_ptr<CdpClient> cdp_;
	std::shared_ptr<ChromeProcess> holder_chrome_; // the headless browser (its whole process tree)
	std::vector<TabPtr> tabs_;
	std::map<std::string, std::pair<std::string, double>> offered_; // Run target -> the URL offered, when
	Timer tick_;                                  // while tabs exist: visibility, strips, sizes
	Timer reload_timer_;
	float chrome_scale_ = 0;  // the device scale Chrome was started with (--force-device-scale-factor)
	Timer restart_timer_;     // the window moved to a screen of another scale: Chrome again at that one
	std::shared_ptr<bool> alive_ = std::make_shared<bool>(true);
	bool shut_down_ = false;
	std::shared_ptr<Pipes> pipes_;                // the tabs' frame pipes by protocol session (the socket's thread)
	std::shared_ptr<ChromeProcess> starting_;     // the browser being started (cancelled at exit)
	uint64_t next_tab_id_ = 1;

	// the tabs by number, for Raven's callbacks (UI thread)
	static std::map<uint64_t, std::weak_ptr<Tab>>& registry();
	static TabPtr tab_of(void* user_data);

	// Chrome
	void ensure_started();
	void on_started(const std::string& ws_url, const std::string& error);
	void stop_chrome();
	void attach(const TabPtr& tab);
	void on_event(const std::string& method, const Json& params, const std::string& session);
	// the tab's pipe has a picture or acks waiting (browser/frames.hpp)
	void frame_ready(uint64_t id);
	void flush_acks(const TabPtr& tab);
	void show_frame(Tab& tab, const Frame& frame);
	void free_texture(Tab& tab);
	void set_session(const TabPtr& tab, const std::string& cdp_session);
	TabPtr tab_of_session(const std::string& session) const;
	TabPtr tab_of_target(const std::string& target) const;
	void send(const TabPtr& tab, const std::string& method, Json params = Json::object(), std::function<void(const Json&, const std::string&)> reply = {});

	// tabs
	TabPtr create_tab(const std::string& session);
	void build_tab(Tab& tab);
	void forget(uint64_t id);
	TabPtr active_tab() const;   // the one in front (focused pane first)
	TabPtr tab_for(const std::string& session) const; // a session's, else the one in front, else any
	bool shown(const Tab& tab) const;
	void show(const Tab& tab);
	void navigate(const TabPtr& tab, std::string url);
	void update_toolbar(Tab& tab);
	void update_title(Tab& tab);
	void tick();
	void apply_viewport(const TabPtr& tab);
	void set_streaming(const TabPtr& tab, bool on);
	void refine(const TabPtr& tab);  // the page's lossless picture once its frames stop
	float window_scale() const;      // the window's device pixels per logical unit
	float page_scale() const;        // the screen's pixels per CSS pixel (browser/viewport: device_scale)
	void restart_chrome();
	void layout_view(Tab& tab, float width, float height);

	// the view (a Raven Custom widget)
	static void on_paint(Rid widget, RPainter* painter, float width, float height, void* user_data);
	static int on_view_event(Rid widget, const REvent* event, void* user_data);
	static void on_root_destroyed(Rid widget, void* user_data);
	void paint(Tab& tab, RPainter* painter, float width, float height);
	bool handle(Tab& tab, const REvent& event);
	bool handle_key(Tab& tab, const REvent& event);
	void mouse(Tab& tab, const char* type, const REvent& event, const char* button, int clicks);
	bool to_page(const Tab& tab, float x, float y, double& px, double& py) const;
	void query_cursor(const TabPtr& tab, double x, double y);

	// toolbar and menus
	void url_committed(Tab& tab);
	void url_changed(Tab& tab, const std::string& text);
	void open_menu(Tab& tab);
	void open_device_menu(Tab& tab);
	std::vector<std::function<void()>> menu_actions_;
	Rid menu_ = R_INVALID_ID;

	// picker
	void set_picker(const TabPtr& tab, bool on);
	void picked(const TabPtr& tab, int backend_node);
	void deliver_pick(const TabPtr& tab, PickedElement element);
	std::vector<std::string> source_roots(const Tab& tab) const;
	session::AgentView* session_view(const Tab& tab) const;

	// console / network / the session strip
	void add_console(const TabPtr& tab, ConsoleEntry entry);
	void map_source(const TabPtr& tab, size_t index);
	void update_strips();
	void update_strip(session::AgentView& view, const std::string& session);
	void send_errors(const TabPtr& tab);
	std::string errors_text(const Tab& tab) const;

	// the MCP tools
	void tool_open(const Json& params, std::function<void(Json)> reply);
	std::string resolve_session(const Json& params) const;
	TabPtr tool_tab(const Json& params) const;
	std::string forwarded(const std::string& url) const;
};

} // namespace ed::browser
