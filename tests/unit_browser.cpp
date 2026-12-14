// The embedded browser's pure side (src/browser): WebSocket framing and handshake, the DevTools
// protocol's ids / replies / events, finding the browser's DevTools URL, the picker's selectors,
// source candidates of Angular / React / Vue / Svelte payloads, template lines, source maps,
// console entries, link routing; and, when a Chrome / Edge / Chromium is installed, the whole
// picker pipeline against a static page served by python3 (with an Angular-like `ng` global):
// headless browser, inspect mode, a click, the element's report, its source in a workspace.
#include "browser/cdp.hpp"
#include "browser/chrome.hpp"
#include "browser/frames.hpp"
#include "browser/inspect.hpp"
#include "browser/links.hpp"
#include "browser/picker.hpp"
#include "browser/resolver.hpp"
#include "browser/viewport.hpp"
#include "browser/websocket.hpp"
#include "session/attachments.hpp"
#include "core/files.hpp"
#include "core/process.hpp"
#include "features/text_search.hpp"
#include "remote/net.hpp"
#include "workspace/file_index.hpp"

#include <cmath>
#include <format>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <cstdio>
#include <fstream>
#include <future>
#include <map>
#include <mutex>
#include <string>
#include <set>
#include <thread>

namespace {

int g_failures = 0;
int g_checks = 0;

#define CHECK(condition)                                                                  \
	do {                                                                                  \
		++g_checks;                                                                       \
		if (!(condition)) {                                                               \
			++g_failures;                                                                 \
			std::fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #condition); \
		}                                                                                 \
	} while (0)

namespace fs = std::filesystem;
using namespace ed;
using namespace ed::browser;

std::string hex(std::string_view bytes) {
	static const char* digits = "0123456789abcdef";
	std::string out;
	for (unsigned char c : bytes) {
		out.push_back(digits[c >> 4]);
		out.push_back(digits[c & 15]);
	}
	return out;
}

void write(const fs::path& file, const std::string& text) {
	std::error_code error;
	fs::create_directories(file.parent_path(), error);
	std::ofstream(file, std::ios::binary) << text;
}

// ---------------------------------------------------------------------------

void test_websocket() {
	CHECK(hex(ws::sha1("abc")) == "a9993e364706816aba3e25717850c26c9cd0d89d");
	CHECK(hex(ws::sha1("")) == "da39a3ee5e6b4b0d3255bfef95601890afd80709");
	// RFC 6455's example
	CHECK(ws::accept_key("dGhlIHNhbXBsZSBub25jZQ==") == "s3pPLMBiTxaQ9kYGzzhZRbK+xOo=");

	// a masked client frame: header, mask, payload xored
	const std::string f = ws::encode_frame(ws::Opcode::Text, "Hi", true, 0x01020304u);
	CHECK(f.size() == 2 + 4 + 2);
	CHECK(static_cast<unsigned char>(f[0]) == 0x81 && static_cast<unsigned char>(f[1]) == (0x80 | 2));
	CHECK(f[6] == ('H' ^ 0x01) && f[7] == ('i' ^ 0x02));
	// lengths: 7-bit, 16-bit, 64-bit
	CHECK(static_cast<unsigned char>(ws::encode_frame(ws::Opcode::Binary, std::string(126, 'x'), false, 0)[1]) == 126);
	CHECK(static_cast<unsigned char>(ws::encode_frame(ws::Opcode::Binary, std::string(70000, 'x'), false, 0)[1]) == 127);

	// the parser: masked frames back to messages, a fragmented one with a ping in its middle, bytes one at a time
	ws::FrameParser parser;
	std::string wire = ws::encode_frame(ws::Opcode::Text, "first", true, 0xA1B2C3D4u);
	wire += ws::encode_frame(ws::Opcode::Text, "par", false, 0, false);
	wire += ws::encode_frame(ws::Opcode::Ping, "p", false, 0);
	wire += ws::encode_frame(ws::Opcode::Continuation, std::string(70000, 'y'), false, 0, false);
	wire += ws::encode_frame(ws::Opcode::Continuation, "end", false, 0, true);
	std::vector<ws::FrameParser::Message> got;
	for (char c : wire) {
		parser.feed(std::string_view(&c, 1));
		ws::FrameParser::Message m;
		while (parser.next(m)) got.push_back(m);
	}
	CHECK(!parser.failed());
	CHECK(got.size() == 3);
	CHECK(got.size() == 3 && got[0].payload == "first" && got[0].opcode == ws::Opcode::Text);
	CHECK(got.size() == 3 && got[1].opcode == ws::Opcode::Ping && got[1].payload == "p");
	CHECK(got.size() == 3 && got[2].payload.size() == 3 + 70000 + 3 && got[2].payload.starts_with("pary") && got[2].payload.ends_with("yend"));
	// a continuation without a start is an error
	ws::FrameParser bad;
	bad.feed(ws::encode_frame(ws::Opcode::Continuation, "x", false, 0));
	ws::FrameParser::Message m;
	CHECK(!bad.next(m) && bad.failed());

	// URLs and the handshake
	auto url = ws::parse_url("ws://127.0.0.1:9222/devtools/browser/abc-123");
	CHECK(url && url->host == "127.0.0.1" && url->port == 9222 && url->path == "/devtools/browser/abc-123");
	CHECK(!ws::parse_url("http://x/"));
	auto v6 = ws::parse_url("ws://[::1]:9000/x");
	CHECK(v6 && v6->host == "::1" && v6->port == 9000);
	const std::string req = ws::handshake_request(*url, "dGhlIHNhbXBsZSBub25jZQ==");
	CHECK(req.starts_with("GET /devtools/browser/abc-123 HTTP/1.1\r\n") && req.find("Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==") != std::string::npos);
	std::string error;
	CHECK(ws::check_handshake("HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Accept: s3pPLMBiTxaQ9kYGzzhZRbK+xOo=\r\n",
		"dGhlIHNhbXBsZSBub25jZQ==", error));
	CHECK(!ws::check_handshake("HTTP/1.1 403 Forbidden\r\n", "x", error) && error.find("403") != std::string::npos);
	CHECK(!ws::check_handshake("HTTP/1.1 101 OK\r\nUpgrade: websocket\r\nSec-WebSocket-Accept: nope\r\n", "dGhlIHNhbXBsZSBub25jZQ==", error));
}

void test_cdp() {
	CdpDispatcher d;
	int id1 = 0, id2 = 0;
	Json got_result;
	std::string got_error = "unset";
	const std::string line = d.request("Page.navigate", Json::object({ { "url", "http://x" } }), "S1",
		[&](const Json& r, const std::string& e) {
			got_result = r;
			got_error = e;
		},
		&id1);
	auto parsed = Json::parse(line);
	CHECK(parsed && (*parsed)["method"].as_string() == "Page.navigate" && (*parsed)["sessionId"].as_string() == "S1" && (*parsed)["id"].as_int() == id1);
	std::string second_error;
	d.request("Runtime.evaluate", Json::object(), "", [&](const Json&, const std::string& e) { second_error = e; }, &id2);
	CHECK(id2 == id1 + 1);
	CHECK(d.pending() == 2);
	// an event, then the replies out of order
	std::string event_method, event_session;
	d.set_event_handler([&](const std::string& method, const Json& params, const std::string& session) {
		event_method = method;
		event_session = session;
		CHECK(params["frameId"].as_string() == "F");
	});
	d.handle(R"({"method":"Page.frameNavigated","params":{"frameId":"F"},"sessionId":"S1"})");
	CHECK(event_method == "Page.frameNavigated" && event_session == "S1");
	d.handle(std::format(R"({{"id":{},"error":{{"code":-32000,"message":"Cannot find context"}}}})", id2));
	CHECK(second_error == "Cannot find context");
	d.handle(std::format(R"({{"id":{},"result":{{"frameId":"F","loaderId":"L"}}}})", id1));
	CHECK(got_error.empty() && got_result["loaderId"].as_string() == "L");
	CHECK(d.pending() == 0);
	d.handle(R"({"id":999,"result":{}})"); // an unknown id: ignored
	d.handle("not json");
	std::string failed;
	d.request("X.y", Json::object(), "", [&](const Json&, const std::string& e) { failed = e; });
	d.fail_all("gone");
	CHECK(failed == "gone" && d.pending() == 0);
}

void test_chrome_output() {
	CHECK(devtools_url_from_output("\nDevTools listening on ws://127.0.0.1:53211/devtools/browser/0f3c-11\n") == "ws://127.0.0.1:53211/devtools/browser/0f3c-11");
	CHECK(devtools_url_from_output("DevTools listening on ws://127.0.0.1:532") == ""); // the line is not whole yet
	CHECK(devtools_url_from_output("[1201/101010.1:ERROR:x] something else\n") == "");
	CHECK(devtools_url_from_port_file("53211\n/devtools/browser/abc\n") == "ws://127.0.0.1:53211/devtools/browser/abc");
	CHECK(devtools_url_from_port_file("garbage") == "");
	const auto args = chrome_args("/x/chrome", "/tmp/profile");
	bool headless = false, profile = false, port = false;
	for (const auto& a : args) {
		headless = headless || a.starts_with("--headless");
		profile = profile || a == "--user-data-dir=/tmp/profile";
		port = port || a == "--remote-debugging-port=0";
	}
	CHECK(headless && profile && port && args.front() == "/x/chrome");
	// the screen's scale: frames of its pixels (headless Chrome sends 1x frames otherwise)
	CHECK(scale_flag(2.0f) == "--force-device-scale-factor=2");
	CHECK(scale_flag(1.25f) == "--force-device-scale-factor=1.25");
	CHECK(scale_flag(1.5f) == "--force-device-scale-factor=1.5");
	const auto scaled = chrome_args("/x/chrome", "/tmp/profile", 1280, 800, 1.25f);
	CHECK(std::find(scaled.begin(), scaled.end(), "--force-device-scale-factor=1.25") != scaled.end() && scaled.back() == "about:blank");
	CHECK(std::none_of(args.begin(), args.end(), [](const std::string& a) { return a.starts_with("--force-device-scale-factor"); }));
	CHECK(!chrome_locations().empty());
}

NodeStep step(std::string tag, std::string id = {}, std::vector<std::string> classes = {}, int nth = 1, int same = 1) {
	NodeStep s;
	s.tag = std::move(tag);
	s.id = std::move(id);
	s.classes = std::move(classes);
	s.nth = nth;
	s.same = same;
	return s;
}

void test_selectors() {
	CHECK(generated_class("ng-star-inserted") && generated_class("css-1x2y3z") && generated_class("title__x1Y2z") && generated_class("md:flex") &&
		  generated_class("item-12345") && !generated_class("title") && !generated_class("btn-primary") && !generated_class("header_title"));
	CHECK(generated_id(":r1:") && generated_id("mat-input-3") && generated_id("12") && generated_id("ember123") && !generated_id("save") && !generated_id("main-nav"));

	// a unique, stable id wins
	std::vector<NodeStep> chain = { step("button", "save", { "btn" }), step("div"), step("body"), step("html") };
	chain[0].id_unique = true;
	CHECK(build_selector(chain) == "#save");
	// a test id
	chain = { step("button", "", { "btn" }), step("div"), step("body"), step("html") };
	chain[0].attrs = { { "data-testid", "submit" } };
	chain[0].testid_unique = true;
	CHECK(build_selector(chain) == "[data-testid=\"submit\"]");
	// a path up to the custom element host, generated classes left out, nth-of-type where siblings share the tag
	chain = { step("h1", "", { "title", "ng-star-inserted" }), step("div", "", { "header" }, 2, 3), step("app-orders", "", {}, 1, 1), step("main"), step("body"),
		step("html") };
	CHECK(build_selector(chain) == "app-orders > div.header:nth-of-type(2) > h1.title");
	CHECK(full_path_selector(chain) == "body > main > app-orders > div:nth-of-type(2) > h1");
	// an ancestor's unique id anchors the path; a generated id does not
	chain = { step("li", "", {}, 3, 5), step("ul", "menu"), step("body"), step("html") };
	chain[1].id_unique = true;
	CHECK(build_selector(chain) == "#menu > li:nth-of-type(3)");
	chain[1].id = ":r5:";
	CHECK(build_selector(chain) == "body > ul > li:nth-of-type(3)");
	// escaping
	chain = { step("div", "", { "2col", "a.b" }), step("body") };
	CHECK(build_selector(chain) == "body > div.\\32 col.a\\.b");
	CHECK(element_label(step("h1", "", { "ng-x", "title" })) == "<h1.title>");
	CHECK(element_label(step("button", "save")) == "<button#save>");
}

PickedElement element_with(std::vector<FrameworkInfo> frameworks) {
	PickedElement e;
	e.url = "http://localhost:4200/orders";
	e.chain = { step("h1", "", { "title" }), step("div", "", { "header" }), step("app-orders"), step("body"), step("html") };
	e.text = "Orders";
	e.frameworks = std::move(frameworks);
	return e;
}

void test_payloads() {
	// the helper's JSON shape, as the page returns it
	const auto json = Json::parse(R"({"url":"http://localhost:4200/","title":"App",
		"chain":[{"tag":"H1","id":"","classes":["title","ng-star-inserted"],"attrs":{"data-testid":"heading"},"nth":1,"same":1,"testid_unique":true},
		         {"tag":"app-orders","id":"","classes":[],"attrs":{},"nth":1,"same":1}],
		"text":"Orders","html":"<h1 class=\"title\">Orders</h1>","styles":{"font-size":"24px","font-weight":"600"},
		"rect":{"x":10,"y":20,"width":300,"height":40},"scrollX":0,"scrollY":100,"dpr":2,
		"frameworks":[{"framework":"angular","component":"OrdersComponent","selector":"app-orders","owner":true,"inputs":{"title":"\"Orders\""}}]})");
	CHECK(json.has_value());
	auto e = parse_element(*json);
	CHECK(e && e->chain.size() == 2 && e->chain[0].tag == "h1" && e->chain[0].attrs.size() == 1 && e->chain[0].testid_unique);
	CHECK(e && e->styles.size() == 2 && e->rect.width == 300 && e->scroll_y == 100 && e->device_pixel_ratio == 2);
	CHECK(e && e->frameworks.size() == 1 && e->frameworks[0].selector == "app-orders" && e->frameworks[0].inputs.size() == 1);
	CHECK(e && build_selector(e->chain) == "[data-testid=\"heading\"]");
	CHECK(!parse_element(*Json::parse(R"({"chain":[]})")));

