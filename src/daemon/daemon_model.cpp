#include "daemon/daemon_model.hpp"
#include "core/brand.hpp"

#include "core/files.hpp"

#include <algorithm>
#include <format>

namespace ed::daemon {

fs::path dir() { return files::config_dir() / "daemon"; }
fs::path info_file() { return dir() / "daemon.json"; }
fs::path settings_file() { return dir() / "settings.json"; }
fs::path lock_file() { return dir() / "daemon.lock"; }
fs::path projects_file() { return dir() / "projects.json"; }
fs::path repos_file() { return dir() / "repos.json"; }
fs::path log_file() { return files::config_dir() / "logs" / "daemon.log"; }

Settings load_settings() {
	Settings s;
	std::string text;
	if (!files::read(settings_file(), text)) return s;
	const auto j = Json::parse(text);
	if (!j || !j->is_object()) return s;
	if ((*j)["daily_cap"].is_number()) s.daily_cap = std::max(0, (*j)["daily_cap"].as_int(30));
	s.paused = (*j)["paused"].as_bool(false);
	return s;
}

bool save_settings(const Settings& s) {
	std::error_code ec;
	fs::create_directories(dir(), ec);
	return files::write(settings_file(), Json::object({ { "daily_cap", s.daily_cap }, { "paused", s.paused } }).dump() + "\n");
}

// ---------------------------------------------------------------------------

Verdict decide(const std::vector<session::ApprovalRule>& rules, const HeadlessAsk& ask, std::string& why) {
	if (ask.tool == "AskUserQuestion") {
		why = "Nobody is at the editor to answer (this routine runs in the background service). Decide with what you know, say what you "
			  "assumed, or use the request_approval tool for a decision only the user can make.";
		return Verdict::Deny;
	}
	const bool edit = ask.tool == "Edit" || ask.tool == "Write" || ask.tool == "MultiEdit" || ask.tool == "NotebookEdit";
	if (ask.draft && edit) {
		why = "This routine runs in draft mode: do not edit files. Write what you would change in your last message instead.";
		return Verdict::Deny;
	}
	session::ApprovalAsk a;
	a.tool = ask.tool;
	a.input = ask.input;
	a.cwd = ask.cwd;
	a.teammate = ask.teammate;
	if (const auto d = session::decide(rules, a)) {
		if (*d == session::ApprovalRule::Decision::Allow) return Verdict::Allow;
		why = "An approval rule of the editor denies this.";
		return Verdict::Deny;
	}
	return Verdict::Ask;
}

// ---------------------------------------------------------------------------

bool DailyCap::allows(int64_t now) const { return cap_ <= 0 || used(now) < static_cast<size_t>(cap_); }

void DailyCap::add(int64_t now) {
	runs_.push_back(now);
	std::erase_if(runs_, [&](int64_t t) { return now - t >= 24 * 3600; });
}

size_t DailyCap::used(int64_t now) const {
	return static_cast<size_t>(std::count_if(runs_.begin(), runs_.end(), [&](int64_t t) { return now - t < 24 * 3600 && t <= now; }));
}

Json DailyCap::to_json() const {
	Json list = Json::array();
	for (int64_t t : runs_) list.push(Json(static_cast<double>(t)));
	return list;
}

void DailyCap::load(const Json& j) {
	runs_.clear();
	for (const Json& t : j.items()) runs_.push_back(static_cast<int64_t>(t.as_number(0)));
}

// ---------------------------------------------------------------------------

std::string pipeline_news(const std::optional<Seen>& before, const ci::Node& now) {
	if (!before) return {}; // the first look: what is there is not news
	const bool ended = now.status == ci::Status::Failed || now.status == ci::Status::Success;
	if (!ended) return {};
	const bool same = before->id == now.id;
	if (same && !ci::active(before->status)) return {}; // seen ended already
	return now.status == ci::Status::Failed ? "pipeline_failed" : "pipeline_passed";
}

std::map<std::string, std::string> pipeline_vars(const ci::Node& p, const std::string& dir, const std::string& repo_name, const std::string& branch) {
	const bool failed = p.status == ci::Status::Failed;
	std::map<std::string, std::string> vars = { { "pipeline.id", std::to_string(p.id) }, { "pipeline.url", p.url },
		{ "pipeline.ref", p.ref.empty() ? branch : p.ref }, { "pipeline.status", failed ? "failed" : "passed" }, { "repo.name", repo_name },
		{ "repo.dir", dir }, { "repo.branch", branch }, { "pipeline.project", std::to_string(p.project) } };
	const auto jobs = ci::failed_jobs(p);
	if (!jobs.empty()) {
		vars["failed.job"] = jobs.front()->name;
		vars["failed.stage"] = jobs.front()->stage;
		vars["failed.job_id"] = std::to_string(jobs.front()->id);
		vars["failed.project"] = std::to_string(jobs.front()->project);
		std::string all;
		for (const ci::Node* j : jobs) all += (all.empty() ? "" : ", ") + j->name;
		vars["failed.jobs"] = all;
	}
	vars["pipeline.verdict"] = failed ? (jobs.empty() ? std::string("failed") : "failed in " + jobs.front()->name) : std::string("passed");
	return vars;
}

// ---------------------------------------------------------------------------

std::string container_signal(const Json& event, std::map<std::string, std::string>& vars) {
	if (event["Type"].as_string() != "container") return {};
	const std::string action = event["Action"].as_string();
	const Json& attrs = event["Actor"]["Attributes"];
	std::string kind;
	if (action == "health_status: unhealthy") kind = "container_unhealthy";
	else if (action == "die") {
		const std::string code = attrs["exitCode"].as_string();
		// a stop (0) or the kill of a stop (137, 143) is no failure
		if (code.empty() || code == "0" || code == "137" || code == "143") return {};
		kind = "container_exited";
	} else return {};
	vars = { { "container.name", attrs["name"].as_string() }, { "container.image", attrs["image"].as_string() },
		{ "container.project", attrs["com.docker.compose.project"].as_string() }, { "container.service", attrs["com.docker.compose.service"].as_string() },
		{ "container.status", kind == "container_unhealthy" ? std::string("unhealthy") : "exited (" + attrs["exitCode"].as_string() + ")" },
		{ "container.exit_code", attrs["exitCode"].as_string() } };
	return kind;
}

// ---------------------------------------------------------------------------

namespace {

std::string one_line(std::string_view s) {
	std::string out;
	for (char c : s) out += c == '\n' || c == '\r' ? ' ' : c;
	return out;
}

[[maybe_unused]] std::string ps_quote(std::string_view s) {
	std::string out;
	for (char c : one_line(s)) {
		if (c == '\'') out += "''";
		else out += c;
	}
	return out;
}

[[maybe_unused]] std::string xml_attr(std::string_view s) {
	std::string out;
	for (char c : s) {
		if (c == '&') out += "&amp;";
		else if (c == '"') out += "&quot;";
		else if (c == '<') out += "&lt;";
		else if (c == '>') out += "&gt;";
		else out += c;
	}
	return out;
}

[[maybe_unused]] std::string shell_quote(std::string_view s) {
	std::string out = "'";
	for (char c : s) {
		if (c == '\'') out += "'\\''";
		else out += c;
	}
	return out + "'";
}

} // namespace

Notification notification(const std::string& title, const std::string& body, const fs::path& image, const std::vector<std::string>& open_argv,
	const std::string& url, bool terminal_notifier) {
	Notification n;
#if defined(__APPLE__)
	(void)url;
	if (terminal_notifier) {
		std::string run;
		for (const std::string& a : open_argv) run += (run.empty() ? "" : " ") + shell_quote(a);
		n.argv = { "terminal-notifier", "-title", one_line(title), "-message", one_line(body), "-group", "odin" };
		if (!image.empty()) n.argv.insert(n.argv.end(), { "-contentImage", image.string() });
		if (!run.empty()) n.argv.insert(n.argv.end(), { "-execute", run });
		return n;
	}
	auto esc = [](std::string_view s) {
		std::string out;
		for (char c : one_line(s)) {
			if (c == '"' || c == '\\') out += '\\';
			out += c;
		}
		return out;
	};
	(void)image;
	(void)open_argv;
	n.argv = { "osascript", "-e", std::format("display notification \"{}\" with title \"{}\"", esc(body), esc(title)) };
	return n;
#elif defined(_WIN32)
	(void)terminal_notifier;
	(void)open_argv;
	// a toast whose click opens odin://inbox/<id> (the link is registered with the service)
	const bool pic = !image.empty();
	const std::string src = pic ? "file:///" + ps_quote(image.generic_string()) : std::string();
	const std::string ps = std::format(
		"[Windows.UI.Notifications.ToastNotificationManager, Windows.UI.Notifications, ContentType = WindowsRuntime] > $null; "
		"$t = [Windows.UI.Notifications.ToastNotificationManager]::GetTemplateContent([Windows.UI.Notifications.ToastTemplateType]::{}); "
		"$x = $t.GetElementsByTagName('text'); $x.Item(0).AppendChild($t.CreateTextNode('{}')) > $null; "
		"$x.Item(1).AppendChild($t.CreateTextNode('{}')) > $null; {}{}"
		"[Windows.UI.Notifications.ToastNotificationManager]::CreateToastNotifier('{{1AC14E77-02E7-4E5D-B744-2EB1AE5198B7}}\\WindowsPowerShell\\v1.0\\powershell.exe').Show([Windows.UI.Notifications.ToastNotification]::new($t))",
		pic ? "ToastImageAndText02" : "ToastText02", ps_quote(title), ps_quote(body),
		pic ? std::format("$t.GetElementsByTagName('image').Item(0).SetAttribute('src', '{}') > $null; ", src) : std::string(),
		url.empty() ? std::string()
					: std::format("$t.DocumentElement.SetAttribute('activationType', 'protocol'); $t.DocumentElement.SetAttribute('launch', '{}'); ",
						  ps_quote(xml_attr(url))));
	n.argv = { "powershell", "-NoProfile", "-WindowStyle", "Hidden", "-Command", ps };
	return n;
#else
	(void)terminal_notifier;
	(void)url;
	n.argv = { "notify-send", "-a", brand::kName };
	if (!image.empty()) n.argv.insert(n.argv.end(), { "-i", image.string() });
	if (!open_argv.empty()) {
		n.argv.insert(n.argv.end(), { "--action=open=Open", "--wait" });
		n.waits_for_action = true;
	}
	n.argv.push_back(one_line(title));
	n.argv.push_back(one_line(body));
	return n;
#endif
}

std::string inbox_id_of_url(std::string_view url) {
	// odin://inbox/<id>, and customeditor://inbox/<id> (the notifications of before the rename)
	std::string_view rest;
	for (std::string_view prefix : { std::string_view("odin://inbox/"), std::string_view("customeditor://inbox/") }) {
		if (url.starts_with(prefix)) rest = url.substr(prefix.size());
	}
	if (rest.empty()) return {};
	std::string id(rest);
	while (!id.empty() && id.back() == '/') id.pop_back();
	// %XX from the link
	std::string out;
	for (size_t i = 0; i < id.size(); ++i) {
		if (id[i] == '%' && i + 2 < id.size()) {
			out += static_cast<char>(std::stoi(id.substr(i + 1, 2), nullptr, 16));
			i += 2;
		} else out += id[i];
	}
	return out;
}

std::string routine_engine(std::string_view bot_engine, std::string_view default_engine) {
	if (!bot_engine.empty()) return std::string(bot_engine);
	if (!default_engine.empty()) return std::string(default_engine);
	return "claude";
}

RoutineCommand routine_command(const std::string& engine_id, const std::string& prompt, const std::string& instructions,
	const std::function<std::string(const std::string&)>& which, const std::function<std::string(const std::string&)>& name_of) {
	RoutineCommand c;
	const std::string id = engine_id.empty() ? std::string("claude") : engine_id;
	const auto name = [&](const std::string& e) { return name_of ? name_of(e) : e; };
	const bool claude_there = which && !which("claude").empty();
	if (id == "claude") {
		c.engine_id = id;
		c.claude = true;
		if (!claude_there) c.error = std::format("{} is not installed (claude is not on the PATH).", name(id));
		return c;
	}
	engine::QuickRequest request;
	request.prompt = prompt;
	request.system_prompt = instructions;
	request.tier = engine::Tier::Default;
	engine::QuickCommand quick = engine::quick_command(id, request, which, name_of);
	if (!quick.error.empty()) {
		c.engine_id = id;
		c.error = quick.error;
		return c;
	}
	if (quick.fell_back()) {
		c.note = engine::quick_program(id).empty() ? std::format("{} has no one-shot mode: {} ran it", name(id), name(quick.engine_id))
												   : std::format("{} is not installed: {} ran it", name(id), name(quick.engine_id));
		if (quick.engine_id == "claude") { // Claude Code: its full session, not its one-shot mode
			c.engine_id = "claude";
			c.claude = true;
			return c;
		}
	}
	c.engine_id = quick.engine_id;
	c.quick = std::move(quick);
	return c;
}

} // namespace ed::daemon

