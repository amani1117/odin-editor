#include "core/command_registry.hpp"
#include "core/crash.hpp"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <utility>

namespace ed {

namespace {

// splits "Mod+Shift++" into "Mod", "Shift", "+"
std::vector<std::string> split_keys(std::string_view keys) {
	std::vector<std::string> parts;
	size_t i = 0;
	while (i < keys.size()) {
		size_t end = keys.find('+', i);
		if (end == i) end = i + 1; // a "+" key
		if (end == std::string_view::npos) end = keys.size();
		parts.emplace_back(keys.substr(i, end - i));
		i = end + 1;
	}
	return parts;
}

const std::pair<const char*, RKey> kNamed[] = {
	{ "Esc", R_KEY_ESCAPE }, { "Enter", R_KEY_ENTER }, { "Tab", R_KEY_TAB }, { "Backspace", R_KEY_BACKSPACE },
	{ "Delete", R_KEY_DELETE }, { "Insert", R_KEY_INSERT }, { "Left", R_KEY_LEFT }, { "Right", R_KEY_RIGHT },
	{ "Up", R_KEY_UP }, { "Down", R_KEY_DOWN }, { "PgUp", R_KEY_PAGE_UP }, { "PgDn", R_KEY_PAGE_DOWN },
	{ "Home", R_KEY_HOME }, { "End", R_KEY_END }, { "Space", R_KEY_SPACE }, { "`", R_KEY_GRAVE },
	{ "[", R_KEY_LEFT_BRACKET }, { "]", R_KEY_RIGHT_BRACKET }, { ";", R_KEY_SEMICOLON }, { "=", R_KEY_EQUAL },
	{ "-", R_KEY_MINUS }, { "/", R_KEY_SLASH }, { ".", R_KEY_PERIOD }, { ",", R_KEY_COMMA },
	{ "\\", R_KEY_BACKSLASH }, { "'", R_KEY_APOSTROPHE }
};

bool parse_key(const std::string& name, RKey& key) {
	for (const auto& [text, value] : kNamed) {
		if (name == text) {
			key = value;
			return true;
		}
	}
	if (name.size() >= 2 && name[0] == 'F' && std::isdigit(static_cast<unsigned char>(name[1]))) {
		const int n = std::atoi(name.c_str() + 1);
		if (n >= 1 && n <= 12) {
			key = static_cast<RKey>(R_KEY_F1 + n - 1);
			return true;
		}
	}
	if (name.size() == 1) {
		const char c = static_cast<char>(std::toupper(static_cast<unsigned char>(name[0])));
		if (c >= 'A' && c <= 'Z') { key = static_cast<RKey>(R_KEY_A + (c - 'A')); return true; }
		if (c >= '0' && c <= '9') { key = static_cast<RKey>(R_KEY_0 + (c - '0')); return true; }
	}
	return false;
}

} // namespace

void CommandRegistry::add(std::string id, std::string title, std::string keys, std::function<void()> run,
	std::function<bool()> available) {
	Command* command = nullptr;
	for (auto& existing : commands_) {
		if (existing->id == id) command = existing.get();
	}
	if (!command) {
		commands_.push_back(std::make_unique<Command>());
		command = commands_.back().get();
		command->id = std::move(id);
	}
	command->title = std::move(title);
	command->default_keys = std::move(keys);
	command->run = std::move(run);
	command->available = std::move(available);
	apply(*command);
	Raction_bind(command->id.c_str(), &CommandRegistry::on_action, command);
	if (window_ != R_INVALID_ID) rebind(); // a command added later (an external panel): its keys too
}

void CommandRegistry::apply(Command& command) const {
	command.bindings = keybindings::effective(command.id, command.default_keys, overrides_);
	command.keys = command.bindings.empty() ? std::string() : command.bindings.front();
}

void CommandRegistry::set_overrides(keybindings::Overrides overrides) {
	if (overrides == overrides_) return;
	overrides_ = std::move(overrides);
	for (auto& command : commands_) apply(*command);
	rebind();
	changed();
}

void CommandRegistry::set_bindings(std::string_view id, std::vector<std::string> combos) {
	keybindings::Overrides next = overrides_;
	const Command* command = find(id);
	const std::vector<std::string> defaults = keybindings::effective(id, command ? command->default_keys : "", {});
	// the default again: nothing to keep
	const bool is_default = combos.size() == defaults.size() &&
		std::equal(combos.begin(), combos.end(), defaults.begin(), [](const std::string& a, const std::string& b) { return keybindings::same(a, b); });
	if (is_default) next.erase(std::string(id));
	else next[std::string(id)] = std::move(combos);
	set_overrides(std::move(next));
}

void CommandRegistry::reset(std::string_view id) {
	keybindings::Overrides next = overrides_;
	next.erase(std::string(id));
	set_overrides(std::move(next));
}

void CommandRegistry::reset_all() { set_overrides({}); }

std::vector<const Command*> CommandRegistry::using_keys(std::string_view combo, std::string_view except) const {
	std::vector<const Command*> out;
	for (const auto& command : commands_) {
		if (command->id == except || command->title.empty()) continue;
		for (const std::string& b : command->bindings) {
			if (keybindings::same(b, combo)) {
				out.push_back(command.get());
				break;
			}
		}
	}
	return out;
}

std::string CommandRegistry::shortcut(std::string_view id) const {
	const Command* command = find(id);
	return command && !command->keys.empty() ? display(command->keys) : std::string();
}

void CommandRegistry::changed() {
	for (const auto& listener : listeners_) listener();
}

namespace {
std::function<std::string(std::string_view)>& gate_fn() {
	static std::function<std::string(std::string_view)> gate;
	return gate;
}
std::function<void(const std::string&)>& blocked_fn() {
	static std::function<void(const std::string&)> on_blocked;
	return on_blocked;
}
void (*g_observer)(std::string_view id) = nullptr;
// runs a command unless the gate holds it back
void run_gated(const Command& command) {
	if (g_observer) g_observer(command.id);
	if (const std::string reason = CommandRegistry::blocked(command.id); !reason.empty()) {
		if (blocked_fn()) blocked_fn()(reason);
		return;
	}
	// an exception of a command is reported (Sentry, with consent) with its id; the editor goes on
	crash::guarded("command " + command.id, command.run);
}
} // namespace

void CommandRegistry::set_observer(void (*observer)(std::string_view id)) { g_observer = observer; }

void CommandRegistry::set_gate(std::function<std::string(std::string_view)> gate, std::function<void(const std::string&)> on_blocked) {
	gate_fn() = std::move(gate);
	blocked_fn() = std::move(on_blocked);
}

std::string CommandRegistry::blocked(std::string_view id) {
	return gate_fn() ? gate_fn()(id) : std::string();
}

void CommandRegistry::on_action(Rid, const char*, void* user_data) {
	run_gated(*static_cast<const Command*>(user_data));
}

const Command* CommandRegistry::find(std::string_view id) const {
	for (const auto& command : commands_) {
		if (command->id == id) return command.get();
	}
	return nullptr;
}

void CommandRegistry::run(std::string_view id) const {
	if (const Command* command = find(id)) run_gated(*command);
}

std::string CommandRegistry::display_all(const Command& command) {
	std::string out;
	for (const std::string& b : command.bindings) {
		if (!out.empty()) out += "  ";
		out += display(b);
	}
	return out;
}

std::string CommandRegistry::key_name(RKey key) {
	for (const auto& [text, value] : kNamed) {
		if (value == key) return text;
	}
	if (key >= R_KEY_F1 && key <= R_KEY_F12) return "F" + std::to_string(key - R_KEY_F1 + 1);
	if (key >= R_KEY_A && key <= R_KEY_Z) return std::string(1, static_cast<char>('A' + (key - R_KEY_A)));
	if (key >= R_KEY_0 && key <= R_KEY_9) return std::string(1, static_cast<char>('0' + (key - R_KEY_0)));
	return {};
}

std::string CommandRegistry::display(std::string_view keys) {
	std::string out;
	for (const std::string& part : split_keys(keys)) {
#ifdef __APPLE__
		if (part == "Mod") out += "⌘";
		else if (part == "Shift") out += "⇧";
		else if (part == "Alt") out += "⌥";
		else if (part == "Ctrl") out += "⌃";
		else out += part;
#else
		if (!out.empty()) out += '+';
		out += part == "Mod" ? "Ctrl" : part;
#endif
	}
	return out;
}

bool CommandRegistry::parse(std::string_view keys, RKey& key, Ruint& modifiers) {
	key = R_KEY_UNKNOWN;
	modifiers = 0;
	for (const std::string& part : split_keys(keys)) {
		if (part == "Mod") {
#ifdef __APPLE__
			modifiers |= R_MOD_SUPER;
#else
			modifiers |= R_MOD_CTRL;
#endif
		} else if (part == "Ctrl") modifiers |= R_MOD_CTRL;
		else if (part == "Shift") modifiers |= R_MOD_SHIFT;
		else if (part == "Alt") modifiers |= R_MOD_ALT;
		else if (part == "Cmd" || part == "Super") modifiers |= R_MOD_SUPER;
		else if (!parse_key(part, key)) return false;
	}
	return key != R_KEY_UNKNOWN;
}

void CommandRegistry::register_shortcuts(Rid window) {
	window_ = window;
	rebind();
}

void CommandRegistry::rebind() {
	if (window_ == R_INVALID_ID) return;
	for (const auto& [key, modifiers] : registered_) Rwindow_unregister_shortcut(window_, key, modifiers);
	registered_.clear();
	// the defaults first, then the user's: a combo both use runs what the user chose
	for (const bool user : { false, true }) {
		for (const auto& command : commands_) {
			if (modified(command->id) != user) continue;
			for (const std::string& b : command->bindings) {
				RKey key;
				Ruint modifiers;
				if (!parse(b, key, modifiers)) {
					std::fprintf(stderr, "keymap: cannot read the keys \"%s\" of %s\n", b.c_str(), command->id.c_str());
					continue;
				}
				Rwindow_register_shortcut(window_, key, modifiers, command->id.c_str());
				registered_.emplace_back(key, modifiers);
			}
		}
	}
}

} // namespace ed