	CHECK(normalize_source_path("webpack://my-app/./src/app/x.component.ts") == "src/app/x.component.ts");
	CHECK(normalize_source_path("webpack:///./src/App.jsx") == "src/App.jsx");
	CHECK(normalize_source_path("http://localhost:5173/src/App.tsx?t=1700000000") == "src/App.tsx");
	CHECK(normalize_source_path("/@fs/home/me/proj/src/App.vue") == "/home/me/proj/src/App.vue");
	CHECK(normalize_source_path("file:///C:/proj/src/a.ts") == "C:/proj/src/a.ts");
	CHECK(normalize_source_path("/src/lib/Card.svelte") == "src/lib/Card.svelte");
	CHECK(normalize_source_path("/home/me/proj/src/App.tsx") == "/home/me/proj/src/App.tsx");

	// React up to 18: _debugSource
	FrameworkInfo react;
	react.framework = "react";
	react.component = "OrdersPage";
	react.file = "/home/me/shop/src/pages/Orders.tsx";
	react.line = 42;
	react.column = 7;
	auto c = source_candidates(element_with({ react }));
	CHECK(c.size() == 1 && c[0].file == "/home/me/shop/src/pages/Orders.tsx" && c[0].line == 42 && c[0].confidence > 0.9);
	// React 19: the creation stack (the runtime's frames skipped)
	FrameworkInfo react19;
	react19.framework = "react";
	react19.component = "App";
	react19.stack = "Error: react-stack-top-frame\n    at exports.jsxDEV (http://localhost:5173/node_modules/.vite/deps/react_jsx-dev-runtime.js?v=1:250:30)\n"
					"    at App (http://localhost:5173/src/App.tsx?t=1712:31:9)\n    at renderWithHooks (http://localhost:5173/node_modules/.vite/deps/chunk-X.js:1:2)";
	c = source_candidates(element_with({ react19 }));
	CHECK(c.size() == 1 && c[0].file == "src/App.tsx" && c[0].line == 31 && c[0].column == 9 && c[0].component == "App");
	// Vue: the component's file, no line
	FrameworkInfo vue;
	vue.framework = "vue";
	vue.component = "OrderList";
	vue.file = "/home/me/shop/src/components/OrderList.vue";
	vue.owner = true;
	c = source_candidates(element_with({ vue }));
	CHECK(c.size() == 1 && c[0].line == 0 && c[0].why.find("Vue") != std::string::npos);
	// Svelte
	FrameworkInfo svelte;
	svelte.framework = "svelte";
	svelte.file = "src/routes/+page.svelte";
	svelte.line = 12;
	c = source_candidates(element_with({ svelte }));
	CHECK(c.size() == 1 && c[0].file == "src/routes/+page.svelte" && c[0].line == 12);
	// Angular: a component to find (by selector), the element's own and its owner
	FrameworkInfo ng;
	ng.framework = "angular";
	ng.component = "OrdersComponent";
	ng.selector = "app-orders";
	ng.owner = true;
	FrameworkInfo attr;
	attr.framework = "attribute";
	attr.file = "src/app/orders/orders.component.html";
	attr.line = 3;
	c = source_candidates(element_with({ ng, attr }));
	CHECK(c.size() == 2 && c[0].framework == "attribute" && c[1].framework == "angular" && c[1].selector == "app-orders" && c[1].file.empty());
}

