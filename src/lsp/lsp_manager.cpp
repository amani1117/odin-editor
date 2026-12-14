#include "lsp/lsp_manager.hpp"

#include "app/editor_app.hpp"
#include "app/layout.hpp"
#include "app/status_bar.hpp"
#include "core/files.hpp"
#include "core/process.hpp"
#include "core/ui_kit.hpp"
#include "editor/document.hpp"
#include "editor/document_manager.hpp"
#include "features/outline.hpp"
#include "core/json.hpp"
#include "lsp/location_panel.hpp"
#include "lsp/location_peek.hpp"
#include "lsp/lsp_client.hpp"
#include "lsp/lsp_util.hpp"
#include "workspace/workspace.hpp"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <format>
#include <map>

namespace ed {

using lsp::ClientState;
using lsp::LspClient;
using lsp::ServerSpec;

namespace {

// ---------------------------------------------------------------------------
//  Languages and servers
// ---------------------------------------------------------------------------

std::string extension_of(const fs::path& path) {
	std::string ext = path.extension().string();
	if (!ext.empty() && ext.front() == '.') ext.erase(0, 1);
	std::transform(ext.begin(), ext.end(), ext.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
	return ext;
}

std::string language_id(const fs::path& path) {
	static const std::map<std::string, std::string> ids = {
		{ "c", "c" }, { "h", "c" }, { "cpp", "cpp" }, { "cc", "cpp" }, { "cxx", "cpp" }, { "hpp", "cpp" }, { "hh", "cpp" },
		{ "hxx", "cpp" }, { "m", "objective-c" }, { "mm", "objective-cpp" }, { "odin", "odin" }, { "rs", "rust" }, { "go", "go" },
		{ "py", "python" }, { "js", "javascript" }, { "jsx", "javascriptreact" }, { "ts", "typescript" }, { "tsx", "typescriptreact" },
		{ "zig", "zig" }, { "java", "java" }, { "lua", "lua" }, { "json", "json" }, { "cs", "csharp" }, { "glsl", "glsl" },
		{ "frag", "glsl" }, { "vert", "glsl" }, { "sh", "shellscript" }, { "toml", "toml" }, { "xml", "xml" }, { "html", "html" },
		{ "css", "css" }, { "md", "markdown" },
	};
	const auto it = ids.find(extension_of(path));
	return it == ids.end() ? "plaintext" : it->second;
}

// extensions of a language id named in [[lsp.servers]] languages
std::vector<std::string> extensions_for(const std::string& language) {
	static const std::map<std::string, std::vector<std::string>> table = {
		{ "c", { "c", "h" } }, { "cpp", { "cpp", "cc", "cxx", "hpp", "hh", "hxx", "h" } }, { "c++", { "cpp", "cc", "cxx", "hpp", "hh", "hxx" } },
		{ "odin", { "odin" } }, { "rust", { "rs" } }, { "go", { "go" } }, { "python", { "py" } },
		{ "javascript", { "js", "jsx", "mjs", "cjs" } }, { "typescript", { "ts", "tsx" } }, { "zig", { "zig" } }, { "java", { "java" } },
		{ "lua", { "lua" } }, { "csharp", { "cs" } }, { "glsl", { "glsl", "frag", "vert" } },
	};
	std::string lower = language;
	std::transform(lower.begin(), lower.end(), lower.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
	const auto it = table.find(lower);
	return it == table.end() ? std::vector<std::string>{ lower } : it->second;
}

// a program in PATH (or the install folders of the Odin editor), "" when missing
std::string find_executable(const std::string& name) {
	if (name.empty()) return {};
	std::error_code error;
	const fs::path direct(name);
	if (direct.has_parent_path()) return fs::exists(direct, error) ? name : std::string();
#ifdef _WIN32
	const char separator = ';';
	const std::vector<std::string> suffixes = { ".exe", ".cmd", ".bat", "" };
#else
	const char separator = ':';
	const std::vector<std::string> suffixes = { "" };
#endif
	std::vector<fs::path> folders;
	if (const char* path = std::getenv("PATH")) {
		std::string_view rest(path);
		while (!rest.empty()) {
			const size_t end = rest.find(separator);
			const std::string_view folder = rest.substr(0, end);
			if (!folder.empty()) folders.emplace_back(std::string(folder));
			if (end == std::string_view::npos) break;
			rest.remove_prefix(end + 1);
		}
	}
	// servers installed by the Odin editor's LSP installer
	const fs::path installed = files::home() / ".config" / "editor" / "lsp" / name;
	folders.push_back(installed);
	folders.push_back(installed / "bin");
	folders.push_back(files::config_dir() / "lsp" / name);
	folders.push_back(files::config_dir() / "lsp" / name / "bin");
#ifdef __APPLE__
	folders.emplace_back("/opt/homebrew/bin");
	folders.emplace_back("/usr/local/bin");
#endif
	for (const fs::path& folder : folders) {
		for (const std::string& suffix : suffixes) {
			const fs::path candidate = folder / (name + suffix);
			if (fs::is_regular_file(candidate, error)) return files::generic(candidate);
		}
	}
	return {};
}

const char* kind_name(int kind) {
	static const char* const names[] = { "", "text", "method", "function", "constructor", "field", "variable", "class", "interface",
		"module", "property", "unit", "value", "enum", "keyword", "snippet", "color", "file", "reference", "folder", "enum member",
		"constant", "struct", "event", "operator", "type parameter" };
	return kind >= 0 && kind < static_cast<int>(std::size(names)) ? names[kind] : "";
}

const char* symbol_kind_name(int kind) {
	static const char* const names[] = { "", "file", "module", "namespace", "package", "class", "method", "property", "field",
		"constructor", "enum", "interface", "function", "variable", "constant", "string", "number", "boolean", "array", "object",
		"key", "null", "enum member", "struct", "event", "operator", "type parameter" };
	return kind >= 0 && kind < static_cast<int>(std::size(names)) ? names[kind] : "";
}

bool is_word(char c) { return std::isalnum(static_cast<unsigned char>(c)) || c == '_' || static_cast<unsigned char>(c) >= 0x80; }

// the lines of an open document
class DocumentLines final : public lsp::LineSource {
public:
	explicit DocumentLines(const Document& doc) : doc_(doc) {}
	std::string_view line(int index) const override { return doc_.line(index); }
	int line_count() const override { return doc_.line_count(); }

private:
	const Document& doc_;
};

// the lines of a file not read (a remote one): every column as the server counts it
class UnknownLines final : public lsp::LineSource {
public:
	std::string_view line(int) const override {
		static const std::string blank(1 << 16, ' ');
		return blank;
	}
	int line_count() const override { return 1 << 30; }
};

std::string key_of(const std::string& id, const fs::path& root) { return id + "|" + files::generic(root); }

} // namespace

// ---------------------------------------------------------------------------
//  Lifetime
// ---------------------------------------------------------------------------

LspManager::LspManager(EditorApp& app) : Module(app) {}
LspManager::~LspManager() = default;

void LspManager::shutdown() {
	completion_timer_.cancel();
	problems_timer_.cancel();
	stop_all();
	clients_.clear(); // kills what did not leave
	docs_.clear();
}

void LspManager::stop_all() {
	for (auto& client : clients_) client->stop();
}

// ---------------------------------------------------------------------------
//  Servers
// ---------------------------------------------------------------------------

std::vector<ServerSpec> LspManager::specs() const {
	std::vector<ServerSpec> out;
	// editor.toml first: they win over the defaults
	for (const auto& s : app_.config().lsp_servers) {
		if (!s.enabled || s.command.empty()) continue;
		ServerSpec spec;
		spec.id = s.id.empty() ? s.command : s.id;
		spec.name = s.name.empty() ? spec.id : s.name;
		spec.command.push_back(s.command);
		spec.command.insert(spec.command.end(), s.args.begin(), s.args.end());
		for (const auto& language : s.languages) {
			for (auto& ext : extensions_for(language)) spec.extensions.push_back(ext);
		}
		spec.priority = 1000 + s.priority;
		out.push_back(std::move(spec));
	}
	struct Default {
		const char* id;
		const char* name;
		std::vector<std::string> command;
		std::vector<std::string> extensions;
	};
	static const std::vector<Default> defaults = {
		{ "clangd", "clangd", { "clangd", "--background-index", "--header-insertion=never" }, { "c", "h", "cpp", "cc", "cxx", "hpp", "hh", "hxx", "m", "mm" } },
		{ "ols", "OLS", { "ols" }, { "odin" } },
		{ "rust-analyzer", "rust-analyzer", { "rust-analyzer" }, { "rs" } },
		{ "gopls", "gopls", { "gopls" }, { "go" } },
		{ "pyright", "Pyright", { "pyright-langserver", "--stdio" }, { "py" } },
		{ "pylsp", "pylsp", { "pylsp" }, { "py" } },
		{ "typescript-language-server", "TypeScript", { "typescript-language-server", "--stdio" }, { "ts", "tsx", "js", "jsx", "mjs", "cjs" } },
		{ "zls", "ZLS", { "zls" }, { "zig" } },
	};
	for (const Default& d : defaults) {
		ServerSpec spec;
		spec.id = d.id;
		spec.name = d.name;
		spec.command = d.command;
		spec.extensions = d.extensions;
		out.push_back(std::move(spec));
	}
	return out;
}

const ServerSpec* LspManager::spec_for(const fs::path& path) const {
	static thread_local std::vector<ServerSpec> cache;
	cache = specs();
	const std::string ext = extension_of(path);
	const ServerSpec* best = nullptr;
	// a remote file: the servers its host has (probed once per connection; none until then)
	if (is_remote_cwd(path)) {
		const auto it = remote_servers_.find(files::remote_base(files::generic(path)));
		if (it == remote_servers_.end() || !it->second.probed) return nullptr;
		for (const ServerSpec& spec : cache) {
			if (std::find(spec.extensions.begin(), spec.extensions.end(), ext) == spec.extensions.end()) continue;
			if (!it->second.found.contains(spec.command.front())) continue;
			if (!best || spec.priority > best->priority) best = &spec;
		}
		return best;
	}
	for (const ServerSpec& spec : cache) {
		if (std::find(spec.extensions.begin(), spec.extensions.end(), ext) == spec.extensions.end()) continue;
		auto it = which_cache_.find(spec.command.front());
		if (it == which_cache_.end()) it = which_cache_.emplace(spec.command.front(), find_executable(spec.command.front())).first;
		if (it->second.empty()) continue;
		if (!best || spec.priority > best->priority) best = &spec;
	}
	return best;
}

// The workspace when the file is in it; else the outermost folder with a project marker
// (Odin: _lsp_find_root); else the file's folder.
fs::path LspManager::root_for(const fs::path& path) const {
	const Workspace& ws = app_.workspace();
	// the workspace root holding the file (with several roots, each is a project)
	if (const int root = ws.roots().root_of(path); root >= 0) return ws.roots().list()[static_cast<size_t>(root)].path;
	if (is_remote_cwd(path)) return path.parent_path(); // no look at a remote disk from the UI thread
	static constexpr const char* markers[] = { "compile_commands.json", "ols.json", "Cargo.toml", "go.mod", "pom.xml",
		"build.gradle", "package.json", "pyproject.toml", ".git" };
	std::error_code error;
	fs::path best;
	for (fs::path dir = path.parent_path(); !dir.empty(); dir = dir.parent_path()) {
		for (const char* marker : markers) {
			if (fs::exists(dir / marker, error)) {
				best = dir;
				break;
			}
		}
		if (dir == dir.parent_path() || dir == files::home()) break;
	}
	return best.empty() ? path.parent_path() : best;
}

namespace {
// the global TypeScript package next to the language server (npm -g puts both in
// lib/node_modules; Windows: in the npm folder itself)
fs::path global_typescript(const std::string& server_command) {
	std::error_code error;
	const fs::path exe = fs::weakly_canonical(fs::path(server_command), error);
	if (exe.empty()) return {};
	for (fs::path dir = exe.parent_path(); !dir.empty() && dir != dir.root_path(); dir = dir.parent_path()) {
		for (const fs::path& candidate : { dir / "node_modules" / "typescript", dir / "lib" / "node_modules" / "typescript" }) {
			if (fs::exists(candidate / "package.json", error)) return candidate;
		}
	}
	return {};
}

// "7.0.2" -> 7
int major_version(const fs::path& package_dir) {
	std::string text;
	if (!files::read(package_dir / "package.json", text)) return 0;
	const auto parsed = Json::parse(text);
	return parsed ? std::atoi((*parsed)["version"].as_string().c_str()) : 0;
}
} // namespace

// ---- servers on a remote target ----

LspManager::RemoteServers* LspManager::remote_servers(const fs::path& path) {
	const std::string key = files::remote_base(files::generic(path));
	if (key.empty()) return nullptr;
	return &remote_servers_[key];
}

// what the remote's login shell finds of every known server command, at once (one exec)
void LspManager::probe_remote(const fs::path& path) {
	RemoteServers* servers = remote_servers(path);
	if (!servers || servers->probing || servers->probed) return;
	servers->probing = true;
	std::vector<std::string> argv = { "sh", "-c",
		"for c in \"$@\"; do p=$(command -v \"$c\" 2>/dev/null) && printf '%s\\t%s\\n' \"$c\" \"$p\"; done", "probe" };
	std::unordered_set<std::string> seen;
	for (const ServerSpec& spec : specs()) {
		if (!spec.command.empty() && seen.insert(spec.command.front()).second) argv.push_back(spec.command.front());
	}
	const std::string key = files::remote_base(files::generic(path));
	const fs::path cwd = root_for(path);
	run_async([this, alive = std::weak_ptr<bool>(alive_), argv, key, cwd] {
		// routed to the target (remote/routing): sh runs through its login shell (~/.profile's PATH)
		const ProcessResult r = Process::run(argv, cwd);
		auto found = std::make_shared<std::unordered_map<std::string, std::string>>();
		bool ok = r.started && r.exit_code >= 0;
		size_t start = 0;
		while (ok && start < r.out.size()) {
			size_t end = r.out.find('\n', start);
			if (end == std::string::npos) end = r.out.size();
			const std::string line = r.out.substr(start, end - start);
			if (const size_t tab = line.find('\t'); tab != std::string::npos && tab + 1 < line.size() && line[tab + 1] == '/')
				(*found)[line.substr(0, tab)] = line.substr(tab + 1);
			start = end + 1;
		}
		post_ui([this, alive, key, found, ok] {
			if (alive.expired()) return;
			RemoteServers& servers = remote_servers_[key];
			servers.probing = false;
			if (!ok) return; // not connected: asked again on the next file
			servers.probed = true;
			servers.found = std::move(*found);
			// the documents of that target opened meanwhile get their server now
			for (const auto& doc : app_.docs().all()) {
				if (doc->untitled() || files::remote_base(files::generic(doc->path())) != key) continue;
				if (!docs_.contains(doc->editor())) did_open(*doc);
			}
			refresh_status();
		});
	});
}

// a remote file whose language has a well-known server the host does not have: how to install it
// there (once per server and host)
void LspManager::hint_missing(const fs::path& path) {
	RemoteServers* servers = remote_servers(path);
	if (!servers || !servers->probed) return;
	static const std::map<std::string, std::string> installs = {
		{ "gopls", "go install golang.org/x/tools/gopls@latest" },
		{ "clangd", "apt install clangd (or the LLVM release)" },
		{ "rust-analyzer", "rustup component add rust-analyzer" },
		{ "pyright", "npm install -g pyright" },
		{ "pylsp", "pip install python-lsp-server" },
		{ "typescript-language-server", "npm install -g typescript typescript-language-server" },
		{ "zls", "see https://github.com/zigtools/zls" },
		{ "ols", "see https://github.com/DanielGavin/ols" },
	};
	const std::string ext = extension_of(path);
	for (const ServerSpec& spec : specs()) {
		if (std::find(spec.extensions.begin(), spec.extensions.end(), ext) == spec.extensions.end()) continue;
		if (!servers->hinted.insert(spec.id).second) return;
		const std::string host = files::remote_base(files::generic(path));
		const auto install = installs.find(spec.id);
		app_.status("{} is not on the PATH of {} (its login shell). Install it there{}{}, then \"LSP: Restart\".", spec.name,
			host.substr(host.find("://") + 3), install == installs.end() ? "" : ": ", install == installs.end() ? "" : install->second);
		return;
	}
}

std::shared_ptr<LspClient> LspManager::client_for(const fs::path& path) {
	const bool remote = is_remote_cwd(path);
	if (remote) {
		// a remote file: its server runs on that host (docs/remote.md, phase 3)
		RemoteServers* servers = remote_servers(path);
		if (!servers) return nullptr;
		if (!servers->probed) {
			probe_remote(path); // the documents open again once it answered
			return nullptr;
		}
	}
	const ServerSpec* found = spec_for(path);
	if (!found) {
		if (remote) hint_missing(path);
		return nullptr;
	}
	ServerSpec spec = *found;
	if (remote) spec.command.front() = remote_servers(path)->found[spec.command.front()];
	else spec.command.front() = which_cache_[spec.command.front()];
	const fs::path root = root_for(path);
	for (auto& client : clients_) {
		if (client->spec().id == spec.id && client->root() == root &&
			(client->state() == ClientState::Starting || client->state() == ClientState::Ready)) return client;
	}
	const std::string key = key_of(spec.id, root);
	if (failed_.contains(key)) return nullptr;
	// typescript-language-server needs a TypeScript; without one in the project it gives
	// up ("Could not find a valid TypeScript installation"): point it at a global one
	// (TypeScript 7 has no tsserver.js: its own `tsc --lsp -stdio` is the server then)
	Json init_options;
	if (spec.id == "typescript-language-server" && !remote) {
		const fs::path typescript = global_typescript(spec.command.front());
		std::error_code ts_error;
		if (!typescript.empty() && major_version(typescript) >= 7 && !Process::which("tsc").empty()) {
			spec.command = { Process::which("tsc"), "--lsp", "-stdio" };
		} else if (!typescript.empty() && fs::exists(typescript / "lib" / "tsserver.js", ts_error)) {
			init_options = Json::object({ { "tsserver", Json::object({ { "path", files::generic(typescript / "lib" / "tsserver.js") } }) } });
		}
	}
	std::string log_name = spec.id;
	if (remote) { // one log per host
		std::string host = files::remote_base(files::generic(path));
		for (char& c : host) {
			if (!std::isalnum(static_cast<unsigned char>(c)) && c != '.' && c != '-' && c != '_') c = '-';
		}
		log_name += "-" + host;
	}
	const fs::path log = files::config_dir() / "lsp-logs" / (log_name + ".log");
	auto client = std::make_shared<LspClient>(spec, root, log);
	wire(*client);
	// the first start of a server with a broken install should not repeat on every file
	if (!client->start(init_options)) {
		failed_.insert(key);
		app_.status("{} could not start ({}).", spec.name, spec.command.front());
		clients_.push_back(client); // kept for the log
		refresh_status();
		return nullptr;
	}
	std::erase_if(clients_, [&](const auto& c) { return c->spec().id == spec.id && c->root() == root; });
	clients_.push_back(client);
	refresh_status();
	return client;
}

void LspManager::wire(LspClient& client) {
	client.on_notification([this](LspClient& c, const std::string& method, const Json& params) { on_notification(c, method, params); });
	client.on_request([this](LspClient& c, const std::string& method, const Json& params) { return on_server_request(c, method, params); });
	client.on_state([this](LspClient& c) {
		if (c.state() == ClientState::Failed) {
			failed_.insert(key_of(c.spec().id, c.root()));
			// why: the last line the server wrote on stderr, with a fix for the usual causes
			std::string why;
			if (std::string err; files::read(c.stderr_log(), err)) {
				while (!err.empty() && (err.back() == '\n' || err.back() == '\r')) err.pop_back();
				why = err.substr(err.rfind('\n') == std::string::npos ? 0 : err.rfind('\n') + 1);
				if (why.size() > 160) why = why.substr(0, 157) + "...";
			}
			std::string fix;
			if (why.find("Unknown binary 'rust-analyzer'") != std::string::npos) fix = " Install it: rustup component add rust-analyzer";
			else if (why.find("not found") != std::string::npos || why.find("No such file") != std::string::npos) fix = " Is it installed and on PATH?";
			if (why.empty()) app_.status("{} stopped. Restart it with \"LSP: Restart\"; details in \"LSP: Show Log\".", c.spec().name);
			else app_.status("{} failed: {}.{}", c.spec().name, why, fix);
		} else if (c.state() == ClientState::Ready) {
			app_.status("{} ready{}.", c.spec().name, c.server_version().empty() ? "" : " (" + c.server_version() + ")");
			// the documents opened while it started: their names in color now
			for (auto& [editor, state] : docs_) {
				if (state.client.get() == &c) request_semantic_tokens(state);
			}
		}
		refresh_status();
	});
}

void LspManager::on_notification(LspClient& client, const std::string& method, const Json& params) {
	if (method == "textDocument/publishDiagnostics") {
		publish_diagnostics(client, params);
	} else if (method == "$/progress") {
		const Json& value = params["value"];
		const std::string& kind = value["kind"].as_string();
		if (kind == "end") progress_.clear();
		else {
			std::string title = value["title"].as_string();
			if (title.empty()) title = value["message"].as_string();
			if (value.has("percentage")) title += std::format(" {}%", value["percentage"].as_int());
			if (!title.empty()) progress_ = client.spec().name + ": " + title;
		}
		refresh_status();
	} else if (method == "window/showMessage") {
		const int type = params["type"].as_int(3);
		if (type <= 2) app_.status("{}: {}", client.spec().name, params["message"].as_string());
	}
}

Json LspManager::on_server_request(LspClient& client, const std::string& method, const Json& params) {
	if (method == "workspace/configuration") {
		Json result = Json::array();
		for (size_t i = 0; i < params["items"].size(); ++i) result.push(Json());
		return result;
	}
	if (method == "workspace/applyEdit") {
		apply_workspace_edit(params["edit"], client);
		return Json::object({ { "applied", true } });
	}
	if (method == "workspace/workspaceFolders") {
		return Json::array({ Json::object({ { "uri", lsp::path_to_uri(client.root()) }, { "name", client.root().filename().string() } }) });
	}
	return Json(); // window/workDoneProgress/create, client/registerCapability, ...
}

void LspManager::remote_reconnected(const std::string& target_key) {
	remote_servers_.erase(target_key);
	auto of_target = [&](const fs::path& p) { return files::remote_base(files::generic(p)) == target_key; };
	std::erase_if(failed_, [&](const std::string& key) { return of_target(fs::path(key.substr(key.find('|') + 1))); });
	std::vector<Document*> reopen;
	for (auto& [editor, state] : docs_) {
		if (state.doc && of_target(state.doc->path())) reopen.push_back(state.doc);
	}
	for (auto& client : clients_) {
		if (of_target(client->root())) client->stop();
	}
	std::erase_if(clients_, [&](const auto& c) { return of_target(c->root()); });
	for (Document* d : reopen) docs_.erase(d->editor());
	for (const auto& doc : app_.docs().all()) {
		if (!doc->untitled() && of_target(doc->path()) && !docs_.contains(doc->editor())) did_open(*doc);
	}
	refresh_status();
}

void LspManager::restart_current() {
	Document* doc = app_.docs().current();
	failed_.clear();
	which_cache_.clear();
	remote_servers_.clear(); // a server installed on a remote meanwhile is found again
	std::shared_ptr<LspClient> old;
	if (doc) {
		if (DocState* state = state_of(doc->editor())) old = state->client;
	}
	std::vector<Document*> reopen;
	for (auto& [editor, state] : docs_) {
		if (!old || state.client == old) reopen.push_back(state.doc);
	}
	if (old) {
		old->stop();
		std::erase(clients_, old);
	} else {
		stop_all();
		clients_.clear();
	}
	for (Document* d : reopen) {
		docs_.erase(d->editor());
		did_open(*d);
	}
	app_.status("Restarted the language server.");
}

// ---------------------------------------------------------------------------
//  Documents
// ---------------------------------------------------------------------------

LspManager::DocState* LspManager::state_of(Rid editor) {
	const auto it = docs_.find(editor);
	return it == docs_.end() ? nullptr : &it->second;
}

LspManager::DocState* LspManager::current_state() {
	Document* doc = app_.docs().current();
	if (!doc) return nullptr;
	DocState* state = state_of(doc->editor());
	return state && state->client && state->client->state() != ClientState::Failed && state->client->state() != ClientState::Stopped ? state : nullptr;
}

bool LspManager::has_server(const Document& doc) const {
	const auto it = docs_.find(doc.editor());
	return it != docs_.end() && it->second.client && it->second.client->state() == ClientState::Ready;
}

Json LspManager::text_document(const DocState& state) const { return Json::object({ { "uri", state.uri } }); }

Json LspManager::position_params(DocState& state) const {
	const TextPos pos = state.doc->cursor();
	return Json::object({
		{ "textDocument", text_document(state) },
		{ "position", lsp::position_to_json(pos.line, pos.column, state.doc->line(pos.line), state.client->caps().utf8) },
	});
}

void LspManager::open_in_client(DocState& state) {
	const std::string_view text = state.doc->text();
	state.synced_hash = std::hash<std::string_view>{}(text);
	state.client->notify("textDocument/didOpen", Json::object({ { "textDocument", Json::object({
		{ "uri", state.uri }, { "languageId", state.language_id }, { "version", state.version }, { "text", std::string(text) } }) } }));
	request_semantic_tokens(state);
}

// textDocument/semanticTokens/full: 5 numbers per token, relative to the one before
// (line delta, start delta, length, type, modifiers). Decoded on a worker into
// (line, from, to, RToken) for the editor, which draws them over the language's colors.
void LspManager::request_semantic_tokens(DocState& state) {
	if (!state.client || state.client->state() != ClientState::Ready || !state.client->caps().semantic_tokens) return;
	const int generation = ++state.semantic_generation;
	const int version = state.version;
	const Rid editor = state.doc->editor();
	state.client->request("textDocument/semanticTokens/full", Json::object({ { "textDocument", Json::object({ { "uri", state.uri } }) } }),
		[this, editor, generation, version](const Json& result, const Json& error) {
			DocState* s = state_of(editor);
			if (!error.is_null() || !s || !s->client || s->semantic_generation != generation) return;
			const auto& caps = s->client->caps();
			auto data = std::make_shared<Json>(result["data"]);
			auto types = std::make_shared<std::vector<std::string>>(caps.semantic_types);
			auto modifiers = std::make_shared<std::vector<std::string>>(caps.semantic_modifiers);
			auto text = std::make_shared<std::string>(s->doc->text());
			const bool utf8 = caps.utf8;
			run_async([this, editor, generation, version, data, types, modifiers, text, utf8] {
				auto spans = std::make_shared<std::vector<int>>(lsp::decode_semantic_tokens(*data, *types, *modifiers, *text, utf8));
				post_ui([this, editor, generation, version, spans] {
					DocState* s = state_of(editor);
					// a newer request, or the text changed since: these columns are stale
					if (!s || s->semantic_generation != generation || s->version != version || !Rwidget_is_valid(editor)) return;
					Rtext_editor_set_token_spans(editor, spans->empty() ? nullptr : spans->data(), static_cast<int>(spans->size() / 4));
				});
			});
		});
}

void LspManager::sync(DocState& state) {
	if (!state.client) return;
	const std::string_view text = state.doc->text();
	const size_t hash = std::hash<std::string_view>{}(text);
	if (hash == state.synced_hash) return;
	state.synced_hash = hash;
	++state.version;
	// the whole text: valid for full and incremental servers
	state.client->notify("textDocument/didChange", Json::object({
		{ "textDocument", Json::object({ { "uri", state.uri }, { "version", state.version } }) },
		{ "contentChanges", Json::array({ Json::object({ { "text", std::string(text) } }) }) },
	}));
}

void LspManager::did_open(Document& doc) {
	if (doc.untitled()) return;
	// a document saved under a new name: close the old one first
	if (DocState* existing = state_of(doc.editor())) {
		if (existing->uri == lsp::path_to_uri(doc.path())) return;
		did_close(doc);
	}
	Rtext_editor_set_completion_callback(doc.editor(), &LspManager::on_completion_request, this);
	auto client = client_for(doc.path());
	if (!client) {
		refresh_status();
		return;
	}
	DocState state;
	state.doc = &doc;
	state.uri = lsp::path_to_uri(doc.path());
	state.language_id = language_id(doc.path());
	state.client = client;
	DocState& stored = docs_[doc.editor()] = std::move(state);
	open_in_client(stored);
	// diagnostics may have come before the file was opened here
	apply_markers(stored);
	refresh_status();
}

void LspManager::did_change(Document& doc) {
	DocState* state = state_of(doc.editor());
	if (!state || !state->client) return;
	sync(*state);
	request_semantic_tokens(*state); // after the typing pause (DocumentManager debounces)
	// signature help / completion after a trigger character
	const TextPos pos = doc.cursor();
	const std::string_view line = doc.line(pos.line);
	if (pos.column <= 0 || pos.column > static_cast<int>(line.size())) return;
	const std::string before(1, line[static_cast<size_t>(pos.column - 1)]);
	const std::string before2 = pos.column >= 2 ? std::string(line.substr(static_cast<size_t>(pos.column - 2), 2)) : std::string();
	const auto& caps = state->client->caps();
	auto contains = [](const std::vector<std::string>& list, const std::string& s) { return std::find(list.begin(), list.end(), s) != list.end(); };
	if (caps.signature_help && (contains(caps.signature_triggers, before) || before == ")")) signature_help(true);
	if (caps.completion && (contains(caps.completion_triggers, before) || contains(caps.completion_triggers, before2)) && before != " ")
		request_completion(doc.editor(), true, 2, before);
}

void LspManager::did_save(Document& doc) {
	DocState* state = state_of(doc.editor());
	if (!state || !state->client) return;
	sync(*state);
	state->client->notify("textDocument/didSave", Json::object({ { "textDocument", text_document(*state) } }));
}

void LspManager::did_close(Document& doc) {
	const auto it = docs_.find(doc.editor());
	if (it == docs_.end()) return;
	if (it->second.client) it->second.client->notify("textDocument/didClose", Json::object({ { "textDocument", text_document(it->second) } }));
	if (completion_editor_ == doc.editor()) completion_editor_ = R_INVALID_ID;
	docs_.erase(it);
	refresh_status();
}

void LspManager::refresh_status() {
	DocumentManager& docs = app_.docs();
	auto label_of = [&](Document* doc, bool& ok) -> std::string {
		ok = false;
		if (!doc) return "";
		const auto it = docs_.find(doc->editor());
		if (it == docs_.end() || !it->second.client) {
			// a server failed for this file?
			for (const auto& client : clients_) {
				if (client->state() == ClientState::Failed && !doc->untitled() && spec_for(doc->path()) && client->spec().id == spec_for(doc->path())->id)
					return client->spec().name + ": Failed";
			}
			return "";
		}
		const LspClient& client = *it->second.client;
		switch (client.state()) {
		case ClientState::Starting: return client.spec().name + ": Starting";
		case ClientState::Ready: ok = true; return client.spec().name + ": Connected";
		case ClientState::Failed: return client.spec().name + ": Failed";
		case ClientState::Stopped: return client.spec().name + ": Stopped";
		}
		return "";
	};
	bool ok = false;
	std::string text = label_of(docs.current(), ok);
	if (!progress_.empty() && ok) text = progress_;
	app_.status_bar().set_lsp(text.empty() ? "LSP off" : text, ok);
	for (int i = 0; i < DocumentManager::kPanes; ++i) {
		const Pane& pane = docs.pane(i);
		const int index = Rtab_view_get_active(pane.tabs);
		Document* doc = index >= 0 ? docs.find_editor(Rtab_view_get_tab(pane.tabs, index)) : nullptr;
		bool pane_ok = false;
		std::string label = label_of(doc, pane_ok);
		if (doc && pane_ok) {
			int errors = 0, warnings = 0;
			const auto d = diagnostics_.find(docs_[doc->editor()].uri);
			if (d != diagnostics_.end()) {
				for (const auto& diag : d->second) (diag.severity == 'E' ? errors : warnings) += diag.severity == 'E' || diag.severity == 'W' ? 1 : 0;
			}
			label = errors || warnings ? std::format("{}  ·  {} errors, {} warnings", label, errors, warnings) : label + "  ·  no problems";
		}
		set_text(pane.state, label.empty() ? "" : (pane_ok ? "● " : "○ ") + label);
		// green only while connected; a failed server in red
		set_class(pane.state, "t-emerald", pane_ok);
		set_class(pane.state, "t-red", !pane_ok && label.ends_with("Failed"));
	}
}

// ---------------------------------------------------------------------------
//  Diagnostics
// ---------------------------------------------------------------------------

void LspManager::publish_diagnostics(LspClient& client, const Json& params) {
	const std::string& uri = params["uri"].as_string();
	const fs::path path = lsp::uri_to_path(uri);
	// columns need the lines of the file
	DocState* open = nullptr;
	for (auto& [editor, state] : docs_) {
		if (state.uri == uri) open = &state;
	}
	std::unique_ptr<lsp::LineSource> lines;
	if (open) lines = std::make_unique<DocumentLines>(*open->doc);
	else if (client.remote()) {
		// a remote file that is not open: not read from the UI thread (columns taken as they come)
		lines = std::make_unique<UnknownLines>();
	} else {
		std::string text;
		files::read(path, text);
		lines = std::make_unique<lsp::TextLines>(std::move(text));
	}
	std::vector<Diagnostic> list;
	for (const Json& d : params["diagnostics"].items()) {
		Diagnostic diag;
		const auto from = lsp::position_from_json(d["range"]["start"], *lines, client.caps().utf8);
		const auto to = lsp::position_from_json(d["range"]["end"], *lines, client.caps().utf8);
		diag.line = from.line;
		diag.column = from.column;
		diag.end_line = to.line;
		diag.end_column = to.column;
		const int severity = d["severity"].as_int(1);
		diag.severity = severity == 1 ? 'E' : severity == 2 ? 'W' : 'I';
		diag.message = d["message"].as_string();
		if (const std::string& source = d["source"].as_string(); !source.empty()) diag.message += "  (" + source + ")";
		diag.raw = std::make_shared<const Json>(d);
		list.push_back(std::move(diag));
	}
	if (list.empty()) diagnostics_.erase(uri);
	else diagnostics_[uri] = std::move(list);
	if (open) apply_markers(*open);
	// many files publish at once while indexing: one refresh
	problems_timer_.start(0.25, false, [this] {
		refresh_problems(false);
		refresh_status();
	});
}

void LspManager::apply_markers(DocState& state) {
	std::vector<Marker> markers;
	if (const auto it = diagnostics_.find(state.uri); it != diagnostics_.end()) {
		markers.reserve(it->second.size());
		for (const Diagnostic& d : it->second) {
			const RMarkerKind kind = d.severity == 'E' ? R_MARKER_ERROR : d.severity == 'W' ? R_MARKER_WARNING : R_MARKER_INFO;
			int to = d.end_line == d.line ? d.end_column : -1;
			if (to <= d.column) to = -1; // empty ranges: to the end of the line
			markers.push_back({ d.line, d.column, to, kind, d.message });
		}
	}
	state.doc->set_markers("lsp", std::move(markers));
}

void LspManager::refresh_problems(bool reveal) {
	if (!problems_) problems_ = std::make_unique<lsp::LocationPanel>(app_, "Problems");
	std::vector<lsp::Location> rows;
	for (const auto& [uri, list] : diagnostics_) {
		const fs::path path = lsp::uri_to_path(uri);
		for (const Diagnostic& d : list) {
			lsp::Location row;
			row.path = path;
			row.line = d.line;
			row.column = d.column;
			row.length = d.end_line == d.line ? std::max(0, d.end_column - d.column) : 0;
			row.text = d.message;
			row.severity = d.severity;
			rows.push_back(std::move(row));
		}
	}
	// errors first, then by file and line
	std::stable_sort(rows.begin(), rows.end(), [](const lsp::Location& a, const lsp::Location& b) {
		auto rank = [](char s) { return s == 'E' ? 0 : s == 'W' ? 1 : 2; };
		if (a.path != b.path) return a.path < b.path;
		if (rank(a.severity) != rank(b.severity)) return rank(a.severity) < rank(b.severity);
		return a.line < b.line;
	});
	problems_->set(std::move(rows), reveal);
}

// ---------------------------------------------------------------------------
//  Completion
//
//  Raven gathers proposals synchronously: the callback adds what the server
//  answered last for this word, sends a new request (debounced), and when the
//  answer comes the list is gathered again with Rtext_editor_show_completions.
// ---------------------------------------------------------------------------

void LspManager::on_completion_request(Rid editor, const char* prefix, void* user_data) {
	auto* self = static_cast<LspManager*>(user_data);
	DocState* state = self->state_of(editor);
	if (!state || !state->client || state->client->state() != ClientState::Ready || !state->client->caps().completion) return;
	const TextPos pos = state->doc->cursor();
	const std::string_view line = state->doc->line(pos.line);
	int start = std::min(pos.column, static_cast<int>(line.size()));
	while (start > 0 && is_word(line[static_cast<size_t>(start - 1)])) --start;
	if (self->completion_editor_ == editor && self->completion_line_ == pos.line && self->completion_start_ == start) {
		for (const CompletionItem& item : self->completion_items_) Rtext_editor_add_completion(editor, item.text.c_str(), item.detail.c_str());
		if (self->refreshing_completion_) return;
	}
	(void)prefix;
	if (self->refreshing_completion_) return;
	self->completion_timer_.start(0.06, false, [self, editor] { self->request_completion(editor, true, 1, ""); });
}

void LspManager::request_completion(Rid editor, bool show_when_ready, int trigger_kind, const std::string& trigger_character) {
	DocState* state = state_of(editor);
	if (!state || !state->client || state->client->state() != ClientState::Ready || !state->client->caps().completion) return;
	sync(*state);
	if (completion_request_ && completion_client_) completion_client_->cancel(completion_request_);
	const TextPos pos = state->doc->cursor();
	const std::string_view line = state->doc->line(pos.line);
	int start = std::min(pos.column, static_cast<int>(line.size()));
	while (start > 0 && is_word(line[static_cast<size_t>(start - 1)])) --start;
	Json params = position_params(*state);
	Json context = Json::object({ { "triggerKind", trigger_kind } });
	if (!trigger_character.empty()) context.set("triggerCharacter", trigger_character);
	params.set("context", std::move(context));
	completion_client_ = state->client;
	const int line_index = pos.line;
	const std::string line_text(line);
	const bool utf8 = state->client->caps().utf8;
	completion_request_ = state->client->request("textDocument/completion", std::move(params),
		[this, editor, line_index, start, show_when_ready, line_text, utf8](const Json& result, const Json& error) {
			completion_request_ = 0;
			if (!error.is_null() || !state_of(editor)) return;
			const Json& items = result.is_array() ? result : result["items"];
			std::vector<CompletionItem> list;
			list.reserve(std::min<size_t>(items.size(), 400));
			for (const Json& item : items.items()) {
				std::string text = item["textEdit"]["newText"].as_string();
				if (text.empty()) text = item["insertText"].as_string();
				if (text.empty()) text = item["label"].as_string();
				if (item["insertTextFormat"].as_int(1) == 2) text = lsp::strip_snippet(text);
				// The editor replaces only the word before the cursor. A text edit that
				// starts earlier (".length" over the "." just typed, "?.x", "->x") repeats
				// what is already there: drop that part, else "a." becomes "a..length".
				const Json& range = item["textEdit"].has("range") ? item["textEdit"]["range"] : item["textEdit"]["insert"];
				if (range.is_object() && range["start"]["line"].as_int(-1) == line_index) {
					int from = range["start"]["character"].as_int(start);
					if (!utf8) from = lsp::utf16_to_byte(line_text, from);
					from = std::clamp(from, 0, start);
					const std::string_view before = std::string_view(line_text).substr(static_cast<size_t>(from), static_cast<size_t>(start - from));
					if (!before.empty() && text.starts_with(before)) text.erase(0, before.size());
				} else if (start > 0 && !text.empty() && text.front() == line_text[static_cast<size_t>(start - 1)] &&
					(text.front() == '.' || text.front() == ':' || text.front() == '>')) {
					text.erase(0, 1); // plain insertText with the trigger character in front
				}
				// one line: the editor inserts words
				if (const size_t nl = text.find('\n'); nl != std::string::npos) text.resize(nl);
				while (!text.empty() && text.front() == ' ') text.erase(0, 1);
				if (text.empty()) continue;
				std::string detail = item["detail"].as_string();
				if (detail.empty() || detail.size() > 40) detail = kind_name(item["kind"].as_int());
				list.push_back({ std::move(text), std::move(detail) });
				if (list.size() >= 400) break;
			}
			completion_editor_ = editor;
			completion_line_ = line_index;
			completion_start_ = start;
			completion_items_ = std::move(list);
			// still on that word, in that editor: gather the list again
			DocState* state = state_of(editor);
			if (!show_when_ready || completion_items_.empty() || !state) return;
			Document* current = app_.docs().current();
			if (!current || current->editor() != editor) return;
			const TextPos now = current->cursor();
			const std::string_view text = current->line(now.line);
			int word = std::min(now.column, static_cast<int>(text.size()));
			while (word > 0 && is_word(text[static_cast<size_t>(word - 1)])) --word;
			if (now.line != line_index || word != start) return;
			refreshing_completion_ = true;
			Rtext_editor_show_completions(editor);
			refreshing_completion_ = false;
		});
}

// ---------------------------------------------------------------------------
//  Hover, signature help
// ---------------------------------------------------------------------------

void LspManager::show_popup(const std::string& markdown) {
	if (popup_ == R_INVALID_ID) {
		static const char xml[] =
			R"(<Border Class="overlay" Padding="12" MaxWidth="620">
				<ScrollBox MaxHeight="360"><Label Name="lsp.hover.text" Markdown="true" Wrap="true" Selectable="true"/></ScrollBox>
			</Border>)";
		popup_ = Rwidget_create_from_xml(xml, sizeof(xml) - 1);
		popup_label_ = Rwidget_find(popup_, "lsp.hover.text");
		popup_drag_ = std::make_unique<Draggable>(Draggable::Kind::Popup, popup_, std::initializer_list<Rid>{ popup_ });
	}
	if (popup_ == R_INVALID_ID) {
		app_.status("{}", markdown.substr(0, 300));
		return;
	}
	Rlabel_set_text(popup_label_, markdown.c_str());
	float x = 200, y = 160, w = 0, h = 0;
	if (Document* doc = app_.docs().current()) {
		Rwidget_get_rect(doc->editor(), &x, &y, &w, &h);
		x += 60;
		y += 40;
	}
	if (Rpopup_is_open(popup_)) Rpopup_close(popup_, 0);
	Rpopup_open(app_.window(), popup_, x, y, nullptr, nullptr);
}

void LspManager::hover() {
	DocState* state = current_state();
	if (!state || !state->client->caps().hover) return;
	sync(*state);
	state->client->request("textDocument/hover", position_params(*state), [this](const Json& result, const Json&) {
		const std::string text = lsp::hover_text(result["contents"]);
		if (text.empty()) {
			app_.status("No information here.");
			return;
		}
		show_popup(text);
	});
}

void LspManager::signature_help(bool quiet) {
	DocState* state = current_state();
	if (!state || !state->client->caps().signature_help) return;
	sync(*state);
	state->client->request("textDocument/signatureHelp", position_params(*state), [this, quiet](const Json& result, const Json&) {
		const Json& signatures = result["signatures"];
		if (signatures.size() == 0) {
			if (!quiet) app_.status("No signature here.");
			return;
		}
		const size_t active = static_cast<size_t>(std::max(0, result["activeSignature"].as_int()));
		const Json& sig = signatures[std::min(active, signatures.size() - 1)];
		std::string label = sig["label"].as_string();
		// mark the active parameter
		const int param = sig.has("activeParameter") ? sig["activeParameter"].as_int() : result["activeParameter"].as_int(-1);
		if (param >= 0 && static_cast<size_t>(param) < sig["parameters"].size()) {
			const Json& p = sig["parameters"][static_cast<size_t>(param)]["label"];
			std::string name = p.is_string() ? p.as_string() : std::string();
			if (p.is_array() && p.size() == 2) {
				const size_t a = static_cast<size_t>(p[0].as_int()), b = static_cast<size_t>(p[1].as_int());
				if (a <= b && b <= label.size()) name = label.substr(a, b - a);
			}
			if (const size_t at = name.empty() ? std::string::npos : label.find(name); at != std::string::npos)
				label = label.substr(0, at) + "‹" + name + "›" + label.substr(at + name.size());
		}
		app_.status("{}", label);
	});
}

// ---------------------------------------------------------------------------
//  Navigation and lists
// ---------------------------------------------------------------------------

// Location | Location[] | LocationLink[] -> one opens, several are listed.
void LspManager::peek(const std::string& title, const std::string& subject, std::vector<lsp::Location> locations) {
	if (!peek_) peek_ = std::make_unique<lsp::LocationPeek>(app_);
	peek_->show(title, subject, std::move(locations));
}

void LspManager::show_locations(const Json& result, const std::string& label, bool open_single) {
	// what the list is about: the word under the cursor
	std::string subject;
	if (Document* doc = app_.docs().current()) {
		const TextPos pos = doc->cursor();
		const std::string_view line = doc->line(pos.line);
		int a = std::min(pos.column, static_cast<int>(line.size())), b = a;
		while (a > 0 && is_word(line[static_cast<size_t>(a - 1)])) --a;
		while (b < static_cast<int>(line.size()) && is_word(line[static_cast<size_t>(b)])) ++b;
		subject = std::string(line.substr(static_cast<size_t>(a), static_cast<size_t>(b - a)));
	}
	struct Raw {
		fs::path path;
		Json start, end;
	};
	std::vector<Raw> raws;
	auto add = [&](const Json& l) {
		if (l.has("targetUri")) raws.push_back({ lsp::uri_to_path(l["targetUri"].as_string()), l["targetSelectionRange"]["start"], l["targetSelectionRange"]["end"] });
		else if (l.has("uri")) raws.push_back({ lsp::uri_to_path(l["uri"].as_string()), l["range"]["start"], l["range"]["end"] });
	};
	if (result.is_array()) {
		for (const Json& l : result.items()) add(l);
	} else if (result.is_object()) {
		add(result);
	}
	if (raws.empty()) {
		app_.status("No {} found.", label);
		return;
	}
	const bool utf8 = [&] {
		DocState* state = current_state();
		return state && state->client->caps().utf8;
	}();
	// texts of the open files are copied: the rest is read on a worker thread
	auto open_texts = std::make_shared<std::map<std::string, std::string>>();
	for (const Raw& r : raws) {
		if (Document* doc = app_.docs().find_path(r.path)) (*open_texts)[files::generic(r.path)] = std::string(doc->text());
	}
	auto shared = std::make_shared<std::vector<Raw>>(std::move(raws));
	run_async([this, shared, open_texts, utf8, label, open_single, subject] {
		std::map<std::string, std::shared_ptr<lsp::TextLines>> cache;
		auto rows = std::make_shared<std::vector<lsp::Location>>();
		for (const Raw& r : *shared) {
			const std::string key = files::generic(r.path);
			auto& lines = cache[key];
			if (!lines) {
				std::string text;
				if (const auto it = open_texts->find(key); it != open_texts->end()) text = it->second;
				else files::read(r.path, text);
				lines = std::make_shared<lsp::TextLines>(std::move(text));
			}
			auto from = lsp::position_from_json(r.start, *lines, utf8);
			const auto to = lsp::position_from_json(r.end, *lines, utf8);
			lsp::Location row;
			row.path = r.path;
			row.length = to.line == from.line ? std::max(0, to.column - from.column) : 0;
			// a file the server indexed before it was edited: the place moved with its lines
			if (!subject.empty()) {
				const lsp::LineColumn settled = lsp::settle_on_word(*lines, from, subject);
				if (settled.line != from.line || settled.column != from.column) row.length = static_cast<int>(subject.size());
				from = settled;
			}
			row.line = from.line;
			row.column = from.column;
			row.text = std::string(lines->line(from.line));
			rows->push_back(std::move(row));
		}
		post_ui([this, rows, label, open_single, subject] {
			if (rows->size() == 1 && open_single) {
				const lsp::Location& l = rows->front();
				app_.docs().open_at(l.path, { l.line, l.column }, l.length);
				return;
			}
			const std::string title = lsp::locations_title(label, rows->size());
			std::string lower_title = title;
			if (!lower_title.empty()) lower_title[0] = static_cast<char>(std::tolower(static_cast<unsigned char>(lower_title[0])));
			app_.status("{} {}.", rows->size(), lower_title);
			peek(title, subject, std::move(*rows));
		});
	});
}

bool LspManager::navigate(const char* method, const char* label) {
	DocState* state = current_state();
	if (!state) return false;
	sync(*state);
	state->client->request(method, position_params(*state), [this, label = std::string(label)](const Json& result, const Json& error) {
		if (!error.is_null()) {
			app_.status("{}: {}", label, error["message"].as_string());
			return;
		}
		show_locations(result, label, true);
	});
	return true;
}

bool LspManager::goto_definition() {
	DocState* state = current_state();
	if (!state || !state->client->caps().definition) return false;
	sync(*state);
	// as IntelliJ: on a use, one definition opens, several (overloads, implementations) are listed
	// in the peek sheet; on the declaration itself (Cmd+click on `fn create_commit`): its references
	const fs::path here = state->doc->path();
	const TextPos pos = state->doc->cursor();
	const std::string line_text(state->doc->line(pos.line));
	const bool utf8 = state->client->caps().utf8;
	state->client->request("textDocument/definition", position_params(*state),
		[this, here, pos, line_text, utf8](const Json& result, const Json& error) {
			if (!error.is_null()) {
				app_.status("definition: {}", error["message"].as_string());
				return;
			}
			if (lsp::definition_is_here(result, here, pos.line, pos.column, line_text, utf8)) {
				if (!references()) app_.status("This is the definition.");
				return;
			}
			// nothing (a server still indexing, a symbol it does not know): the editor's own guess
			const bool none = result.is_null() || (result.is_array() && result.size() == 0);
			if (none) {
				app_.outline().guess_definition();
				return;
			}
			show_locations(result, "definition", true);
		});
	return true;
}

bool LspManager::references() {
	DocState* state = current_state();
	if (!state || !state->client->caps().references) return false;
	sync(*state);
	Json params = position_params(*state);
	params.set("context", Json::object({ { "includeDeclaration", true } }));
	state->client->request("textDocument/references", std::move(params), [this](const Json& result, const Json&) {
		show_locations(result, "references", false);
	});
	return true;
}

void LspManager::document_symbols() {
	DocState* state = current_state();
	if (!state || !state->client->caps().document_symbol) return;
	sync(*state);
	const fs::path path = state->doc->path();
	const bool utf8 = state->client->caps().utf8;
	Rid editor = state->doc->editor();
	state->client->request("textDocument/documentSymbol", Json::object({ { "textDocument", text_document(*state) } }),
		[this, path, utf8, editor](const Json& result, const Json&) {
			DocState* s = state_of(editor);
			if (!s) return;
			DocumentLines lines(*s->doc);
			std::vector<lsp::Location> rows;
			std::function<void(const Json&, const std::string&)> walk = [&](const Json& list, const std::string& prefix) {
				for (const Json& sym : list.items()) {
					const Json& range = sym.has("selectionRange") ? sym["selectionRange"] : sym["location"]["range"];
					const auto from = lsp::position_from_json(range["start"], lines, utf8);
					lsp::Location row;
					row.path = path;
					row.line = from.line;
					row.column = from.column;
					row.length = static_cast<int>(sym["name"].as_string().size());
					row.text = std::format("{}{}  ·  {}", prefix, sym["name"].as_string(), symbol_kind_name(sym["kind"].as_int()));
					rows.push_back(std::move(row));
					walk(sym["children"], prefix + sym["name"].as_string() + ".");
				}
			};
			walk(result, "");
			peek("Symbols", app_.docs().current() ? app_.docs().current()->name() : std::string(), std::move(rows));
		});
}

void LspManager::workspace_symbols() {
	DocState* state = current_state();
	if (!state || !state->client->caps().workspace_symbol) return;
	std::string word;
	if (Document* doc = state->doc) word = doc->selected_text();
	const auto query = prompt_text(app_.window(), "Workspace symbols", "Name or part of a name", word);
	if (!query) return;
	state = current_state();
	if (!state) return;
	state->client->request("workspace/symbol", Json::object({ { "query", *query } }), [this](const Json& result, const Json&) {
		Json locations = Json::array();
		for (const Json& sym : result.items()) {
			if (sym["location"].has("range")) locations.push(sym["location"]);
		}
		show_locations(locations, "symbols", false);
	});
}

// ---------------------------------------------------------------------------
//  Edits: rename, format, code actions, workspace edits
// ---------------------------------------------------------------------------

void LspManager::apply_edits_to_document(Document& doc, const Json& edits, bool utf8) {
	if (edits.size() == 0) return;
	DocumentLines lines(doc);
	std::vector<lsp::TextEdit> list = lsp::edits_from_json(edits, lines, utf8);
	const std::string old_text(doc.text());
	const lsp::TextLines old_lines(old_text);
	const std::string new_text = lsp::apply_edits(old_lines, std::move(list));
	if (new_text == old_text) return;
	// one replacement of the span that differs: one undo step, the rest untouched
	size_t prefix = 0;
	while (prefix < old_text.size() && prefix < new_text.size() && old_text[prefix] == new_text[prefix]) ++prefix;
	size_t suffix = 0;
	while (suffix < old_text.size() - prefix && suffix < new_text.size() - prefix &&
		old_text[old_text.size() - 1 - suffix] == new_text[new_text.size() - 1 - suffix]) ++suffix;
	auto to_pos = [&](size_t offset) {
		TextPos pos;
		size_t line_start = 0;
		for (size_t i = 0; i < offset; ++i) {
			if (old_text[i] == '\n') {
				++pos.line;
				line_start = i + 1;
			}
		}
		pos.column = static_cast<int>(offset - line_start);
		return pos;
	};
	const TextPos cursor = doc.cursor();
	doc.replace({ to_pos(prefix), to_pos(old_text.size() - suffix) }, std::string_view(new_text).substr(prefix, new_text.size() - prefix - suffix));
	doc.set_cursor({ std::min(cursor.line, doc.line_count() - 1), cursor.column });
}

void LspManager::apply_workspace_edit(const Json& edit, const LspClient& client) {
	const bool utf8 = client.caps().utf8;
	std::vector<std::pair<std::string, const Json*>> per_file;
	for (const auto& [uri, edits] : edit["changes"].members()) per_file.emplace_back(uri, &edits);
	for (const Json& change : edit["documentChanges"].items()) {
		if (change.has("textDocument")) per_file.emplace_back(change["textDocument"]["uri"].as_string(), &change["edits"]);
	}
	int files_changed = 0, edits_count = 0;
	for (const auto& [uri, edits] : per_file) {
		const fs::path path = lsp::uri_to_path(uri);
		edits_count += static_cast<int>(edits->size());
		if (Document* doc = app_.docs().find_path(path)) {
			apply_edits_to_document(*doc, *edits, utf8);
		} else if (is_remote_cwd(path)) {
			// a remote file that is not open: read, edited and written there on a worker
			run_async([path, edits = *edits, utf8] {
				std::string text;
				if (!files::read(path, text)) return;
				const lsp::TextLines lines(std::move(text));
				files::write(path, lsp::apply_edits(lines, lsp::edits_from_json(edits, lines, utf8)));
			});
		} else {
			std::string text;
			if (!files::read(path, text)) continue;
			const lsp::TextLines lines(std::move(text));
			const std::string updated = lsp::apply_edits(lines, lsp::edits_from_json(*edits, lines, utf8));
			files::write(path, updated);
		}
		++files_changed;
	}
	app_.status("{} edits in {} files.", edits_count, files_changed);
}

void LspManager::rename() {
	DocState* state = current_state();
	if (!state || !state->client->caps().rename) return;
	const TextPos pos = state->doc->cursor();
	const std::string_view line = state->doc->line(pos.line);
	int a = std::min(pos.column, static_cast<int>(line.size())), b = a;
	while (a > 0 && is_word(line[static_cast<size_t>(a - 1)])) --a;
	while (b < static_cast<int>(line.size()) && is_word(line[static_cast<size_t>(b)])) ++b;
	const std::string word(line.substr(static_cast<size_t>(a), static_cast<size_t>(b - a)));
	if (word.empty()) return;
	const auto name = prompt_text(app_.window(), "Rename symbol", "New name for " + word, word);
	if (!name || name->empty() || *name == word) return;
	state = current_state();
	if (!state) return;
	sync(*state);
	Json params = position_params(*state);
	params.set("newName", *name);
	std::weak_ptr<LspClient> weak = state->client;
	state->client->request("textDocument/rename", std::move(params), [this, weak](const Json& result, const Json& error) {
		auto client = weak.lock();
		if (!error.is_null() || !client) {
			app_.status("Rename: {}", error["message"].as_string());
			return;
		}
		apply_workspace_edit(result, *client);
	});
}

void LspManager::will_rename(const fs::path& from, const fs::path& to, std::function<void(bool)> done) {
	struct Pending {
		int waiting = 0;
		bool finished = false, handled = false;
		std::function<void(bool)> done;
		Timer timeout;
	};
	auto pending = std::make_shared<Pending>();
	pending->done = std::move(done);
	auto finish = [pending] {
		if (pending->finished) return;
		pending->finished = true;
		pending->timeout.cancel();
		auto callback = std::move(pending->done);
		const bool handled = pending->handled;
		post_ui([callback = std::move(callback), handled] { callback(handled); });
	};
	const std::string from_s = files::generic(from);
	Json params = Json::object({ { "files", Json::array({ Json::object({ { "oldUri", lsp::path_to_uri(from) }, { "newUri", lsp::path_to_uri(to) } }) }) } });
	for (const auto& client : clients_) {
		if (client->state() != lsp::ClientState::Ready || !client->caps().will_rename_files) continue;
		const std::string root = files::generic(client->root());
		if (from_s.compare(0, root.size(), root) != 0) continue; // not this server's project
		++pending->waiting;
		std::weak_ptr<lsp::LspClient> weak = client;
		client->request("workspace/willRenameFiles", params, [this, pending, weak, finish](const Json& result, const Json& error) {
			auto c = weak.lock();
			if (c && error.is_null() && result.is_object() && !pending->finished) {
				apply_workspace_edit(result, *c);
				pending->handled = true;
			}
			if (--pending->waiting == 0) finish();
		});
	}
	if (pending->waiting == 0) {
		finish();
		return;
	}
	// a slow server does not hold the rename back
	pending->timeout.start(3.0, false, finish);
}

void LspManager::did_rename(const fs::path& from, const fs::path& to) {
	const std::string from_s = files::generic(from);
	Json params = Json::object({ { "files", Json::array({ Json::object({ { "oldUri", lsp::path_to_uri(from) }, { "newUri", lsp::path_to_uri(to) } }) }) } });
	for (const auto& client : clients_) {
		if (client->state() != lsp::ClientState::Ready || !client->caps().did_rename_files) continue;
		const std::string root = files::generic(client->root());
		if (from_s.compare(0, root.size(), root) == 0) client->notify("workspace/didRenameFiles", params);
	}
}

void LspManager::rename_symbol() {
	if (DocState* state = current_state(); state && state->client->caps().rename) {
		rename();
		return;
	}
	// no server that renames: whole-word replace in this file, one undo step
	Document* doc = app_.docs().current();
	if (!doc) return;
	const TextPos pos = doc->cursor();
	const std::string_view line = doc->line(pos.line);
	int a = std::min(pos.column, static_cast<int>(line.size())), b = a;
	while (a > 0 && is_word(line[static_cast<size_t>(a - 1)])) --a;
	while (b < static_cast<int>(line.size()) && is_word(line[static_cast<size_t>(b)])) ++b;
	const std::string word(line.substr(static_cast<size_t>(a), static_cast<size_t>(b - a)));
	if (word.empty()) {
		app_.status("No symbol under the cursor.");
		return;
	}
	const auto name = prompt_text(app_.window(), "Rename in this file", "No language server for this file: every whole-word \"" + word + "\" here is renamed", word);
	if (!name || name->empty() || *name == word) return;
	const std::string text(doc->text());
	std::string out;
	out.reserve(text.size());
	int count = 0;
	size_t at = 0;
	while (true) {
		const size_t hit = text.find(word, at);
		if (hit == std::string::npos) break;
		const size_t end = hit + word.size();
		const bool whole = (hit == 0 || !is_word(text[hit - 1])) && (end >= text.size() || !is_word(text[end]));
		out.append(text, at, hit - at);
		out += whole ? *name : word;
		count += whole ? 1 : 0;
		at = end;
	}
	out.append(text, at, std::string::npos);
	if (count == 0) return;
	Rtext_editor_select_all(doc->editor());
	doc->insert(out); // as typed: one step of undo
	doc->set_cursor(pos);
	app_.status("Renamed {} use{} of {} in this file (no language server: other files unchanged)", count, count == 1 ? "" : "s", word);
}

void LspManager::format() {
	DocState* state = current_state();
	if (!state || !state->client->caps().formatting) return;
	sync(*state);
	const Rid editor = state->doc->editor();
	const bool utf8 = state->client->caps().utf8;
	state->client->request("textDocument/formatting",
		Json::object({ { "textDocument", text_document(*state) },
			{ "options", Json::object({ { "tabSize", app_.config().tab_size }, { "insertSpaces", app_.config().use_spaces } }) } }),
		[this, editor, utf8](const Json& result, const Json& error) {
			DocState* s = state_of(editor);
			if (!s || !error.is_null()) return;
			apply_edits_to_document(*s->doc, result, utf8);
			app_.status("Formatted.");
		});
}

bool LspManager::format_document(Document& doc, std::function<void()> done) {
	const auto it = docs_.find(doc.editor());
	if (it == docs_.end() || !it->second.client || it->second.client->state() != lsp::ClientState::Ready ||
		!it->second.client->caps().formatting) return false;
	DocState& state = it->second;
	sync(state);
	const Rid editor = doc.editor();
	const bool utf8 = state.client->caps().utf8;
	// a server that does not answer does not hold the save: done after 1.5 s at most
	auto finished = std::make_shared<bool>(false);
	auto finish = [finished, done] {
		if (std::exchange(*finished, true)) return;
		done();
	};
	auto timer = std::make_shared<Timer>();
	timer->start(1.5, false, [finish, timer] { finish(); });
	state.client->request("textDocument/formatting",
		Json::object({ { "textDocument", text_document(state) },
			{ "options", Json::object({ { "tabSize", app_.config().tab_size }, { "insertSpaces", app_.config().use_spaces } }) } }),
		[this, editor, utf8, finish, timer](const Json& result, const Json& error) {
			timer->cancel();
			if (DocState* s = state_of(editor); s && error.is_null() && result.is_array()) apply_edits_to_document(*s->doc, result, utf8);
			finish();
		});
	return true;
}

void LspManager::code_actions() {
	DocState* state = current_state();
	if (!state || !state->client->caps().code_action) return;
	sync(*state);
	TextRange range;
	if (!state->doc->selection(range)) range.from = range.to = state->doc->cursor();
	const bool utf8 = state->client->caps().utf8;
	Json diagnostics = Json::array();
	if (const auto it = diagnostics_.find(state->uri); it != diagnostics_.end()) {
		for (const Diagnostic& d : it->second) {
			if (d.line <= range.to.line && d.end_line >= range.from.line) diagnostics.push(*d.raw);
		}
	}
	Json params = Json::object({
		{ "textDocument", text_document(*state) },
		{ "range", Json::object({ { "start", lsp::position_to_json(range.from.line, range.from.column, state->doc->line(range.from.line), utf8) },
					   { "end", lsp::position_to_json(range.to.line, range.to.column, state->doc->line(range.to.line), utf8) } }) },
		{ "context", Json::object({ { "diagnostics", std::move(diagnostics) } }) },
	});
	actions_client_ = state->client;
	state->client->request("textDocument/codeAction", std::move(params), [this](const Json& result, const Json&) {
		actions_.clear();
		for (const Json& action : result.items()) actions_.push_back(std::make_shared<const Json>(action));
		if (actions_.empty()) {
			app_.status("No code actions here.");
			return;
		}
		if (actions_popup_ == R_INVALID_ID) {
			static const char xml[] =
				R"(<Border Class="overlay" Padding="8" Width="460">
					<VBox Spacing="6"><Label Class="section">CODE ACTIONS</Label><ListView Name="lsp.actions" Height="220"/></VBox>
				</Border>)";
			actions_popup_ = Rwidget_create_from_xml(xml, sizeof(xml) - 1);
			actions_list_ = Rwidget_find(actions_popup_, "lsp.actions");
			actions_drag_ = std::make_unique<Draggable>(Draggable::Kind::Popup, actions_popup_, std::initializer_list<Rid>{ actions_popup_ });
			Rlist_view_set_activated_callback(actions_list_, [](Rid, int index, void* user_data) {
				auto* self = static_cast<LspManager*>(user_data);
				Rpopup_close(self->actions_popup_, 0);
				if (index < 0 || static_cast<size_t>(index) >= self->actions_.size() || !self->actions_client_) return;
				const Json& action = *self->actions_[static_cast<size_t>(index)];
				if (action.has("edit")) self->apply_workspace_edit(action["edit"], *self->actions_client_);
				const Json& command = action["command"].is_object() ? action["command"] : action;
				if (command["command"].is_string())
					self->actions_client_->request("workspace/executeCommand",
						Json::object({ { "command", command["command"] }, { "arguments", command["arguments"] } }), nullptr);
			}, this);
		}
		Rlist_view_clear_items(actions_list_);
		for (const auto& action : actions_) Rlist_view_add_item(actions_list_, (*action)["title"].as_string().c_str());
		Rlist_view_set_selected(actions_list_, 0);
		float x = 200, y = 160, w = 0, h = 0;
		if (Document* doc = app_.docs().current()) {
			Rwidget_get_rect(doc->editor(), &x, &y, &w, &h);
			x += 60;
			y += 40;
		}
		Rpopup_open(app_.window(), actions_popup_, x, y, nullptr, nullptr);
		Rwidget_focus(actions_list_);
	});
}

// ---------------------------------------------------------------------------
//  Log
// ---------------------------------------------------------------------------

void LspManager::show_log() {
	std::string text;
	for (const auto& client : clients_) {
		text += std::format("── {} · {} · {}\n", client->spec().name, files::generic(client->root()),
			client->state() == ClientState::Ready ? "ready" : client->state() == ClientState::Starting ? "starting"
				: client->state() == ClientState::Failed ? "failed" : "stopped");
		for (const auto& line : client->log()) text += line + "\n";
		// the tail of what the server wrote on stderr
		std::string err;
		if (files::read(client->stderr_log(), err) && !err.empty()) {
			if (err.size() > 16384) err = "…" + err.substr(err.size() - 16384);
			text += "── stderr (" + files::generic(client->stderr_log()) + ")\n" + err + "\n";
		}
		text += "\n";
	}
	if (text.empty()) text = "No language server is running.\n\nServers come from [[lsp.servers]] in editor.toml, or are found in PATH:\nclangd, ols, rust-analyzer, gopls, pyright-langserver, pylsp, typescript-language-server, zls.\n";
	if (log_editor_ == R_INVALID_ID) {
		log_editor_ = Rtext_editor_create(nullptr);
		Rtext_editor_set_read_only(log_editor_, R_TRUE);
		Rwidget_set_destroy_callback(log_editor_, [](Rid, void* user_data) { static_cast<LspManager*>(user_data)->log_editor_ = R_INVALID_ID; }, this);
		if (app_.code_font() != R_INVALID_ID) Rtext_editor_set_font(log_editor_, app_.code_font(), app_.config().font_size);
		// its ✕ hides the tab; the next "LSP: Show Log" puts it back
		app_.layout().bottom().keep(log_editor_, "LSP Log");
	}
	Rtext_editor_set_text(log_editor_, text.c_str());
	app_.layout().bottom().show(log_editor_);
}

bool LspManager::supports(const std::function<bool(const LspClient&)>& test) const {
	Document* doc = app_.docs().current();
	if (!doc) return false;
	const auto it = docs_.find(doc->editor());
	return it != docs_.end() && it->second.client && it->second.client->state() == ClientState::Ready && test(*it->second.client);
}

// ---------------------------------------------------------------------------
//  Commands
// ---------------------------------------------------------------------------

void LspManager::init() {
	// another project: its servers start for its files; the old ones end, their problems go
	app_.workspace().on_changed([this](bool switched) {
		if (!switched) return;
		stop_all();
		std::erase_if(clients_, [this](const std::shared_ptr<lsp::LspClient>& client) {
			for (const auto& [editor, state] : docs_) {
				if (state.client == client) return false; // still serving an open file
			}
			return true;
		});
		failed_.clear();
		diagnostics_.clear();
		refresh_problems(false);
		refresh_status();
	});
	auto& c = app_.commands();
	auto cap = [this](bool lsp::ServerCaps::*field) {
		return [this, field] { return supports([field](const LspClient& client) { return client.caps().*field; }); };
	};
	using Caps = lsp::ServerCaps;
	c.add("lsp.problems", "Problems", "Mod+Shift+M", [this] { refresh_problems(true); });
	c.add("lsp.hover", "LSP: Show Hover", "Mod+Shift+H", [this] { hover(); }, cap(&Caps::hover));
	c.add("lsp.signature", "LSP: Signature Help", "Mod+Shift+Space", [this] { signature_help(false); }, cap(&Caps::signature_help));
	c.add("lsp.definition", "LSP: Go to Definition", "", [this] { goto_definition(); }, cap(&Caps::definition));
	c.add("lsp.declaration", "LSP: Go to Declaration", "", [this] { navigate("textDocument/declaration", "declaration"); }, cap(&Caps::declaration));
	c.add("lsp.implementation", "LSP: Go to Implementation", "Mod+F12", [this] { navigate("textDocument/implementation", "implementations"); }, cap(&Caps::implementation));
	c.add("lsp.type_definition", "LSP: Go to Type Definition", "Mod+Shift+F12", [this] { navigate("textDocument/typeDefinition", "type definition"); }, cap(&Caps::type_definition));
	c.add("lsp.references", "LSP: Find References", "Mod+I", [this] { references(); }, cap(&Caps::references));
	c.add("lsp.document_symbols", "LSP: Symbols in File", "", [this] { document_symbols(); }, cap(&Caps::document_symbol));
	c.add("lsp.workspace_symbols", "LSP: Workspace Symbols", "Mod+T", [this] { workspace_symbols(); }, cap(&Caps::workspace_symbol));
	c.add("lsp.rename", "Rename Symbol", "F2", [this] { rename_symbol(); });
	c.add("lsp.format", "LSP: Format Document", "Mod+Shift+I", [this] { format(); }, cap(&Caps::formatting));
	c.add("lsp.code_actions", "LSP: Code Actions", "Mod+.", [this] { code_actions(); }, cap(&Caps::code_action));
	c.add("lsp.complete", "LSP: Trigger Completion", "", [this] {
		if (Document* doc = app_.docs().current()) request_completion(doc->editor(), true, 1, "");
	}, cap(&Caps::completion));
	c.add("lsp.restart", "LSP: Restart Server", "", [this] { restart_current(); });
	c.add("lsp.stop", "LSP: Stop Servers", "", [this] {
		stop_all();
		refresh_status();
		app_.status("Language servers stopped.");
	});
	c.add("lsp.log", "LSP: Show Log", "", [this] { show_log(); });
	refresh_status();
}

} // namespace ed
