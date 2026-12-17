#include "analytics/usage_window.hpp"

#include "app/editor_app.hpp"
#include "core/appearance.hpp"
#include "core/command_registry.hpp"
#include "core/files.hpp"
#include "core/json.hpp"
#include "core/modal_panel.hpp"
#include "core/raven.hpp"
#include "engine/engine.hpp"
#include "engine/engine_quick.hpp"
#include "session/agent_protocol.hpp"
#include "session/chat_view.hpp"
#include "session/session_model.hpp"
#include "session/sessions.hpp"
#include "team/team.hpp"
#include "workspace/workspace.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <format>

namespace ed {

using namespace analytics;

namespace {

std::string esc(std::string_view text) {
	std::string out;
	out.reserve(text.size());
	for (char c : text) {
		if (c == '<') out += "&lt;";
		else if (c == '>') out += "&gt;";
		else if (c == '&') out += "&amp;";
		else if (c == '"') out += "&quot;";
		else if (c == '\n') out += "&#10;";
		else out += c;
	}
	return out;
}

std::string hex(appearance::Rgba c) {
	auto b = [](float v) { return static_cast<int>(std::lround(std::clamp(v, 0.0f, 1.0f) * 255.0f)); };
	return std::format("#{:02X}{:02X}{:02X}", b(c.r), b(c.g), b(c.b));
}

int64_t now_seconds() { return static_cast<int64_t>(std::time(nullptr)); }

fs::path usage_dir() { return files::config_dir() / "usage"; }

std::string clock_text(int64_t t, bool date) {
	const std::time_t tt = static_cast<std::time_t>(t);
	std::tm local{};
#if defined(_WIN32)
	localtime_s(&local, &tt);
#else
	localtime_r(&tt, &local);
#endif
	char buf[64];
	std::strftime(buf, sizeof(buf), date ? "%b %e, %H:%M" : "%H:%M", &local);
	return buf;
}

std::string day_text(int64_t t, bool hours) {
	const std::time_t tt = static_cast<std::time_t>(t);
	std::tm local{};
#if defined(_WIN32)
	localtime_s(&local, &tt);
#else
	localtime_r(&tt, &local);
#endif
	char buf[32];
	std::strftime(buf, sizeof(buf), hours ? "%H" : "%e", &local);
	std::string s = buf;
	while (!s.empty() && s.front() == ' ') s.erase(s.begin());
	return s;
}

std::string long_day(int64_t t, bool hours) {
	const std::time_t tt = static_cast<std::time_t>(t);
	std::tm local{};
#if defined(_WIN32)
	localtime_s(&local, &tt);
#else
	localtime_r(&tt, &local);
#endif
	char buf[48];
	std::strftime(buf, sizeof(buf), hours ? "%H:00" : "%a %b %e", &local);
	return buf;
}

// the four series of the chart, one colour each, from the theme in use
struct Series {
	std::string in, cache_read, cache_write, out;
};
Series series_colors(Rid widget) {
	const appearance::Palette p = appearance::palette(widget);
	return { hex(p.accent), hex(p.green), hex(p.violet), hex(p.amber) };
}

std::string swatch(const std::string& color, const char* label) {
	return std::format(R"(<HBox Spacing="5"><Border Width="9" Height="9" CornerRadius="2" Background="{}" Slot.VAlign="Center"/><Label Class="dim" FontSize="11" Slot.VAlign="Center">{}</Label></HBox>)",
		color, label);
}

std::string cost_or_na(const Totals& t) { return t.cost_known() ? cost_label(t.cost) : std::string("n/a"); }
std::string per_turn_or_na(const Totals& t) { return t.cost_known() ? cost_label(t.cost_per_turn()) : std::string("n/a"); }
std::string pct_or_dash(double v) { return v < 0 ? std::string("\xE2\x80\x94") : percent_label(v); }

const char* score_class(int v) { return v >= 80 ? "t-emerald" : v >= 60 ? "t-amber" : "t-red"; }

std::string short_title(const std::string& text, size_t max) {
	if (text.size() <= max) return text;
	size_t cut = max;
	while (cut > 0 && (static_cast<unsigned char>(text[cut]) & 0xC0) == 0x80) --cut;
	return text.substr(0, cut) + "\xE2\x80\xA6";
}

Rid make(const std::string& xml) { return Rwidget_create_from_xml(xml.c_str(), xml.size()); }

// a table's cell: a right-aligned number
std::string cell(const std::string& text, int width, const char* cls = "muted", const std::string& tip = {}) {
	return std::format(R"(<Label Class="{}" FontSize="12" Width="{}" TextAlign="Right" Slot.VAlign="Center"{}>{}</Label>)", cls, width,
		tip.empty() ? std::string() : " Tooltip=\"" + esc(tip) + "\"", esc(text));
}
std::string head(const std::string& text, int width, const std::string& tip = {}) {
	return std::format(R"(<Label Class="caption" Width="{}" TextAlign="Right" Slot.VAlign="Center"{}>{}</Label>)", width,
		tip.empty() ? std::string() : " Tooltip=\"" + esc(tip) + "\"", esc(text));
}

} // namespace

UsageWindow::UsageWindow(EditorApp& app) : Module(app) {}

UsageWindow::~UsageWindow() { *alive_ = false; }

void UsageWindow::init() {
	app_.commands().add("ai.usage", "AI: Token Usage & Analytics\xE2\x80\xA6 (cost, context window, cache, workflow health and efficiency)", "", [this] { open(); });
}

bool UsageWindow::build() {
	if (root_ != R_INVALID_ID) return true;
	const Rid find = app_.widget("findwidget");
	const Rid overlay = find != R_INVALID_ID ? Rwidget_get_parent(find) : R_INVALID_ID;
	if (overlay == R_INVALID_ID) return false;
	modal_ = std::make_unique<ModalPanel>(overlay, files::generic(app_.ui_dir()), "Token Usage", "sparkle", "usage.content");
	modal_->set_size_policy("usage", 0.9f, 0.88f);
	root_ = Rwidget_create_from_xml_file(files::generic(app_.ui_dir() / "panels" / "analytics.xml").c_str());
	if (root_ == R_INVALID_ID) return false;
	Rwidget_add_child(modal_->content(), root_);
	Rslot_set_fill(root_, 1.0f);
	body_ = find_widget(root_, "usage.body");
	engines_ = find_widget(root_, "usage.engines");
	status_ = find_widget(root_, "usage.status");
	source_ = find_widget(root_, "usage.source");
	fb_by_ = find_widget(root_, "usage.fb.by");
	fb_button_ = find_widget(root_, "usage.feedback");
	fb_box_ = find_widget(root_, "usage.fb.view");
	const char* ranges[3] = { "usage.range.today", "usage.range.week", "usage.range.month" };
	for (int i = 0; i < 3; ++i) {
		range_buttons_[i] = find_widget(root_, ranges[i]);
		on_click(range_buttons_[i], [this, i] {
			range_ = static_cast<Range>(i);
			recompute();
		}, false);
	}
	scope_all_ = find_widget(root_, "usage.scope.all");
	scope_project_ = find_widget(root_, "usage.scope.project");
	on_click(scope_all_, [this] {
		only_project_ = false;
		recompute();
	}, false);
	on_click(scope_project_, [this] {
		only_project_ = true;
		recompute();
	}, false);
	on_click(find_widget(root_, "usage.refresh"), [this] { reload(); }, false);
	on_click(fb_button_, [this] { get_feedback(); }, false);
	// the feedback: the chat's Markdown renderer, as a document
	conv_ = std::make_unique<session::Conversation>();
	fb_view_ = std::make_unique<session::ChatView>(Rfont_get_default(), app_.code_font(), app_.config().font_size);
	fb_view_->set_conversation(conv_.get());
	fb_view_->fold_steps = false;
	fb_view_->document = true;
	fb_view_->set_placeholder("No feedback yet.");
	if (fb_box_ != R_INVALID_ID) {
		Rwidget_add_child(fb_box_, fb_view_->widget());
		Rslot_set_fill(fb_view_->widget(), 1.0f);
	}
	return true;
}

void UsageWindow::open() {
	if (!build()) return;
	modal_->open();
	load_feedback();
	render_feedback();
	if (have_report_) render();
	reload();
}

void UsageWindow::open_for_project(const std::string& engine) {
	only_project_ = true;
	engine_ = engine;
	open();
	sync_segments();
	if (have_report_) recompute();
}

std::vector<std::pair<std::string, std::string>> UsageWindow::names() const {
	std::vector<std::pair<std::string, std::string>> out;
	engine::Registry& registry = engine::Registry::get();
	for (const engine::EngineProfile& p : registry.profiles()) out.emplace_back(p.id, registry.short_name(p.id));
	for (const team::Teammate& t : app_.team().members())
		out.emplace_back("bot:" + t.id, t.emoji.empty() ? t.name : t.emoji + " " + t.name);
	return out;
}

Query UsageWindow::query() const {
	const int64_t now = now_seconds();
	Query q = make_query(range_, now, local_utc_offset(now));
	for (const WorkspaceRoot& r : app_.workspace().roots().list()) q.roots.push_back(files::generic(r.path));
	if (q.roots.empty() && !app_.workspace().folder().empty()) q.roots.push_back(files::generic(app_.workspace().folder()));
	q.only_project = only_project_;
	q.engine = engine_;
	return q;
}

void UsageWindow::reload() {
	set_text(status_, "Reading\xE2\x80\xA6");
	const unsigned long long gen = ++generation_;
	const bool demo = demo_;
	const std::string demo_root = app_.workspace().roots().empty() ? std::string("/work/odin-demo") : files::generic(app_.workspace().roots().list().front().path);
	const fs::path dir = usage_dir();
	const fs::path projects = session::claude_home() / "projects";
	std::weak_ptr<bool> alive = alive_;
	run_async([this, alive, gen, demo, demo_root, dir, projects] {
		const int64_t now = now_seconds();
		// the longest range and the one before it: 60 days back
		const int64_t since = make_query(Range::Month, now, local_utc_offset(now)).prev_start;
		auto turns = std::make_shared<std::vector<Turn>>();
		size_t logged = 0, estimated = 0;
		if (demo) {
			*turns = demo_turns(now, demo_root);
			logged = turns->size();
		} else {
			*turns = read_log_dir(dir, since);
			logged = turns->size();
			// the history from before the log: Claude Code's transcripts, up to the log's first line
			const int64_t until = turns->empty() ? now + 1 : turns->front().t;
			if (until > since) {
				std::vector<Turn> old = read_claude_transcripts(projects, since, until);
				estimated = old.size();
				turns->insert(turns->begin(), std::make_move_iterator(old.begin()), std::make_move_iterator(old.end()));
			}
		}
		post_ui([this, alive, gen, turns, logged, estimated] {
			const auto a = alive.lock();
			if (!a || !*a || gen != generation_) return;
			turns_ = turns;
			log_turns_ = logged;
			estimated_turns_ = estimated;
			recompute();
		});
	});
}

void UsageWindow::recompute() {
	sync_segments();
	if (!turns_) return;
	const unsigned long long gen = ++generation_;
	const Query q = query();
	const auto n = names();
	const auto turns = turns_;
	std::weak_ptr<bool> alive = alive_;
	run_async([this, alive, gen, q, n, turns] {
		Report r = aggregate(*turns, q, n);
		post_ui([this, alive, gen, r = std::move(r)]() mutable {
			const auto a = alive.lock();
			if (!a || !*a || gen != generation_) return;
			report_ = std::move(r);
			have_report_ = true;
			render();
		});
	});
}

void UsageWindow::sync_segments() {
	for (int i = 0; i < 3; ++i) set_class(range_buttons_[i], "active", static_cast<int>(range_) == i);
	set_class(scope_all_, "active", !only_project_);
	set_class(scope_project_, "active", only_project_);
}

void UsageWindow::on_click(Rid button, std::function<void()> fn, bool dynamic) {
	if (button == R_INVALID_ID) return;
	auto& list = dynamic ? dynamic_hits_ : hits_;
	list.push_back(std::make_unique<Hit>(Hit{ std::move(fn) }));
	Rbutton_set_clicked_callback(button, &UsageWindow::on_hit, list.back().get());
}

void UsageWindow::on_hit(Rid, void* user_data) {
	// after the click: the handler rebuilds the report (and this button)
	auto fn = static_cast<Hit*>(user_data)->fn;
	post_ui([fn] { fn(); });
}

void UsageWindow::open_session(const std::string& key, const std::string& engine_id, const std::string& cwd, const std::string& title) {
	if (key.empty()) return;
	modal_->close();
	Sessions& sessions = app_.sessions();
	if (const session::SessionRecord* r = sessions.find_record(key)) sessions.open_session(r->key);
	else sessions.resume_session(key, engine::stored_engine(engine_id), cwd, title);
}

void UsageWindow::render() {
	if (body_ == R_INVALID_ID) return;
	sync_segments();
	const Report& r = report_;
	const Totals& t = r.total;
	const auto n = names();
	auto name_of = [&](const std::string& id) {
		for (const auto& [k, v] : n)
			if (k == id) return v;
		return id;
	};
	dynamic_hits_.clear();
	Rwidget_clear_children(body_);
	Rwidget_clear_children(engines_);

	// the engine chips: All, then every engine seen in the range
	{
		std::string xml = R"(<Border Class="segmented" Padding="2"><HBox Name="chips" Spacing="2">)";
		xml += std::string(R"(<Button Name="e.all" Style="Flat" Class="seg)") + (engine_.empty() ? " active" : "") + R"(">All engines</Button>)";
		for (size_t i = 0; i < r.engines.size(); ++i)
			xml += std::format(R"(<Button Name="e.{}" Style="Flat" Class="seg{}">{}</Button>)", i, r.engines[i] == engine_ ? " active" : "", esc(name_of(r.engines[i])));
		if (!engine_.empty() && std::find(r.engines.begin(), r.engines.end(), engine_) == r.engines.end())
			xml += std::format(R"(<Button Name="e.x" Style="Flat" Class="seg active">{}</Button>)", esc(name_of(engine_)));
		xml += "</HBox></Border>";
		if (const Rid chips = make(xml); chips != R_INVALID_ID) {
			Rwidget_add_child(engines_, chips);
			on_click(Rwidget_find(chips, "e.all"), [this] {
				engine_.clear();
				recompute();
			}, true);
			for (size_t i = 0; i < r.engines.size(); ++i) {
				const std::string id = r.engines[i];
				on_click(Rwidget_find(chips, std::format("e.{}", i).c_str()), [this, id] {
					engine_ = id;
					recompute();
				}, true);
			}
		}
	}

	set_text(status_, have_report_ ? std::format("{} turns \xC2\xB7 {}", t.turns, range_label(range_)) : std::string(" "));
	{
		std::string src = demo_ ? std::string("Demo data (in memory)") : std::format("{} turns from {}", log_turns_, files::generic(usage_dir() / "turns.jsonl"));
		if (estimated_turns_ > 0) src += std::format(" \xC2\xB7 {} estimated from Claude Code transcripts (before the log; no cost)", estimated_turns_);
		set_text(source_, src);
	}

	if (t.turns == 0 && t.compact_auto + t.compact_manual == 0) {
		const std::string xml = std::format(
			R"(<Border Class="card" Padding="16,14"><VBox Spacing="6"><Label Class="name" FontSize="14">No AI turns {}</Label><Label Class="dim" FontSize="12" Wrap="true">Every engine's session writes a line per finished turn to {}: what it read from the cache, wrote, sent and cost, how full its context was. Run a session, then come back (Refresh).</Label></VBox></Border>)",
			range_ == Range::Today ? "today" : range_ == Range::Week ? "in the last 7 days" : "in the last 30 days", esc(files::generic(usage_dir() / "turns.jsonl")));
		if (const Rid w = make(xml); w != R_INVALID_ID) Rwidget_add_child(body_, w);
		return;
	}

	const Series colors = series_colors(root_);

	// ---- the tiles ----
	{
		auto tile = [](const std::string& value, const std::string& caption, const std::string& sub, const char* value_class = "sheet-title",
						const std::string& tip = {}) {
			return std::format(
				R"(<Border Class="card" Padding="12,8" Width="186"{}><VBox Spacing="1"><Label Class="caption">{}</Label><Label Class="{}" FontSize="20">{}</Label><Label Class="dim" FontSize="11" Wrap="true">{}</Label></VBox></Border>)",
				tip.empty() ? std::string() : " Tooltip=\"" + esc(tip) + "\"", esc(caption), value_class, esc(value), esc(sub));
		};
		std::string xml = R"(<WrapBox Spacing="10">)";
		xml += tile(tokens_label(t.tokens()), "TOKENS",
			std::format("in {} \xC2\xB7 cache read {} \xC2\xB7 write {} \xC2\xB7 out {}", tokens_label(t.in), tokens_label(t.cache_read), tokens_label(t.cache_write),
				tokens_label(t.out)));
		std::string no_cost;
		for (const std::string& e : r.engines_no_cost) no_cost += (no_cost.empty() ? "" : ", ") + name_of(e);
		std::string cost_sub = t.cost_known() ? std::format("{} per turn", cost_label(t.cost_per_turn())) : std::string("no engine reported a cost");
		if (t.cost_known() && !no_cost.empty()) cost_sub += " \xC2\xB7 n/a for " + no_cost;
		xml += tile(t.cost_known() ? cost_label(t.cost) : std::string("n/a"), "COST", cost_sub, "sheet-title",
			"What the engines reported. An engine that does not report a cost is left out (n/a), never guessed.");
		xml += tile(std::to_string(t.turns), "TURNS", std::format("{} session{} \xC2\xB7 {} error{}", t.sessions, t.sessions == 1 ? "" : "s", t.errors, t.errors == 1 ? "" : "s"));
		xml += tile(pct_or_dash(t.cache_hit()), "CACHE HIT", "of the input read from the cache", t.cache_hit() >= 0 && t.cache_hit() < 0.5 ? "t-amber" : "sheet-title",
			"cache read / (fresh input + cache read + cache write)");
		xml += tile(pct_or_dash(t.avg_occupancy()), "CONTEXT", "full at a turn's end, on average", t.avg_occupancy() > 0.8 ? "t-amber" : "sheet-title");
		xml += tile(std::to_string(t.compact_auto + t.compact_manual), "COMPACTIONS", std::format("{} automatic \xC2\xB7 {} manual", t.compact_auto, t.compact_manual),
			t.compact_auto >= 3 ? "t-amber" : "sheet-title");
		xml += tile(pct_or_dash(t.injected_share()), "ODIN CONTEXT", std::format("{} tokens Odin added", tokens_label(t.injected.total())),
			t.injected_share() > 0.15 ? "t-amber" : "sheet-title",
			std::format("handoffs {} \xC2\xB7 instructions {} \xC2\xB7 personas {} \xC2\xB7 skills {} \xC2\xB7 other {}", tokens_label(t.injected.handoff),
				tokens_label(t.injected.instructions), tokens_label(t.injected.persona), tokens_label(t.injected.skills), tokens_label(t.injected.other)));
		if (r.previous.tokens() > 0) {
			const double change = (static_cast<double>(t.tokens()) - static_cast<double>(r.previous.tokens())) / static_cast<double>(r.previous.tokens());
			xml += tile(std::format("{}{:.0f}%", change >= 0 ? "+" : "\xE2\x88\x92", std::abs(change) * 100.0), "VS PERIOD BEFORE",
				std::format("{} tokens{} before", tokens_label(r.previous.tokens()), r.previous.cost_known() ? ", " + cost_label(r.previous.cost) : std::string()),
				change > 0.25 ? "t-amber" : change < -0.1 ? "t-emerald" : "sheet-title");
		}
		if (t.tool_turns > 0)
			xml += tile(std::format("{:.1f}", t.calls_per_turn()), "TOOL CALLS / TURN",
				std::format("{} per call \xC2\xB7 {} of input", tokens_label(static_cast<int64_t>(std::max(0.0, t.tokens_per_call()))), pct_or_dash(t.tool_share())));
		xml += "</WrapBox>";
		if (const Rid w = make(xml); w != R_INVALID_ID) Rwidget_add_child(body_, w);
	}

	// ---- the chart ----
	{
		const bool hours = r.bucket_seconds < 86400;
		int64_t top = 1;
		for (const Day& d : r.days) top = std::max(top, d.tokens());
		constexpr float kHeight = 120.0f;
		std::string bars, labels;
		const size_t count = r.days.size();
		const size_t every = count > 20 ? 5 : count > 12 ? 2 : 1;
		for (size_t i = 0; i < count; ++i) {
			const Day& d = r.days[i];
			auto seg = [&](int64_t v, const std::string& color, bool first) {
				if (v <= 0) return std::string();
				const float h = std::max(1.0f, kHeight * static_cast<float>(v) / static_cast<float>(top));
				return std::format(R"(<Border Height="{:.1f}" Background="{}"{}/>)", h, color, first ? R"( CornerRadius="3,3,0,0")" : "");
			};
			std::string stack;
			// top to bottom: out, cache write, cache read, fresh in (the first one drawn gets the rounded top)
			const int64_t parts[4] = { d.out, d.cache_write, d.cache_read, d.in };
			const std::string* cols[4] = { &colors.out, &colors.cache_write, &colors.cache_read, &colors.in };
			bool first = true;
			for (int k = 0; k < 4; ++k) {
				const std::string s = seg(parts[k], *cols[k], first);
				if (!s.empty()) first = false;
				stack += s;
			}
			const std::string tip = std::format("{}: {} tokens (in {}, cache read {}, write {}, out {}){}{}", long_day(d.start, hours), tokens_label(d.tokens()),
				tokens_label(d.in), tokens_label(d.cache_read), tokens_label(d.cache_write), tokens_label(d.out), d.turns > 0 ? std::format(" \xC2\xB7 {} turns", d.turns) : std::string(),
				d.cost > 0 ? " \xC2\xB7 " + cost_label(d.cost) : std::string());
			bars += std::format(R"(<Border Slot.Fill="1" Padding="0" Tooltip="{}"><VBox Spacing="0"><Spacer Slot.Fill="1"/>{}</VBox></Border>)", esc(tip), stack);
			labels += std::format(R"(<Label Class="dim" FontSize="9.5" TextAlign="Center" Slot.Fill="1">{}</Label>)", i % every == 0 || i + 1 == count ? day_text(d.start, hours) : std::string(" "));
		}
		std::string xml = R"(<Border Class="card" Padding="14,10"><VBox Spacing="8"><HBox Spacing="12">)";
		xml += std::format(R"(<Label Class="caption" Slot.VAlign="Center" Slot.Fill="1">{} )" "\xC2\xB7" R"( PEAK {}</Label>)", hours ? "TOKENS PER HOUR" : "TOKENS PER DAY", tokens_label(top));
		xml += swatch(colors.in, "Fresh input") + swatch(colors.cache_read, "Cache read") + swatch(colors.cache_write, "Cache write") + swatch(colors.out, "Output");
		xml += std::format(R"(</HBox><HBox Spacing="3" Height="{:.0f}">{}</HBox><HBox Spacing="3">{}</HBox></VBox></Border>)", kHeight, bars, labels);
		if (const Rid w = make(xml); w != R_INVALID_ID) Rwidget_add_child(body_, w);
	}

	// ---- the insights: workflow health and efficiency ----
	auto insights_card = [&](const char* caption, const char* empty, bool efficiency) {
		std::string xml = std::format(R"(<VBox Spacing="8"><Label Class="caption">{}</Label>)", caption);
		std::vector<const Insight*> shown;
		for (const Insight& i : r.insights) {
			const bool eff = i.kind == Insight::Kind::Reread || i.kind == Insight::Kind::HeavyOutput || i.kind == Insight::Kind::ManyCalls ||
				i.kind == Insight::Kind::ToolFailures || i.kind == Insight::Kind::DupSearches || i.kind == Insight::Kind::ReadsAfterCompact;
			if (eff == efficiency) shown.push_back(&i);
		}
		if (shown.empty()) xml += std::format(R"(<Label Class="dim" FontSize="12" Wrap="true">{}</Label>)", empty);
		for (size_t k = 0; k < shown.size(); ++k) {
			const Insight& i = *shown[k];
			std::string save;
			if (i.savable_tokens > 0) {
				save = "could save ~" + tokens_label(i.savable_tokens) + " tokens";
				if (i.savable_cost > 0.005) save += " (~" + cost_label(i.savable_cost) + ")";
			}
			xml += R"(<Border Class="card" Padding="12,8"><VBox Spacing="3"><HBox Spacing="8">)";
			xml += std::format(R"(<Label Class="{}" FontSize="12" Slot.VAlign="Center">{}</Label>)", i.warning ? "t-amber" : "t-cyan", i.warning ? "\xE2\x97\x86" : "\xE2\x97\x8F");
			xml += std::format(R"(<Label Class="name" FontSize="13" Wrap="true" Slot.Fill="1" Slot.VAlign="Center">{}</Label>)", esc(i.title));
			if (!save.empty()) xml += std::format(R"(<Label Class="t-emerald" FontSize="11.5" Slot.VAlign="Center">{}</Label>)", esc(save));
			if (!i.session.empty()) xml += std::format(R"(<Button Name="open.{}" Style="Flat" Slot.VAlign="Center" Tooltip="Open the session">Open</Button>)", k);
			xml += std::format(R"(</HBox><Label Class="dim" FontSize="12" Wrap="true">{}</Label></VBox></Border>)", esc(i.detail));
		}
		xml += "</VBox>";
		const Rid w = make(xml);
		if (w == R_INVALID_ID) return;
		Rwidget_add_child(body_, w);
		for (size_t k = 0; k < shown.size(); ++k) {
			const Insight& i = *shown[k];
			if (i.session.empty()) continue;
			const std::string key = i.session, eng = i.engine, cwd = i.cwd, title = i.subject;
			on_click(Rwidget_find(w, std::format("open.{}", k).c_str()), [this, key, eng, cwd, title] { open_session(key, eng, cwd, title); }, true);
		}
	};
	insights_card("WORKFLOW HEALTH", "Nothing stands out in this period: the cache works, the contexts stay reasonable, no bot spends far more than its peers.", false);

	// ---- a usage table ----
	auto usage_table = [&](const std::string& caption, const std::vector<Row>& rows, bool sessions, bool scores) {
		if (rows.empty()) return;
		std::string xml = std::format(R"(<VBox Spacing="2"><HBox Spacing="6" Slot.Padding="8,0,8,2"><Label Class="caption" Slot.Fill="1" Slot.VAlign="Center">{}</Label>)", esc(caption));
		xml += head("TOKENS", 64) + head("IN", 56, "fresh input") + head("CACHE R", 60, "read from the cache") + head("CACHE W", 60, "written to the cache") + head("OUT", 54) +
			head("HIT", 44, "cache hit rate") + head("CTX", 44, "average context occupancy at a turn's end") + head("TURNS", 50) + head("COST", 64) + head("$/TURN", 58);
		if (scores) xml += head("SCORE", 50, "Efficiency 0-100: hover a score for its parts");
		xml += "</HBox>";
		for (size_t k = 0; k < rows.size(); ++k) {
			const Row& row = rows[k];
			const Totals& x = row.totals;
			std::string label = row.label.empty() ? row.key : row.label;
			if (row.estimated) label += " (estimated)";
			xml += std::format(R"(<Border{} Padding="8,3"><HBox Spacing="6">)", k % 2 ? R"( Class="card-dim")" : "");
			if (sessions)
				xml += std::format(R"(<HBox Slot.Fill="1"><Button Name="row.{}" Style="Flat" Slot.VAlign="Center" Tooltip="{}">{}</Button><Label Class="dim" FontSize="11" Slot.VAlign="Center">{}</Label><Spacer Slot.Fill="1"/></HBox>)",
					k, esc("Open it (" + name_of(row.engine) + ", " + files::name_of(row.cwd) + ")"), esc(short_title(label, 44)), esc(" " + name_of(row.engine)));
			else
				xml += std::format(R"(<Label Class="name" FontSize="12" Slot.Fill="1" Slot.VAlign="Center">{}</Label>)", esc(short_title(label, 48)));
			xml += cell(tokens_label(x.tokens()), 64, "name") + cell(tokens_label(x.in), 56) + cell(tokens_label(x.cache_read), 60) + cell(tokens_label(x.cache_write), 60) +
				cell(tokens_label(x.out), 54) + (x.cache_read + x.cache_write > 0 ? cell(pct_or_dash(x.cache_hit()), 44, x.cache_hit() < 0.5 ? "t-amber" : "muted")
															: cell("\xE2\x80\x94", 44, "dim", "No cache reported")) +
				cell(pct_or_dash(x.avg_occupancy()), 44, x.avg_occupancy() > 0.8 ? "t-amber" : "muted") + cell(std::to_string(x.turns), 50) +
				cell(cost_or_na(x), 64, x.cost_known() ? "name" : "dim") + cell(per_turn_or_na(x), 58, x.cost_known() ? "muted" : "dim");
			if (scores) xml += row.score.known ? cell(std::to_string(row.score.value), 50, score_class(row.score.value), row.score.explain()) : cell("\xE2\x80\x94", 50, "dim");
			xml += "</HBox></Border>";
		}
		xml += "</VBox>";
		const Rid w = make(xml);
		if (w == R_INVALID_ID) return;
		Rwidget_add_child(body_, w);
		if (sessions)
			for (size_t k = 0; k < rows.size(); ++k) {
				const Row& row = rows[k];
				const std::string key = row.key, eng = row.engine, cwd = row.cwd, title = row.title;
				on_click(Rwidget_find(w, std::format("row.{}", k).c_str()), [this, key, eng, cwd, title] { open_session(key, eng, cwd, title); }, true);
			}
	};
	usage_table("BY ENGINE", r.by_engine, false, true);
	usage_table("BY MODEL", r.by_model, false, false);
	usage_table("BY ORIGIN", r.by_origin, false, false);
	usage_table("BY BOT", r.by_bot, false, false);
	usage_table("BY PROJECT", r.by_project, false, false);
	usage_table("LARGEST SESSIONS", r.top_sessions, true, true);

	// ---- workflow efficiency ----
	if (t.tool_turns > 0) {
		insights_card("WORKFLOW EFFICIENCY", "No re-read files, heavy outputs or failing calls stand out.", true);
		auto eff_table = [&](const std::string& caption, const std::vector<Row>& rows) {
			if (rows.empty()) return;
			std::string xml = std::format(R"(<VBox Spacing="2"><HBox Spacing="6" Slot.Padding="8,0,8,2"><Label Class="caption" Slot.Fill="1" Slot.VAlign="Center">{}</Label>)", esc(caption));
			xml += head("CALLS/TURN", 74, "tool calls per turn") + head("TOK/CALL", 64, "result tokens per call") + head("TOOL SHARE", 72, "share of the input that came from tool results") +
				head("RE-READ", 64, "tokens spent reading files again, and their share of the input") + head("DUP SEARCH", 72, "searches repeated in the same session") +
				head("FAIL+RETRY", 72, "failed or retried calls per call") + head("CHURN", 50, "edits redone on the same file") + head("SUBAGENTS", 66) +
				head("SCORE", 50, "Efficiency 0-100: hover a score for its parts");
			xml += "</HBox>";
			size_t k = 0;
			for (const Row& row : rows) {
				const Totals& x = row.totals;
				if (x.tool_turns == 0) continue;
				xml += std::format(R"(<Border{} Padding="8,3"><HBox Spacing="6">)", k++ % 2 ? R"( Class="card-dim")" : "");
				xml += std::format(R"(<Label Class="name" FontSize="12" Slot.Fill="1" Slot.VAlign="Center">{}</Label>)", esc(short_title(row.label.empty() ? row.key : row.label, 44)));
				xml += cell(std::format("{:.1f}", x.calls_per_turn()), 74) + cell(tokens_label(static_cast<int64_t>(std::max(0.0, x.tokens_per_call()))), 64) +
					cell(pct_or_dash(x.tool_share()), 72) +
					cell(x.dup_read_tokens > 0 ? tokens_label(x.dup_read_tokens) + " \xC2\xB7 " + pct_or_dash(x.waste_share()) : std::string("\xE2\x80\x94"), 64,
						x.waste_share() > 0.08 ? "t-amber" : "muted") +
					cell(std::to_string(x.dup_searches), 72) + cell(pct_or_dash(x.fail_rate()), 72, x.fail_rate() > 0.15 ? "t-amber" : "muted") +
					cell(std::to_string(x.edit_churn), 50) + cell(std::to_string(x.subagents), 66) +
					(row.score.known ? cell(std::to_string(row.score.value), 50, score_class(row.score.value), row.score.explain()) : cell("\xE2\x80\x94", 50, "dim"));
				xml += "</HBox></Border>";
			}
			xml += "</VBox>";
			if (k == 0) return;
			if (const Rid w = make(xml); w != R_INVALID_ID) Rwidget_add_child(body_, w);
		};
		eff_table("EFFICIENCY BY ENGINE", r.by_engine);
		eff_table("BOTS, FLOWS AND ROUTINES", r.by_actor);
		eff_table("EFFICIENCY BY ORIGIN", r.by_origin);
		// the files read most often, the heaviest results
		auto list = [&](const std::string& caption, const std::vector<std::array<std::string, 4>>& items, const std::vector<std::array<std::string, 4>>& open) {
			if (items.empty()) return;
			std::string xml = std::format(R"(<VBox Spacing="2"><Label Class="caption" Slot.Padding="8,0,8,2">{}</Label>)", esc(caption));
			for (size_t k = 0; k < items.size(); ++k) {
				xml += std::format(R"(<Border{} Padding="8,3"><HBox Spacing="8">)", k % 2 ? R"( Class="card-dim")" : "");
				xml += std::format(R"(<Label Class="name" FontSize="12" Slot.VAlign="Center">{}</Label>)", esc(items[k][0]));
				xml += std::format(R"(<Label Class="dim" FontSize="11.5" Slot.VAlign="Center" Slot.Fill="1">{}</Label>)", esc(items[k][1]));
				xml += cell(items[k][2], 80) + cell(items[k][3], 70, "name");
				if (!open[k][0].empty()) xml += std::format(R"(<Button Name="o.{}" Style="Flat" Slot.VAlign="Center" Tooltip="Open the session">Open</Button>)", k);
				xml += "</HBox></Border>";
			}
			xml += "</VBox>";
			const Rid w = make(xml);
			if (w == R_INVALID_ID) return;
			Rwidget_add_child(body_, w);
			for (size_t k = 0; k < open.size(); ++k) {
				if (open[k][0].empty()) continue;
				const auto o = open[k];
				on_click(Rwidget_find(w, std::format("o.{}", k).c_str()), [this, o] { open_session(o[0], o[1], o[2], o[3]); }, true);
			}
		};
		std::vector<std::array<std::string, 4>> items, open;
		for (const Reread& rr : r.rereads) {
			items.push_back({ short_title(rr.path, 60), "in " + short_title(rr.session_label, 50), std::format("{}\xC3\x97 again", rr.reads), tokens_label(rr.tokens) });
			open.push_back({ rr.session, rr.engine, rr.cwd, rr.session_label });
		}
		list("FILES READ AGAIN", items, open);
		items.clear();
		open.clear();
		for (const HeavyResult& h : r.heavy) {
			items.push_back({ h.tool, short_title(h.what.empty() ? "in " + h.session_label : h.what + "  \xC2\xB7  " + h.session_label, 80), "", tokens_label(h.tokens) });
			open.push_back({ h.session, h.engine, h.cwd, h.session_label });
		}
		list("HEAVIEST TOOL RESULTS", items, open);
		if (!r.by_tool.empty()) {
			std::string calls;
			for (size_t k = 0; k < r.by_tool.size() && k < 12; ++k) calls += (calls.empty() ? "" : "  \xC2\xB7  ") + std::format("{} {}", r.by_tool[k].first, r.by_tool[k].second);
			const std::string xml = std::format(R"(<VBox Spacing="2"><Label Class="caption" Slot.Padding="8,0,8,2">CALLS BY TOOL</Label><Label Class="muted" FontSize="12" Wrap="true" Slot.Padding="8,0,8,0">{}</Label></VBox>)", esc(calls));
			if (const Rid w = make(xml); w != R_INVALID_ID) Rwidget_add_child(body_, w);
		}
	}
}

// ---- Get Feedback ----

void UsageWindow::load_feedback() {
	if (asking_) return;
	std::string text;
	if (files::read(usage_dir() / "feedback.md", text))
		if (auto f = parse_feedback_file(text)) feedback_ = std::move(*f);
}

void UsageWindow::render_feedback() {
	if (!fb_view_) return;
	std::string by;
	if (!fb_status_.empty()) by = fb_status_;
	else if (!feedback_.markdown.empty())
		by = std::format("by {} \xC2\xB7 {}{}", feedback_.by.empty() ? std::string("the engine") : feedback_.by, clock_text(feedback_.t, true),
			feedback_.range.empty() ? std::string() : " \xC2\xB7 on " + feedback_.range);
	else
		by = "Recommendations from the engine in use on the numbers shown: what to compact, cache, trim or move to another model.";
	set_text(fb_by_, by);
	set_text(fb_button_, asking_ ? "Asking\xE2\x80\xA6" : feedback_.markdown.empty() ? "Get Feedback" : "Ask Again");
	Rwidget_set_enabled(fb_button_, asking_ ? R_FALSE : R_TRUE);
	conv_->clear();
	if (!feedback_.markdown.empty()) {
		Json content = Json::array();
		content.push(Json::object({ { "type", "text" }, { "text", feedback_.markdown } }));
		conv_->apply(Json::object({ { "type", "assistant" },
			{ "message", Json::object({ { "id", "usage-feedback" }, { "role", "assistant" }, { "content", std::move(content) } }) } }));
		conv_->settle();
		for (size_t i = 0; i < conv_->size(); ++i) conv_->block(i).revision = ++revision_;
	}
	fb_view_->refresh();
	fb_view_->scroll_to_top();
}

void UsageWindow::get_feedback() {
	if (asking_ || !have_report_) return;
	if (report_.total.turns == 0) {
		fb_status_ = "Nothing to review in this range.";
		render_feedback();
		return;
	}
	const Query q = query();
	const FeedbackPrompt p = feedback_prompt(report_, q, names());
	engine::QuickRequest request;
	request.prompt = p.prompt;
	request.system_prompt = p.system;
	request.tier = engine::Tier::Default;
	const std::string range = q.range_label;
	std::weak_ptr<bool> alive = alive_;
	const engine::QuickCommand command =
		engine::quick_prompt_async({}, request, files::config_dir() / "cache" / "usage-feedback", [this, alive, range](engine::QuickResult res) {
			const auto a = alive.lock();
			if (!a || !*a) return;
			asking_ = false;
			if (!res.ok || res.text.empty()) {
				fb_status_ = std::format("{} did not answer{}", res.name.empty() ? std::string("The engine") : res.name,
					res.error.empty() ? std::string(".") : ": " + short_title(res.error, 160));
				render_feedback();
				return;
			}
			fb_status_.clear();
			feedback_.by = res.name;
			feedback_.t = now_seconds();
			feedback_.range = range;
			feedback_.markdown = res.text;
			std::error_code error;
			fs::create_directories(usage_dir(), error);
			files::write(usage_dir() / "feedback.md", feedback_file_text(feedback_));
			render_feedback();
		});
	if (!command.error.empty()) {
		fb_status_ = command.error;
		render_feedback();
		return;
	}
	asking_ = true;
	fb_status_ = std::format("{}{} is reading the numbers\xE2\x80\xA6", command.note.empty() ? std::string() : command.note + " ", command.name);
	render_feedback();
}

// ---- tests ----

void UsageWindow::test(const std::string& what) {
	if (what == "open") open();
	else if (what == "demo") {
		demo_ = true;
		if (!modal_ || !modal_->visible()) open();
		else reload();
	} else if (what.starts_with("range:")) {
		const std::string r = what.substr(6);
		range_ = r == "today" ? Range::Today : r == "month" ? Range::Month : Range::Week;
		recompute();
	} else if (what.starts_with("scope:")) {
		only_project_ = what.substr(6) == "project";
		recompute();
	} else if (what.starts_with("engine:")) {
		engine_ = what.substr(7) == "all" ? std::string() : what.substr(7);
		recompute();
	} else if (what == "feedback-demo") {
		// a canned answer (screenshots: no engine runs)
		asking_ = false;
		fb_status_.clear();
		feedback_.by = "Claude";
		feedback_.t = now_seconds();
		feedback_.range = range_label(range_);
		feedback_.markdown =
			"1. **Compact the long sessions at half the window.** Two sessions compacted automatically 3+ times with the context above 85%: "
			"each turn re-sent ~170k tokens. Run `/compact` at a break, or hand off to a fresh session.\n\n"
			"2. **Fix the cache misses on Codex.** Its hit rate is 28% against 86% on Claude: something early in the prompt changes every turn. "
			"Keep the instructions stable and append what varies.\n\n"
			"3. **Trim `ctest` output in the Fixo flow.** Its Bash results average 19k tokens; pipe through `tail -50` or `grep -A5 FAILED`.\n\n"
			"4. **Give Scout a narrower brief.** It makes 4x the tool calls per turn of the other bots.\n\n"
			"5. **Use a cheaper model for routines.** The nightly audit runs on the default model; a small one would do.";
		render_feedback();
	} else if (what.starts_with("scroll:")) { // scroll:<y> or scroll:end, the report (screenshots)
		const Rid scroll = body_ != R_INVALID_ID ? Rwidget_get_parent(body_) : R_INVALID_ID;
		if (scroll == R_INVALID_ID) return;
		if (what == "scroll:end") Rscroll_box_scroll_to_end(scroll);
		else Rscroll_box_set_offset(scroll, 0.0f, std::strtof(what.c_str() + 7, nullptr));
	} else if (what == "dump") {
		const Totals& t = report_.total;
		std::fprintf(stderr, "[usage] range=%s turns=%d sessions=%d tokens=%lld cost=%.2f hit=%.2f engines=%zu insights=%zu days=%zu feedback=%s\n",
			range_label(range_), t.turns, t.sessions, static_cast<long long>(t.tokens()), t.cost, t.cache_hit(), report_.by_engine.size(),
			report_.insights.size(), report_.days.size(), feedback_.by.c_str());
		for (const Insight& i : report_.insights) std::fprintf(stderr, "[usage]   %s | save %lld\n", i.title.c_str(), static_cast<long long>(i.savable_tokens));
	}
}

} // namespace ed