void test_templates() {
	const std::string html = "<div class=\"header\">\n  <h1>Other</h1>\n  <h1\n     class=\"title big\">\n    Orders\n  </h1>\n</div>\n";
	PickedElement e = element_with({});
	e.chain[0].classes = { "title", "big" };
	CHECK(locate_in_template(html, e) == 3);
	// the text alone, when no tag matches
	e.chain[0].tag = "span";
	CHECK(locate_in_template(html, e) == 5);
	// an inline template, the tag after it
	const std::string ts = "@Component({\n  selector: 'app-x',\n  template: `\n    <h1 class=\"title\">Orders</h1>\n  `,\n  styleUrls: ['./x.css', './y.scss']\n})\nexport class X {}\n";
	e.chain[0].tag = "h1";
	CHECK(inline_template_line(ts) == 3);
	CHECK(locate_in_template(ts, e, 3) == 4);
	CHECK(template_url_of("@Component({ selector: 'app-orders', templateUrl: './orders.component.html' })") == "./orders.component.html");
	CHECK(template_url_of(ts).empty());
	const auto styles = style_urls_of(ts);
	CHECK(styles.size() == 2 && styles[0] == "./x.css" && styles[1] == "./y.scss");
	CHECK(style_urls_of("styleUrl: './a.css'").size() == 1);
}

void test_source_maps() {
	// line 1 -> a.ts line 1; line 2 col 0 -> a.ts line 2; col 4 -> b.ts line 10 col 2
	const auto map = SourceMap::parse(R"({"version":3,"sources":["a.ts","b.ts"],"sourceRoot":"","mappings":"AAAA;AACA,ICQE"})");
	CHECK(map.has_value());
	if (map) {
		auto p = map->lookup(1, 0);
		CHECK(p && p->source == "a.ts" && p->line == 1);
		p = map->lookup(2, 0);
		CHECK(p && p->source == "a.ts" && p->line == 2);
		p = map->lookup(2, 6);
		CHECK(p && p->source == "b.ts" && p->line == 10 && p->column == 2);
		CHECK(!map->lookup(9, 0));
	}
	CHECK(!SourceMap::parse("{}"));
	CHECK(source_map_url("var a=1;\n//# sourceMappingURL=main.js.map\n") == "main.js.map");
	CHECK(source_map_url("x") == "");
	CHECK(resolve_url("http://localhost:4200/main.js?v=1", "main.js.map") == "http://localhost:4200/main.js.map");
	CHECK(resolve_url("http://localhost:4200/a/b/c.js", "../d.js.map") == "http://localhost:4200/a/d.js.map");
	CHECK(resolve_url("http://localhost:4200/a/c.js", "/x.map") == "http://localhost:4200/x.map");
	CHECK(resolve_url("http://h/a.js", "data:application/json;base64,e30=").starts_with("data:"));
}