namespace ed::daemon {

RoutineEngine routine_session_engine(const std::string& wanted, const std::string& in_use, bool fallback,
	const std::function<bool(const std::string&)>& installed, const std::function<std::string(const std::string&)>& name_of) {
	RoutineEngine e;
	const std::string id = wanted.empty() ? (in_use.empty() ? std::string("claude") : in_use) : wanted;
	const auto name = [&](const std::string& x) { return name_of ? name_of(x) : x; };
	const auto there = [&](const std::string& x) { return installed && installed(x); };
	e.engine_id = id;
	if (there(id)) return e;
	if (fallback) {
		for (const std::string& other : { in_use, std::string("claude") }) {
			if (other.empty() || other == id || !there(other)) continue;
			e.engine_id = other;
			e.note = std::format("{} is not installed: {} ran it", name(id), name(other));
			return e;
		}
	}
	e.error = std::format("{} is not installed.", name(id));
	return e;
}

void RunReader::line(const Json& j) {
	const std::string& type = j["type"].as_string();
	if (type == "system" && j["subtype"].as_string() == "init") {
		if (const std::string& id = j["session_id"].as_string(); !id.empty()) session_id = id;
	} else if (type == "assistant" && j["parent_tool_use_id"].is_null()) {
		// the main agent's words: a tool call starts its answer over (what it says last is the result)
		for (const Json& block : j["message"]["content"].items()) {
			const std::string& kind = block["type"].as_string();
			if (kind == "tool_use") answer.clear();
			else if (kind == "text" && !block["text"].as_string().empty()) answer += (answer.empty() ? "" : "\n\n") + block["text"].as_string();
		}
	} else if (type == "result") {
		finished = true;
		failed = j["is_error"].as_bool() || (j["subtype"].is_string() && j["subtype"].as_string() != "success");
		said = j["result"].is_string() && !j["result"].as_string().empty() ? j["result"].as_string() : answer;
		const size_t from = said.find_first_not_of(" \t\r\n"), to = said.find_last_not_of(" \t\r\n");
		said = from == std::string::npos ? std::string() : said.substr(from, to - from + 1);
		if (session_id.empty()) session_id = j["session_id"].as_string();
	}
}

std::string run_session_id(const Json& data) {
	const std::string& id = data["session_id"].as_string();
	return id.empty() ? data["claude_id"].as_string() : id;
}

std::string run_engine(const Json& data) { return data["engine"].as_string(); }

} // namespace ed::daemon
