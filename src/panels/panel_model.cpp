#include "panels/panel_model.hpp"

#include "core/files.hpp"
#include "core/json.hpp"
#include "engine/engine.hpp"

#include <algorithm>
#include <format>
#include <map>

namespace ed::panels {

namespace {

int order_of(ItemState state) { return static_cast<int>(state); }

std::string string_of(const Json& value) { return value.is_string() ? value.as_string() : std::string(); }

} // namespace

int PanelState::attention() const {
	return static_cast<int>(std::count_if(items.begin(), items.end(), [](const Item& i) { return i.state == ItemState::Attention; }));
}

bool parse_state(std::string_view text, ItemState& state) {
	static constexpr std::pair<std::string_view, ItemState> names[] = {
		{ "attention", ItemState::Attention }, { "error", ItemState::Error }, { "running", ItemState::Running },
		{ "idle", ItemState::Idle }, { "done", ItemState::Done },
	};
	for (const auto& [name, value] : names) {
		if (text == name) {
			state = value;
			return true;
		}
	}
	return false;
}

const char* state_name(ItemState state) {
	switch (state) {
	case ItemState::Attention: return "attention";
	case ItemState::Error: return "error";
	case ItemState::Running: return "running";
	case ItemState::Idle: return "idle";
	case ItemState::Done: return "done";
	}
	return "idle";
}

PanelState parse_panel(std::string_view text) {
	PanelState panel;
	const std::optional<Json> parsed = Json::parse(text);
	if (!parsed || !parsed->is_object()) {
		panel.status = PanelState::Status::Invalid;
		panel.error = "not a JSON object";
		return panel;
	}
	const Json& root = *parsed;
	if (!root["version"].is_number()) {
		panel.status = PanelState::Status::Invalid;
		panel.error = "no \"version\"";
		return panel;
	}
	panel.status = PanelState::Status::Ok;
	panel.version = root["version"].as_int();
	if (panel.version > kSupportedVersion)
		panel.warning = std::format("format version {} is newer than this editor's ({}): showing what it understands", panel.version, kSupportedVersion);
	panel.title = string_of(root["title"]);
	panel.generated_at = string_of(root["generated_at"]);
	int skipped = 0;
	for (const Json& raw : root["items"].items()) {
		Item item;
		item.id = string_of(raw["id"]);
		item.label = string_of(raw["label"]);
		if (item.id.empty() || item.label.empty() || !parse_state(string_of(raw["state"]), item.state)) {
			++skipped; // the required fields are missing (or the state is unknown)
			continue;
		}
		item.subtitle = string_of(raw["subtitle"]);
		item.detail = string_of(raw["detail"]);
		item.message = string_of(raw["message"]);
		item.updated_at = string_of(raw["updated_at"]);
		for (const Json& a : raw["actions"].items()) {
			ItemAction action{ string_of(a["id"]), string_of(a["label"]) };
			if (action.id.empty()) continue;
			if (action.label.empty()) action.label = action.id;
			item.actions.push_back(std::move(action));
		}
		for (const Json& f : raw["files"].items()) {
			ItemFile file{ string_of(f["label"]), string_of(f["path"]), f["line"].as_int(0), f["line_end"].as_int(0) };
			if (file.path.empty()) continue;
			if (file.label.empty()) file.label = files::name_of(file.path);
			item.files.push_back(std::move(file));
		}
		for (const Json& p : raw["scope_paths"].items()) {
			if (p.is_string() && !p.as_string().empty()) item.scope_paths.push_back(p.as_string());
		}
		item.link_url = string_of(raw["link"]["url"]);
		item.link_label = string_of(raw["link"]["label"]);
		if (item.link_label.empty()) item.link_label = item.link_url;
		panel.items.push_back(std::move(item));
	}
	if (skipped > 0) {
		const std::string note = std::format("{} item{} without id, label or a known state skipped", skipped, skipped == 1 ? "" : "s");
		panel.warning = panel.warning.empty() ? note : panel.warning + "; " + note;
	}
	std::stable_sort(panel.items.begin(), panel.items.end(), [](const Item& a, const Item& b) { return order_of(a.state) < order_of(b.state); });
	panel.footer_label = string_of(root["footer"]["label"]);
	for (const Json& e : root["footer"]["entries"].items()) {
		FooterEntry entry{ string_of(e["label"]), string_of(e["path"]) };
		if (entry.label.empty()) entry.label = entry.path;
		if (!entry.label.empty()) panel.footer.push_back(std::move(entry));
	}
	return panel;
}

PanelState load_panel(const std::string& path) {
	std::string text;
	if (path.empty() || !files::read(path, text)) return {}; // Missing
	return parse_panel(text);
}

std::vector<std::string> action_argv(const std::vector<std::string>& command, const std::string& action_id, const std::string& item_id) {
	std::vector<std::string> argv = command;
	argv.push_back(action_id);
	argv.push_back(item_id);
	return argv;
}

ActionOutcome classify_action(bool started, int exit_code, const std::string& out, const std::string& err) {
	ActionOutcome outcome;
	if (!started) {
		outcome.kind = ActionOutcome::Kind::Failed;
		outcome.text = "the command could not start";
		return outcome;
	}
	auto trimmed = [](std::string s) {
		while (!s.empty() && (s.back() == '\n' || s.back() == '\r' || s.back() == ' ')) s.pop_back();
		return s;
	};
	if (exit_code == 0) {
		outcome.kind = ActionOutcome::Kind::Done;
		const std::string t = trimmed(out);
		const size_t nl = t.rfind('\n');
		outcome.text = nl == std::string::npos ? t : t.substr(nl + 1);
		if (!outcome.text.empty() && outcome.text.back() == '\r') outcome.text.pop_back();
	} else if (exit_code == 3) {
		outcome.kind = ActionOutcome::Kind::Conversation;
		outcome.text = trimmed(out);
	} else {
		outcome.kind = ActionOutcome::Kind::Failed;
		outcome.text = trimmed(err);
		if (outcome.text.empty()) outcome.text = std::format("exit code {}", exit_code);
	}
	return outcome;
}

long long parse_utc(std::string_view t) {
	// YYYY-MM-DDTHH:MM:SSZ
	if (t.size() != 20 || t[4] != '-' || t[7] != '-' || t[10] != 'T' || t[13] != ':' || t[16] != ':' || t[19] != 'Z') return -1;
	auto num = [&](size_t at, size_t n) {
		long long v = 0;
		for (size_t i = at; i < at + n; ++i) {
			if (t[i] < '0' || t[i] > '9') return -1LL;
			v = v * 10 + (t[i] - '0');
		}
		return v;
	};
	const long long y = num(0, 4), mo = num(5, 2), d = num(8, 2), h = num(11, 2), mi = num(14, 2), se = num(17, 2);
	if (y < 0 || mo < 1 || mo > 12 || d < 1 || d > 31 || h < 0 || h > 23 || mi < 0 || mi > 59 || se < 0 || se > 60) return -1;
	// days from the civil date (Howard Hinnant's algorithm)
	const long long yy = y - (mo <= 2 ? 1 : 0);
	const long long era = (yy >= 0 ? yy : yy - 399) / 400;
	const long long yoe = yy - era * 400;
	const long long doy = (153 * (mo + (mo > 2 ? -3 : 9)) + 2) / 5 + d - 1;
	const long long doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
	const long long days = era * 146097 + doe - 719468;
	return days * 86400 + h * 3600 + mi * 60 + se;
}

PanelState claude_events_panel(std::string_view jsonl, size_t max_sessions, long long now, long long max_age) {
	struct Session {
		std::string id, cwd, last_event, time, message, engine;
		size_t order = 0; // the line of its last event
	};
	std::map<std::string, Session> sessions;
	size_t line_no = 0, start = 0;
	while (start < jsonl.size()) {
		size_t end = jsonl.find('\n', start);
		if (end == std::string_view::npos) end = jsonl.size();
		const std::string_view line = jsonl.substr(start, end - start);
		start = end + 1;
		++line_no;
		const std::optional<Json> v = Json::parse(line);
		if (!v || !v->is_object()) continue;
		const std::string id = string_of((*v)["session"]);
		if (id.empty()) continue;
		Session& s = sessions[id];
		s.id = id;
		if (const std::string cwd = string_of((*v)["cwd"]); !cwd.empty()) s.cwd = cwd;
		s.last_event = string_of((*v)["event"]);
		s.time = string_of((*v)["time"]);
		if (const std::string m = string_of((*v)["message"]); !m.empty()) s.message = m;
		if (const std::string e = string_of((*v)["engine"]); !e.empty()) s.engine = e;
		s.order = line_no;
	}
	std::vector<const Session*> list;
	for (const auto& [id, s] : sessions) {
		// over: its last event is older than max_age
		if (max_age > 0 && now > 0) {
			const long long at = parse_utc(s.time);
			if (at >= 0 && now - at > max_age) continue;
		}
		list.push_back(&s);
	}
	std::sort(list.begin(), list.end(), [](const Session* a, const Session* b) { return a->order > b->order; });
	if (list.size() > max_sessions) list.resize(max_sessions);
	PanelState panel;
	panel.status = PanelState::Status::Ok;
	panel.version = kSupportedVersion;
	panel.title = "Live Bots";
	for (const Session* s : list) {
		Item item;
		item.id = s->id;
		item.label = s->cwd.empty() ? s->id.substr(0, 8) : files::name_of(s->cwd);
		item.subtitle = s->cwd;
		item.updated_at = s->time;
		item.badge = engine::record_engine(s->engine); // a record without an engine is Claude Code's (its plugin's hooks)
		// Notification: the session waits for an answer (a permission, an idle prompt); Stop: the turn ended
		if (s->last_event == "Notification") {
			item.state = ItemState::Attention;
			item.message = s->message.empty() ? std::string("Waiting for you") : s->message;
			item.detail = "waiting for you";
		} else if (s->last_event == "SubagentStop") {
			item.state = ItemState::Running;
			item.detail = "a subagent finished";
		} else {
			item.state = ItemState::Done;
			item.detail = "finished";
			if (!s->message.empty()) item.message = s->message;
		}
		if (!s->cwd.empty()) item.scope_paths.push_back(s->cwd);
		item.actions.push_back({ "focus", "Focus" });
		panel.items.push_back(std::move(item));
	}
	std::stable_sort(panel.items.begin(), panel.items.end(), [](const Item& a, const Item& b) { return order_of(a.state) < order_of(b.state); });
	return panel;
}

} // namespace ed::panels