void test_console() {
	auto log = console_entry("Runtime.consoleAPICalled", *Json::parse(R"J({"type":"error","args":[{"type":"string","value":"boom"},{"type":"number","value":3}],
		"stackTrace":{"callFrames":[{"functionName":"load","url":"http://localhost:4200/main.js","lineNumber":9,"columnNumber":4}]}})J"));
	CHECK(log && log->level == "error" && log->text == "boom 3" && log->line == 10 && log->column == 5 && log->stack.find("at load") != std::string::npos);
	auto ex = console_entry("Runtime.exceptionThrown", *Json::parse(R"J({"exceptionDetails":{"text":"Uncaught","lineNumber":0,"columnNumber":10,"url":"http://h/x.js",
		"exception":{"description":"TypeError: x is undefined\n    at f (http://h/x.js:1:11)"}}})J"));
	CHECK(ex && ex->level == "exception" && ex->text == "TypeError: x is undefined" && ex->stack.find("at f") != std::string::npos);
	auto net = console_entry("Log.entryAdded", *Json::parse(R"J({"entry":{"source":"network","level":"error","text":"Failed to load resource: 404","url":"http://h/api"}})J"));
	CHECK(net && net->level == "network");
	CHECK(!console_entry("Page.loadEventFired", Json::object()));
	ConsoleEntry mapped = *log;
	mapped.source = "src/app/orders/orders.component.ts:12:5";
	NetworkFailure f{ "GET", "http://localhost:4200/api/orders", "404 Not Found", 404, "Fetch", 0, 0 };
	const std::string md = errors_markdown({ mapped }, { f }, "http://localhost:4200/");
	CHECK(md.find("boom 3") != std::string::npos && md.find("src/app/orders/orders.component.ts:12:5") != std::string::npos);
	CHECK(md.find("GET http://localhost:4200/api/orders → 404 Not Found (Fetch)") != std::string::npos);
}

void test_links() {
	CHECK(is_local_url("http://localhost:4200/x") && is_local_url("http://127.0.0.1:8080") && is_local_url("https://app.localhost") &&
		  is_local_url("http://[::1]:3000/") && !is_local_url("https://example.com") && !is_local_url("file:///x"));
	CHECK(route_link("http://localhost:4200", LinkMode::Auto, false) == LinkTarget::Internal);
	CHECK(route_link("http://localhost:4200", LinkMode::Auto, true) == LinkTarget::External);
	CHECK(route_link("https://example.com", LinkMode::Auto, false) == LinkTarget::External);
	CHECK(route_link("https://example.com", LinkMode::Auto, true) == LinkTarget::Internal);
	CHECK(route_link("https://example.com", LinkMode::Internal, false) == LinkTarget::Internal);
	CHECK(route_link("http://localhost:1", LinkMode::External, false) == LinkTarget::External);
	CHECK(route_link("mailto:a@b.c", LinkMode::Internal, true) == LinkTarget::External);
	CHECK(link_mode_from("internal") == LinkMode::Internal && std::string(link_mode_name(LinkMode::External)) == "external");

	CHECK(dev_server_url("  ➜  Local:   http://localhost:5173/") == "http://localhost:5173/");
	CHECK(dev_server_url("** Angular Live Development Server is listening on localhost:4200, open your browser on http://localhost:4200/ **") == "http://localhost:4200/");
	CHECK(dev_server_url("  Local:        http://localhost:3000") == "http://localhost:3000");
	CHECK(dev_server_url("Tomcat started on port 8080 (http) with context path ''") == "http://localhost:8080");
	CHECK(dev_server_url("Tomcat started on port(s): 8081 (http)") == "http://localhost:8081");
	CHECK(dev_server_url("Serving at http://0.0.0.0:8000/.") == "http://localhost:8000/");
	CHECK(dev_server_url("Compiled successfully.") == "");
	CHECK(dev_server_url("  ➜  Network: http://192.168.1.4:5173/") == "");

	CHECK(rewrite_forwarded("http://localhost:4200/orders?x=1", { { 4200, 51234 } }) == "http://localhost:51234/orders?x=1");
	CHECK(rewrite_forwarded("http://localhost:3000/", { { 4200, 51234 } }) == "http://localhost:3000/");
	CHECK(rewrite_forwarded("https://example.com:4200/", { { 4200, 1 } }) == "https://example.com:4200/");
	CHECK(local_port("http://localhost:4200/") == 4200 && local_port("http://localhost/") == 80 && local_port("https://x.io") == 0);

	CHECK(normalize_typed_url("localhost:4200") == "http://localhost:4200");
	CHECK(normalize_typed_url(":8080/x") == "http://localhost:8080/x");
	CHECK(normalize_typed_url("example.com/docs") == "https://example.com/docs");
	CHECK(normalize_typed_url("http://a.b") == "http://a.b");
	CHECK(normalize_typed_url("angular signals") == "https://duckduckgo.com/?q=angular+signals");
	const std::vector<std::string> history = { "http://localhost:4200/orders", "https://www.example.com/", "http://localhost:3000/" };
	auto completed = complete_url(history, "local");
	CHECK(completed.size() == 2 && completed[0] == "http://localhost:4200/orders");
	completed = complete_url(history, "exa");
	CHECK(completed.size() == 1 && completed[0] == "https://www.example.com/");
	completed = complete_url(history, "orders");
	CHECK(completed.size() == 1);

	bool called = false;
	CHECK(!open_link("http://x", false));
	set_link_handler([&](const std::string&, bool) { return called = true; });
	CHECK(open_link("http://x", false) && called);
	set_link_handler(nullptr);
}

void test_markdown() {
	PickedElement e = element_with({});
	e.selector = "app-orders > div.header > h1.title";
	e.styles = { { "font-size", "24px" } };
	e.rect = { 10, 20, 300, 40 };
	e.outer_html = "<h1 class=\"title\">Orders</h1>";
	FrameworkInfo ng;
	ng.framework = "angular";
	ng.component = "OrdersComponent";
	ng.inputs = { { "title", "\"Orders\"" } };
	e.frameworks = { ng };
	SourceCandidate t;
	t.framework = "angular";
	t.component = "OrdersComponent";
	t.file = "/work/shop/src/app/orders/orders.component.html";
	t.line = 12;
	t.resolved = true;
	t.confidence = 0.9;
	t.why = "Angular component OrdersComponent (template)";
	CHECK(chip_label(e, { t }) == "<h1.title> \xC2\xB7 orders.component.html:12");
	CHECK(chip_label(e, {}) == "<h1.title>");
	const std::string md = context_markdown(e, { t }, "/work/shop");
	CHECK(md.find("`src/app/orders/orders.component.html:12`") != std::string::npos);
	CHECK(md.find("Selector: `app-orders > div.header > h1.title`") != std::string::npos);
	CHECK(md.find("font-size: 24px") != std::string::npos && md.find("Inputs of OrdersComponent: title = \"Orders\"") != std::string::npos);
	CHECK(md.find("```html\n<h1 class=\"title\">Orders</h1>") != std::string::npos);
}

// a workspace in memory: search is a plain / regex match per line
WorkspaceIo memory_io(std::map<std::string, std::string> files) {
	auto shared = std::make_shared<std::map<std::string, std::string>>(std::move(files));
	WorkspaceIo io;
	io.read = [shared](const std::string& path, std::function<void(std::optional<std::string>)> done) {
		const auto it = shared->find(path);
		done(it == shared->end() ? std::nullopt : std::optional<std::string>(it->second));
	};
	io.search = [shared](const std::string& root, const std::string& query, bool regex, const std::string& include, std::function<void(std::vector<WorkspaceHit>)> done) {
		std::vector<WorkspaceHit> hits;
		Matcher matcher(query, SearchOptions{ true, false, regex });
		GlobList globs(include);
		for (const auto& [path, text] : *shared) {
			if (!path.starts_with(root + "/")) continue;
			const std::string rel = path.substr(root.size() + 1);
			if (!globs.empty() && !globs.matches(rel)) continue;
			for (const auto& h : text_search::search(text, matcher)) hits.push_back({ path, h.line + 1, h.preview });
		}
		done(std::move(hits));
	};
	return io;
}

void test_resolver() {
	CHECK(join_relative("/w/src/app/orders", "./orders.component.html") == "/w/src/app/orders/orders.component.html");
	CHECK(join_relative("/w/src/app/orders", "../shared/x.css") == "/w/src/app/shared/x.css");
	CHECK(join_relative("ssh://host/home/me/w", "src/a.ts") == "ssh://host/home/me/w/src/a.ts");
	CHECK(parent_dir("/w/a/b.ts") == "/w/a");

	const std::map<std::string, std::string> files = {
		{ "/w/src/app/orders/orders.component.ts",
			"import { Component, Input } from '@angular/core';\n\n@Component({\n  selector: 'app-orders',\n  templateUrl: './orders.component.html',\n  styleUrls: ['./orders.component.css'],\n})\nexport class OrdersComponent {\n  @Input() title = 'Orders';\n}\n" },
		{ "/w/src/app/orders/orders.component.html", "<div class=\"header\">\n  <h1 class=\"title\">{{ title }}</h1>\n</div>\n" },
		{ "/w/src/app/orders/orders.component.css", "h1 { color: red; }\n" },
		{ "/w/src/pages/Orders.tsx", "export function Orders() {\n  return (\n    <div>\n      <h1 className=\"title\">Orders</h1>\n    </div>\n  );\n}\n" },
		{ "/w/src/static/about.html", "<main>\n  <p class=\"lead\">Read more about us</p>\n</main>\n" },
	};
	// Angular: by selector -> class, template (with the element's line), styles
	FrameworkInfo ng;
	ng.framework = "angular";
	ng.component = "OrdersComponent";
	ng.selector = "app-orders";
	ng.owner = true;
	PickedElement e = element_with({ ng });
	std::vector<SourceCandidate> out;
	resolve_sources(e, source_candidates(e), { "/w" }, memory_io(files), [&](std::vector<SourceCandidate> r) { out = std::move(r); });
	CHECK(out.size() == 3);
	CHECK(!out.empty() && out[0].file == "/w/src/app/orders/orders.component.html" && out[0].line == 2 && out[0].resolved && out[0].confidence >= 0.9);
	CHECK(out.size() >= 2 && out[1].file == "/w/src/app/orders/orders.component.ts" && out[1].line == 4);
	CHECK(out.size() >= 3 && out[2].file == "/w/src/app/orders/orders.component.css");
	// a production build: only the host's tag; the class name read from the file
	ng.component.clear();
	e = element_with({ ng });
	resolve_sources(e, source_candidates(e), { "/w" }, memory_io(files), [&](std::vector<SourceCandidate> r) { out = std::move(r); });
	CHECK(!out.empty() && out[0].line == 2 && out[0].component == "OrdersComponent");
	// a path of the dev server (relative), found under the root; one from another machine, by its tail
	FrameworkInfo react;
	react.framework = "react";
	react.file = "/app/src/pages/Orders.tsx"; // a container's path
	react.line = 4;
	e = element_with({ react });
	resolve_sources(e, source_candidates(e), { "/w" }, memory_io(files), [&](std::vector<SourceCandidate> r) { out = std::move(r); });
	CHECK(!out.empty() && out[0].file == "/w/src/pages/Orders.tsx" && out[0].line == 4 && out[0].resolved);
	// nothing from a framework: the text in the templates, then the class
	PickedElement plain = element_with({});
	plain.chain = { step("p", "", { "lead" }), step("main"), step("body") };
	plain.text = "Read more about us";
	resolve_sources(plain, source_candidates(plain), { "/w" }, memory_io(files), [&](std::vector<SourceCandidate> r) { out = std::move(r); });
	CHECK(out.size() == 1 && out[0].file == "/w/src/static/about.html" && out[0].line == 2 && out[0].framework == "text");
	plain.text = "nowhere";
	resolve_sources(plain, source_candidates(plain), { "/w" }, memory_io(files), [&](std::vector<SourceCandidate> r) { out = std::move(r); });
	CHECK(out.size() == 1 && out[0].framework == "class" && out[0].line == 2);
}

// ---------------------------------------------------------------------------
//  End to end: a real headless browser
// ---------------------------------------------------------------------------

int free_port() {
	net::Listener l;
	std::string error;
	if (!l.start(0, [](net::socket_t s) { net::close_socket(s); }, error)) return 0;
	const int port = l.port();
	l.stop();
	return port;
}

void test_end_to_end(const fs::path& dir) {
	const auto chrome = find_chrome();
	if (!chrome) {
		std::printf("end to end: no Chrome / Edge / Chromium found, skipped\n");
		return;
	}
	if (Process::which("python3").empty()) {
		std::printf("end to end: no python3, skipped\n");
		return;
	}
	const fs::path www = dir / "www", work = dir / "workspace";
	write(work / "src/app/orders/orders.component.ts",
		"import { Component } from '@angular/core';\n\n@Component({\n  selector: 'app-orders',\n  templateUrl: './orders.component.html',\n  styleUrls: ['./orders.component.css'],\n})\nexport class OrdersComponent {\n  title = 'Orders';\n}\n");
	write(work / "src/app/orders/orders.component.html", "<section class=\"page\">\n  <div class=\"header\">\n    <h1 class=\"title\">{{ title }}</h1>\n  </div>\n</section>\n");
	write(work / "src/app/orders/orders.component.css", ".title { font-size: 24px; }\n");
	// the page: what an Angular dev build renders, and an `ng` global like Angular's dev mode one
	write(www / "index.html", R"(<!doctype html><html><head><meta charset="utf-8"><title>Shop</title>
<style>body{margin:0;font-family:sans-serif}.title{font-size:24px;font-weight:600;margin:20px}</style></head>
<body><app-orders _nghost-ng-c1><section _ngcontent-ng-c1 class="page"><div _ngcontent-ng-c1 class="header">
<h1 _ngcontent-ng-c1 class="title ng-star-inserted">Orders</h1></div></section></app-orders>
<script>
class OrdersComponent { constructor() { this.title = 'Orders'; } }
OrdersComponent.ɵcmp = { selectors: [['app-orders']], inputs: { title: 'title' } };
const instance = new OrdersComponent();
window.ng = {
  getComponent: (el) => el.tagName === 'APP-ORDERS' ? instance : null,
  getOwningComponent: (el) => el.closest('app-orders') ? instance : null,
};
console.error('fixture error', 42);
</script></body></html>)");

	const int port = free_port();
	CHECK(port > 0);
	auto server = Process::spawn_tree({ "python3", "-m", "http.server", std::to_string(port), "--bind", "127.0.0.1" }, www, [](std::string_view) {}, [](int) {});
	CHECK(server != nullptr);
	if (!server) return;
	// the server answers
	for (int i = 0; i < 100; ++i) {
		std::string error;
		const net::socket_t s = net::connect_tcp("127.0.0.1", port, error);
		if (s != net::invalid_socket()) {
			net::close_socket(s);
			break;
		}
		std::this_thread::sleep_for(std::chrono::milliseconds(50));
	}

	ChromeProcess browser;
	std::string error;
	const std::string ws_url = browser.start(*chrome, dir / "browser-profile", error);
	CHECK(!ws_url.empty());
	if (ws_url.empty()) {
		std::fprintf(stderr, "chrome: %s\n", error.c_str());
		server->terminate();
		return;
	}
	auto cdp = std::make_shared<CdpClient>();
	CHECK(cdp->connect(ws_url, error));

	// the events the test waits for
	std::mutex mutex;
	std::condition_variable cv;
	bool loaded = false;
	int backend_node = 0;
	std::vector<ConsoleEntry> console;
	cdp->on_event([&](const std::string& method, const Json& params, const std::string&) {
		std::lock_guard lock(mutex);
		if (method == "Page.loadEventFired") loaded = true;
		else if (method == "Overlay.inspectNodeRequested") backend_node = params["backendNodeId"].as_int();
		else if (auto entry = console_entry(method, params)) console.push_back(*entry);
		cv.notify_all();
	});
	auto wait_for = [&](auto predicate) {
		std::unique_lock lock(mutex);
		return cv.wait_for(lock, std::chrono::seconds(30), predicate);
	};

	const auto target = cdp->call("Target.createTarget", Json::object({ { "url", "about:blank" } }), error);
	CHECK(target.has_value());
	const auto attached = cdp->call("Target.attachToTarget", Json::object({ { "targetId", (*target)["targetId"].as_string() }, { "flatten", true } }), error);
	const std::string session = attached ? (*attached)["sessionId"].as_string() : std::string();
	CHECK(!session.empty());
	for (const char* domain : { "Page.enable", "Runtime.enable", "DOM.enable", "Overlay.enable" }) CHECK(cdp->call(domain, Json::object(), error, session).has_value());
	cdp->call("Emulation.setDeviceMetricsOverride", Json::object({ { "width", 900 }, { "height", 600 }, { "deviceScaleFactor", 1 }, { "mobile", false } }), error, session);
	cdp->call("Page.navigate", Json::object({ { "url", std::format("http://127.0.0.1:{}/index.html", port) } }), error, session);
	CHECK(wait_for([&] { return loaded; }));
	CHECK(wait_for([&] { return !console.empty(); }));
	{
		std::lock_guard lock(mutex);
		CHECK(!console.empty() && console[0].level == "error" && console[0].text == "fixture error 42");
	}

	// the picker: inspect mode, a click on the heading, the node it reports
	CHECK(cdp->call("Overlay.setInspectMode", Json::object({ { "mode", "searchForNode" }, { "highlightConfig", highlight_config() } }), error, session).has_value());
	const auto box = cdp->call("Runtime.evaluate",
		Json::object({ { "expression", "(() => { const r = document.querySelector('h1').getBoundingClientRect(); return { x: r.x + r.width / 2, y: r.y + r.height / 2 }; })()" },
			{ "returnByValue", true } }),
		error, session);
	const double x = box ? (*box)["result"]["value"]["x"].as_number() : 0, y = box ? (*box)["result"]["value"]["y"].as_number() : 0;
	CHECK(x > 0 && y > 0);
	for (const char* type : { "mouseMoved", "mousePressed", "mouseReleased" }) {
		Json ev = Json::object({ { "type", type }, { "x", x }, { "y", y }, { "button", std::string(type) == "mouseMoved" ? "none" : "left" }, { "clickCount", 1 } });
		cdp->call("Input.dispatchMouseEvent", std::move(ev), error, session);
	}
	CHECK(wait_for([&] { return backend_node != 0; }));

	std::promise<std::optional<PickedElement>> picked;
	inspect_node(cdp, session, Json::object({ { "backendNodeId", backend_node } }), true,
		[&](std::optional<PickedElement> e, std::string) { picked.set_value(std::move(e)); });
	auto future = picked.get_future();
	CHECK(future.wait_for(std::chrono::seconds(30)) == std::future_status::ready);
	const auto element = future.get();
	CHECK(element.has_value());
	if (element) {
		CHECK(element->chain.size() >= 4 && element->chain[0].tag == "h1" && element->text == "Orders");
		CHECK(element->selector == "app-orders > section.page > div.header > h1.title");
		CHECK(element->screenshot_png.size() > 100 && element->screenshot_png.substr(1, 3) == "PNG");
		bool found_style = false;
		for (const auto& [k, v] : element->styles) found_style = found_style || (k == "font-size" && v == "24px");
		CHECK(found_style);
		CHECK(element->frameworks.size() == 1 && element->frameworks[0].framework == "angular" && element->frameworks[0].component == "OrdersComponent" &&
			  element->frameworks[0].selector == "app-orders" && element->frameworks[0].owner);
		CHECK(!element->frameworks.empty() && element->frameworks[0].inputs.size() == 1 && element->frameworks[0].inputs[0].second == "\"Orders\"");

		// the workspace: searched on the disk as the editor's local host does
		WorkspaceIo io;
		io.read = [](const std::string& path, std::function<void(std::optional<std::string>)> done) {
			std::string text;
			done(files::read(fs::path(path), text) ? std::optional<std::string>(std::move(text)) : std::nullopt);
		};
		io.search = [](const std::string& root, const std::string& query, bool regex, const std::string& include, std::function<void(std::vector<WorkspaceHit>)> done) {
			text_search::TreeQuery q;
			q.root = fs::path(root);
			q.matcher = Matcher(query, SearchOptions{ true, false, regex });
			q.include = GlobList(include);
			q.skip_dir = &file_index::skipped_dir;
			std::vector<WorkspaceHit> hits;
			std::atomic<bool> cancelled{ false };
			text_search::search_tree(q, cancelled, [&](std::vector<text_search::FileHits>&& batch) {
				for (auto& f : batch)
					for (auto& h : f.hits) hits.push_back({ root + "/" + f.path, h.line + 1, h.preview });
			});
			done(std::move(hits));
		};
		std::vector<SourceCandidate> resolved;
		resolve_sources(*element, source_candidates(*element), { files::generic(work) }, io, [&](std::vector<SourceCandidate> r) { resolved = std::move(r); });
		CHECK(!resolved.empty() && resolved[0].file.ends_with("src/app/orders/orders.component.html") && resolved[0].line == 3);
		const std::string md = context_markdown(*element, resolved, files::generic(work));
		CHECK(md.find("src/app/orders/orders.component.html:3") != std::string::npos);
		CHECK(chip_label(*element, resolved) == "<h1.title> \xC2\xB7 orders.component.html:3");
	}

	// browser_dom_query's expression
	const auto query = cdp->call("Runtime.evaluate", Json::object({ { "expression", dom_query_expression("h1.title", 5) }, { "returnByValue", true } }), error, session);
	CHECK(query && (*query)["result"]["value"]["count"].as_int() == 1 && (*query)["result"]["value"]["matches"][0]["text"].as_string() == "Orders");

	cdp->close();
	browser.stop();
	CHECK(!browser.running());
	server->terminate();
	server.reset();
}

// the view's geometry and which screencast frames belong to the viewport applied (browser/viewport)
void test_viewport() {
	using namespace ed::browser;
	// the view's size: whole CSS pixels painted at their size (a fractional view at 125% on Windows)
	Viewport v = fit_viewport(1003.6f, 701.2f, 0, 0, 1.0f);
	CHECK(v.css_w == 1003 && v.css_h == 701);
	CHECK(v.rect_w == 1003.0f && v.rect_h == 701.0f && v.rect_x == 0 && v.rect_y == 0);
	v = fit_viewport(1000, 700, 0, 0, 2.0f);
	CHECK(v.css_w == 500 && v.css_h == 350 && v.rect_w == 1000.0f);
	// a device fitted in the view, centred on whole pixels
	v = fit_viewport(857, 606, 390, 844, 1.0f);
	CHECK(v.css_w == 390 && v.css_h == 844);
	CHECK(std::fabs(v.rect_h - (606 - 32)) < 0.01f);
	CHECK(v.rect_x == std::round(v.rect_x) && v.rect_y == std::round(v.rect_y));
	// the key changes only with what the page is told: the same size twice sends nothing again
	// (the page told 8 times a second relaid itself out and its frames restarted: it shook)
	CHECK(fit_viewport(1147, 726, 0, 0, 1).key(0, 2) == fit_viewport(1147.2f, 726.4f, 0, 0, 1).key(0, 2));
	CHECK(fit_viewport(1147, 726, 0, 0, 1).key(0, 2) != fit_viewport(1147, 726, 0, 0, 1).key(0, 1));
	CHECK(fit_viewport(1147, 726, 0, 0, 1).key(0, 1) != fit_viewport(1147, 726, 0, 0, 1).key(2, 1));
	// frames: any scale with the viewport's proportions (1x in headless, 2x, the 1.25x screenshot)
	CHECK(frame_fits(1147, 726, 1147, 726));
	CHECK(frame_fits(2294, 1452, 1147, 726));
	CHECK(frame_fits(1254, 877, 1003, 701));
	CHECK(frame_fits(530, 1148, 390, 844));
	// ...not one of the size before a resize, still in flight (it would be stretched: a jump)
	CHECK(!frame_fits(1147, 726, 857, 606));
	CHECK(!frame_fits(785, 497, 785, 517));
	CHECK(!frame_fits(390, 844, 857, 606));
	CHECK(!frame_fits(0, 0, 857, 606));
	CHECK(!frame_fits(857, 606, 0, 0));

	// sharpness: the page at the screen's pixels, the editor's UI scale left out (Windows at 100%
	// with the UI 15% larger: 1, not 1.15; Retina: 2; 125% / 150%)
	CHECK(device_scale(1.15f, 1.15f) == 1.0f);
	CHECK(device_scale(2.0f, 1.0f) == 2.0f);
	CHECK(device_scale(1.25f, 1.0f) == 1.25f && device_scale(1.5f, 1.0f) == 1.5f);
	CHECK(device_scale(2.3f, 1.15f) == 2.0f);
	// the view in logical units holds whole CSS pixels of the screen's size: 997.17 units at 1.15
	// are 1146.75 pixels -> 1146 CSS pixels at 1x, painted in 996.52 units (1146 pixels, no stretch)
	v = fit_viewport(997.17f, 608.61f, 0, 0, 1.0f, 1.0f / 1.15f);
	CHECK(v.css_w == 1146 && v.css_h == 699);
	CHECK(std::fabs(v.rect_w * 1.15f - 1146.0f) < 0.01f && std::fabs(v.rect_h * 1.15f - 699.0f) < 0.01f);
	v = fit_viewport(1147, 726, 0, 0, 1.0f, 2.0f / 2.0f); // Retina: CSS = logical units
	CHECK(v.css_w == 1147 && v.rect_w == 1147.0f);
	// a frame rendered for these pixels: screencast rounds up (1147 x 1.25 = 1433.75 -> 1434),
	// screenshots to the nearest; one of another scale is not
	CHECK(frame_native(2294, 1452, 1147, 726, 2.0f));
	CHECK(frame_native(1434, 908, 1147, 726, 1.25f) && frame_native(1433, 907, 1147, 726, 1.25f));
	CHECK(frame_native(1721, 1089, 1147, 726, 1.5f));
	CHECK(!frame_native(1147, 726, 1147, 726, 2.0f)); // the 1x frame of headless Chrome
	CHECK(!frame_native(1435, 908, 1147, 726, 1.25f));
	CHECK(!frame_native(0, 0, 1147, 726, 1.0f));
	// texel for pixel when native; scaled (a zoom, a device) filtered
	CHECK(frame_filter(true, 2294, 1452, 1147, 726, 2.0f) == FrameFilter::Pixels);
	CHECK(frame_filter(false, 780, 1688, 265, 574, 2.0f) == FrameFilter::Mipmap); // a phone shrunk
	CHECK(frame_filter(false, 1147, 726, 1147, 726, 2.0f) == FrameFilter::Linear); // a 1x frame magnified
	// Chrome's JPEG copy of the lossless picture is the same page; a change (a caret: dark on white) is not
	std::vector<uint8_t> a(16 * 4, 255), b = a;
	for (size_t i = 0; i < b.size(); i += 4) b[i + 2] = 230, b[i] = 250;          // JPEG noise (colour)
	CHECK(same_picture(a.data(), b.data(), 16));
	b[20] = b[21] = b[22] = 40;                                                     // one dark pixel
	CHECK(!same_picture(a.data(), b.data(), 16));
}

} // namespace


