#include "browser/inspect.hpp"

#include "session/attachments.hpp"

#include <algorithm>
#include <format>

namespace ed::browser {

std::string js_string(const std::string& text) { return Json::quote(text); }

Json highlight_config() {
	auto rgba = [](int r, int g, int b, double a) { return Json::object({ { "r", r }, { "g", g }, { "b", b }, { "a", a } }); };
	return Json::object({ { "showInfo", true }, { "showStyles", false }, { "showExtensionLines", false },
		{ "contentColor", rgba(111, 168, 220, 0.55) }, { "paddingColor", rgba(147, 196, 125, 0.45) }, { "borderColor", rgba(255, 229, 153, 0.6) },
		{ "marginColor", rgba(246, 178, 107, 0.45) } });
}

namespace {

void screenshot_of(std::shared_ptr<CdpClient> cdp, std::string session, PickedElement e, InspectDone done) {
	const double pad = 6.0;
	const double x = std::max(0.0, e.rect.x + e.scroll_x - pad), y = std::max(0.0, e.rect.y + e.scroll_y - pad);
	const double w = std::min(e.rect.width + 2 * pad, 4000.0), h = std::min(e.rect.height + 2 * pad, 4000.0);
	if (w < 2 || h < 2) return done(std::move(e), {});
	const double scale = std::min(1.0, 1600.0 / std::max(w, h)) * std::max(1.0, std::min(2.0, e.device_pixel_ratio));
	Json clip = Json::object({ { "x", x }, { "y", y }, { "width", w }, { "height", h }, { "scale", scale / std::max(1.0, e.device_pixel_ratio) } });
	cdp->send("Page.captureScreenshot", Json::object({ { "format", "png" }, { "clip", std::move(clip) }, { "captureBeyondViewport", true } }),
		[e = std::move(e), done](const Json& result, const std::string&) mutable {
			if (auto bytes = session::base64_decode(result["data"].as_string())) e.screenshot_png = std::move(*bytes);
			done(std::move(e), {});
		},
		session);
}

// the short selector when the page finds only the element with it, else the full path
void check_selector(std::shared_ptr<CdpClient> cdp, std::string session, std::string object_id, PickedElement e, bool screenshot, InspectDone done) {
	const std::string short_selector = build_selector(e.chain);
	const std::string full = full_path_selector(e.chain);
	const std::string fn = "function (a, b) { try { const l = document.querySelectorAll(a); if (l.length === 1 && l[0] === this) return a; } catch (x) {} return b; }";
	cdp->send("Runtime.callFunctionOn",
		Json::object({ { "objectId", object_id }, { "functionDeclaration", fn },
			{ "arguments", Json::array({ Json::object({ { "value", short_selector } }), Json::object({ { "value", full } }) }) }, { "returnByValue", true } }),
		[cdp, session, e = std::move(e), screenshot, done, short_selector](const Json& result, const std::string&) mutable {
			e.selector = result["result"]["value"].as_string_or(short_selector);
			if (screenshot) return screenshot_of(cdp, session, std::move(e), done);
			done(std::move(e), {});
		},
		session);
}

void run_helper(std::shared_ptr<CdpClient> cdp, std::string session, std::string object_id, bool screenshot, InspectDone done) {
	cdp->send("Runtime.callFunctionOn",
		Json::object({ { "objectId", object_id }, { "functionDeclaration", page_helper_js() }, { "returnByValue", true } }),
		[cdp, session, object_id, screenshot, done](const Json& result, const std::string& error) {
			if (!error.empty()) return done(std::nullopt, error);
			if (result.has("exceptionDetails")) return done(std::nullopt, "the page helper failed: " + result["exceptionDetails"]["exception"]["description"].as_string());
			auto element = parse_element(result["result"]["value"]);
			if (!element) return done(std::nullopt, "the page did not describe the element");
			check_selector(cdp, session, object_id, std::move(*element), screenshot, done);
		},
		session);
}

} // namespace

void inspect_node(std::shared_ptr<CdpClient> cdp, std::string session, Json node, bool screenshot, InspectDone done) {
	if (node["objectId"].is_string()) return run_helper(cdp, session, node["objectId"].as_string(), screenshot, std::move(done));
	cdp->send("DOM.resolveNode", Json::object({ { "backendNodeId", node["backendNodeId"].as_int() } }),
		[cdp, session, screenshot, done](const Json& result, const std::string& error) {
			const std::string id = result["object"]["objectId"].as_string();
			if (id.empty()) return done(std::nullopt, error.empty() ? std::string("the element is gone") : error);
			run_helper(cdp, session, id, screenshot, done);
		},
		session);
}

void inspect_selector(std::shared_ptr<CdpClient> cdp, std::string session, const std::string& selector, bool screenshot, InspectDone done) {
	cdp->send("Runtime.evaluate", Json::object({ { "expression", "document.querySelector(" + js_string(selector) + ")" } }),
		[cdp, session, screenshot, done, selector](const Json& result, const std::string& error) {
			const std::string id = result["result"]["objectId"].as_string();
			if (id.empty() || result["result"]["subtype"].as_string() == "null")
				return done(std::nullopt, error.empty() ? "no element matches " + selector : error);
			run_helper(cdp, session, id, screenshot, done);
		},
		session);
}

std::string dom_query_expression(const std::string& selector, int limit) {
	return std::format(R"JS((() => {{
  let list;
  try {{ list = Array.from(document.querySelectorAll({})); }} catch (e) {{ return {{ error: String(e) }}; }}
  return {{ count: list.length, matches: list.slice(0, {}).map((el) => {{
    const r = el.getBoundingClientRect();
    const attrs = {{}};
    for (const a of Array.from(el.attributes).slice(0, 12)) attrs[a.name] = a.value.slice(0, 120);
    let html = el.outerHTML || '';
    if (html.length > 600) html = html.slice(0, 600) + '…';
    const cs = getComputedStyle(el);
    return {{ tag: el.tagName.toLowerCase(), text: String(el.innerText || el.textContent || '').replace(/\s+/g, ' ').trim().slice(0, 200),
      box: {{ x: Math.round(r.x), y: Math.round(r.y), width: Math.round(r.width), height: Math.round(r.height) }},
      visible: r.width > 0 && r.height > 0 && cs.visibility !== 'hidden' && cs.display !== 'none',
      attributes: attrs, html: html,
      styles: {{ display: cs.display, color: cs.color, 'background-color': cs.backgroundColor, 'font-size': cs.fontSize, 'font-weight': cs.fontWeight }} }};
  }}) }};
}})())JS",
		js_string(selector), std::clamp(limit, 1, 50));
}

} // namespace ed::browser
