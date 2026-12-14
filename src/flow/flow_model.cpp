#include "flow/flow_model.hpp"

#include "core/files.hpp"
#include "engine/engine_catalog.hpp"
#include "flow/flow_yaml.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <format>
#include <functional>
#include <initializer_list>

namespace ed::flow {

namespace {

std::string upper(std::string_view s) {
	std::string out(s);
	for (char& c : out) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
	return out;
}

std::string lower(std::string_view s) {
	std::string out(s);
	for (char& c : out) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
	return out;
}

std::string join(const std::vector<std::string>& list, std::string_view sep) {
	std::string out;
	for (const auto& s : list) out += (out.empty() ? "" : std::string(sep)) + s;
	return out;
}

std::string cut(std::string s, size_t max) {
	if (s.size() <= max) return s;
	size_t n = max;
	while (n > 0 && (static_cast<unsigned char>(s[n]) & 0xC0) == 0x80) --n;
	return s.substr(0, n) + "\xE2\x80\xA6";
}

bool valid_id(std::string_view id) {
	if (id.empty()) return false;
	for (char c : id) {
		if (!std::isalnum(static_cast<unsigned char>(c)) && c != '_' && c != '-') return false;
	}
	return true;
}

// the line of `key:` under the step with `id: <id>` (best effort, for error messages)
int line_of(std::string_view yaml, std::string_view step_id, std::string_view key) {
	int line = 1, step_line = 0;
	size_t at = 0;
	while (at < yaml.size()) {
		const size_t nl = yaml.find('\n', at);
		const std::string_view l = yaml.substr(at, nl == std::string_view::npos ? std::string_view::npos : nl - at);
		const size_t first = l.find_first_not_of(" -");
		const std::string_view t = first == std::string_view::npos ? std::string_view() : l.substr(first);
		if (!step_id.empty() && (t == std::format("id: {}", step_id) || t == std::format("id: \"{}\"", step_id) || t == std::format("id: '{}'", step_id))) {
			step_line = line;
			if (key.empty() || key == "id") return line;
		}
		if ((step_id.empty() || step_line > 0) && !key.empty() && t.starts_with(std::string(key) + ":")) return line;
		if (nl == std::string_view::npos) break;
		at = nl + 1;
		++line;
	}
	return step_line;
}

// the closest of `names` to `word` (one edit away, or the same in another case): "" none
std::string near(std::string_view word, const std::vector<std::string>& names) {
	auto distance = [](std::string_view a, std::string_view b) {
		std::vector<size_t> prev(b.size() + 1), cur(b.size() + 1);
		for (size_t j = 0; j <= b.size(); ++j) prev[j] = j;
		for (size_t i = 1; i <= a.size(); ++i) {
			cur[0] = i;
			for (size_t j = 1; j <= b.size(); ++j)
				cur[j] = std::min({ prev[j] + 1, cur[j - 1] + 1, prev[j - 1] + (std::tolower(a[i - 1]) == std::tolower(b[j - 1]) ? 0u : 1u) });
			std::swap(prev, cur);
		}
		return prev[b.size()];
	};
	std::string best;
	size_t best_d = 3;
	for (const auto& n : names) {
		const size_t d = distance(word, n);
		if (d < best_d) {
			best_d = d;
			best = n;
		}
	}
	return best;
}

} // namespace

// ---------------------------------------------------------------------------
//  STATUS
// ---------------------------------------------------------------------------

std::vector<std::string> Vocabulary::all() const {
	std::vector<std::string> out = ok;
	out.insert(out.end(), warn.begin(), warn.end());
	out.insert(out.end(), error.begin(), error.end());
	return out;
}

std::string status_word(std::string_view report) {
	const std::string up = upper(report);
	std::string word;
	for (size_t at = up.find("STATUS"); at != std::string::npos; at = up.find("STATUS", at + 1)) {
		// a word boundary before it
		if (at > 0 && (std::isalnum(static_cast<unsigned char>(up[at - 1])) || up[at - 1] == '_')) continue;
		size_t i = at + 6;
		while (i < up.size() && (up[i] == '*' || up[i] == '`' || up[i] == ' ')) ++i;
		if (i >= up.size() || up[i] != ':') continue;
		++i;
		while (i < up.size() && (up[i] == ' ' || up[i] == '*' || up[i] == '`' || up[i] == '\t')) ++i;
		std::string w;
		// the word as written (its case kept from the upper-cased copy: words are compared upper case)
		while (i < up.size() && (std::isalnum(static_cast<unsigned char>(up[i])) || up[i] == '_' || up[i] == '-')) w += up[i++];
		while (!w.empty() && w.back() == '-') w.pop_back();
		if (!w.empty()) word = std::move(w);
	}
	return word;
}

std::string status_kind(std::string_view word, const Vocabulary& vocab) {
	const std::string w = upper(word);
	auto in = [&](const std::vector<std::string>& list) {
		return std::any_of(list.begin(), list.end(), [&](const std::string& s) { return upper(s) == w; });
	};
	if (w.empty()) return {};
	if (in(vocab.error) || w == "ERROR" || w == "FAILED" || w == "REPROVADO") return "error";
	if (in(vocab.warn) || w == "BLOCKED" || w == "CHANGES_REQUESTED" || w == "DIVERGE") return "warn";
	if (in(vocab.ok) || w == "READY" || w == "APPROVED" || w == "DONE" || w == "APROVADO" || w == "CONCORDA") return "ok";
	return {};
}

// ---------------------------------------------------------------------------
//  Specs
// ---------------------------------------------------------------------------

const Step* FlowSpec::step(std::string_view id) const {
	for (const Step& s : steps) {
		if (s.id == id) return &s;
	}
	return nullptr;
}

namespace {

const std::vector<std::string> kFlowKeys = { "name", "description", "inputs", "budget", "steps", "version" };
const std::vector<std::string> kStepKeys = { "id", "title", "teammate", "engine", "model", "prompt", "task", "after", "parallel", "merge", "judge",
	"worktrees", "loop_until", "max_rounds", "on", "approve", "cwd", "timeout_s" };
const std::vector<std::string> kRunnerKeys = { "teammate", "engine", "model", "label", "id" };

std::vector<std::string> string_list(const Json& v) {
	std::vector<std::string> out;
	if (v.is_string()) {
		if (!v.as_string().empty()) out.push_back(v.as_string());
	} else if (v.is_array()) {
		for (const Json& x : v.items()) {
			if (x.is_string() && !x.as_string().empty()) out.push_back(x.as_string());
			else if (x.is_number()) out.push_back(std::format("{}", x.as_number()));
		}
	}
	return out;
}

std::string text_of(const Json& v) {
	if (v.is_string()) return v.as_string();
	if (v.is_number()) {
		const double d = v.as_number();
		return d == std::floor(d) ? std::format("{}", static_cast<long long>(d)) : std::format("{}", d);
	}
	if (v.is_bool()) return v.as_bool() ? "true" : "false";
	return {};
}

Runner runner_of(const Json& v) {
	Runner r;
	if (v.is_string()) {
		r.teammate = v.as_string();
		return r;
	}
	r.teammate = text_of(v["teammate"]);
	r.engine = text_of(v["engine"]);
	r.model = text_of(v["model"]);
	r.label = text_of(v["label"]);
	if (r.label.empty()) r.label = text_of(v["id"]);
	return r;
}

} // namespace

std::optional<FlowSpec> parse_flow(std::string_view yaml, std::string_view fallback_name, std::vector<Issue>& issues) {
	YamlError err;
	const auto doc = parse_yaml(yaml, err);
	if (!doc) {
		issues.push_back({ err.line, err.message, true });
		return std::nullopt;
	}
	if (!doc->is_object()) {
		issues.push_back({ 1, "a flow is a mapping (name:, steps:)", true });
		return std::nullopt;
	}
	FlowSpec spec;
	spec.name = text_of((*doc)["name"]);
	if (spec.name.empty()) spec.name = std::string(fallback_name);
	spec.description = text_of((*doc)["description"]);
	for (const auto& [k, v] : doc->members()) {
		(void)v;
		if (std::find(kFlowKeys.begin(), kFlowKeys.end(), k) == kFlowKeys.end()) {
			const std::string hint = near(k, kFlowKeys);
			issues.push_back({ line_of(yaml, {}, k), std::format("unknown key \"{}\"{}", k, hint.empty() ? "" : std::format(" (did you mean \"{}\"?)", hint)), true });
		}
	}
	// inputs: a list of names / {name, description, required, default}, or a mapping name -> {…}
	const Json& inputs = (*doc)["inputs"];
	auto add_input = [&](const std::string& name, const Json& v) {
		Input in;
		in.name = name;
		if (v.is_object()) {
			in.description = text_of(v["description"]);
			in.required = v["required"].as_bool(false);
			in.default_value = text_of(v["default"]);
		} else if (v.is_string()) in.description = v.as_string();
		spec.inputs.push_back(std::move(in));
	};
	if (inputs.is_object()) {
		for (const auto& [k, v] : inputs.members()) add_input(k, v);
	} else if (inputs.is_array()) {
		for (const Json& v : inputs.items()) {
			if (v.is_string()) add_input(v.as_string(), Json());
			else if (v.is_object() && v["name"].is_string()) add_input(v["name"].as_string(), v);
		}
	}
	if (const Json& b = (*doc)["budget"]; b.is_object()) {
		spec.budget.max_cost_usd = b["max_cost_usd"].as_number(b["max_cost"].as_number(0.0));
		spec.budget.max_tokens = static_cast<int64_t>(b["max_tokens"].as_number(0.0));
		spec.budget.max_steps = b["max_steps"].as_int(0);
		for (const auto& [k, v] : b.members()) {
			(void)v;
			if (k != "max_cost_usd" && k != "max_cost" && k != "max_tokens" && k != "max_steps")
				issues.push_back({ line_of(yaml, {}, k), std::format("budget: unknown key \"{}\" (max_cost_usd, max_tokens, max_steps)", k), true });
		}
	}
	const Json& steps = (*doc)["steps"];
	if (!steps.is_array() || steps.size() == 0) {
		issues.push_back({ line_of(yaml, {}, "steps"), "a flow needs steps: (a list)", true });
		return spec;
	}
	int index = 0;
	for (const Json& s : steps.items()) {
		++index;
		if (!s.is_object()) {
			issues.push_back({ 0, std::format("step {} is not a mapping (id:, teammate:, prompt:)", index), true });
			continue;
		}
		Step st;
		st.id = text_of(s["id"]);
		if (st.id.empty()) st.id = std::format("step{}", index);
		st.title = text_of(s["title"]);
		st.run = runner_of(s);
		st.prompt = text_of(s["prompt"]);
		if (st.prompt.empty()) st.prompt = text_of(s["task"]);
		st.after = string_list(s["after"]);
		st.merge = text_of(s["merge"]);
		if (s.has("judge")) st.judge = runner_of(s["judge"]);
		st.worktrees = s["worktrees"].as_bool(false);
		st.loop_until = upper(text_of(s["loop_until"]));
		st.max_rounds = s["max_rounds"].as_int(0);
		st.approve = s["approve"].as_bool(false);
		st.cwd = text_of(s["cwd"]);
		st.timeout_s = s["timeout_s"].as_int(0);
		if (const Json& on = s["on"]; on.is_object()) {
			for (const auto& [k, v] : on.members()) st.on[upper(k)] = text_of(v);
		} else if (!on.is_null()) {
			issues.push_back({ line_of(yaml, st.id, "on"), std::format("step \"{}\": on: is a mapping (STATUS: step)", st.id), true });
		}
		if (const Json& p = s["parallel"]; p.is_array()) {
			int b = 0;
			for (const Json& r : p.items()) {
				Runner run = runner_of(r);
				if (run.teammate.empty()) run.teammate = st.run.teammate;
				if (run.label.empty()) run.label = !run.engine.empty() ? run.engine : run.teammate;
				// two branches with the same name: numbered
				for (const Runner& other : st.parallel) {
					if (other.label == run.label) run.label += std::format("-{}", b + 1);
				}
				st.parallel.push_back(std::move(run));
				++b;
				if (r.is_object()) {
					for (const auto& [k, v] : r.members()) {
						(void)v;
						if (std::find(kRunnerKeys.begin(), kRunnerKeys.end(), k) == kRunnerKeys.end())
							issues.push_back({ line_of(yaml, st.id, k), std::format("step \"{}\": a parallel branch has an unknown key \"{}\" (teammate, engine, model, label)", st.id, k), true });
					}
				}
			}
		} else if (!p.is_null()) {
			issues.push_back({ line_of(yaml, st.id, "parallel"), std::format("step \"{}\": parallel: is a list of branches ({{ teammate:, engine:, model: }})", st.id), true });
		}
		for (const auto& [k, v] : s.members()) {
			(void)v;
			if (std::find(kStepKeys.begin(), kStepKeys.end(), k) == kStepKeys.end()) {
				const std::string hint = near(k, kStepKeys);
				issues.push_back({ line_of(yaml, st.id, k),
					std::format("step \"{}\": unknown key \"{}\"{}", st.id, k, hint.empty() ? "" : std::format(" (did you mean \"{}\"?)", hint)), true });
			}
		}
		spec.steps.push_back(std::move(st));
	}
	// lines for the checks that follow (validate): kept by message
	return spec;
}

void validate(const FlowSpec& spec, const Known& known, std::vector<Issue>& issues) {
	std::vector<std::string> ids;
	for (const Step& s : spec.steps) ids.push_back(s.id);
	const std::string id_list = join(ids, ", ");
	auto err = [&](const std::string& msg) { issues.push_back({ 0, msg, true }); };
	auto warn = [&](const std::string& msg) { issues.push_back({ 0, msg, false }); };
	if (spec.name.empty()) err("the flow has no name");
	std::set<std::string> seen;
	auto check_runner = [&](const Step& s, const Runner& r, const std::string& where) {
		if (r.teammate.empty()) {
			err(std::format("step \"{}\"{}: no teammate (teammate: maestro, revi, an agent of yours)", s.id, where));
			return;
		}
		if (known.check_teammates && !known.teammates.count(r.teammate)) {
			std::vector<std::string> all(known.teammates.begin(), known.teammates.end());
			const std::string hint = near(r.teammate, all);
			err(std::format("step \"{}\"{}: no teammate \"{}\"{}", s.id, where, r.teammate, hint.empty() ? "" : std::format(" (did you mean \"{}\"?)", hint)));
		}
		if (!r.engine.empty() && known.check_engines && !known.engines.count(r.engine))
			err(std::format("step \"{}\"{}: {}", s.id, where, unknown_engine_message(r.engine, known.engines)));
	};
	for (const Step& s : spec.steps) {
		if (!valid_id(s.id)) err(std::format("step id \"{}\": letters, digits, '-' and '_' only", s.id));
		if (!seen.insert(s.id).second) err(std::format("two steps are called \"{}\"", s.id));
		if (s.id == "stop" || s.id == "continue" || s.id == "input" || s.id == "previous") err(std::format("\"{}\" is a reserved word, not a step id", s.id));
		if (s.parallel.empty()) check_runner(s, s.run, {});
		else {
			if (s.parallel.size() < 2) warn(std::format("step \"{}\": parallel: with one branch is a plain step", s.id));
			if (s.parallel.size() > 8) err(std::format("step \"{}\": at most 8 parallel branches", s.id));
			for (const Runner& r : s.parallel) check_runner(s, r, std::format(" (branch {})", r.label));
			if (!s.merge.empty() && s.merge != "user" && s.merge != "judge" && s.merge != "all")
				err(std::format("step \"{}\": merge: \"{}\" is not one of user, judge, all", s.id, s.merge));
			if (s.merge == "judge" && s.judge.teammate.empty()) err(std::format("step \"{}\": merge: judge needs judge: <teammate>", s.id));
			if (!s.judge.teammate.empty()) check_runner(s, s.judge, " (judge)");
		}
		if (s.parallel.empty() && (!s.merge.empty() || s.worktrees))
			warn(std::format("step \"{}\": merge: / worktrees: only matter with parallel:", s.id));
		if (s.prompt.empty()) err(std::format("step \"{}\": no prompt (what to do)", s.id));
		for (const std::string& a : s.after) {
			if (!spec.step(a)) {
				const std::string hint = near(a, ids);
				err(std::format("step \"{}\": after: names no step \"{}\"{} (steps: {})", s.id, a, hint.empty() ? "" : std::format(", did you mean \"{}\"?", hint), id_list));
			} else if (a == s.id) err(std::format("step \"{}\" waits for itself", s.id));
		}
		for (const auto& [word, target] : s.on) {
			if (target == "stop" || target == "continue") continue;
			if (!spec.step(target)) {
				const std::string hint = near(target, ids);
				err(std::format("step \"{}\": on.{} names no step \"{}\"{} (steps: {}; or stop, continue)", s.id, word, target,
					hint.empty() ? "" : std::format(", did you mean \"{}\"?", hint), id_list));
			}
		}
		if (s.max_rounds < 0 || s.max_rounds > 20) err(std::format("step \"{}\": max_rounds must be between 1 and 20", s.id));
		if (!s.loop_until.empty()) {
			// where it goes back to: an on: target, else the step it comes after
			bool back = s.on.size() > 0 || !s.after.empty();
			if (!back) err(std::format("step \"{}\": loop_until: {} needs a step to go back to (after: or on:)", s.id, s.loop_until));
		}
		if (s.timeout_s < 0) err(std::format("step \"{}\": timeout_s cannot be negative", s.id));
	}
	// cycles among after: (loops are made with loop_until / on:, not with after:)
	std::map<std::string, int> mark;
	std::function<bool(const std::string&, std::vector<std::string>&)> dfs = [&](const std::string& id, std::vector<std::string>& path) {
		mark[id] = 1;
		path.push_back(id);
		if (const Step* s = spec.step(id)) {
			for (const std::string& a : s->after) {
				if (!spec.step(a)) continue;
				if (mark[a] == 1) {
					path.push_back(a);
					return true;
				}
				if (mark[a] == 0 && dfs(a, path)) return true;
			}
		}
		path.pop_back();
		mark[id] = 2;
		return false;
	};
	for (const Step& s : spec.steps) {
		std::vector<std::string> path;
		if (mark[s.id] == 0 && dfs(s.id, path)) {
			err(std::format("after: makes a cycle ({}); loop with loop_until: / on: instead", join(path, " \xE2\x86\x92 ")));
			break;
		}
	}
	if (spec.budget.max_cost_usd < 0 || spec.budget.max_tokens < 0) err("budget: limits cannot be negative");
}

bool has_errors(const std::vector<Issue>& issues) {
	return std::any_of(issues.begin(), issues.end(), [](const Issue& i) { return i.error; });
}

std::string format_issues(const std::vector<Issue>& issues, std::string_view file) {
	std::string out;
	for (const Issue& i : issues) {
		if (!out.empty()) out += '\n';
		out += file.empty() ? std::string() : std::string(file);
		if (i.line > 0) out += std::format(":{}", i.line);
		out += file.empty() && i.line <= 0 ? "" : ": ";
		out += i.error ? "" : "warning: ";
		out += i.message;
	}
	return out;
}

std::string unknown_engine_message(std::string_view id, const std::set<std::string>& known) {
	std::vector<std::string> all(known.begin(), known.end());
	const std::string hint = near(id, all);
	return std::format(
		"no engine \"{}\" is configured{}. Engines: {}. A model of an engine goes in model: (e.g. engine: codex, model: astra). "
		"To add an agent that speaks ACP as an engine, put in editor.toml:\n"
		"[ai.engines.{}]\nname = \"{}\"\ncommand = \"<its ACP command>\"\nargs = [\"--acp\"]\n(docs/engines.md, \"Adding a custom ACP engine\")",
		id, hint.empty() ? "" : std::format(" (did you mean \"{}\"?)", hint), all.empty() ? std::string("none") : join(all, ", "), id, id);
}

// ---------------------------------------------------------------------------
//  Templates
// ---------------------------------------------------------------------------

const std::vector<std::pair<std::string, std::string>>& templates() {
	static const std::vector<std::pair<std::string, std::string>> list = {
		{ "feature", R"yaml(# Plan, implement, review until approved.
name: feature
description: Plan the change, implement it, review it in a loop until approved
inputs:
  input: { description: What to build, required: true }
budget: { max_cost_usd: 10 }
steps:
  - id: plan
    teammate: maestro
    prompt: |
      Plan this change (no code yet): {{input}}
      Give the files to touch and the steps, then a test plan.
    approve: true
  - id: implement
    teammate: fixo
    after: [plan]
    prompt: |
      Implement this plan:
      {{steps.plan.report}}
      {{feedback}}
  - id: review
    teammate: revi
    # the review on another engine / model, e.g. Codex with model astra:
    # engine: codex
    # model: astra
    after: [implement]
    prompt: |
      Review the change made for: {{input}}
      Files changed: {{steps.implement.files}}
      End with STATUS: APPROVED, or STATUS: CHANGES_REQUESTED with what to fix.
    loop_until: APPROVED
    max_rounds: 3
    on: { CHANGES_REQUESTED: implement, BLOCKED: stop }
)yaml" },
		{ "compare-plans", R"yaml(# The same task planned by two engines, side by side; pick one or let a judge merge them.
name: compare-plans
description: Two plans of the same task (Codex and Claude), compared, then the chosen one implemented
inputs:
  input: { description: The task to plan, required: true }
steps:
  - id: plans
    title: Plans
    prompt: |
      Plan this task (no code): {{input}}
      Give the approach, the files to touch, risks and a test plan.
    parallel:
      - { label: codex, teammate: maestro, engine: codex }
      - { label: claude, teammate: maestro, engine: claude }
    merge: user
    judge: revi
  - id: implement
    teammate: fixo
    after: [plans]
    prompt: |
      Implement this plan:
      {{steps.plans.report}}
)yaml" },
		{ "dual-review", R"yaml(# The same change reviewed by two engines at once (Claude with Fable, Codex with Astra); it goes on
# only when both approve, else back to the implementation with both reviews.
name: dual-review
description: Implement, then a dual review in parallel (Claude/Fable and Codex/Astra) until both approve
inputs:
  input: { description: What to build or change, required: true }
budget: { max_cost_usd: 15 }
steps:
  - id: implement
    teammate: fixo
    prompt: |
      Implement: {{input}}
      {{feedback}}
  - id: review
    title: Dual review
    after: [implement]
    prompt: |
      Review the change made for: {{input}}
      Files changed: {{steps.implement.files}}
      Read the diff (git diff) yourself. End with STATUS: APPROVED, or STATUS: CHANGES_REQUESTED with what to fix.
    parallel:
      - { label: fable, teammate: revi, engine: claude, model: claude-fable-5-2 }
      - { label: astra, teammate: revi, engine: codex, model: astra }
    merge: all
    loop_until: APPROVED
    max_rounds: 3
    on: { CHANGES_REQUESTED: implement, BLOCKED: stop }
)yaml" },
		{ "bugfix", R"yaml(# Triage, fix, verify; a blocked fix goes back to triage.
name: bugfix
description: Triage a bug, fix it, verify the fix (a blocked fix goes back to triage)
inputs:
  input: { description: "The bug (symptom, logs, issue link)", required: true }
budget: { max_cost_usd: 5 }
steps:
  - id: triage
    teammate: bugsy
    prompt: |
      Triage this bug, find the root cause, do not fix it yet: {{input}}
      {{feedback}}
  - id: fix
    teammate: fixo
    after: [triage]
    prompt: |
      Fix the bug with the smallest change, add a regression test.
      Triage: {{steps.triage.report}}
    on: { BLOCKED: triage }
    max_rounds: 2
  - id: verify
    teammate: testa
    after: [fix]
    prompt: |
      Verify the fix of: {{input}}
      Files changed: {{steps.fix.files}}
      Run the relevant tests. End with STATUS: READY or STATUS: BLOCKED (what still fails).
    loop_until: READY
    max_rounds: 2
    on: { BLOCKED: fix }
)yaml" },
	};
	return list;
}

std::vector<Loaded> load_flows(const std::vector<std::pair<fs::path, std::string>>& dirs) {
	std::vector<Loaded> out;
	auto put = [&](Loaded l) {
		for (Loaded& o : out) {
			if (o.spec.name == l.spec.name) {
				o = std::move(l);
				return;
			}
		}
		out.push_back(std::move(l));
	};
	for (const auto& [name, yaml] : templates()) {
		Loaded l;
		if (auto s = parse_flow(yaml, name, l.issues)) l.spec = std::move(*s);
		l.spec.scope = "builtin";
		put(std::move(l));
	}
	for (const auto& [dir, scope] : dirs) {
		std::error_code ec;
		if (!fs::is_directory(dir, ec)) continue;
		std::vector<fs::path> found;
		for (const auto& e : fs::directory_iterator(dir, ec)) {
			const std::string ext = e.path().extension().string();
			if (ext == ".yml" || ext == ".yaml") found.push_back(e.path());
		}
		std::sort(found.begin(), found.end());
		for (const fs::path& f : found) {
			std::string text;
			if (!files::read(f, text)) continue;
			Loaded l;
			if (auto s = parse_flow(text, f.stem().string(), l.issues)) l.spec = std::move(*s);
			else l.spec.name = f.stem().string();
			l.spec.file = f;
			l.spec.scope = scope;
			put(std::move(l));
		}
	}
	return out;
}

std::string render(std::string_view tmpl, const std::map<std::string, std::string>& vars) {
	std::string out;
	size_t at = 0;
	while (at < tmpl.size()) {
		const size_t open = tmpl.find("{{", at);
		if (open == std::string_view::npos) {
			out += tmpl.substr(at);
			break;
		}
		const size_t close = tmpl.find("}}", open + 2);
		if (close == std::string_view::npos) {
			out += tmpl.substr(at);
			break;
		}
		out += tmpl.substr(at, open - at);
		std::string name(tmpl.substr(open + 2, close - open - 2));
		while (!name.empty() && name.front() == ' ') name.erase(0, 1);
		while (!name.empty() && name.back() == ' ') name.pop_back();
		if (auto it = vars.find(name); it != vars.end()) out += it->second;
		at = close + 2;
	}
	// lines left empty by an empty variable at their end: kept (prompts are read by models)
	while (!out.empty() && (out.back() == '\n' || out.back() == ' ')) out.pop_back();
	return out;
}

// ---------------------------------------------------------------------------
//  Graph
// ---------------------------------------------------------------------------

const char* state_key(NodeState s) {
	switch (s) {
	case NodeState::Queued: return "queued";
	case NodeState::Running: return "running";
	case NodeState::Waiting: return "waiting";
	case NodeState::Done: return "done";
	case NodeState::Failed: return "failed";
	case NodeState::Stopped: return "stopped";
	case NodeState::Skipped: return "skipped";
	case NodeState::Stalled: return "stalled";
	}
	return "queued";
}

NodeState state_from(std::string_view k) {
	if (k == "running") return NodeState::Running;
	if (k == "waiting") return NodeState::Waiting;
	if (k == "done") return NodeState::Done;
	if (k == "failed") return NodeState::Failed;
	if (k == "stopped") return NodeState::Stopped;
	if (k == "skipped") return NodeState::Skipped;
	if (k == "stalled") return NodeState::Stalled;
	return NodeState::Queued;
}

bool finished(NodeState s) { return s == NodeState::Done || s == NodeState::Failed || s == NodeState::Stopped || s == NodeState::Skipped; }

Node* Graph::node(std::string_view id) {
	for (Node& n : nodes) {
		if (n.id == id) return &n;
	}
	return nullptr;
}

const Node* Graph::node(std::string_view id) const {
	for (const Node& n : nodes) {
		if (n.id == id) return &n;
	}
	return nullptr;
}

Node& Graph::upsert(const std::string& id) {
	if (Node* n = node(id)) return *n;
	nodes.push_back(Node{});
	nodes.back().id = id;
	++revision;
	return nodes.back();
}

void Graph::link(const std::string& from, const std::string& to, const std::string& kind, const std::string& label) {
	if (from.empty() || to.empty() || from == to) return;
	++revision;
	for (Edge& e : edges) {
		if (e.from == from && e.to == to && e.kind == kind) {
			++e.count;
			if (!label.empty()) e.label = label;
			return;
		}
	}
	edges.push_back({ from, to, kind, label, 1 });
}

std::string Graph::summary() const {
	int running = 0, failed = 0;
	double cost = 0;
	for (const Node& n : nodes) {
		if (n.state == NodeState::Running || n.state == NodeState::Waiting) ++running;
		if (n.state == NodeState::Failed) ++failed;
		cost += n.cost_usd;
	}
	std::string out = std::format("{} bot{}", nodes.size(), nodes.size() == 1 ? "" : "s");
	if (running) out += std::format(" \xC2\xB7 {} running", running);
	if (failed) out += std::format(" \xC2\xB7 {} failed", failed);
	if (cost > 0) out += " \xC2\xB7 " + cost_text(cost);
	return out;
}

Json to_json(const Graph& g) {
	Json nodes = Json::array();
	for (const Node& n : g.nodes) {
		Json files = Json::array();
		for (const auto& f : n.files) files.push(f);
		nodes.push(Json::object({ { "id", n.id }, { "parent", n.parent }, { "kind", n.kind }, { "teammate", n.teammate }, { "engine", n.engine },
			{ "model", n.model }, { "title", n.title }, { "task", n.task }, { "start", n.start }, { "end", n.end }, { "status", state_key(n.state) },
			{ "status_word", n.status_word }, { "files", std::move(files) }, { "tokens", n.tokens }, { "cost_usd", n.cost_usd }, { "rounds", n.rounds },
			{ "session", n.session }, { "report", n.report }, { "note", n.note }, { "flow_run", n.flow_run }, { "step", n.step }, { "worktree", n.worktree }, { "context", n.context }, { "wait", n.wait } }));
	}
	Json edges = Json::array();
	for (const Edge& e : g.edges)
		edges.push(Json::object({ { "from", e.from }, { "to", e.to }, { "kind", e.kind }, { "label", e.label }, { "count", e.count } }));
	return Json::object({ { "version", 1 }, { "session", g.session }, { "title", g.title }, { "nodes", std::move(nodes) }, { "edges", std::move(edges) } });
}

Graph graph_from_json(const Json& j) {
	Graph g;
	g.session = j["session"].as_string();
	g.title = j["title"].as_string();
	for (const Json& n : j["nodes"].items()) {
		Node x;
		x.id = n["id"].as_string();
		if (x.id.empty()) continue;
		x.parent = n["parent"].as_string();
		x.kind = n["kind"].as_string();
		x.teammate = n["teammate"].as_string();
		x.engine = n["engine"].as_string();
		x.model = n["model"].as_string();
		x.title = n["title"].as_string();
		x.task = n["task"].as_string();
		x.start = static_cast<int64_t>(n["start"].as_number());
		x.end = static_cast<int64_t>(n["end"].as_number());
		x.state = state_from(n["status"].as_string());
		x.status_word = n["status_word"].as_string();
		for (const Json& f : n["files"].items()) x.files.push_back(f.as_string());
		x.tokens = static_cast<int64_t>(n["tokens"].as_number());
		x.cost_usd = n["cost_usd"].as_number();
		x.rounds = n["rounds"].as_int();
		x.session = n["session"].as_string();
		x.report = n["report"].as_string();
		x.note = n["note"].as_string();
		x.flow_run = n["flow_run"].as_string();
		x.step = n["step"].as_string();
		x.worktree = n["worktree"].as_string();
		x.context = n["context"].as_string();
		// a node that ran when the editor closed did not finish here: stopped
		if (!finished(x.state)) {
			x.state = NodeState::Stopped;
			if (x.note.empty()) x.note = "the editor closed while it ran";
		}
		g.nodes.push_back(std::move(x));
	}
	for (const Json& e : j["edges"].items())
		g.edges.push_back({ e["from"].as_string(), e["to"].as_string(), e["kind"].as_string(), e["label"].as_string(), std::max(1, e["count"].as_int(1)) });
	return g;
}

fs::path graph_file(const fs::path& dir, std::string_view session) {
	std::string name;
	for (char c : session) name += std::isalnum(static_cast<unsigned char>(c)) || c == '-' || c == '_' || c == '.' ? c : '_';
	if (name.empty()) name = "session";
	return dir / (name + ".json");
}

bool apply_event(Graph& g, const AgentEvent& e, const std::string& root) {
	if (e.id.empty()) return false;
	const std::string id = "sa:" + e.id;
	Node* n = g.node(id);
	if (!n) {
		if (e.kind != AgentEvent::Kind::Started && e.agent_type.empty() && e.description.empty()) return false;
		n = &g.upsert(id);
		n->kind = e.background ? "background" : "subagent";
		n->teammate = e.agent_type.empty() ? std::string("general-purpose") : e.agent_type;
		n->engine = e.engine;
		n->title = cut(e.description, 80);
		n->task = e.description;
		n->start = e.at;
		n->state = NodeState::Running;
		n->rounds = 1;
		n->parent = e.parent.empty() ? root : "sa:" + e.parent;
		if (!n->parent.empty()) g.link(n->parent, id, "spawned-by");
		++g.revision;
	}
	const uint64_t before = g.revision;
	if (e.tokens >= 0 && e.tokens != n->tokens) {
		n->tokens = e.tokens;
		++g.revision;
	}
	for (const auto& f : e.files) {
		if (std::find(n->files.begin(), n->files.end(), f) == n->files.end()) {
			n->files.push_back(f);
			++g.revision;
		}
	}
	if (e.kind == AgentEvent::Kind::Ended && !finished(n->state)) {
		n->state = e.stopped ? NodeState::Stopped : e.failed ? NodeState::Failed : NodeState::Done;
		n->end = e.at;
		n->report = cut(e.report, 4000);
		n->status_word = status_word(e.report);
		++g.revision;
	}
	return g.revision != before || e.kind == AgentEvent::Kind::Started;
}

// ---------------------------------------------------------------------------
//  Layout
// ---------------------------------------------------------------------------

Layout layout(const Graph& g, float card_w, float card_h, float gap_x, float gap_y) {
	Layout out;
	const size_t n = g.nodes.size();
	std::map<std::string, size_t> index;
	for (size_t i = 0; i < n; ++i) index[g.nodes[i].id] = i;
	// forward edges (spawned-by, handoff-after), cycles broken by a DFS (an edge to a node on the stack is a back edge)
	std::vector<std::vector<size_t>> out_edges(n), in_edges(n);
	std::vector<std::pair<size_t, size_t>> forward;
	{
		std::vector<std::vector<size_t>> adj(n);
		for (const Edge& e : g.edges) {
			if (e.kind == "review-of") continue;
			auto a = index.find(e.from), b = index.find(e.to);
			if (a == index.end() || b == index.end()) continue;
			adj[a->second].push_back(b->second);
		}
		std::vector<int> mark(n, 0);
		std::function<void(size_t)> dfs = [&](size_t u) {
			mark[u] = 1;
			for (size_t v : adj[u]) {
				if (mark[v] == 1) continue; // back edge
				forward.emplace_back(u, v);
				if (mark[v] == 0) dfs(v);
			}
			mark[u] = 2;
		};
		for (size_t i = 0; i < n; ++i) {
			if (mark[i] == 0) dfs(i);
		}
		for (auto [a, b] : forward) {
			out_edges[a].push_back(b);
			in_edges[b].push_back(a);
		}
	}
	// longest path layering (topological order by Kahn)
	std::vector<int> layer(n, 0), indeg(n, 0);
	for (size_t i = 0; i < n; ++i) indeg[i] = static_cast<int>(in_edges[i].size());
	std::vector<size_t> queue;
	for (size_t i = 0; i < n; ++i) {
		if (indeg[i] == 0) queue.push_back(i);
	}
	for (size_t q = 0; q < queue.size(); ++q) {
		const size_t u = queue[q];
		for (size_t v : out_edges[u]) {
			layer[v] = std::max(layer[v], layer[u] + 1);
			if (--indeg[v] == 0) queue.push_back(v);
		}
	}
	int layers = 0;
	for (size_t i = 0; i < n; ++i) layers = std::max(layers, layer[i] + 1);
	std::vector<std::vector<size_t>> rows(static_cast<size_t>(layers));
	for (size_t i = 0; i < n; ++i) rows[static_cast<size_t>(layer[i])].push_back(i); // in the order they came
	std::vector<double> pos(n, 0.0);
	auto renumber = [&] {
		for (auto& r : rows)
			for (size_t k = 0; k < r.size(); ++k) pos[r[k]] = static_cast<double>(k);
	};
	renumber();
	// barycenters: down then up, twice
	for (int sweep = 0; sweep < 4; ++sweep) {
		const bool down = sweep % 2 == 0;
		for (size_t li = 0; li < rows.size(); ++li) {
			const size_t L = down ? li : rows.size() - 1 - li;
			auto& r = rows[L];
			std::vector<std::pair<double, size_t>> keyed;
			for (size_t k = 0; k < r.size(); ++k) {
				const auto& nb = down ? in_edges[r[k]] : out_edges[r[k]];
				double sum = 0;
				for (size_t m : nb) sum += pos[m];
				keyed.emplace_back(nb.empty() ? static_cast<double>(k) : sum / static_cast<double>(nb.size()) + static_cast<double>(k) * 1e-3, r[k]);
			}
			std::stable_sort(keyed.begin(), keyed.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
			for (size_t k = 0; k < r.size(); ++k) r[k] = keyed[k].second;
			for (size_t k = 0; k < r.size(); ++k) pos[r[k]] = static_cast<double>(k);
		}
	}
	size_t tallest = 1;
	for (const auto& r : rows) tallest = std::max(tallest, r.size());
	const float full_h = static_cast<float>(tallest) * card_h + static_cast<float>(tallest - 1) * gap_y;
	out.nodes.resize(n);
	for (size_t L = 0; L < rows.size(); ++L) {
		const auto& r = rows[L];
		const float h = static_cast<float>(r.size()) * card_h + static_cast<float>(r.size() > 0 ? r.size() - 1 : 0) * gap_y;
		const float top = (full_h - h) * 0.5f;
		for (size_t k = 0; k < r.size(); ++k) {
			Placed& p = out.nodes[r[k]];
			p.id = g.nodes[r[k]].id;
			p.layer = static_cast<int>(L);
			p.row = static_cast<int>(k);
			p.x = static_cast<float>(L) * (card_w + gap_x);
			p.y = top + static_cast<float>(k) * (card_h + gap_y);
		}
	}
	out.width = layers > 0 ? static_cast<float>(layers) * card_w + static_cast<float>(layers - 1) * gap_x : 0.0f;
	out.height = n > 0 ? full_h : 0.0f;
	for (const Edge& e : g.edges) {
		auto a = index.find(e.from), b = index.find(e.to);
		if (a == index.end() || b == index.end()) continue;
		PlacedEdge pe;
		pe.from = a->second;
		pe.to = b->second;
		pe.kind = e.kind;
		pe.label = e.label;
		pe.count = e.count;
		pe.back = out.nodes[pe.to].layer <= out.nodes[pe.from].layer;
		out.edges.push_back(std::move(pe));
	}
	if (std::any_of(out.edges.begin(), out.edges.end(), [](const PlacedEdge& e) { return e.back; })) out.height += card_h * 0.6f; // room for the loop arcs
	return out;
}

// ---------------------------------------------------------------------------
//  Delegation text
// ---------------------------------------------------------------------------

namespace {
// "READY, BLOCKED, ERROR (READY done, ...)": the words a report may end with
std::string status_words_text(const Vocabulary& vocab, bool user_vocab) {
	return join(vocab.all(), ", ") +
		(user_vocab ? std::string(" (the user's own status words)")
					: std::format(" ({} done, {} cannot go on without help, {} failed)", vocab.ok.empty() ? "READY" : vocab.ok[0],
						  vocab.warn.empty() ? "BLOCKED" : vocab.warn[0], vocab.error.empty() ? "ERROR" : vocab.error[0]));
}
} // namespace

std::string report_contract(const Vocabulary& vocab, bool user_vocab) {
	return std::format(
		"## Report (required format)\n"
		"When done, reply with exactly these sections:\n"
		"## Summary\nwhat you did, in a few lines\n"
		"## Files changed\none path per line (\"none\" when none)\n"
		"## Risks\nwhat could break, what you did not check\n"
		"## Open questions\nfor the user or the next step (\"none\" when none)\n"
		"Then the last line, exactly: `STATUS: <word>` with one of: {}.\n"
		"Do not ask questions in plain text unless you are blocked (then STATUS: {}).\n",
		status_words_text(vocab, user_vocab), vocab.warn.empty() ? "BLOCKED" : vocab.warn[0]);
}

std::string report_contract_light(const Vocabulary& vocab, bool user_vocab) {
	return std::format(
		"## Reply\n"
		"Answer naturally, as you would in a chat (your own voice): no report headings for a simple answer.\n"
		"Only when they apply, add after your answer the sections that have something to say: `## Files changed` (one path per line), "
		"`## Risks`, `## Open questions`. Leave out the ones with nothing in them.\n"
		"Then the last line, exactly: `STATUS: <word>` with one of: {}.\n",
		status_words_text(vocab, user_vocab));
}

bool question_like(std::string_view task) {
	std::string t = lower(task);
	while (!t.empty() && std::isspace(static_cast<unsigned char>(t.back()))) t.pop_back();
	while (!t.empty() && std::isspace(static_cast<unsigned char>(t.front()))) t.erase(0, 1);
	if (t.empty()) return false;
	// a word of it (letters only around it), so "fix" is not found in "prefix"
	auto has_word = [&](std::string_view w) {
		for (size_t at = t.find(w); at != std::string::npos; at = t.find(w, at + 1)) {
			const bool left = at == 0 || !std::isalpha(static_cast<unsigned char>(t[at - 1]));
			const size_t end = at + w.size();
			const bool right = end >= t.size() || !std::isalpha(static_cast<unsigned char>(t[end]));
			if (left && right) return true;
		}
		return false;
	};
	// code work: the full report
	static constexpr std::string_view kDo[] = { "fix", "implement", "add", "refactor", "change", "edit", "write", "create", "remove", "delete",
		"update", "rename", "build", "migrate", "commit", "patch", "corrija", "corrigir", "conserte", "implemente", "implementar", "adicione",
		"adicionar", "altere", "alterar", "mude", "crie", "criar", "remova", "remover", "apague", "refatore", "refatorar", "escreva", "atualize",
		"atualizar", "renomeie", "faça", "faca" };
	for (std::string_view w : kDo) {
		if (has_word(w)) return false;
	}
	if (t.find('?') != std::string::npos) return true;
	static constexpr std::string_view kAsk[] = { "what", "why", "how", "when", "where", "who", "which", "is", "are", "can", "could", "does", "do",
		"did", "explain", "tell", "describe", "summarize", "list", "show", "o que", "que", "qual", "quais", "como", "por que", "porque", "quando",
		"onde", "quem", "quanto", "quantos", "explique", "me diga", "diga", "descreva", "resuma", "liste", "mostre" };
	for (std::string_view w : kAsk) {
		if (t.starts_with(w) && (t.size() == w.size() || !std::isalpha(static_cast<unsigned char>(t[w.size()])))) return true;
	}
	return false;
}

bool light_report(const Handoff& h) {
	const std::string mode = lower(h.report);
	if (mode == "full") return false;
	if (mode == "light") return true;
	return h.files.empty() && !h.worktree && question_like(h.task);
}

bool empty_section(std::string_view text) {
	std::string t = lower(text);
	auto strip = [&] {
		while (!t.empty() && (std::isspace(static_cast<unsigned char>(t.front())) || t.front() == '-' || t.front() == '*' || t.front() == '_' ||
								 t.front() == '(' || t.front() == '`'))
			t.erase(0, 1);
		while (!t.empty() && (std::isspace(static_cast<unsigned char>(t.back())) || t.back() == '.' || t.back() == ')' || t.back() == '*' ||
								 t.back() == '_' || t.back() == '`' || t.back() == '!'))
			t.pop_back();
	};
	strip();
	if (t.empty()) return true;
	static constexpr std::string_view kNone[] = { "none", "nothing", "n/a", "na", "nil", "nenhum", "nenhuma", "nada", "no risks", "no risk",
		"no open questions", "no questions", "no files", "no files changed", "nothing changed", "none so far", "sem riscos", "sem perguntas",
		"nenhum risco", "nenhuma pergunta", "nenhum arquivo", "nenhuma alteração" };
	for (std::string_view w : kNone) {
		if (t == w) return true;
		// "None — a question, nothing changed", "none (read only)": a short line, the word, then a mark
		if (t.size() >= 80 || t.find('\n') != std::string::npos || !t.starts_with(w) || w.size() <= 3) continue;
		size_t k = w.size();
		while (k < t.size() && t[k] == ' ') ++k;
		if (k < t.size() && (std::string_view(".,;:(-").find(t[k]) != std::string_view::npos || static_cast<unsigned char>(t[k]) == 0xE2)) return true;
	}
	return false;
}

ReportParts parse_report(std::string_view report) {
	ReportParts p;
	std::string lead; // before the first section (a light report's answer)
	bool sections = false;
	std::string* into = nullptr;
	size_t at = 0;
	while (at <= report.size()) {
		const size_t nl = report.find('\n', at);
		std::string line(report.substr(at, nl == std::string_view::npos ? std::string_view::npos : nl - at));
		at = nl == std::string_view::npos ? report.size() + 1 : nl + 1;
		std::string head = line;
		while (!head.empty() && (head.front() == '#' || head.front() == ' ' || head.front() == '*')) head.erase(0, 1);
		while (!head.empty() && (head.back() == ':' || head.back() == ' ' || head.back() == '*')) head.pop_back();
		const std::string low = lower(head);
		const bool heading = line.starts_with("#") || (line.starts_with("**") && line.find("**", 2) != std::string::npos);
		std::string* section = nullptr;
		if (heading && low == "summary") section = &p.summary;
		else if (heading && (low == "files changed" || low == "files")) section = &p.files;
		else if (heading && low == "risks") section = &p.risks;
		else if (heading && (low == "open questions" || low == "questions")) section = &p.questions;
		if (section) {
			into = section;
			sections = true;
		} else if (upper(line).find("STATUS") != std::string::npos && !status_word(line).empty()) into = nullptr;
		else if (into) *into += (into->empty() ? "" : "\n") + line;
		else if (!sections) lead += (lead.empty() ? "" : "\n") + line;
	}
	auto trim_text = [](std::string& t) {
		while (!t.empty() && (t.back() == '\n' || t.back() == ' ')) t.pop_back();
		while (!t.empty() && (t.front() == '\n' || t.front() == ' ')) t.erase(0, 1);
	};
	trim_text(p.summary);
	trim_text(p.files);
	trim_text(p.risks);
	trim_text(p.questions);
	trim_text(lead);
	p.status = status_word(report);
	// a light report: its answer before the sections is the summary
	p.structured = sections;
	if (p.summary.empty() && sections && !lead.empty()) p.summary = lead;
	// a report without the sections: its start is the summary
	if (p.summary.empty() && p.files.empty()) {
		std::string t(report);
		if (const size_t st = upper(t).rfind("STATUS"); st != std::string::npos && !p.status.empty()) t = t.substr(0, st);
		trim_text(t);
		p.summary = cut(t, 1200);
	}
	return p;
}

FriendlyReport friendly_report(std::string_view report) {
	FriendlyReport f;
	const ReportParts p = parse_report(report);
	f.status = p.status;
	f.structured = p.structured;
	if (!p.structured) {
		// a plain answer: all of it but its STATUS line
		std::string t(report);
		if (!p.status.empty()) {
			for (size_t at = t.size(); at > 0;) {
				const size_t nl = t.rfind('\n', at - 1);
				const size_t from = nl == std::string::npos ? 0 : nl + 1;
				const std::string line = t.substr(from, at - from);
				if (upper(line).find("STATUS") != std::string::npos && !status_word(line).empty()) {
					t.erase(from, at - from + (at < t.size() ? 1 : 0));
					break;
				}
				if (nl == std::string::npos) break;
				at = nl;
			}
		}
		while (!t.empty() && std::isspace(static_cast<unsigned char>(t.back()))) t.pop_back();
		while (!t.empty() && std::isspace(static_cast<unsigned char>(t.front()))) t.erase(0, 1);
		f.body = std::move(t);
		return f;
	}
	f.body = p.summary;
	if (!empty_section(p.files)) {
		size_t at = 0;
		while (at <= p.files.size()) {
			const size_t nl = p.files.find('\n', at);
			std::string line = p.files.substr(at, nl == std::string::npos ? std::string::npos : nl - at);
			at = nl == std::string::npos ? p.files.size() + 1 : nl + 1;
			if (empty_section(line)) continue;
			// "- `src/a.cpp` (new)": the path
			size_t a = line.find_first_not_of(" \t-*+`");
			if (a == std::string::npos) continue;
			size_t z = a;
			while (z < line.size() && !std::isspace(static_cast<unsigned char>(line[z])) && line[z] != '`') ++z;
			std::string path = line.substr(a, z - a);
			while (!path.empty() && (path.back() == ':' || path.back() == ',' || path.back() == ';')) path.pop_back();
			if (!path.empty() && std::find(f.files.begin(), f.files.end(), path) == f.files.end()) f.files.push_back(std::move(path));
		}
	}
	if (!empty_section(p.risks)) f.risks = p.risks;
	if (!empty_section(p.questions)) f.questions = p.questions;
	return f;
}

namespace {
std::string encode_link(std::string_view path) {
	std::string out;
	for (char c : path) {
		if (c == ' ') out += "%20";
		else if (c == '(') out += "%28";
		else if (c == ')') out += "%29";
		else if (c == '%') out += "%25";
		else out += c;
	}
	return out;
}
// a note's text quoted ("> " on every line)
std::string quoted(std::string_view head, std::string_view text) {
	std::string out = "> " + std::string(head);
	size_t at = 0;
	bool first = true;
	while (at <= text.size()) {
		const size_t nl = text.find('\n', at);
		const std::string_view line = text.substr(at, nl == std::string_view::npos ? std::string_view::npos : nl - at);
		at = nl == std::string_view::npos ? text.size() + 1 : nl + 1;
		out += (first ? " " : "\n> ") + std::string(line);
		first = false;
	}
	return out + "\n";
}
} // namespace

std::string diff_link_path(std::string_view url) {
	if (!url.starts_with("odin-diff:")) return {};
	url.remove_prefix(10);
	std::string out;
	for (size_t i = 0; i < url.size(); ++i) {
		if (url[i] == '%' && i + 2 < url.size() && std::isxdigit(static_cast<unsigned char>(url[i + 1])) && std::isxdigit(static_cast<unsigned char>(url[i + 2]))) {
			out += static_cast<char>(std::stoi(std::string(url.substr(i + 1, 2)), nullptr, 16));
			i += 2;
		} else out += url[i];
	}
	return out;
}

std::string friendly_markdown(const FriendlyReport& r, const std::vector<std::string>& real_files, std::string_view cwd, bool diff_links) {
	std::string out = r.body;
	const std::vector<std::string>& files = real_files.empty() ? r.files : real_files;
	if (!files.empty()) {
		std::string base(cwd);
		while (!base.empty() && (base.back() == '/' || base.back() == '\\')) base.pop_back();
		out += std::string(out.empty() ? "" : "\n\n") + std::format("**Files changed ({})**\n", files.size());
		const size_t shown = std::min<size_t>(files.size(), 12);
		for (size_t i = 0; i < shown; ++i) {
			std::string rel = files[i];
			if (!base.empty() && rel.size() > base.size() + 1 && rel.starts_with(base) && (rel[base.size()] == '/' || rel[base.size()] == '\\'))
				rel = rel.substr(base.size() + 1);
			out += "- `" + rel + "`" + (diff_links ? " \xC2\xB7 [diff](odin-diff:" + encode_link(files[i]) + ")" : std::string()) + "\n";
		}
		if (files.size() > shown) out += std::format("- \xE2\x80\xA6 and {} more\n", files.size() - shown);
	}
	if (!r.risks.empty()) out += "\n" + quoted("\xE2\x9A\xA0\xEF\xB8\x8F **Risks:**", r.risks);
	if (!r.questions.empty()) out += "\n" + quoted("\xE2\x9D\x93 **Open questions:**", r.questions);
	while (!out.empty() && std::isspace(static_cast<unsigned char>(out.back()))) out.pop_back();
	while (!out.empty() && std::isspace(static_cast<unsigned char>(out.front()))) out.erase(0, 1);
	return out;
}

namespace {
size_t lines_in(std::string_view text) {
	size_t n = 0;
	size_t at = 0;
	while (at <= text.size()) {
		const size_t nl = text.find('\n', at);
		std::string_view line = text.substr(at, nl == std::string_view::npos ? std::string_view::npos : nl - at);
		at = nl == std::string_view::npos ? text.size() + 1 : nl + 1;
		while (!line.empty() && (line.front() == ' ' || line.front() == '-' || line.front() == '*')) line.remove_prefix(1);
		if (!line.empty()) ++n;
	}
	return n;
}
} // namespace

std::string report_chips(const FriendlyReport& r, size_t files) {
	std::vector<std::string> chips;
	if (files > 0) chips.push_back(std::format("{} file{}", files, files == 1 ? "" : "s"));
	if (!r.risks.empty()) {
		const size_t n = std::max<size_t>(1, lines_in(r.risks));
		chips.push_back(std::format("{} risk{}", n, n == 1 ? "" : "s"));
	}
	if (!r.questions.empty()) {
		const size_t n = std::max<size_t>(1, lines_in(r.questions));
		chips.push_back(std::format("{} question{}", n, n == 1 ? "" : "s"));
	}
	return join(chips, " \xC2\xB7 ");
}

ReportView report_view(const FriendlyReport& r, std::string_view raw, const std::vector<std::string>& real_files, std::string_view cwd, bool diff_links) {
	ReportView v;
	const size_t files = real_files.empty() ? r.files.size() : real_files.size();
	v.folded = r.body;
	// a plain answer (no sections, nothing changed): nothing more to show
	if (!r.structured && files == 0) return v;
	FriendlyReport rest = r;
	rest.body.clear();
	std::string details = friendly_markdown(rest, real_files, cwd, diff_links);
	std::string raw_text(raw);
	while (!raw_text.empty() && std::isspace(static_cast<unsigned char>(raw_text.back()))) raw_text.pop_back();
	if (!raw_text.empty()) details += std::string(details.empty() ? "" : "\n\n") + "**Raw report**\n```text\n" + raw_text + "\n```";
	const std::string chips = report_chips(r, files);
	const std::string tail = chips.empty() ? std::string() : " \xC2\xB7 " + chips;
	const std::string sep = r.body.empty() ? "" : "\n\n";
	v.folded = r.body + sep + "[\xE2\x96\xB8 details](odin-details:)" + tail;
	v.open = r.body + sep + "[\xE2\x96\xBE details](odin-details:)" + tail + "\n\n" + details;
	return v;
}

std::string report_card_text(const FriendlyReport& r, const std::vector<std::string>& real_files) {
	auto flat = [](std::string_view t) {
		std::string out;
		bool space = false;
		for (char c : t) {
			if (c == '\n' || c == '\r' || c == '\t') c = ' ';
			if (c == ' ' && space) continue;
			space = c == ' ';
			out += c;
		}
		while (!out.empty() && out.back() == ' ') out.pop_back();
		return out;
	};
	const std::vector<std::string>& files = real_files.empty() ? r.files : real_files;
	std::string out = cut(flat(r.body), 240);
	const std::string chips = report_chips(r, files.size());
	if (!chips.empty()) out += "\n" + chips;
	if (!files.empty()) {
		std::string list;
		for (size_t i = 0; i < files.size() && i < 4; ++i) list += (i ? ", " : "") + fs::path(files[i]).filename().string();
		if (files.size() > 4) list += std::format(" +{}", files.size() - 4);
		out += "\nFiles: " + list;
	}
	if (!r.risks.empty()) out += "\nRisk: " + cut(flat(r.risks), 200);
	if (!r.questions.empty()) out += "\nQuestion: " + cut(flat(r.questions), 200);
	return out;
}

std::string notebook_entry(std::string_view step, std::string_view who, int round, std::string_view report) {
	const ReportParts p = parse_report(report);
	std::string out = std::format("\n## {} \xC2\xB7 {}{}\n", step, who, round > 1 ? std::format(" \xC2\xB7 round {}", round) : "");
	out += "### Summary\n" + (p.summary.empty() ? std::string("(none)") : p.summary) + "\n";
	if (!p.files.empty()) out += "### Files changed\n" + p.files + "\n";
	if (!p.risks.empty()) out += "### Risks\n" + p.risks + "\n";
	if (!p.questions.empty()) out += "### Open questions\n" + p.questions + "\n";
	out += "STATUS: " + (p.status.empty() ? std::string("(none)") : p.status) + "\n";
	return out;
}

std::string trim_notebook(std::string_view notebook, size_t max_chars) {
	if (notebook.size() <= max_chars) return std::string(notebook);
	// split into a preamble and "## " entries
	std::vector<std::string> parts;
	size_t at = 0;
	std::string current;
	while (at <= notebook.size()) {
		const size_t nl = notebook.find('\n', at);
		std::string line(notebook.substr(at, nl == std::string_view::npos ? std::string_view::npos : nl - at));
		at = nl == std::string_view::npos ? notebook.size() + 1 : nl + 1;
		if (line.starts_with("## ") && !current.empty()) {
			parts.push_back(std::move(current));
			current.clear();
		}
		current += line + "\n";
	}
	if (!current.empty()) parts.push_back(std::move(current));
	const std::string preamble = !parts.empty() && !parts[0].starts_with("## ") ? parts[0] : std::string();
	const size_t first = preamble.empty() ? 0 : 1;
	// older entries in short: heading, the first lines of the summary, STATUS
	auto shorten = [](const std::string& entry) {
		std::string out;
		size_t a = 0;
		int summary_lines = 0;
		bool in_summary = false;
		while (a < entry.size()) {
			const size_t nl = entry.find('\n', a);
			const std::string line = entry.substr(a, nl == std::string::npos ? std::string::npos : nl - a);
			a = nl == std::string::npos ? entry.size() : nl + 1;
			if (line.starts_with("## ")) out += line + " (summarized)\n";
			else if (line.starts_with("### ")) in_summary = line == "### Summary";
			else if (line.starts_with("STATUS:")) out += line + "\n";
			else if (in_summary && summary_lines < 2 && !line.empty()) {
				out += cut(line, 240) + "\n";
				++summary_lines;
			}
		}
		return out;
	};
	std::vector<std::string> kept(parts.begin() + static_cast<long>(first), parts.end());
	const std::string head = cut(preamble, std::min<size_t>(preamble.size(), max_chars / 4));
	const size_t room = max_chars > head.size() + 80 ? max_chars - head.size() - 80 : 0; // 80: the note on left-out entries
	auto total = [&] {
		size_t n = 0;
		for (const auto& k : kept) n += k.size();
		return n;
	};
	// shorten from the oldest until it fits (the newest entry is always whole)
	for (size_t i = 0; i + 1 < kept.size() && total() > room; ++i) kept[i] = shorten(kept[i]);
	size_t dropped = 0;
	while (kept.size() > 1 && total() > room) {
		kept.erase(kept.begin());
		++dropped;
	}
	std::string body;
	for (const auto& k : kept) body += k;
	// the newest alone is still too long: its end is kept
	if (body.size() > room) {
		size_t from = body.size() - room;
		while (from < body.size() && (static_cast<unsigned char>(body[from]) & 0xC0) == 0x80) ++from;
		body = "[\xE2\x80\xA6]" + body.substr(from);
	}
	std::string out = head;
	if (dropped) out += std::format("\n({} older entr{} left out: the notebook file has them)\n", dropped, dropped == 1 ? "y" : "ies");
	return out + body;
}

std::string build_package(const PackageInput& in) {
	std::string out;
	if (in.resumed) {
		out = std::format("Round {} of \"{}\" in the flow {}. You did this step before in this conversation: keep your earlier comments in mind.\n",
			in.round, in.step_id, in.flow_name);
		if (!in.since_last_round.empty()) out += "\n## Changes since your last round (git diff --stat)\n```\n" + in.since_last_round + "\n```\nRead the files yourself.\n";
		out += "\n## Your task\n" + in.task + "\n";
		if (!in.notebook.empty()) out += "\n## Flow notebook (latest entries)\n" + trim_notebook(in.notebook, std::min<size_t>(in.notebook_chars, 8000)) + "\n";
		out += "\n" + report_contract(in.vocab, in.user_vocab);
		return out;
	}
	out = std::format("You are one step (\"{}\") of the flow \"{}\", run by the user's editor. Earlier steps were done by other agents, maybe "
					  "on other engines: this package is what you get from them (not their transcripts).\n",
		in.step_id, in.flow_name);
	if (!in.goal.empty()) out += "\n## Goal of the flow\n" + cut(in.goal, 4000) + "\n";
	out += "\n## Your task\n" + in.task + "\n";
	out += "\n## Workspace (the source of truth)\n";
	out += "You work in " + (in.cwd.empty() ? std::string("the session's folder") : in.cwd) + (in.branch.empty() ? "" : " (branch " + in.branch + ")") +
		   ", the same checkout as the steps before: the code there is what they did. Read the files yourself; `git diff` shows everything changed "
		   "since the flow started.\n";
	if (!in.diff_stat.empty()) out += "\nChanged since the flow started (git diff --stat):\n```\n" + cut(in.diff_stat, 3000) + "\n```\n";
	else if (in.changed_files.empty()) out += "\nNothing changed since the flow started.\n";
	if (!in.changed_files.empty() && in.diff_stat.empty()) {
		out += "\nChanged files:\n";
		for (size_t i = 0; i < in.changed_files.size() && i < 60; ++i) out += "- " + in.changed_files[i] + "\n";
	}
	if (!in.since_last_round.empty()) out += "\nChanged since your last round:\n```\n" + cut(in.since_last_round, 2000) + "\n```\n";
	if (!in.notebook.empty()) out += "\n## Flow notebook (goal, decisions, every step's report)\n" + trim_notebook(in.notebook, in.notebook_chars) + "\n";
	if (!in.rules.empty())
		out += "\n## The project's rules (" + (in.rules_source.empty() ? std::string("CLAUDE.md") : in.rules_source) + ", follow them)\n" + in.rules + "\n";
	if (!in.skills.empty()) out += "\n" + in.skills;
	out += "\n" + report_contract(in.vocab, in.user_vocab);
	return out;
}

StepVerdict judge_turn(const TurnSignal& s) {
	if (s.stopped_by_user) return { StepPhase::Stopped, "stopped by the user" };
	if (s.paused) return { StepPhase::Waiting, "paused by a usage limit (it goes on by itself)" };
	if (s.pending_approvals > 0) return { StepPhase::Waiting, s.pending_approvals == 1 ? "waiting for your permission" : std::format("waiting for {} permissions", s.pending_approvals) };
	if (!s.turn_ended) {
		if (s.exited) return { StepPhase::Failed, "the engine exited before the turn ended" };
		if (s.stalled) return { StepPhase::Stalled, "no word from it for a while: resume or stop it" };
		return { StepPhase::Running, {} };
	}
	const std::string& r = s.stop_reason;
	if (r == "cancelled") return { StepPhase::Failed, "the turn was cancelled" };
	if (r == "refusal") return { StepPhase::Failed, "the agent refused to go on" };
	if (r == "max_tokens") return { StepPhase::Failed, "the answer was cut (max tokens)" };
	if (r == "max_turn_requests") return { StepPhase::Failed, "too many steps in one turn" };
	if (s.error) return { StepPhase::Failed, r.empty() ? std::string("the turn ended with an error") : "the turn ended with an error (" + r + ")" };
	// Claude: the turn is over but background tasks it started still run: not done yet
	if (s.running_tasks > 0) return { StepPhase::Running, std::format("waiting for {} background task{}", s.running_tasks, s.running_tasks == 1 ? "" : "s") };
	return { StepPhase::Done, {} };
}

std::string status_reminder(const Vocabulary& vocab) {
	return std::format("Your report did not end with a STATUS line. Reply with your report again in the required format, ending with exactly "
					   "`STATUS: <word>` (one of: {}).",
		join(vocab.all(), ", "));
}

std::string project_rules(const fs::path& cwd, std::string_view engine, std::string& source, size_t max_chars) {
	source.clear();
	// the instructions files each engine reads itself (its profile's instructions_files): the target's are left to
	// it, another engine's are carried (CLAUDE.md to Codex, AGENTS.md to Claude Code). "" is a record's Claude Code
	const std::string id = engine.empty() ? std::string("claude") : std::string(engine);
	const std::vector<engine::EngineProfile> profiles = engine::builtin_profiles();
	const engine::EngineProfile* target = engine::find_profile(profiles, id);
	auto reads = [&](const std::string& name) {
		return target && std::find(target->instructions_files.begin(), target->instructions_files.end(), name) != target->instructions_files.end();
	};
	// every engine's files at a project's top, in the catalog's order (CLAUDE.md first); a folder's (Kiro's steering) aside
	std::vector<std::string> names;
	for (const engine::EngineProfile& p : profiles) {
		for (const std::string& f : p.instructions_files) {
			if (f.find('*') == std::string::npos && std::find(names.begin(), names.end(), f) == names.end()) names.push_back(f);
		}
	}
	// from the folder up to the repository's top: the nearest folder with any of them
	std::error_code ec;
	for (fs::path dir = cwd; !dir.empty(); dir = dir.parent_path()) {
		std::vector<std::pair<std::string, std::string>> own, other; // name, text
		std::vector<fs::path> own_files;
		for (const std::string& name : names) {
			const fs::path f = dir / name;
			std::string text;
			if (!fs::is_regular_file(f, ec) || !files::read(f, text) || text.empty()) continue;
			if (reads(name)) {
				own.emplace_back(name, text);
				own_files.push_back(f);
			} else {
				other.emplace_back(name, text);
			}
		}
		if (!own.empty() || !other.empty()) {
			std::string out;
			for (const auto& [name, text] : other) {
				const fs::path f = dir / name;
				// already in what it reads: the same file (a link), the same text, or @-imported by its own file
				const bool same = std::any_of(own_files.begin(), own_files.end(), [&](const fs::path& o) { return fs::equivalent(o, f, ec); }) ||
					std::any_of(own.begin(), own.end(), [&](const auto& o) { return o.second == text || o.second.find("@" + name) != std::string::npos; });
				if (same) continue;
				source = files::generic(f);
				out = cut(text, max_chars);
				break;
			}
			if (out.empty()) return {};
			for (const auto& [name, text] : own)
				out += "\n(" + name + " in " + files::generic(dir) + " applies too: " + (target ? engine::short_name(*target) : id) + " reads it itself.)";
			return out;
		}
		if (fs::exists(dir / ".git", ec) || dir == dir.parent_path()) break;
	}
	return {};
}

std::string handoff_prompt(const Handoff& h) {
	const bool light = light_report(h);
	std::string out = std::format("{} hands you a task{}. Work on it on your own and {}.\n\n## Task\n{}\n",
		h.caller_name.empty() ? std::string("The orchestrator") : h.caller_name, h.engine_name.empty() ? "" : " (you run on " + h.engine_name + ")",
		light ? "answer" : "report back", h.task);
	if (!h.context.empty()) out += "\n## Context\n" + cut(h.context, 6000) + "\n";
	if (!h.files.empty()) {
		out += "\n## Files to start from\n";
		for (size_t i = 0; i < h.files.size() && i < 40; ++i) out += "- " + h.files[i] + "\n";
	}
	if (!h.cwd.empty()) out += "\nYou work in " + h.cwd + ", the caller's checkout: read the files yourself, `git diff` shows the work in progress.\n";
	if (!h.rules.empty()) out += "\n## The project's rules (" + (h.rules_source.empty() ? std::string("CLAUDE.md") : h.rules_source) + ", follow them)\n" + h.rules + "\n";
	if (!h.skills.empty()) out += "\n" + h.skills;
	out += "\n" + (light ? report_contract_light(h.vocab, h.user_vocab) : report_contract(h.vocab, h.user_vocab));
	return out;
}

std::string outcome_text(const Outcome& o) {
	std::string who = o.teammate;
	if (!o.engine.empty()) who += " on " + o.engine + (o.model.empty() ? "" : " (" + o.model + ")");
	std::string out = std::format("{} {}", who,
		o.state == NodeState::Done ? "finished" : o.state == NodeState::Stopped ? "was stopped" : o.state == NodeState::Failed ? "failed" : state_key(o.state));
	std::vector<std::string> meta;
	if (o.seconds > 0) meta.push_back(elapsed_text(o.seconds));
	if (o.cost_usd > 0) meta.push_back(cost_text(o.cost_usd));
	if (o.tokens > 0) meta.push_back(std::format("{} tokens", o.tokens));
	if (!meta.empty()) out += " (" + join(meta, ", ") + ")";
	out += ".\n";
	if (!o.note.empty()) out += o.note + "\n";
	if (!o.files.empty()) {
		out += "Files changed:\n";
		for (const auto& f : o.files) out += "- " + f + "\n";
	}
	out += "STATUS: " + (o.status_word.empty() ? std::string("(none given)") : o.status_word) + "\n";
	if (!o.report.empty()) out += "\n--- report ---\n" + o.report + "\n";
	return out;
}

std::string over_budget(const Budget& b, double cost, int64_t tokens, int steps) {
	if (b.max_cost_usd > 0 && cost > b.max_cost_usd) return std::format("budget exceeded: {} spent, the limit is {}", cost_text(cost), cost_text(b.max_cost_usd));
	if (b.max_tokens > 0 && tokens > b.max_tokens) return std::format("budget exceeded: {} tokens used, the limit is {}", tokens, b.max_tokens);
	const int max_steps = b.max_steps > 0 ? b.max_steps : 50;
	if (steps > max_steps) return std::format("budget exceeded: {} steps started, the limit is {}", steps, max_steps);
	return {};
}

std::string resolve_model(std::string_view wanted, const std::vector<ModelOption>& models, std::string& error) {
	error.clear();
	if (wanted.empty() || models.empty()) return std::string(wanted);
	const std::string w = lower(wanted);
	for (const auto& m : models) {
		if (lower(m.value) == w || lower(m.label) == w || (!m.resolved.empty() && lower(m.resolved) == w)) return m.value;
	}
	// a word of it: "fable" in "claude-fable-5-2", "astra" in "Astra (preview)"
	auto word_in = [&](const std::string& text) {
		const std::string t = lower(text);
		for (size_t at = t.find(w); at != std::string::npos; at = t.find(w, at + 1)) {
			const bool start = at == 0 || !std::isalnum(static_cast<unsigned char>(t[at - 1]));
			const bool end = at + w.size() >= t.size() || !std::isalpha(static_cast<unsigned char>(t[at + w.size()]));
			if (start && end) return true;
		}
		return false;
	};
	std::vector<const ModelOption*> hits;
	for (const auto& m : models) {
		if (word_in(m.value) || word_in(m.label) || word_in(m.resolved)) hits.push_back(&m);
	}
	if (hits.size() == 1) return hits[0]->value;
	std::vector<std::string> names;
	for (const auto& m : models) names.push_back(m.label.empty() || lower(m.label) == lower(m.value) ? m.value : m.value + " (" + m.label + ")");
	if (hits.size() > 1) {
		std::vector<std::string> h;
		for (const auto* m : hits) h.push_back(m->value);
		error = std::format("model \"{}\" matches several: {}; write the exact one", wanted, join(h, ", "));
	} else {
		error = std::format("model \"{}\" is not available on this engine (with your account): it offers {}", wanted, join(names, ", "));
	}
	return {};
}

std::string models_engine(std::string_view asked, std::string_view default_id) {
	return std::string(asked.empty() ? default_id : asked);
}

// ---------------------------------------------------------------------------
//  The team strip and the cards
// ---------------------------------------------------------------------------

std::string node_bot(const Node& n, const std::vector<TeamBot>& bots) {
	if (n.kind == "flow") {
		for (const auto& b : bots)
			if (b.orchestrator) return b.id;
		return {};
	}
	if (n.teammate.empty()) return {};
	for (const auto& b : bots)
		if (b.id == n.teammate) return b.id;
	// "odin:revi": the editor's plugin publishes its bots under its name
	const size_t colon = n.teammate.rfind(':');
	if (colon == std::string::npos) return {};
	const std::string_view name = std::string_view(n.teammate).substr(colon + 1);
	for (const auto& b : bots)
		if (b.id == name) return b.id;
	return {};
}

std::vector<StripEntry> team_strip(const Graph& g, const std::vector<TeamBot>& bots) {
	std::vector<StripEntry> all(bots.size());
	for (size_t i = 0; i < bots.size(); ++i) all[i].bot = i;
	std::map<std::string, size_t> index;
	for (size_t i = 0; i < bots.size(); ++i) index.emplace(bots[i].id, i);
	for (const Node& n : g.nodes) {
		const auto it = index.find(node_bot(n, bots));
		if (it == index.end()) continue;
		StripEntry& e = all[it->second];
		e.nodes.push_back(n.id);
		const bool works = n.kind != "session" && (n.state == NodeState::Running || n.state == NodeState::Waiting || n.state == NodeState::Stalled);
		e.presence = works ? Presence::Working : e.presence == Presence::Working ? Presence::Working : Presence::Present;
	}
	std::vector<StripEntry> out;
	for (size_t i = 0; i < bots.size(); ++i)
		if (bots[i].orchestrator) out.push_back(all[i]);
	for (size_t i = 0; i < bots.size(); ++i)
		if (!bots[i].orchestrator && bots[i].enabled) out.push_back(all[i]);
	for (size_t i = 0; i < bots.size(); ++i)
		if (!bots[i].orchestrator && !bots[i].enabled && !all[i].nodes.empty()) out.push_back(all[i]);
	return out;
}

namespace {

// on one line, its runs of spaces as one
std::string flat(std::string_view s) {
	std::string out;
	bool space = false;
	for (char c : s) {
		if (c == '\n' || c == '\r' || c == '\t' || c == ' ') {
			space = !out.empty();
			continue;
		}
		if (space) out += ' ';
		space = false;
		out += c;
	}
	return out;
}

std::string dot_join(std::initializer_list<std::string_view> parts) {
	std::string out;
	for (std::string_view p : parts) {
		if (p.empty()) continue;
		if (!out.empty()) out += " \xC2\xB7 ";
		out += p;
	}
	return out;
}

} // namespace

CardText card_text(const Node& n, const CardWho& who) {
	CardText c;
	const std::string name = !who.name.empty() ? who.name : n.teammate;
	if (n.kind == "session") {
		c.title = flat(!who.session_title.empty() ? who.session_title : n.title);
		if (c.title.empty()) c.title = "Session";
		c.secondary = dot_join({ who.engine, n.model });
		if (c.secondary.empty()) c.secondary = "session";
		return c;
	}
	if (n.kind == "flow") {
		c.title = flat(n.title.empty() ? n.task : n.title);
		c.secondary = "flow";
		return c;
	}
	const bool side = n.kind == "subagent" || n.kind == "background";
	// a subagent's description is what it does; a step's / delegation's title is its card's line
	c.title = flat(side ? (n.task.empty() ? n.title : n.task) : (n.title.empty() ? n.task : n.title));
	if (who.bot) c.secondary = dot_join({ name, who.engine, n.model });
	else c.secondary = dot_join({ name, side ? (n.kind == "background" ? "background bot" : "subagent") : std::string_view() });
	if (c.title.empty()) {
		// nothing said what it does: who it is, as the title
		c.title = name.empty() ? std::string("Untitled") : name;
		c.secondary = side ? std::string(n.kind == "background" ? "background bot" : "subagent") : who.bot ? dot_join({ who.engine, n.model }) : std::string();
	}
	return c;
}

std::string elapsed_text(int64_t s) {
	if (s < 0) s = 0;
	if (s < 60) return std::format("{}s", s);
	if (s < 3600) return std::format("{}m {:02}s", s / 60, s % 60);
	return std::format("{}h {:02}m", s / 3600, (s % 3600) / 60);
}

std::string cost_text(double usd) {
	if (usd <= 0) return {};
	if (usd < 0.01) return "<$0.01";
	return std::format("${:.2f}", usd);
}

} // namespace ed::flow