// ---------------------------------------------------------------------------
//  The frames' pipe (browser/frames.hpp): one decode at a time, the newest frame only, every frame
//  acknowledged once (shown or dropped), nothing growing, nothing announced once closed
// ---------------------------------------------------------------------------

// "W,H,V": a W x H picture of value V (what the fake decoder makes of it)
std::string fake_frame(int w, int h, int v) { return std::to_string(w) + "," + std::to_string(h) + "," + std::to_string(v); }

struct PipeRig {
	std::mutex mutex;
	std::condition_variable cv;
	int ready_calls = 0;
	std::atomic<int> decoding{ 0 }, max_decoding{ 0 };
	std::atomic<int> decode_ms{ 0 };
	std::vector<std::thread> threads;
	std::mutex threads_mutex;
	double clock = 100.0;
	std::shared_ptr<FramePipe> pipe;

	PipeRig() {
		FrameHooks h;
		h.decode = [this](std::string_view text, Frame& out) {
			const int now = ++decoding;
			int seen = max_decoding;
			while (now > seen && !max_decoding.compare_exchange_weak(seen, now)) {
			}
			if (decode_ms) std::this_thread::sleep_for(std::chrono::milliseconds(decode_ms.load()));
			int w = 0, hh = 0, v = 0;
			const bool ok = std::sscanf(std::string(text).c_str(), "%d,%d,%d", &w, &hh, &v) == 3 && w > 0 && hh > 0;
			if (ok) {
				out.w = w;
				out.h = hh;
				out.rgba.assign(static_cast<size_t>(w) * hh * 4, static_cast<uint8_t>(v));
			}
			--decoding;
			return ok;
		};
		h.run = [this](std::function<void()> task) {
			std::lock_guard lock(threads_mutex);
			threads.emplace_back(std::move(task));
		};
		h.ready = [this] {
			std::lock_guard lock(mutex);
			++ready_calls;
			cv.notify_all();
		};
		h.clock = [this] { return clock; };
		pipe = std::make_shared<FramePipe>(std::move(h));
	}
	~PipeRig() { join(); }
	void join() {
		for (;;) {
			std::vector<std::thread> list;
			{
				std::lock_guard lock(threads_mutex);
				list.swap(threads);
			}
			if (list.empty()) return;
			for (auto& t : list) t.join();
		}
	}
	// waits for a ready() call (true) or `ms`
	bool wait_ready(int calls, int ms = 2000) {
		std::unique_lock lock(mutex);
		return cv.wait_for(lock, std::chrono::milliseconds(ms), [&] { return ready_calls >= calls; });
	}
};

