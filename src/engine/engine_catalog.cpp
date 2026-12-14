#include "engine/engine_catalog.hpp"

#include <algorithm>
#include <cctype>
#include <format>
#include <system_error>

namespace ed::engine {

namespace {

std::vector<std::string> split_bar(std::string_view s) {
	std::vector<std::string> out;
	size_t start = 0;
	while (start <= s.size()) {
		const size_t bar = s.find('|', start);
		const std::string_view part = s.substr(start, bar == std::string_view::npos ? std::string_view::npos : bar - start);
		if (!part.empty()) out.emplace_back(part);
		if (bar == std::string_view::npos) break;
		start = bar + 1;
	}
	return out;
}

} // namespace

std::vector<EngineProfile> builtin_profiles() {
	std::vector<EngineProfile> out;
	{
		EngineProfile p;
		p.id = "claude";
		p.name = "Claude Code";
		p.short_name = "Claude";
		p.kind = EngineKind::Claude;
		p.command = "claude";
		p.args.clear();
		p.models = { "default", "opus", "sonnet", "haiku" };
		p.install = "npm install -g @anthropic-ai/claude-code";
		p.login = "claude  (then /login)";
		p.docs = "https://docs.claude.com/en/docs/claude-code";
		p.model_aliases = { { "fable", "Fable 5.2" }, { "opus", "Opus 5.5" }, { "sonnet", "Sonnet 5.5" }, { "haiku", "Haiku 5.5" } };
		p.instructions_files = { "CLAUDE.md", ".claude/CLAUDE.md" };
		p.native_subagents = true; // the Agent tool
		p.lists_skills = true;
		p.resume_args = { "claude", "--resume", "{id}" };
		out.push_back(std::move(p));
	}
	{
		// the ACP adapter of the Codex CLI (agentclientprotocol/codex-acp): a `codex-acp` on the
		// PATH, else through npx. It takes the client's MCP servers (the editor's own goes with every
		// session); the user's ~/.codex is read by it, never written by the editor.
		EngineProfile p;
		p.id = "codex";
		p.name = "Codex";
		p.command = "codex-acp";
		p.args.clear();
		p.fallback = { "npx", "-y", "@agentclientprotocol/codex-acp" };
		p.version_program = "codex";
		// read-only asks before every change; the default one ("auto" / "agent") works in the folder
		// and asks for the rest; full access asks nothing
		p.modes = { { "manual", "read-only" }, { "plan", "read-only" }, { "acceptEdits", "auto|agent|workspace-write" },
			{ "auto", "auto|agent|workspace-write" }, { "bypassPermissions", "full-access|agent-full-access|danger-full-access" } };
		p.install = "npm install -g @agentclientprotocol/codex-acp @openai/codex";
		p.login = "codex login  (or OPENAI_API_KEY / CODEX_API_KEY)";
		p.credential_files = { ".codex/auth.json" };
		p.credential_env = { "CODEX_API_KEY", "OPENAI_API_KEY" };
		p.docs = "https://github.com/agentclientprotocol/codex-acp";
		p.instructions_files = { "AGENTS.md" };
		p.lists_skills = true;
		p.min_node = "22.15"; // the adapter imports node:zlib's createZstdDecompress
		// the adapter's session id is Codex's own thread id (its rollout in ~/.codex/sessions)
		p.resume_args = { "codex", "resume", "{id}" };
		p.builtin = true;
		out.push_back(std::move(p));
	}
	{
		// Google's agent (it replaced the Gemini CLI for individual accounts): `agy acp` speaks ACP and
		// lists its models (gemini-4-…-low/-high) on session/new; each session/new is a saved
		// conversation of its own, so the model probe deletes the one it made
		EngineProfile p;
		p.id = "agy";
		p.name = "Antigravity";
		p.command = "agy";
		p.args = { "acp" };
		p.modes = { { "manual", "default" }, { "plan", "plan" }, { "acceptEdits", "accept-edits" }, { "auto", "auto" }, { "bypassPermissions", "auto" } };
		p.install = "https://antigravity.google (installs the agy CLI)";
		p.login = "agy  (sign in once in a terminal)";
		p.docs = "https://antigravity.google";
		p.instructions_files = { "GEMINI.md", "AGENTS.md" };
		p.native_subagents = true;
		p.lists_skills = true;
		p.forget_session = { "agy", "conversations", "clean", "-y", "{session}" };
		// the ACP session is one of its saved conversations
		p.resume_args = { "agy", "--conversation", "{id}" };
		// its custom agents (.agents/agents/<name>.md, ~/.gemini/config/agents): `agy acp --agent <name>`
		// (session/new lists no agents among its modes or config options)
		p.agent_args = { "--agent", "{agent}" };
		p.builtin = true;
		out.push_back(std::move(p));
	}
	{
		EngineProfile p;
		p.id = "opencode";
		p.name = "OpenCode";
		p.command = "opencode";
		p.args = { "acp" };
		// its modes are its primary agents: build (acts) and plan (reads)
		p.modes = { { "manual", "build" }, { "plan", "plan" }, { "acceptEdits", "build" }, { "auto", "build" }, { "bypassPermissions", "build" } };
		p.install = "npm install -g opencode-ai";
		p.login = "opencode auth login";
		p.credential_files = { ".local/share/opencode/auth.json" };
		p.docs = "https://opencode.ai/docs/acp";
		p.instructions_files = { "AGENTS.md" };
		p.native_subagents = true; // its subagents (the task tool)
		p.resume_args = { "opencode", "--session", "{id}" };
		p.agent_as_mode = true; // its agents are its ACP modes
		p.builtin = true;
		out.push_back(std::move(p));
	}
	{
		EngineProfile p;
		p.id = "kiro";
		p.name = "Kiro";
		p.command = "kiro-cli";
		p.args = { "acp" };
		p.kiro = true;
		p.agent_as_mode = true; // its agents are its ACP modes
		p.install = "curl -fsSL https://cli.kiro.dev/install | bash";
		p.login = "kiro-cli login";
		p.docs = "https://kiro.dev/docs/cli/";
		p.instructions_files = { ".kiro/steering/*" };
		p.native_subagents = true;
		p.resume_args = { "kiro-cli", "chat", "--resume-id", "{id}" };
		p.builtin = true;
		out.push_back(std::move(p));
	}
	{
		// Google moved individual accounts to Antigravity: session/new answers "This client is no longer
		// supported" for them. Kept for Cloud / Enterprise accounts (GOOGLE_CLOUD_PROJECT), listed when installed
		EngineProfile p;
		p.id = "gemini";
		p.name = "Gemini CLI (legacy)";
		p.legacy = "legacy \xE2\x80\x94 use Antigravity";
		p.short_name = "Gemini";
		p.command = "gemini";
		p.args = { "--acp" };
		p.modes = { { "manual", "default" }, { "plan", "plan" }, { "acceptEdits", "auto_edit|autoEdit" }, { "auto", "auto_edit|autoEdit" },
			{ "bypassPermissions", "yolo" } };
		p.install = "npm install -g @google/gemini-cli";
		p.min_node = "20.0";
		p.login = "gemini  (sign in once in a terminal, or GEMINI_API_KEY)";
		p.credential_files = { ".gemini/oauth_creds.json" };
		p.credential_env = { "GEMINI_API_KEY", "GOOGLE_API_KEY", "GOOGLE_GENAI_USE_VERTEXAI" };
		p.docs = "https://geminicli.com/docs/cli/acp-mode/";
		p.instructions_files = { "GEMINI.md" };
		// no resume_args: its --resume takes "latest" or a list index, not a session id
		p.builtin = true;
		out.push_back(std::move(p));
	}
	out.front().builtin = true;
	return out;
}

std::vector<EngineProfile> resolve_profiles(const std::vector<EngineOverride>& configured) {
	std::vector<EngineProfile> out = builtin_profiles();
	for (const EngineOverride& o : configured) {
		if (o.id.empty()) continue;
		auto it = std::find_if(out.begin(), out.end(), [&](const EngineProfile& p) { return p.id == o.id; });
		if (it == out.end()) {
			if (o.command.empty()) continue; // nothing to run
			EngineProfile p;
			p.id = o.id;
			p.name = o.id;
			out.push_back(std::move(p));
			it = out.end() - 1;
		}
		EngineProfile& p = *it;
		p.configured = true;
		if (!o.name.empty()) p.name = o.name;
		if (!o.model.empty()) p.model = o.model;
		p.permission_mode = o.permission_mode;
		// Claude Code too: its command (a wrapper), arguments and environment (ODIN_CLAUDE_CMD still wins)
		if (!o.command.empty() && o.command != p.command) {
			p.command = o.command;
			// the user's command is the one: no adapter through npx behind it
			p.fallback.clear();
			if (p.id == "codex") p.version_program.clear();
		}
		if (o.has_args) p.args = o.args;
		if (o.has_env) p.env = o.env;
		if (o.has_client_fs) p.client_fs = o.client_fs;
	}
	return out;
}

const EngineProfile* find_profile(const std::vector<EngineProfile>& profiles, std::string_view id) {
	for (const EngineProfile& p : profiles) {
		if (p.id == id) return &p;
	}
	return nullptr;
}

std::string agent_mode(const EngineProfile& p, std::string_view editor, const std::vector<std::string>& offered) {
	for (const auto& [from, to] : p.modes) {
		if (from != editor) continue;
		for (const std::string& candidate : split_bar(to)) {
			if (std::find(offered.begin(), offered.end(), candidate) != offered.end()) return candidate;
		}
		return {};
	}
	return {};
}

std::string editor_mode(const EngineProfile& p, std::string_view agent) {
	if (agent.empty()) return {};
	for (const auto& [from, to] : p.modes) {
		for (const std::string& candidate : split_bar(to)) {
			if (candidate == agent) return from;
		}
	}
	return {};
}

bool apply_native_agent(const EngineProfile& p, const std::string& agent, std::vector<std::string>& argv, std::string& mode) {
	if (agent.empty()) return false;
	if (!p.agent_args.empty()) {
		for (const std::string& a : p.agent_args) argv.push_back(a == "{agent}" ? agent : a);
		return true;
	}
	if (p.agent_as_mode) {
		mode = agent;
		return true;
	}
	return false;
}

void apply_profile_command(const EngineProfile& p, std::vector<std::string>& argv) {
	if (argv.empty()) return;
	if (!p.command.empty()) argv[0] = p.command;
	argv.insert(argv.begin() + 1, p.args.begin(), p.args.end());
}

std::vector<std::string> resume_argv(const EngineProfile& p, const std::string& session_id) {
	if (session_id.empty() || p.resume_args.empty()) return {};
	std::vector<std::string> argv;
	for (const std::string& a : p.resume_args) argv.push_back(a == "{id}" ? session_id : a);
	return argv;
}

std::vector<std::string> launch_argv(const EngineProfile& p, const std::function<std::string(const std::string&)>& which) {
	if (!p.command.empty() && !which(p.command).empty()) {
		std::vector<std::string> argv = { p.command };
		argv.insert(argv.end(), p.args.begin(), p.args.end());
		return argv;
	}
	if (!p.fallback.empty() && !which(p.fallback.front()).empty()) {
		std::vector<std::string> argv = p.fallback;
		argv.insert(argv.end(), p.args.begin(), p.args.end());
		return argv;
	}
	return {};
}

std::string parse_version(std::string_view output) {
	auto is_version = [](std::string_view w) {
		if (w.starts_with("v") || w.starts_with("V")) w.remove_prefix(1);
		if (w.empty() || !std::isdigit(static_cast<unsigned char>(w.front()))) return false;
		return w.find('.') != std::string_view::npos;
	};
	std::string_view first_line = output.substr(0, output.find('\n'));
	size_t i = 0;
	while (i < output.size()) {
		while (i < output.size() && std::isspace(static_cast<unsigned char>(output[i]))) ++i;
		size_t j = i;
		while (j < output.size() && !std::isspace(static_cast<unsigned char>(output[j]))) ++j;
		std::string_view word = output.substr(i, j - i);
		while (!word.empty() && (word.back() == ',' || word.back() == ')' || word.back() == ';')) word.remove_suffix(1);
		if (!word.empty() && word.front() == '(') word.remove_prefix(1);
		if (is_version(word)) {
			if (word.front() == 'v' || word.front() == 'V') word.remove_prefix(1);
			return std::string(word);
		}
		i = j;
	}
	while (!first_line.empty() && std::isspace(static_cast<unsigned char>(first_line.back()))) first_line.remove_suffix(1);
	return std::string(first_line.substr(0, 40));
}

Detection detect(const EngineProfile& p, const DetectEnv& env) {
	Detection d;
	const std::string found = p.command.empty() ? std::string() : env.which(p.command);
	if (!found.empty()) d.path = found;
	else if (!p.fallback.empty()) {
		d.path = env.which(p.fallback.front());
		d.via_fallback = !d.path.empty();
	}
	if (d.path.empty()) {
		d.state = Detection::State::Missing;
		return d;
	}
	// the version: of the program the profile names (Codex: the codex CLI), else of the command
	// itself (never of the fallback: npx would download the adapter)
	std::string program = p.version_program;
	if (program.empty() && !d.via_fallback) program = p.command;
	if (!program.empty() && env.version_text) {
		const std::string where = program == p.command ? d.path : env.which(program);
		if (!where.empty()) d.version = parse_version(env.version_text({ where, "--version" }));
	}
	d.state = Detection::State::Ready;
	if (!p.credential_files.empty() || !p.credential_env.empty()) {
		bool logged = false;
		for (const std::string& var : p.credential_env) logged = logged || (env.has_env && env.has_env(var));
		std::error_code ec;
		for (const std::string& f : p.credential_files) logged = logged || (!env.home.empty() && fs::exists(env.home / f, ec));
		if (!logged) d.state = Detection::State::NeedsLogin;
	}
	return d;
}

std::string status_line(const EngineProfile& p, const Detection& d) {
	switch (d.state) {
	case Detection::State::Unknown:
	case Detection::State::Checking: return "Checking\xE2\x80\xA6";
	case Detection::State::Missing: return std::format("Not installed ({} is not on the PATH)", p.command);
	case Detection::State::NeedsLogin:
	case Detection::State::Ready: break;
	}
	std::string line = "\xE2\x9C\x93 " + d.path;
	if (d.via_fallback) line = "\xE2\x9C\x93 through npx (the adapter downloads at first use)";
	if (!d.version.empty()) line += " \xC2\xB7 " + d.version;
	if (d.state == Detection::State::NeedsLogin) line += " \xC2\xB7 needs login";
	return line;
}

} // namespace ed::engine
