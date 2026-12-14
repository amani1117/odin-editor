// A one-shot "quick prompt" per engine, as data (engine_quick.hpp). Running one:
// engine_quick_run.cpp (the PATH, the registry, a worker thread).
#include "engine/engine_quick.hpp"

#include <algorithm>
#include <cctype>
#include <format>

namespace ed::engine {

namespace {

// what fits on a command line everywhere (Linux: 128 KiB per argument; Windows: 32 K characters
// for the whole line): a longer prompt given as an argument is cut
#ifdef _WIN32
constexpr size_t kMaxArgPrompt = 24 * 1024;
#else
constexpr size_t kMaxArgPrompt = 100 * 1024;
#endif

std::string arg_prompt(const std::string& prompt) {
	if (prompt.size() <= kMaxArgPrompt) return prompt;
	size_t cut = kMaxArgPrompt;
	while (cut > 0 && (static_cast<unsigned char>(prompt[cut]) & 0xC0) == 0x80) --cut; // not inside a UTF-8 character
	return prompt.substr(0, cut) + "\n\n[...the rest was cut: too long]";
}

// the prompt as one text: the system prompt first (the engines without a system prompt option)
std::string full_prompt(const QuickRequest& r) {
	if (r.system_prompt.empty()) return r.prompt;
	return r.system_prompt + "\n\n---\n\n" + r.prompt;
}

// the engines whose prompt goes on stdin (the rest take it as an argument)
bool prompt_on_stdin(const std::string& id) { return id == "claude" || id == "codex" || id == "gemini"; }

// the built-in engines with a one-shot mode, in the built-in order, and their programs
constexpr std::pair<const char*, const char*> kBuiltin[] = {
	{ "claude", "claude" }, { "codex", "codex" }, { "agy", "agy" }, { "kiro", "kiro-cli" }, { "opencode", "opencode" }, { "gemini", "gemini" },
};

bool has_quick_mode(const std::string& id) {
	for (const auto& [e, program] : kBuiltin)
		if (id == e) return true;
	return false;
}

// `program`: the words that start the engine's CLI ({"claude"}, {"/opt/bin/kiro-cli"})
std::vector<std::string> argv_for(const std::string& id, std::vector<std::string> a, const QuickRequest& r) {
	if (a.empty()) return {};
	if (id == "claude") {
		a.push_back("-p");
		const std::string model = !r.claude_model.empty() ? r.claude_model : r.tier == Tier::Cheap ? std::string("haiku") : std::string();
		if (!model.empty()) a.insert(a.end(), { "--model", model });
		if (r.json) a.insert(a.end(), { "--output-format", "json" });
		// no tools, no MCP, nothing kept: an answer only
		a.insert(a.end(), { "--tools", "", "--strict-mcp-config", "--no-session-persistence" });
		if (!r.system_prompt.empty()) a.insert(a.end(), { "--system-prompt", r.system_prompt });
		return a;
	}
	if (id == "codex") {
		a.insert(a.end(), { "exec", "--ephemeral", "--skip-git-repo-check", "--sandbox", "read-only", "--color", "never" });
		if (r.tier == Tier::Cheap) a.insert(a.end(), { "-c", "model_reasoning_effort=\"low\"" });
		a.insert(a.end(), { "--output-last-message", kQuickOutFile, "-" });
		return a;
	}
	if (id == "agy") { // flags before --print: the prompt is the last word whether --print takes it or not
		a.insert(a.end(), { "--disable-slash-commands", "--output-format", "text", "--print", arg_prompt(full_prompt(r)) });
		return a;
	}
	if (id == "kiro") {
		a.insert(a.end(), { "chat", "--no-interactive", "--trust-tools=", "--wrap", "never", arg_prompt(full_prompt(r)) });
		return a;
	}
	if (id == "opencode") {
		a.insert(a.end(), { "run", arg_prompt(full_prompt(r)) });
		return a;
	}
	if (id == "gemini") { // the prompt on stdin; -p's text is added after it
		a.insert(a.end(), { "--output-format", "text", "-p", "(Answer the request above.)" });
		return a;
	}
	return {};
}

std::string stem_of(const std::string& program) {
	std::string name = fs::path(program).filename().string();
	if (name.size() > 4) {
		std::string ext = name.substr(name.size() - 4);
		for (char& c : ext) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
		if (ext == ".exe" || ext == ".cmd" || ext == ".bat") name.resize(name.size() - 4);
	}
	return name;
}

} // namespace

std::string quick_program(const std::string& engine_id) {
	for (const auto& [e, program] : kBuiltin)
		if (engine_id == e) return program;
	return {};
}

std::string quick_program(const EngineProfile& p) {
	if (!has_quick_mode(p.id)) return {};
	if (p.id == "codex") {
		// its command is the ACP adapter (codex-acp); `codex exec` is the CLI's
		if (!p.command.empty() && stem_of(p.command) == "codex") return p.command;
		return p.version_program.empty() ? quick_program(p.id) : p.version_program;
	}
	return p.command.empty() ? quick_program(p.id) : p.command;
}

std::vector<std::string> quick_prompt_argv(const std::string& engine_id, const std::string& prompt, Tier tier) {
	QuickRequest r;
	r.prompt = prompt;
	r.tier = tier;
	const std::string program = quick_program(engine_id);
	return program.empty() ? std::vector<std::string>{} : argv_for(engine_id, { program }, r);
}

QuickCommand quick_command(const std::string& engine_id, const QuickRequest& request, const QuickEnv& env) {
	QuickCommand c;
	c.asked_id = engine_id.empty() ? (env.default_id.empty() ? std::string("claude") : env.default_id) : engine_id;
	const auto name_of = [&](const std::string& id) {
		const std::string n = env.name_of ? env.name_of(id) : std::string();
		return n.empty() ? id : n;
	};
	const auto profile_of = [&](const std::string& id) -> const EngineProfile* {
		for (const EngineProfile& p : env.profiles)
			if (p.id == id) return &p;
		return nullptr;
	};
	// the program that runs `id`'s one-shot mode ("" it has none)
	const auto program_of = [&](const std::string& id) {
		if (const EngineProfile* p = profile_of(id)) return quick_program(*p);
		return quick_program(id);
	};
	const auto installed = [&](const std::string& id) {
		const std::string program = program_of(id);
		return !program.empty() && env.which && !env.which(program).empty();
	};
	std::string id = c.asked_id;
	if (!installed(id)) {
		// the order to try: the default engine, then every other one (the registry's, else the built-in)
		std::vector<std::string> order;
		const auto add = [&](const std::string& e) {
			if (!e.empty() && e != c.asked_id && std::find(order.begin(), order.end(), e) == order.end()) order.push_back(e);
		};
		add(env.default_id);
		if (env.profiles.empty())
			for (const auto& [e, program] : kBuiltin) add(e);
		else
			for (const EngineProfile& p : env.profiles) add(p.id);
		std::string other;
		for (const std::string& e : order)
			if (installed(e)) {
				other = e;
				break;
			}
		const std::string asked = name_of(c.asked_id);
		const std::string program = program_of(c.asked_id);
		const std::string why = program.empty() ? std::format("{} has no one-shot mode", asked) : std::format("{} ({}) is not on the PATH", asked, program);
		if (other.empty()) {
			c.name = asked;
			c.error = program.empty() ? std::format("Not available on {}: it has no one-shot mode, and no other installed engine has one to answer instead.", asked)
									  : std::format("Not available on {}: {} is not on the PATH, and no other installed engine has a one-shot mode.", asked, program);
			return c;
		}
		id = other;
		c.note = std::format("{}: {} answers instead.", why, name_of(id));
	}
	c.engine_id = id;
	c.name = name_of(id);
	c.argv = argv_for(id, { program_of(id) }, request);
	if (prompt_on_stdin(id)) c.input = id == "claude" ? request.prompt : full_prompt(request);
	for (const std::string& a : c.argv) c.output_file = c.output_file || a == kQuickOutFile;
	return c;
}

QuickCommand quick_command(const std::string& engine_id, const QuickRequest& request, const std::function<std::string(const std::string&)>& which,
	const std::function<std::string(const std::string&)>& name_of) {
	QuickEnv env;
	env.which = which;
	env.name_of = name_of;
	return quick_command(engine_id, request, env);
}

std::string quick_clean_output(const std::string& engine_id, const std::string& out) {
	std::string s;
	s.reserve(out.size());
	for (size_t i = 0; i < out.size(); ++i) {
		if (out[i] == '\x1b') { // ESC [ ... final byte, ESC ] ... BEL / ESC \, ESC x
			if (i + 1 < out.size() && out[i + 1] == '[') {
				i += 2;
				while (i < out.size() && !(out[i] >= 0x40 && out[i] <= 0x7E)) ++i;
			} else if (i + 1 < out.size() && out[i + 1] == ']') {
				i += 2;
				while (i < out.size() && out[i] != '\x07' && !(out[i] == '\x1b' && i + 1 < out.size() && out[i + 1] == '\\')) ++i;
				if (i < out.size() && out[i] == '\x1b') ++i;
			} else ++i;
			continue;
		}
		if (out[i] == '\r') continue;
		s += out[i];
	}
	const size_t b = s.find_first_not_of(" \t\n");
	if (b == std::string::npos) return {};
	s = s.substr(b, s.find_last_not_of(" \t\n") - b + 1);
	if (engine_id == "kiro" && s.starts_with("> ")) s.erase(0, 2);
	return s;
}

} // namespace ed::engine