void test_frame_pipe() {
	// a flood: frames come faster than they decode; the UI takes what is ready meanwhile
	{
		PipeRig rig;
		rig.decode_ms = 4;
		rig.pipe->set_viewport(200, 100);
		std::atomic<bool> done{ false };
		std::set<int> acked;
		int shown = 0;
		size_t most = 0;
		std::thread reader([&] {
			for (int i = 1; i <= 300; ++i) {
				rig.pipe->push_frame(fake_frame(200, 100, i % 250), i);
				if (i % 3 == 0) std::this_thread::sleep_for(std::chrono::milliseconds(1));
			}
			done = true;
		});
		auto take_all = [&] {
			FramePipe::Out out = rig.pipe->take();
			if (out.frame) ++shown;
			for (int a : out.acks) {
				CHECK(acked.insert(a).second); // never twice
			}
			most = std::max(most, rig.pipe->held_bytes());
		};
		while (!done) {
			take_all();
			std::this_thread::sleep_for(std::chrono::milliseconds(2));
		}
		reader.join();
		rig.join();
		take_all();
		const FramePipe::Stats st = rig.pipe->stats();
		CHECK(st.received == 300);
		CHECK(acked.size() == 300); // every frame acknowledged, shown or dropped
		CHECK(st.max_decoding == 1 && rig.max_decoding == 1);
		CHECK(st.decoded < 300 && st.dropped > 0); // the ones that waited were replaced
		CHECK(shown > 0 && shown <= st.decoded);
		// never more than a message waiting, a picture ready, one held and one refined
		CHECK(most <= 4 * 200 * 100 * 4 + 64);
	}
	// the copy Chrome sends of a lossless picture is not shown (it would undo it)
	{
		PipeRig rig;
		rig.pipe->set_viewport(200, 100);
		const int shot = rig.pipe->begin_shot();
		CHECK(shot == 1);
		CHECK(rig.pipe->begin_shot() == 0); // one on its way
		rig.pipe->push_shot(fake_frame(200, 100, 7), shot);
		CHECK(rig.wait_ready(1));
		FramePipe::Out out = rig.pipe->take();
		CHECK(out.frame && !out.cast && out.acks.empty());
		rig.pipe->push_frame(fake_frame(200, 100, 8), 41); // its JPEG copy (a little off)
		CHECK(rig.wait_ready(2));
		out = rig.pipe->take();
		CHECK(!out.frame && out.acks == std::vector<int>{ 41 });
		CHECK(rig.pipe->stats().echoes == 1);
		rig.pipe->push_frame(fake_frame(200, 100, 200), 42); // a change: shown
		CHECK(rig.wait_ready(3));
		out = rig.pipe->take();
		CHECK(out.frame && out.cast && out.frame->rgba[0] == 200 && out.acks == std::vector<int>{ 42 });
		CHECK(rig.pipe->cast_frames() == 1);
	}
	// a frame that comes while the picture is taken waits for it; another picture than the frame:
	// the frame (the page changed after the picture)
	{
		PipeRig rig;
		rig.pipe->set_viewport(200, 100);
		const int shot = rig.pipe->begin_shot();
		rig.pipe->push_frame(fake_frame(200, 100, 90), 5);
		CHECK(rig.wait_ready(1));
		FramePipe::Out out = rig.pipe->take();
		CHECK(!out.frame && out.hold && out.acks == std::vector<int>{ 5 });
		rig.pipe->push_shot(fake_frame(200, 100, 10), shot);
		CHECK(rig.wait_ready(2));
		out = rig.pipe->take();
		CHECK(out.frame && out.cast && out.frame->rgba[0] == 90);
		// a late picture: the held frame is shown when asked (the UI's timer)
		const int again = rig.pipe->begin_shot();
		CHECK(again == 2);
		rig.pipe->push_frame(fake_frame(200, 100, 60), 6);
		CHECK(rig.wait_ready(3));
		CHECK(rig.pipe->take().hold);
		rig.pipe->release_held();
		CHECK(rig.wait_ready(4));
		out = rig.pipe->take();
		CHECK(out.frame && out.cast && out.frame->rgba[0] == 60);
		rig.pipe->push_shot(fake_frame(200, 100, 60), again); // too late: dropped
		rig.join();
		CHECK(!rig.pipe->take().frame);
	}
	// a picture asked for before the screencast restarted is never shown; a frame of the size
	// before a resize neither (it would be stretched), but it is acknowledged
	{
		PipeRig rig;
		rig.pipe->set_viewport(200, 100);
		const int shot = rig.pipe->begin_shot();
		rig.pipe->reset();
		rig.pipe->push_shot(fake_frame(200, 100, 1), shot);
		rig.join();
		CHECK(!rig.pipe->take().frame);
		rig.pipe->set_viewport(300, 100);
		rig.pipe->push_frame(fake_frame(200, 100, 3), 9);
		CHECK(rig.wait_ready(1));
		FramePipe::Out out = rig.pipe->take();
		CHECK(!out.frame && out.acks == std::vector<int>{ 9 });
		rig.clock += 2.0; // long after the resize: any frame
		rig.pipe->push_frame(fake_frame(200, 100, 3), 10);
		CHECK(rig.wait_ready(2));
		CHECK(rig.pipe->take().frame != nullptr);
	}
	// closed while a decode runs: close() waits for it, nothing is announced afterwards
	{
		PipeRig rig;
		rig.decode_ms = 150;
		rig.pipe->set_viewport(200, 100);
		rig.pipe->push_frame(fake_frame(200, 100, 1), 1);
		std::this_thread::sleep_for(std::chrono::milliseconds(30));
		CHECK(rig.decoding == 1);
		rig.pipe->close();
		CHECK(rig.decoding == 0);
		rig.pipe->push_frame(fake_frame(200, 100, 2), 2);
		rig.pipe->push_shot(fake_frame(200, 100, 2), 1);
		rig.join();
		CHECK(rig.ready_calls == 0);
		CHECK(rig.pipe->held_bytes() == 0);
		CHECK(rig.pipe->begin_shot() == 0);
	}
	// the pipe outlives its owner while a decode runs (the worker holds it): no use after free
	{
		auto rig = std::make_unique<PipeRig>();
		rig->decode_ms = 50;
		rig->pipe->set_viewport(200, 100);
		rig->pipe->push_frame(fake_frame(200, 100, 1), 1);
		std::weak_ptr<FramePipe> weak = rig->pipe;
		rig->pipe->close();
		rig->pipe.reset();
		rig->join();
		CHECK(weak.expired());
	}
}

