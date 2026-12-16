// Approval rules: what Claude may do without asking again. A permission prompt (can_use_tool)
// is answered by a rule when one matches; the others still ask in the chat.
//
// Two places a rule can live:
//   - the editor's own rules (<config>/approval-rules.json): applied by the editor when the
//     prompt arrives (allow or deny), optionally only under a project folder or for a teammate;
//   - a project's .claude/settings.local.json (permissions.allow): Claude Code's own rule, merged
//     in (keys and the other entries kept, a backup written first). ~/.claude/settings.json is
//     never written.
//
// A rule is written as Claude Code writes them: Tool or Tool(spec). Bash(go test:*) is a prefix
// ("go test", "go test ./..."), Bash(npm run build) an exact command, Edit(src/**) a glob of the
// file path (relative to the project, or absolute), WebFetch(domain:example.com) a host.
//
// Some commands are never allowed by a rule, whatever it says (the user's workflow forbids them:
// git reset --hard, push --force, ...): they always ask.
#pragma once

#include "core/json.hpp"

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace ed::session {

namespace fs = std::filesystem;

struct ApprovalRule {
	enum class Decision : uint8_t { Allow, Deny };
	std::string id;
	std::string tool;     // "Bash", "Edit", "mcp__server__tool"
	std::string spec;     // what is inside the parentheses ("" any use of the tool)
	Decision decision = Decision::Allow;
	std::string project;  // "" anywhere; else only under this folder ('/' separators)
	std::string teammate; // "" any; else only sessions running as it ("fixo")
	int64_t created = 0;
	// "Bash(go test:*)"
	std::string text() const;
};

// "Bash(go test:*)" -> tool "Bash", spec "go test:*"; false when it is not a rule
bool parse_rule(std::string_view text, std::string& tool, std::string& spec);

// what a prompt asks: the tool, its input, where the session runs and as whom
struct ApprovalAsk {
	std::string tool;
	Json input;
	fs::path cwd;
	std::string teammate;
};

// a command (or one of the commands of a compound line) the editor never lets a rule allow
bool dangerous_command(std::string_view command);
// the parts of a shell line: split on && || ; | and newlines (quotes respected)
std::vector<std::string> command_parts(std::string_view command);
// a rule's spec matches this use of its tool
bool spec_matches(const std::string& tool, const std::string& spec, const Json& input, const fs::path& project_root);
// the rule applies to this prompt (tool, spec, project, teammate); an Allow never applies to a dangerous command
bool rule_matches(const ApprovalRule& rule, const ApprovalAsk& ask);
// a prompt that bypass permissions may allow on its own (never questions, never dangerous commands)
bool bypass_allows(const ApprovalAsk& ask);
// the first matching rule's decision (a Deny wins over an Allow); none: allow when `bypass` permits, else ask
std::optional<ApprovalRule::Decision> decide(const std::vector<ApprovalRule>& rules, const ApprovalAsk& ask, bool bypass = false);
// a rule suggested for a prompt: "Bash(go test:*)" for "go test ./... -run X", "Edit(src/app/**)" for a file
std::string suggest_rule(const std::string& tool, const Json& input, const fs::path& project_root);

// <config>/approval-rules.json
std::vector<ApprovalRule> load_rules(const fs::path& file);
bool save_rules(const fs::path& file, const std::vector<ApprovalRule>& rules);

// Claude Code's project rule: `rule` added to permissions.allow of <project>/.claude/settings.local.json
// (created when missing; its other keys and entries kept; the old file copied to .bak first).
// false with `error` when the file is not JSON (it is left as it is).
bool add_local_allow(const fs::path& project, const std::string& rule, std::string& error);
// JSON written with two-space indents (the files people read)
std::string pretty_json(const Json& value);

} // namespace ed::session
