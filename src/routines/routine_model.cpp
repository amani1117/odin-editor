#include "routines/routine_model.hpp"

#include "core/toml_edit.hpp"

#include <algorithm>
#include <cctype>
#include <ctime>
#include <format>
#include <system_error>

namespace ed::routines {

namespace {

std::string trim(std::string_view s) {
	size_t a = 0, b = s.size();
	while (a < b && std::isspace(static_cast<unsigned char>(s[a]))) ++a;
	while (b > a && std::isspace(static_cast<unsigned char>(s[b - 1]))) --b;
	return std::string(s.substr(a, b - a));
}

std::string lower(std::string s) {
	for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
	return s;
}

// a TOML basic string ("..." with escapes) or a multi-line one ("""...""")
std::string unquote(std::string_view v) {
	std::string t = trim(v);
	if (t.size() >= 6 && t.starts_with("\"\"\"") && t.ends_with("\"\"\"")) {
		std::string body = t.substr(3, t.size() - 6);
		if (body.starts_with("\n")) body.erase(0, 1);
		return body;
	}
	if (t.size() >= 2 && t.front() == '\'' && t.back() == '\'') return t.substr(1, t.size() - 2);
	if (t.size() < 2 || t.front() != '"') return t;
	std::string out;
	for (size_t i = 1; i + 1 < t.size(); ++i) {
		char c = t[i];
		if (c == '\\' && i + 2 < t.size()) {
			const char n = t[++i];
			switch (n) {
			case 'n': out += '\n'; break;
			case 't': out += '\t'; break;
			case 'r': out += '\r'; break;
			case '"': out += '"'; break;
			case '\\': out += '\\'; break;
			default: out += '\\'; out += n;
			}
			continue;
		}
		out += c;
	}
	return out;
}

int day_bit(std::string_view d) {
	static const char* names[] = { "sun", "mon", "tue", "wed", "thu", "fri", "sat" };
	const std::string l = lower(std::string(d.substr(0, 3)));
	for (int i = 0; i < 7; ++i) {
		if (l == names[i]) return i;
	}
	return -1;
}

std::tm local(int64_t t) {
	const std::time_t tt = static_cast<std::time_t>(t);
	std::tm out{};
#ifdef _WIN32
	localtime_s(&out, &tt);
#else
	localtime_r(&tt, &out);
#endif
	return out;
}

int64_t at_time(std::tm day, int hour, int minute) {
	day.tm_hour = hour;
	day.tm_min = minute;
	day.tm_sec = 0;
	day.tm_isdst = -1;
	return static_cast<int64_t>(std::mktime(&day));
}

} // namespace

const std::vector<TriggerInfo>& triggers() {
	static const std::vector<TriggerInfo> list = {
		{ "schedule", "At a time (when: \"mon 09:00\", \"weekdays 18:30\", \"every 30m\")", "now, date, workspace" },
		{ "pipeline_failed", "A watched pipeline failed", "pipeline.id, pipeline.url, pipeline.ref, failed.job, failed.stage, failed.jobs, pipeline.errors, repo.name, repo.dir" },
		{ "pipeline_passed", "A watched pipeline passed", "pipeline.id, pipeline.url, pipeline.ref, repo.name, repo.dir" },
		{ "mr_comment", "A new unresolved thread on one of my merge requests", "mr.iid, mr.title, mr.url, mr.source, mr.target, thread.id, thread.author, thread.body, thread.path, thread.line, repo.dir" },
		{ "review_requested", "A merge request asks for my review", "mr.iid, mr.title, mr.url, mr.author, mr.source, mr.target, repo.dir" },
		{ "container_unhealthy", "A Docker container became unhealthy", "container.name, container.image, container.project, container.service, container.status" },
		{ "container_exited", "A Docker container exited with an error", "container.name, container.image, container.project, container.exit_code" },
		{ "build_failed", "A build / test a session ran failed", "build.command, build.label, build.exit_code, build.output, session.title" },
		{ "file_saved", "A file was saved (filter: a glob of its path)", "file.path, file.rel, file.name" },
	};
	return list;
}

bool known_trigger(std::string_view id) {
	for (const TriggerInfo& t : triggers()) {
		if (id == t.id) return true;
	}
	return false;
}

std::vector<Routine> parse(std::string_view toml, const std::string& source, bool project) {
	std::vector<Routine> out;
	Routine* cur = nullptr;
	size_t start = 0;
	while (start < toml.size()) {
		size_t end = toml.find('\n', start);
		if (end == std::string_view::npos) end = toml.size();
		std::string line = trim(toml.substr(start, end - start));
		start = end + 1;
		if (line.empty() || line.front() == '#') continue;
		if (line.front() == '[') {
			cur = nullptr;
			if (line == "[[routine]]") {
				out.emplace_back();
				cur = &out.back();
				cur->source = source;
				cur->project = project;
			}
			continue;
		}
		if (!cur) continue;
		const size_t eq = line.find('=');
		if (eq == std::string::npos) continue;
		const std::string key = trim(std::string_view(line).substr(0, eq));
		std::string raw = trim(std::string_view(line).substr(eq + 1));
		// a multi-line string goes on to its closing """
		if (raw.starts_with("\"\"\"") && (raw.size() < 6 || !raw.ends_with("\"\"\""))) {
			while (start < toml.size()) {
				size_t e = toml.find('\n', start);
				if (e == std::string_view::npos) e = toml.size();
				const std::string_view next = toml.substr(start, e - start);
				start = e + 1;
				raw += "\n";
				raw += next;
				if (trim(next).ends_with("\"\"\"")) break;
			}
		} else if (!raw.empty() && raw.front() != '"' && raw.front() != '\'') {
			if (const size_t hash = raw.find(" #"); hash != std::string::npos) raw = trim(std::string_view(raw).substr(0, hash));
		} else if (!raw.empty() && raw.front() == '"') {
			// a comment after the closing quote
			for (size_t i = 1; i < raw.size(); ++i) {
				if (raw[i] == '\\') {
					++i;
					continue;
				}
				if (raw[i] == '"') {
					raw.resize(i + 1);
					break;
				}
			}
		}
		const std::string v = unquote(raw);
		auto number = [&](int fallback) {
			try {
				return std::stoi(v);
			} catch (...) {
				return fallback;
			}
		};
		if (key == "name") cur->name = v;
		else if (key == "teammate") cur->teammate = lower(v);
		else if (key == "trigger") cur->trigger = lower(v);
		else if (key == "when") cur->when = v;
		else if (key == "filter") cur->filter = v;
		else if (key == "prompt") cur->prompt = v;
		else if (key == "scope") cur->scope = v;
		else if (key == "mode") cur->mode = lower(v) == "run" ? "run" : "draft";
		else if (key == "max_per_hour") cur->max_per_hour = std::clamp(number(4), 0, 120);
		else if (key == "cooldown_min") cur->cooldown_min = std::clamp(number(10), 0, 24 * 60);
		else if (key == "dedupe") cur->dedupe = v;
		else if (key == "catch_up") cur->catch_up = v == "true";
		else if (key == "enabled") cur->enabled = v == "true";
	}
	std::erase_if(out, [](const Routine& r) { return r.name.empty() || r.prompt.empty(); });
	return out;
}

std::string serialize(const std::vector<Routine>& routines) {
	std::string out = "# Routines of Odin (Routines... in the command palette edits them).\n"
					  "# A bot runs by itself when something happens or at a time; see the editor's README.\n";
	for (const Routine& r : routines) {
		out += "\n[[routine]]\n";
		out += "name = " + toml_edit::quote(r.name) + "\n";
		out += "teammate = " + toml_edit::quote(r.teammate.empty() ? std::string("maestro") : r.teammate) + "\n";
		out += "trigger = " + toml_edit::quote(r.trigger) + "\n";
		if (!r.when.empty()) out += "when = " + toml_edit::quote(r.when) + "\n";
		if (!r.filter.empty()) out += "filter = " + toml_edit::quote(r.filter) + "\n";
		out += "prompt = " + toml_edit::quote(r.prompt) + "\n";
		if (!r.scope.empty()) out += "scope = " + toml_edit::quote(r.scope) + "\n";
		out += "mode = " + toml_edit::quote(r.mode) + "\n";
		out += std::format("max_per_hour = {}\ncooldown_min = {}\n", r.max_per_hour, r.cooldown_min);
		if (!r.dedupe.empty()) out += "dedupe = " + toml_edit::quote(r.dedupe) + "\n";
		if (!r.catch_up) out += "catch_up = false\n";
		out += std::string("enabled = ") + (r.enabled ? "true" : "false") + "\n";
	}
	return out;
}

std::optional<Schedule> parse_schedule(std::string_view text) {
	const std::string t = lower(trim(text));
	if (t.empty()) return std::nullopt;
	Schedule s;
	if (t.starts_with("every ")) {
		std::string n = trim(std::string_view(t).substr(6));
		int mult = 1;
		if (n.ends_with("h")) {
			mult = 60;
			n.pop_back();
		} else if (n.ends_with("min")) n.resize(n.size() - 3);
		else if (n.ends_with("m")) n.pop_back();
		try {
			s.every_minutes = std::stoi(n) * mult;
		} catch (...) {
			return std::nullopt;
		}
		if (s.every_minutes < 5) return std::nullopt; // not a busy loop
		s.kind = Schedule::Kind::Every;
		return s;
	}
	// "<days> HH:MM": daily, weekdays, weekends, mon, mon,wed,fri, mon-fri
	const size_t space = t.rfind(' ');
	std::string days = space == std::string::npos ? std::string("daily") : trim(std::string_view(t).substr(0, space));
	const std::string clock = space == std::string::npos ? t : trim(std::string_view(t).substr(space + 1));
	const size_t colon = clock.find(':');
	if (colon == std::string::npos) return std::nullopt;
	try {
		s.hour = std::stoi(clock.substr(0, colon));
		s.minute = std::stoi(clock.substr(colon + 1));
	} catch (...) {
		return std::nullopt;
	}
	if (s.hour < 0 || s.hour > 23 || s.minute < 0 || s.minute > 59) return std::nullopt;
	if (days == "daily" || days == "every day" || days == "everyday") s.days = 0x7f;
	else if (days == "weekdays") s.days = 0x3e;
	else if (days == "weekends") s.days = 0x41;
	else {
		s.days = 0;
		size_t i = 0;
		while (i < days.size()) {
			size_t e = days.find_first_of(", ", i);
			if (e == std::string::npos) e = days.size();
			const std::string part = days.substr(i, e - i);
			i = e + 1;
			if (part.empty()) continue;
			if (const size_t dash = part.find('-'); dash != std::string::npos) {
				const int a = day_bit(part.substr(0, dash)), b = day_bit(part.substr(dash + 1));
				if (a < 0 || b < 0) return std::nullopt;
				for (int d = a;; d = (d + 1) % 7) {
					s.days |= 1 << d;
					if (d == b) break;
				}
			} else {
				const int d = day_bit(part);
				if (d < 0) return std::nullopt;
				s.days |= 1 << d;
			}
		}
		if (s.days == 0) return std::nullopt;
	}
	s.kind = Schedule::Kind::At;
	return s;
}

int64_t next_due(const Schedule& s, int64_t after) {
	if (s.kind == Schedule::Kind::Every) {
		const int64_t step = static_cast<int64_t>(s.every_minutes) * 60;
		return (after / step + 1) * step; // aligned: every 30m at :00 and :30
	}
	std::tm day = local(after);
	for (int i = 0; i < 8; ++i) {
		std::tm d = day;
		d.tm_mday += i;
		d.tm_isdst = -1;
		const int64_t t = at_time(d, s.hour, s.minute);
		const std::tm check = local(t);
		if ((s.days & (1 << check.tm_wday)) && t > after) return t;
	}
	return after + 7 * 86400;
}

int64_t last_due(const Schedule& s, int64_t now) {
	if (s.kind == Schedule::Kind::Every) return 0;
	std::tm day = local(now);
	for (int i = 0; i < 8; ++i) {
		std::tm d = day;
		d.tm_mday -= i;
		d.tm_isdst = -1;
		const int64_t t = at_time(d, s.hour, s.minute);
		const std::tm check = local(t);
		if ((s.days & (1 << check.tm_wday)) && t <= now) return t;
	}
	return 0;
}

std::string expand(std::string_view text, const std::map<std::string, std::string>& vars) {
	std::string out;
	size_t i = 0;
	while (i < text.size()) {
		const size_t open = text.find("{{", i);
		if (open == std::string_view::npos) {
			out += text.substr(i);
			break;
		}
		const size_t close = text.find("}}", open + 2);
		if (close == std::string_view::npos) {
			out += text.substr(i);
			break;
		}
		out += text.substr(i, open - i);
		std::string name = trim(text.substr(open + 2, close - open - 2));
		std::string fallback;
		if (const size_t bar = name.find('|'); bar != std::string::npos) {
			fallback = trim(std::string_view(name).substr(bar + 1));
			name = trim(std::string_view(name).substr(0, bar));
		}
		const auto it = vars.find(name);
		out += it != vars.end() && !it->second.empty() ? it->second : fallback;
		i = close + 2;
	}
	return out;
}

bool glob_match(std::string_view p, std::string_view t) {
	if (p.empty()) return true;
	size_t pi = 0, ti = 0, star = std::string_view::npos, mark = 0;
	while (ti < t.size()) {
		if (pi < p.size() && (p[pi] == '?' || p[pi] == t[ti])) {
			++pi;
			++ti;
		} else if (pi < p.size() && p[pi] == '*') {
			star = pi++;
			mark = ti;
		} else if (star != std::string_view::npos) {
			pi = star + 1;
			ti = ++mark;
		} else return false;
	}
	while (pi < p.size() && p[pi] == '*') ++pi;
	return pi == p.size();
}

bool wants(const Routine& r, const std::string& kind, const std::map<std::string, std::string>& vars) {
	if (!r.enabled || r.trigger != kind) return false;
	if (r.filter.empty()) return true;
	auto get = [&](const char* k) {
		const auto it = vars.find(k);
		return it == vars.end() ? std::string() : it->second;
	};
	// the subjects a filter is tried on, by trigger
	std::vector<std::string> subjects;
	if (kind.starts_with("pipeline_")) subjects = { get("pipeline.ref"), get("repo.name") };
	else if (kind == "mr_comment" || kind == "review_requested") subjects = { get("mr.source"), get("mr.target"), get("repo.name"), get("thread.path") };
	else if (kind.starts_with("container_")) subjects = { get("container.name"), get("container.project"), get("container.service") };
	else if (kind == "build_failed") subjects = { get("build.label"), get("build.command") };
	else if (kind == "file_saved") subjects = { get("file.rel"), get("file.path"), get("file.name") };
	for (const std::string& s : subjects) {
		if (!s.empty() && glob_match(r.filter, s)) return true;
	}
	return false;
}

std::string RunLog::check(const Routine& r, const std::string& dedupe_key, int64_t now, bool running) const {
	if (running) return "running";
	const std::string key = r.key();
	if (!dedupe_key.empty()) {
		if (const auto it = dedupe_.find(key + '\x1f' + dedupe_key); it != dedupe_.end()) return "already ran for " + dedupe_key;
	}
	const auto it = runs_.find(key);
	if (it == runs_.end() || it->second.empty()) return {};
	const int64_t last = it->second.back();
	if (r.cooldown_min > 0 && now - last < static_cast<int64_t>(r.cooldown_min) * 60) return "cooldown";
	if (r.max_per_hour > 0) {
		int n = 0;
		for (const int64_t t : it->second) n += now - t < 3600;
		if (n >= r.max_per_hour) return std::format("{} runs in the last hour", n);
	}
	return {};
}

void RunLog::started(const Routine& r, const std::string& dedupe_key, int64_t now) {
	auto& list = runs_[r.key()];
	list.push_back(now);
	std::erase_if(list, [&](int64_t t) { return now - t > 86400; });
	if (!dedupe_key.empty()) dedupe_[r.key() + '\x1f' + dedupe_key] = now;
	// a dedupe key is remembered a week
	std::erase_if(dedupe_, [&](const auto& kv) { return now - kv.second > 7 * 86400; });
}

int64_t RunLog::last_run(const std::string& routine_key) const {
	const auto it = runs_.find(routine_key);
	return it == runs_.end() || it->second.empty() ? 0 : it->second.back();
}

std::vector<Routine> templates() {
	std::vector<Routine> t;
	Routine a;
	a.name = "Pipeline failed \xE2\x86\x92 Fixo diagnoses";
	a.teammate = "fixo";
	a.trigger = "pipeline_failed";
	a.prompt = "The pipeline {{pipeline.url}} of `{{pipeline.ref}}` in {{repo.name}} failed in `{{failed.jobs}}`.\n\n"
			   "Its errors (job {{failed.job_id}}):\n```\n{{pipeline.errors|(not read yet: use job_log)}}\n```\n\n"
			   "Find the cause (read the job's log with the editor's job_log tool and the code). Do not change files: write a short "
			   "diagnosis (what failed, why, the fix with file:line) for the user to apply or send to a bot.";
	a.dedupe = "{{pipeline.id}}";
	a.mode = "draft";
	t.push_back(a);
	Routine b;
	b.name = "New MR comment \xE2\x86\x92 Revi drafts a reply";
	b.teammate = "revi";
	b.trigger = "mr_comment";
	b.prompt = "@{{thread.author}} commented on !{{mr.iid}} \"{{mr.title}}\"{{thread.where}}:\n\n> {{thread.body}}\n\n"
			   "Read the code it is about. Do not change files and do not post anything: write only the reply to post on the thread "
			   "(short, in the language of the comment). If a code change is needed, say which in the reply.";
	b.dedupe = "{{thread.id}}:{{thread.notes}}";
	b.mode = "draft";
	t.push_back(b);
	Routine c;
	c.name = "Container unhealthy \xE2\x86\x92 Bugsy investigates";
	c.teammate = "bugsy";
	c.trigger = "container_unhealthy";
	c.prompt = "The container {{container.name}} ({{container.image}}, compose project {{container.project}}) became unhealthy: "
			   "{{container.status}}.\n\nRead its log (run_logs with target \"container:{{container.name}}\") and the code, find why. "
			   "Do not change files and do not restart anything: write what you found and the fix you propose.";
	c.dedupe = "{{container.name}}";
	c.cooldown_min = 30;
	c.mode = "draft";
	t.push_back(c);
	Routine d;
	d.name = "Monday 09:00 \xE2\x86\x92 Maestro's weekly summary";
	d.teammate = "maestro";
	d.trigger = "schedule";
	d.when = "mon 09:00";
	d.prompt = "Good morning. Write my weekly summary for {{workspace}}: my open merge requests and the ones waiting for my review "
			   "(mr_list with scope mine / review), their pipelines (pipeline_status), unresolved threads, and what needs me first. "
			   "Read only; do not change anything.";
	d.mode = "run";
	t.push_back(d);
	return t;
}

std::filesystem::path project_file_new(const std::filesystem::path& root) { return root / ".odin" / "routines.toml"; }

std::filesystem::path project_file_legacy(const std::filesystem::path& root) { return root / ".claude" / "editor-routines.toml"; }

std::filesystem::path project_file(const std::filesystem::path& root) {
	std::error_code ec;
	const std::filesystem::path now = project_file_new(root);
	if (std::filesystem::exists(now, ec)) return now;
	const std::filesystem::path before = project_file_legacy(root);
	if (std::filesystem::exists(before, ec)) return before;
	return now;
}

} // namespace ed::routines