// ---------------------------------------------------------------------------
//  The socket's lifetime: closed or destroyed from any thread, its own reader's callbacks
//  included, while messages stream (a fake DevTools server)
// ---------------------------------------------------------------------------

// a WebSocket server on 127.0.0.1 that streams `message` as fast as it can (and answers the first
// requests' ids 1..`replies` once), until the client goes
struct StreamServer {
	net::Listener listener;
	std::vector<std::thread> threads;
	std::mutex mutex;
	std::atomic<bool> stopping{ false };
	std::string message;
	int replies = 0;
	int port = 0;
	bool start(std::string msg, int answer = 0) {
		message = std::move(msg);
		replies = answer;
		std::string error;
		if (!listener.start(0, [this](net::socket_t s) {
				std::lock_guard lock(mutex);
				threads.emplace_back([this, s] { serve(s); });
			}, error))
			return false;
		port = listener.port();
		return true;
	}
	void serve(net::socket_t s) {
		std::string head;
		char buffer[4096];
		while (head.find("\r\n\r\n") == std::string::npos) {
			const long n = net::recv_some(s, buffer, sizeof buffer);
			if (n <= 0) return net::close_socket(s);
			head.append(buffer, static_cast<size_t>(n));
		}
		std::string key;
		if (const size_t k = head.find("Sec-WebSocket-Key: "); k != std::string::npos) key = head.substr(k + 19, head.find("\r\n", k) - k - 19);
		net::send_all(s, "HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Accept: " + ws::accept_key(key) + "\r\n\r\n");
		const std::string frame = ws::encode_frame(ws::Opcode::Text, message, false, 0);
		int sent = 0;
		for (int id = 1; !stopping; ++sent) {
			if (id <= replies && sent % 5 == 4) {
				if (!net::send_all(s, ws::encode_frame(ws::Opcode::Text, "{\"id\":" + std::to_string(id++) + ",\"result\":{}}", false, 0))) break;
			}
			if (!net::send_all(s, frame)) break;
			if (sent % 64 == 0) std::this_thread::sleep_for(std::chrono::milliseconds(1));
		}
		net::shutdown_both(s);
		net::close_socket(s);
	}
	~StreamServer() {
		stopping = true;
		listener.stop();
		std::lock_guard lock(mutex);
		for (auto& t : threads) t.join();
	}
};

void test_socket_lifetime() {
	StreamServer server;
	CHECK(server.start(R"({"method":"Page.screencastFrame","params":{"data":"QUJD","sessionId":3},"sessionId":"S1"})", 3));
	const std::string url = "ws://127.0.0.1:" + std::to_string(server.port) + "/devtools/browser/x";
	// closed from another thread while messages stream; a close() racing the reader's end
	for (int round = 0; round < 20; ++round) {
		auto socket = std::make_unique<ws::WebSocket>();
		std::atomic<int> got{ 0 };
		socket->on_message = [&](std::string) { ++got; };
		socket->on_closed = [&] { ++got; };
		std::string error;
		CHECK(socket->connect(url, error));
		while (got < 20 + round * 10) std::this_thread::yield();
		std::thread closer([&] { socket->close(); });
		socket->close();
		closer.join();
		CHECK(!socket->is_open());
		socket.reset();
	}
	// destroyed by its own reader (the last owner let go in a callback)
	{
		auto holder = std::make_shared<std::unique_ptr<ws::WebSocket>>(std::make_unique<ws::WebSocket>());
		std::atomic<bool> gone{ false };
		std::atomic<int> got{ 0 };
		(*holder)->on_message = [holder_weak = std::weak_ptr(holder), &gone, &got](std::string) {
			if (++got == 50)
				if (auto h = holder_weak.lock()) {
					h->reset(); // ~WebSocket on the reader thread
					gone = true;
				}
		};
		std::string error;
		CHECK((*holder)->connect(url, error));
		for (int i = 0; i < 500 && !gone; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(10));
		CHECK(gone);
		std::this_thread::sleep_for(std::chrono::milliseconds(50)); // the detached reader ends by itself
	}
	// the DevTools client: closed while events stream, replies pending; and its last owner let go
	// in a reply (its reader's thread)
	for (int round = 0; round < 10; ++round) {
		auto cdp = std::make_shared<CdpClient>();
		std::atomic<int> events{ 0 }, replies{ 0 };
		cdp->on_event([&](const std::string&, const Json&, const std::string&) { ++events; });
		std::atomic<bool> closed_called{ false };
		cdp->on_closed([&] { closed_called = true; });
		std::string error;
		CHECK(cdp->connect(url, error));
		cdp->send("Page.captureScreenshot", Json::object(), [&](const Json&, const std::string&) { ++replies; });
		while (events < 30) std::this_thread::yield();
		cdp->close();
		const int after = events;
		std::this_thread::sleep_for(std::chrono::milliseconds(20));
		CHECK(events == after); // no event once close() returned
		CHECK(!closed_called);  // nor the closed handler
		CHECK(replies == 1);    // the pending reply was answered (with "closed", or its reply)
	}
	{
		auto cdp = std::make_shared<CdpClient>();
		std::string error;
		CHECK(cdp->connect(url, error));
		std::atomic<bool> released{ false };
		auto keep = std::make_shared<std::shared_ptr<CdpClient>>(cdp);
		cdp->send("Runtime.evaluate", Json::object(), [keep, &released](const Json&, const std::string&) {
			keep->reset(); // the client's last owner: ~CdpClient on its reader's thread
			released = true;
		});
		cdp.reset();
		keep.reset();
		for (int i = 0; i < 300 && !released; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(10));
		CHECK(released);
		std::this_thread::sleep_for(std::chrono::milliseconds(50));
	}
}

// ---------------------------------------------------------------------------
//  With a real headless browser: frames streaming into a pipe, closed in the middle of them, in
//  the middle of a capture, its last owner let go on the socket's thread; tabs opened and closed
//  quickly; the browser ended without the caller waiting (and gone afterwards)
// ---------------------------------------------------------------------------

void test_chrome_lifetime(const fs::path& dir) {
	const auto chrome = find_chrome();
	if (!chrome) {
		std::printf("chrome lifetime: no Chrome / Edge / Chromium found, skipped\n");
		return;
	}
	const std::string page = "data:text/html,<style>div{width:200px;height:200px;background:linear-gradient(45deg,red,blue);animation:r 1s linear infinite}"
							 "@keyframes r{to{transform:rotate(360deg)}}</style><div></div><input autofocus>";
	for (int round = 0; round < 3; ++round) {
		ChromeProcess browser;
		std::string error;
		const std::string ws_url = browser.start(*chrome, dir / ("lifetime-profile-" + std::to_string(round)), error);
		CHECK(!ws_url.empty());
		if (ws_url.empty()) {
			std::fprintf(stderr, "chrome: %s\n", error.c_str());
			return;
		}
		auto cdp = std::make_shared<CdpClient>();
		CHECK(cdp->connect(ws_url, error));
		const auto target = cdp->call("Target.createTarget", Json::object({ { "url", "about:blank" } }), error);
		const auto attached = target ? cdp->call("Target.attachToTarget", Json::object({ { "targetId", (*target)["targetId"].as_string() }, { "flatten", true } }), error) : std::nullopt;
		const std::string session = attached ? (*attached)["sessionId"].as_string() : std::string();
		CHECK(!session.empty());
		cdp->call("Page.enable", Json::object(), error, session);
		// (as the editor does: the page's size, then its frames)
		cdp->call("Emulation.setDeviceMetricsOverride", Json::object({ { "width", 600 }, { "height", 400 }, { "deviceScaleFactor", 1 }, { "mobile", false } }), error, session);
		cdp->call("Page.navigate", Json::object({ { "url", page } }), error, session);

		// the frames: the socket's thread pushes them, this thread takes and acknowledges them
		FrameHooks hooks;
		hooks.decode = [](std::string_view base64, Frame& out) {
			auto bytes = session::base64_decode(base64);
			if (!bytes || bytes->size() < 4) return false;
			out.w = 2;
			out.h = 1;
			out.rgba.assign(8, static_cast<uint8_t>(bytes->size() & 0xFF));
			return true;
		};
		std::vector<std::thread> workers;
		std::mutex workers_mutex;
		hooks.run = [&](std::function<void()> task) {
			std::lock_guard lock(workers_mutex);
			workers.emplace_back(std::move(task));
		};
		std::atomic<int> ready{ 0 };
		hooks.ready = [&] { ++ready; };
		hooks.clock = [] { return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count(); };
		auto pipe = std::make_shared<FramePipe>(std::move(hooks));
		std::weak_ptr<FramePipe> weak_pipe = pipe;
		cdp->on_event([weak_pipe](const std::string& method, const Json& params, const std::string&) {
			if (method == "Page.screencastFrame")
				if (auto p = weak_pipe.lock()) p->push_frame(params["data"].as_string(), params["sessionId"].as_int());
		});
		// (headless Chrome sends the frames of the page in front only)
		cdp->call("Target.activateTarget", Json::object({ { "targetId", (*target)["targetId"].as_string() } }), error);
		cdp->send("Page.startScreencast", Json::object({ { "format", "jpeg" }, { "quality", 60 }, { "maxWidth", 600 }, { "maxHeight", 400 }, { "everyNthFrame", 1 } }), {}, session);
		int shown = 0;
		const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(15);
		auto restarted = std::chrono::steady_clock::now();
		while (shown < 15 && std::chrono::steady_clock::now() < until) {
			// (headless Chrome may not count the page as in front yet: asked again)
			if (pipe->stats().received == 0 && std::chrono::steady_clock::now() - restarted > std::chrono::milliseconds(1500)) {
				restarted = std::chrono::steady_clock::now();
				cdp->send("Page.stopScreencast", Json::object(), {}, session);
				cdp->send("Target.activateTarget", Json::object({ { "targetId", (*target)["targetId"].as_string() } }));
				cdp->send("Page.bringToFront", Json::object(), {}, session);
				cdp->send("Page.startScreencast", Json::object({ { "format", "jpeg" }, { "quality", 60 }, { "maxWidth", 600 }, { "maxHeight", 400 }, { "everyNthFrame", 1 } }), {}, session);
			}
			FramePipe::Out out = pipe->take();
			if (out.frame) ++shown;
			for (int a : out.acks) cdp->send("Page.screencastFrameAck", Json::object({ { "sessionId", a } }), {}, session);
			std::this_thread::sleep_for(std::chrono::milliseconds(16));
		}
		CHECK(shown >= 15); // the page moves: frames keep coming while they are acknowledged
		const FramePipe::Stats st = pipe->stats();
		if (shown < 15 || st.max_decoding != 1)
			std::fprintf(stderr, "chrome lifetime round %d: shown %d received %d decoded %d max_decoding %d\n", round, shown, st.received, st.decoded, st.max_decoding);
		CHECK(st.max_decoding == 1);

		// a few more tabs opened and closed at once (their pages' frames never asked for)
		for (int i = 0; i < 4; ++i) {
			const auto t = cdp->call("Target.createTarget", Json::object({ { "url", "about:blank" }, { "background", true } }), error);
			CHECK(t.has_value());
			if (t) cdp->send("Target.closeTarget", Json::object({ { "targetId", (*t)["targetId"].as_string() } }));
		}
		// a capture under way, its reply holding the client's last share; then everything closed
		// while frames still stream: the reply runs (with an error), nothing after
		std::atomic<bool> shot_replied{ false };
		auto keep = std::make_shared<std::shared_ptr<CdpClient>>(cdp);
		const int shot = pipe->begin_shot();
		cdp->send("Page.captureScreenshot", Json::object({ { "format", "png" } }), [keep, weak_pipe, shot, &shot_replied](const Json& r, const std::string&) {
			if (auto p = weak_pipe.lock()) p->push_shot(r["data"].as_string(), shot);
			keep->reset();
			shot_replied = true;
		}, session);
		const auto t0 = std::chrono::steady_clock::now();
		if (round == 1) {
			// the client let go first: the reply's share is the last one (it ends on whichever thread)
			cdp.reset();
		} else {
			cdp->send("Browser.close");
			cdp->close();
		}
		pipe->close();
		browser.stop_later();
		const double took = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
		CHECK(took < 0.5); // the caller (the UI thread) never waits for the browser to go
		CHECK(!browser.running());
		for (int i = 0; i < 300 && !shot_replied; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(10));
		if (round == 1 && !shot_replied) {
			// the reply never came (the browser ended first): the client is released with the reply
			keep.reset();
		}
		{
			std::lock_guard lock(workers_mutex);
			for (auto& w : workers) w.join();
			workers.clear();
		}
		const int before = ready;
		std::this_thread::sleep_for(std::chrono::milliseconds(50));
		CHECK(ready == before); // closed: nothing announced
		cdp.reset();
		keep.reset();
		CHECK(ChromeProcess::wait_stopped(8000)); // ended, the whole tree
	}
	// a start given up (the editor closing while the browser starts)
	{
		ChromeProcess browser;
		browser.cancel();
		std::string error;
		CHECK(browser.start(*chrome, dir / "lifetime-profile", error).empty() && error == "cancelled");
	}
}

int main() {
	const fs::path dir = fs::temp_directory_path() / "odin_browser_tests";
	std::error_code error;
	fs::remove_all(dir, error);
	fs::create_directories(dir, error);
	test_websocket();
	test_cdp();
	test_chrome_output();
	test_selectors();
	test_payloads();
	test_templates();
	test_source_maps();
	test_console();
	test_links();
	test_markdown();
	test_resolver();
	test_viewport();
	test_frame_pipe();
	test_socket_lifetime();
	if (!std::getenv("EDITOR_NO_BROWSER")) test_end_to_end(dir);
	if (!std::getenv("EDITOR_NO_BROWSER")) test_chrome_lifetime(dir);
	fs::remove_all(dir, error);
	std::printf("%d checks, %d failures\n", g_checks, g_failures);
	return g_failures == 0 ? 0 : 1;
}
