#include "app/clone_sheet.hpp"

#include "app/editor_app.hpp"
#include "board/jobs.hpp"
#include "ci/ci_cli.hpp"
#include "session/sessions.hpp"
#include "core/files.hpp"
#include "core/json.hpp"
#include "core/modal_panel.hpp"
#include "core/rich_list.hpp"
#include "core/toast.hpp"
#include "remote/host.hpp"
#include "remote/remote_ui.hpp"
#include "remote/target.hpp"
#include "workspace/workspace.hpp"

#include <algorithm>
#include <cstdio>
#include <ctime>
#include <format>

namespace ed {

namespace {

fs::path prefs_path() { return files::config_dir() / "clone.json"; }

// "~/dev" for a folder under the home folder (this computer's)
std::string shown(const fs::path& path) {
	const std::string p = files::generic(path), home = files::generic(files::home());
	if (files::is_remote(path)) return p;
	if (!home.empty() && p == home) return "~";
	if (!home.empty() && p.size() > home.size() && p.compare(0, home.size(), home) == 0 && p[home.size()] == '/') return "~" + p.substr(home.size());
	return p;
}

std::string percent_label(const clone::Progress& p) { return std::format("{}%", static_cast<int>(p.fraction * 100.0 + 0.5)); }

std::string progress_line(const clone::Progress& p) {
	std::string line = p.phase.empty() ? std::string("Cloning") : p.phase;
	if (p.percent >= 0) line += std::format(" {}%", p.percent);
	if (!p.detail.empty()) line += " \xC2\xB7 " + p.detail;
	return line;
}

} // namespace

CloneSheet::CloneSheet(EditorApp& app) : Module(app) {}
CloneSheet::~CloneSheet() { *alive_ = false; }

void CloneSheet::init() {
	load_prefs();
	CommandRegistry& c = app_.commands();
	c.add("git.clone", "Git: Clone Repository\xE2\x80\xA6 (a URL, or yours on GitHub / GitLab)", "", [this] { open(); });
	c.add("workspace.new_from_git", "Workspace: New from Git\xE2\x80\xA6 (clone a repository and open it)", "", [this] {
		Request r;
		r.title = "New Workspace from Git";
		r.after = After::Open;
		open(std::move(r));
	});
	// tests and screenshots (hidden: no title)
	for (const char* what : { "github", "gitlab", "start", "cancel", "dump", "pick:1", "pick:2" })
		c.add(std::string("debug:clone-") + what, "", "", [this, w = std::string(what)] { test(w); });
	c.add("debug:clone-url-local", "", "", [this] {
		// the URL in $ODIN_CLONE_TEST_URL (a local bare repository in tests)
		const char* u = std::getenv("ODIN_CLONE_TEST_URL");
		test(std::string("url:") + (u ? u : ""));
	});
}

void CloneSheet::shutdown() {
	*alive_ = false;
	search_timer_.cancel();
	branch_timer_.cancel();
	if (job_) job_->cancel();
}

std::string CloneSheet::text_of(Rid input) const {
	if (input == R_INVALID_ID) return {};
	const char* raw = Rtext_input_get_text(input);
	std::string s = raw ? raw : "";
	while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back()))) s.pop_back();
	while (!s.empty() && std::isspace(static_cast<unsigned char>(s.front()))) s.erase(0, 1);
	return s;
}

void CloneSheet::set_input(Rid input, const std::string& text) {
	if (input == R_INVALID_ID) return;
	filling_ = true;
	Rtext_input_set_text(input, text.c_str());
	filling_ = false;
}

// ---------------------------------------------------------------------------
//  remembered: "Clone into" per target, the switches
// ---------------------------------------------------------------------------

void CloneSheet::load_prefs() {
	std::string text;
	if (!files::read(prefs_path(), text)) return;
	const auto j = Json::parse(text);
	if (!j) return;
	for (const auto& [key, value] : (*j)["parents"].members())
		if (value.is_string() && !value.as_string().empty()) parents_.emplace_back(key, value.as_string());
	shallow_default_ = (*j)["shallow"].as_bool();
	submodules_default_ = (*j)["submodules"].as_bool();
}

void CloneSheet::save_prefs() const {
	Json parents = Json::object();
	for (const auto& [key, value] : parents_) parents.set(key, Json(value));
	Json j = Json::object();
	j.set("parents", std::move(parents));
	j.set("shallow", Json(shallow_default_));
	j.set("submodules", Json(submodules_default_));
	std::error_code error;
	fs::create_directories(prefs_path().parent_path(), error);
	files::write(prefs_path(), j.dump());
}

fs::path CloneSheet::default_parent(const std::string& key) const {
	for (const auto& [k, v] : parents_)
		if (k == key) return fs::path(v);
	const Workspace& ws = app_.workspace();
	if (!key.empty()) {
		// the workspace's own remote folder: beside it
		if (ws.has_folder() && files::remote_base(files::generic(ws.current_root())) == key) {
			const std::string root = files::remote_canonical(files::generic(ws.current_root()));
			const size_t slash = root.find_last_of('/');
			if (slash != std::string::npos && slash > key.size()) return fs::path(root.substr(0, slash));
		}
		if (const auto host = remote::host_by_key(key)) {
			if (const std::string home = host->home(); !home.empty()) return fs::path(key + home);
		}
		return fs::path(key + "/");
	}
	// this computer: the usual places for repositories, else the home folder
	std::error_code error;
	for (const char* name : { "dev", "Developer", "src", "code", "projects", "git" })
		if (fs::is_directory(files::home() / name, error)) return files::home() / name;
	return files::home();
}

std::string CloneSheet::target_key() const { return files::remote_base(text_of(parent_)); }

fs::path CloneSheet::parent_path() const {
	std::string p = text_of(parent_);
	if (p.empty()) return {};
	if (files::is_remote(fs::path(p))) return fs::path(files::remote_canonical(p));
	if (p == "~") return files::home();
	if (p.starts_with("~/")) return files::home() / p.substr(2);
	return fs::path(p);
}

fs::path CloneSheet::destination() const {
	const fs::path parent = parent_path();
	const std::string name = text_of(name_);
	if (parent.empty() || name.empty()) return {};
	if (files::is_remote(parent)) {
		std::string base = files::generic(parent);
		while (base.size() > 1 && base.back() == '/') base.pop_back();
		return fs::path(base + "/" + name);
	}
	return parent / name;
}

// ---------------------------------------------------------------------------
//  the sheet
// ---------------------------------------------------------------------------

bool CloneSheet::build() {
	if (modal_) return root_ != R_INVALID_ID;
	const Rid find = app_.widget("findwidget");
	const Rid overlay = find != R_INVALID_ID ? Rwidget_get_parent(find) : R_INVALID_ID;
	if (overlay == R_INVALID_ID) return false;
	modal_ = std::make_unique<ModalPanel>(overlay, files::generic(app_.ui_dir()), "Clone a Repository", "git", "clone.content");
	modal_->set_size_policy("clone", 0.5f, 0.76f);
	root_ = Rwidget_create_from_xml_file(files::generic(app_.ui_dir() / "panels" / "clone_sheet.xml").c_str());
	if (root_ == R_INVALID_ID) return false;
	Rwidget_add_child(modal_->content(), root_);
	Rslot_set_fill(root_, 1.0f);
	auto w = [this](const char* name) { return find_widget(root_, name); };
	tab_url_ = w("clone.tab.url");
	tab_github_ = w("clone.tab.github");
	tab_gitlab_ = w("clone.tab.gitlab");
	where_ = w("clone.where");
	url_page_ = w("clone.url.page");
	url_ = w("clone.url");
	url_hint_ = w("clone.url.hint");
	list_page_ = w("clone.list.page");
	search_ = w("clone.search");
	owner_ = w("clone.owner");
	list_status_ = w("clone.list.status");
	parent_ = w("clone.parent");
	browse_ = w("clone.browse");
	name_ = w("clone.name");
	branch_ = w("clone.branch");
	branches_ = w("clone.branches");
	dest_ = w("clone.dest");
	shallow_ = w("clone.shallow");
	submodules_ = w("clone.submodules");
	ai_ = w("clone.ai");
	after_open_ = w("clone.after.open");
	after_add_ = w("clone.after.add");
	after_none_ = w("clone.after.none");
	progress_box_ = w("clone.progress.box");
	phase_ = w("clone.phase");
	percent_ = w("clone.percent");
	bar_ = w("clone.bar");
	detail_ = w("clone.detail");
	error_box_ = w("clone.error.box");
	error_ = w("clone.error");
	status_ = w("clone.status");
	cancel_ = w("clone.cancel");
	go_ = w("clone.go");

	auto on_button = [](Rid button, void* user_data) {
		auto* self = static_cast<CloneSheet*>(user_data);
		const Rid b = button;
		post_ui([self, b] {
			if (b == self->tab_url_) self->set_source(Source::Url);
			else if (b == self->tab_github_) self->set_source(Source::GitHub);
			else if (b == self->tab_gitlab_) self->set_source(Source::GitLab);
			else if (b == self->after_open_) self->set_after(After::Open);
			else if (b == self->after_add_) self->set_after(After::Add);
			else if (b == self->after_none_) self->set_after(After::None);
			else if (b == self->go_) self->start();
			else if (b == self->cancel_) {
				if (self->job_ && self->job_->running()) self->cancel();
				else self->modal_->close();
			} else if (b == self->browse_) {
				if (files::is_remote(self->parent_path())) {
					self->app_.status("Type the folder on {} (Open Remote Folder\xE2\x80\xA6 lists it)", self->target_key());
					return;
				}
				self->app_.workspace().ask_path(Workspace::Ask::Folder, "Clone into", [self, alive = std::weak_ptr<bool>(self->alive_)](fs::path p) {
					if (const auto a = alive.lock(); !a || !*a || p.empty()) return;
					self->set_input(self->parent_, shown(p));
					self->update_destination();
					if (self->modal_ && !self->modal_->visible()) self->modal_->open();
				});
			} else if (b == find_widget(self->root_, "clone.refresh")) self->fetch_repos(false);
		});
	};
	for (Rid b : { tab_url_, tab_github_, tab_gitlab_, after_open_, after_add_, after_none_, go_, cancel_, browse_, find_widget(root_, "clone.refresh") })
		if (b != R_INVALID_ID) Rbutton_set_clicked_callback(b, on_button, this);

	Rtext_input_set_changed_callback(url_, [](Rid, const char*, void* user_data) {
		auto* self = static_cast<CloneSheet*>(user_data);
		if (!self->filling_) self->url_changed();
	}, this);
	Rtext_input_set_changed_callback(name_, [](Rid, const char*, void* user_data) {
		auto* self = static_cast<CloneSheet*>(user_data);
		if (self->filling_) return;
		self->name_edited_ = true;
		self->update_destination();
	}, this);
	Rtext_input_set_changed_callback(parent_, [](Rid, const char*, void* user_data) {
		auto* self = static_cast<CloneSheet*>(user_data);
		if (!self->filling_) self->update_destination();
	}, this);
	Rtext_input_set_changed_callback(search_, [](Rid, const char*, void* user_data) {
		auto* self = static_cast<CloneSheet*>(user_data);
		if (self->filling_) return;
		self->fill_repos();
		// GitLab searches on the server (more than the 100 listed); GitHub within an owner
		self->search_timer_.start(0.45, false, [self] { self->fetch_repos(true); });
	}, this);
	Rcombo_box_set_changed_callback(owner_, [](Rid, int, void* user_data) {
		auto* self = static_cast<CloneSheet*>(user_data);
		if (!self->filling_) self->fill_repos();
	}, this);
	Rcombo_box_set_changed_callback(branches_, [](Rid combo, int index, void* user_data) {
		auto* self = static_cast<CloneSheet*>(user_data);
		if (self->filling_ || index < 0) return;
		const char* t = Rcombo_box_get_item_text(combo, index);
		self->set_input(self->branch_, index == 0 || !t ? std::string() : std::string(t));
		self->update_destination();
	}, this);
	// Enter clones (in any field); arrows move the list from the search field
	auto on_key = [](Rid input, const REvent* event, void* user_data) -> int {
		auto* self = static_cast<CloneSheet*>(user_data);
		if (event->type != R_EVENT_KEY_DOWN) return R_FALSE;
		if (input == self->search_ && self->list_ && (event->key == R_KEY_UP || event->key == R_KEY_DOWN)) {
			const int count = static_cast<int>(self->list_->size());
			if (count == 0) return R_TRUE;
			const int at = std::clamp(self->list_->selected() + (event->key == R_KEY_UP ? -1 : 1), 0, count - 1);
			self->list_->select(at, true);
			return R_TRUE;
		}
		if (event->key == R_KEY_ENTER || event->key == R_KEY_KP_ENTER) {
			post_ui([self] { self->start(); });
			return R_TRUE;
		}
		return R_FALSE;
	};
	for (Rid input : { url_, search_, parent_, name_, branch_ })
		if (input != R_INVALID_ID) Rwidget_set_event_callback(input, on_key, this);
	for (Rid box : { shallow_, submodules_ })
		if (box != R_INVALID_ID)
			Rcheckbox_set_changed_callback(box, [](Rid, int, void* user_data) {
				auto* self = static_cast<CloneSheet*>(user_data);
				if (self->filling_) return;
				self->shallow_default_ = Rcheckbox_is_checked(self->shallow_) != 0;
				self->submodules_default_ = Rcheckbox_is_checked(self->submodules_) != 0;
				self->save_prefs();
			}, this);

	list_ = std::make_unique<RichList>();
	list_->set_empty_text("No repository.");
	if (const Rid box = w("clone.repos"); box != R_INVALID_ID) {
		Rwidget_add_child(box, list_->widget());
		Rslot_set_fill(list_->widget(), 1.0f);
	}
	list_->on_select = [this](int index) { pick(index); };
	list_->on_activate = [this](int index) {
		pick(index);
		post_ui([this] { start(); });
	};
	modal_->on_open = [this] {
		const Rid focus = source_ == Source::Url ? url_ : search_;
		Rwidget_focus(focus);
		Rtext_input_select_all(focus);
	};
	return true;
}

void CloneSheet::open() { open(Request{}); }

void CloneSheet::open(Request request) {
	if (!build()) {
		app_.status("Cannot show the clone sheet.");
		return;
	}
	// a clone running: the sheet shows it (its progress, Cancel)
	if (job_ && job_->running()) {
		modal_->open();
		return;
	}
	request_ = std::move(request);
	modal_->set_title(request_.title.empty() ? std::string("Clone a Repository") : request_.title);
	name_edited_ = false;
	picked_ = -1;
	parsed_ = {};
	set_visible(progress_box_, false);
	set_visible(error_box_, false);
	set_text(status_, " ");
	set_input(name_, "");
	set_input(branch_, "");
	filling_ = true;
	Rcombo_box_clear_items(branches_);
	Rcombo_box_add_item(branches_, "Default branch");
	Rcombo_box_set_selected(branches_, 0);
	Rcheckbox_set_checked(shallow_, shallow_default_ ? R_TRUE : R_FALSE);
	Rcheckbox_set_checked(submodules_, submodules_default_ ? R_TRUE : R_FALSE);
	Rcheckbox_set_checked(ai_, request_.ai ? R_TRUE : R_FALSE);
	filling_ = false;
	// where it lands: asked, else the workspace's remote, else this computer (remembered per host)
	std::string key = files::remote_base(files::generic(request_.parent));
	if (request_.parent.empty() && app_.workspace().has_folder()) key = files::remote_base(files::generic(app_.workspace().current_root()));
	set_input(parent_, request_.parent.empty() ? shown(default_parent(key)) : shown(request_.parent));
	// after: the AI picker's request takes the folder itself
	const bool picker = static_cast<bool>(request_.on_cloned);
	for (Rid b : { after_open_, after_add_, after_none_, ai_ }) set_visible(b, !picker);
	if (const Rid box = after_open_ != R_INVALID_ID ? Rwidget_get_parent(after_open_) : R_INVALID_ID; box != R_INVALID_ID)
		set_visible(Rwidget_get_parent(box), !picker);
	set_after(app_.workspace().has_folder() || request_.after != After::Add ? request_.after : After::Open);
	set_visible(after_add_, !picker && app_.workspace().has_folder());
	set_text(go_, picker ? "Clone & Start Session" : "Clone");
	// the URL: asked, else the clipboard's when it is one
	std::string url = request_.url;
	bool from_clipboard = false;
	if (url.empty()) {
		const char* clip = Rclipboard_get_text();
		if (clip && clone::looks_like_url(clip)) {
			url = clip;
			from_clipboard = true;
		}
	}
	set_input(url_, url);
	set_source(Source::Url);
	url_changed();
	if (from_clipboard && parsed_.ok()) set_text(url_hint_, "From the clipboard \xC2\xB7 " + std::string(url_hint_ != R_INVALID_ID ? Rlabel_get_text(url_hint_) : ""));
	// which forge CLIs are installed: looked up once, the tabs say it
	if (!looked_for_cli_) {
		looked_for_cli_ = true;
		run_async([this, alive = std::weak_ptr<bool>(alive_)] {
			const bool gh = !Process::which("gh").empty(), glab = !Process::which("glab").empty();
			post_ui([this, alive, gh, glab] {
				if (const auto a = alive.lock(); !a || !*a) return;
				has_gh_ = gh;
				has_glab_ = glab;
				Rwidget_set_tooltip(tab_github_, gh ? "Your GitHub repositories (gh)" : "gh is not installed (https://cli.github.com): paste a URL instead");
				Rwidget_set_tooltip(tab_gitlab_, glab ? "Your GitLab projects (glab)" : "glab is not installed (https://gitlab.com/gitlab-org/cli): paste a URL instead");
			});
		});
	}
	modal_->open();
}

void CloneSheet::set_source(Source source) {
	source_ = source;
	set_class(tab_url_, "active", source == Source::Url);
	set_class(tab_github_, "active", source == Source::GitHub);
	set_class(tab_gitlab_, "active", source == Source::GitLab);
	set_visible(url_page_, source == Source::Url);
	set_visible(list_page_, source != Source::Url);
	if (source == Source::Url) {
		picked_ = -1;
		url_changed();
		Rwidget_focus(url_);
		return;
	}
	picked_ = -1;
	repos_.clear();
	fill_repos();
	set_input(search_, "");
	Rwidget_focus(search_);
	fetch_repos(false);
}

void CloneSheet::set_after(After after) {
	after_ = after;
	set_class(after_open_, "active", after == After::Open);
	set_class(after_add_, "active", after == After::Add);
	set_class(after_none_, "active", after == After::None);
}

void CloneSheet::url_changed() {
	const std::string text = text_of(url_);
	std::vector<std::string> gitlab = ci::forge_hosts(ci::Forge::GitLab), github = ci::forge_hosts(ci::Forge::GitHub);
	parsed_ = clone::parse_url(text, gitlab, github);
	if (text.empty()) set_text(url_hint_, "https, ssh (git@host:group/repo.git) or a local path. A GitHub / GitLab page of the repository works too.");
	else if (!parsed_.ok()) set_text(url_hint_, "Not a git URL.");
	else {
		std::string hint;
		switch (parsed_.forge) {
		case ci::Forge::GitHub: hint = "GitHub"; break;
		case ci::Forge::GitLab: hint = "GitLab"; break;
		default: hint = parsed_.kind == clone::Url::Kind::File ? "A local repository" : parsed_.host; break;
		}
		if (!parsed_.path.empty()) hint += " \xC2\xB7 " + parsed_.path;
		hint += parsed_.kind == clone::Url::Kind::Ssh ? "  (SSH: your keys / ssh-agent)" : parsed_.kind == clone::Url::Kind::Https ? "  (HTTPS: your git credentials)" : "";
		if (!parsed_.branch.empty()) hint += " \xC2\xB7 branch " + parsed_.branch;
		set_text(url_hint_, hint);
	}
	set_class(url_hint_, "t-red", !text.empty() && !parsed_.ok());
	if (parsed_.ok()) {
		if (!name_edited_) set_input(name_, clone::folder_name(parsed_.name));
		if (!parsed_.branch.empty()) set_input(branch_, parsed_.branch);
	}
	update_destination();
	// its branches, once the URL rests a moment
	const int generation = ++branch_generation_;
	if (parsed_.ok()) branch_timer_.start(0.8, false, [this, generation] {
		if (generation == branch_generation_) fetch_branches();
	});
}

void CloneSheet::update_destination() {
	const fs::path dest = destination();
	const std::string key = target_key();
	std::string where = "On this computer";
#ifdef __APPLE__
	where = "On this Mac";
#endif
	if (!key.empty()) {
		if (const auto split = remote::split_path(fs::path(key + "/"))) where = "On " + split->target.label();
		else where = "On " + key;
	}
	set_text(where_, where);
	if (dest.empty()) {
		set_text(dest_, " ");
		return;
	}
	std::string line = "\xE2\x86\x92 " + shown(dest);
	if (const auto bad = clone::check_destination(dest)) {
		line += "  \xE2\x80\x94 already exists";
		set_class(dest_, "t-amber", true);
	} else {
		set_class(dest_, "t-amber", false);
	}
	set_text(dest_, line);
}

// ---------------------------------------------------------------------------
//  the user's repositories
// ---------------------------------------------------------------------------

void CloneSheet::fetch_repos(bool search) {
	if (source_ == Source::Url) return;
	const ci::Forge forge = source_ == Source::GitHub ? ci::Forge::GitHub : ci::Forge::GitLab;
	const std::string query = text_of(search_);
	const int owner_index = Rcombo_box_get_selected(owner_);
	const std::string owner = owner_index > 0 && static_cast<size_t>(owner_index) < owner_items_.size() ? owner_items_[static_cast<size_t>(owner_index)] : "";
	// GitHub searches on the server only within an owner; the rest is filtered here
	if (search && (query.empty() || (forge == ci::Forge::GitHub && owner.empty()))) return;
	std::vector<std::string> hosts = ci::forge_hosts(forge);
	if (hosts.empty()) hosts.push_back(forge == ci::Forge::GitHub ? "github.com" : "gitlab.com");
	const int generation = ++list_generation_;
	listing_ = true;
	set_text(list_status_, std::format("Listing your {} on {}\xE2\x80\xA6", forge == ci::Forge::GitHub ? "repositories" : "projects", hosts.front()));
	run_async_slow([this, alive = std::weak_ptr<bool>(alive_), forge, hosts, query = search ? query : std::string(), owner = search ? owner : std::string(), generation, search] {
		auto found = std::make_shared<std::vector<clone::Repo>>();
		std::string error;
		for (const std::string& host : hosts) {
			std::string e;
			std::vector<clone::Repo> got = clone::fetch(forge, host, query, owner, e);
			if (!e.empty() && error.empty()) error = hosts.size() > 1 ? host + ": " + e : e;
			found->insert(found->end(), std::make_move_iterator(got.begin()), std::make_move_iterator(got.end()));
		}
		post_ui([this, alive, found, error, generation, search, forge] {
			if (const auto a = alive.lock(); !a || !*a) return;
			if (generation != list_generation_ || (source_ == Source::GitHub) != (forge == ci::Forge::GitHub)) return;
			listing_ = false;
			list_error_ = error;
			if (search) {
				// what the server found joins the list (each once)
				for (clone::Repo& r : *found) {
					if (std::none_of(repos_.begin(), repos_.end(), [&](const clone::Repo& x) { return x.host == r.host && x.full == r.full; }))
						repos_.push_back(std::move(r));
				}
			} else {
				repos_ = std::move(*found);
			}
			clone::sort_recent(repos_);
			// the owner filter: "All", then the owners with the most repositories first
			const int keep = Rcombo_box_get_selected(owner_);
			const std::string kept = keep > 0 && static_cast<size_t>(keep) < owner_items_.size() ? owner_items_[static_cast<size_t>(keep)] : "";
			owner_items_ = { "" };
			for (const std::string& o : clone::owners(repos_)) owner_items_.push_back(o);
			filling_ = true;
			Rcombo_box_clear_items(owner_);
			Rcombo_box_add_item(owner_, forge == ci::Forge::GitHub ? "All owners" : "All groups");
			int select = 0;
			for (size_t i = 1; i < owner_items_.size(); ++i) {
				Rcombo_box_add_item(owner_, owner_items_[i].c_str());
				if (owner_items_[i] == kept) select = static_cast<int>(i);
			}
			Rcombo_box_set_selected(owner_, select);
			filling_ = false;
			fill_repos();
		});
	});
}

void CloneSheet::fill_repos() {
	if (!list_) return;
	const std::string query = text_of(search_);
	const int owner_index = Rcombo_box_get_selected(owner_);
	const std::string owner = owner_index > 0 && static_cast<size_t>(owner_index) < owner_items_.size() ? owner_items_[static_cast<size_t>(owner_index)] : "";
	const std::vector<const clone::Repo*> hits = clone::filter(repos_, query, owner);
	shown_.clear();
	std::vector<RichList::Row> rows;
	const long long now = static_cast<long long>(std::time(nullptr));
	std::string picked_key = picked_ >= 0 && static_cast<size_t>(picked_) < repos_.size() ? repos_[static_cast<size_t>(picked_)].host + "/" + repos_[static_cast<size_t>(picked_)].full : "";
	for (const clone::Repo* r : hits) {
		shown_.push_back(static_cast<size_t>(r - repos_.data()));
		RichList::Row row;
		row.key = r->host + "/" + r->full;
		RichList::Seg owner_seg;
		owner_seg.text = r->owner.empty() ? std::string() : r->owner + " /";
		owner_seg.tone = RichList::Tone::Dim;
		row.line1.push_back(owner_seg);
		RichList::Seg name;
		name.text = r->name;
		name.bold = true;
		row.line1.push_back(name);
		if (r->is_private) {
			RichList::Seg chip;
			chip.text = "private";
			chip.tone = RichList::Tone::Dim;
			chip.chip = true;
			chip.size = -1.0f;
			row.line1.push_back(chip);
		}
		if (r->fork) {
			RichList::Seg chip;
			chip.text = "fork";
			chip.tone = RichList::Tone::Dim;
			chip.chip = true;
			chip.size = -1.0f;
			row.line1.push_back(chip);
		}
		RichList::Seg when;
		when.text = clone::ago(r->updated, now);
		when.tone = RichList::Tone::Dim;
		when.right = true;
		when.size = -1.0f;
		row.line1.push_back(when);
		RichList::Seg desc;
		desc.text = r->description.empty() ? std::string("No description") : r->description;
		desc.tone = RichList::Tone::Faint;
		desc.fill = true;
		desc.size = -1.0f;
		row.line2.push_back(desc);
		if (!r->default_branch.empty()) {
			RichList::Seg branch;
			branch.text = "\xE2\x8E\x87 " + r->default_branch;
			branch.tone = RichList::Tone::Dim;
			branch.right = true;
			branch.size = -1.0f;
			row.line2.push_back(branch);
		}
		rows.push_back(std::move(row));
	}
	const ci::Forge forge = source_ == Source::GitHub ? ci::Forge::GitHub : ci::Forge::GitLab;
	const bool installed = forge == ci::Forge::GitHub ? has_gh_ || !looked_for_cli_ : has_glab_ || !looked_for_cli_;
	list_->set_empty_text(listing_ ? "Listing\xE2\x80\xA6"
		: !list_error_.empty() ? list_error_
		: !installed ? std::string(forge == ci::Forge::GitHub ? "gh is not installed: paste the URL instead." : "glab is not installed: paste the URL instead.")
		: repos_.empty() ? "No repository." : "No repository matches.");
	list_->set_rows(std::move(rows));
	if (!picked_key.empty()) list_->select_key(picked_key);
	std::string status;
	if (listing_) status = "Listing\xE2\x80\xA6";
	else if (!list_error_.empty()) status = list_error_;
	else status = std::format("{} of {} {} \xC2\xB7 most recent first \xC2\xB7 \xE2\x86\x91\xE2\x86\x93 pick \xC2\xB7 Enter clone", hits.size(), repos_.size(),
		forge == ci::Forge::GitHub ? "repositories" : "projects");
	set_text(list_status_, status);
	set_class(list_status_, "t-red", !list_error_.empty() && !listing_);
}

void CloneSheet::pick(int index) {
	if (index < 0 || static_cast<size_t>(index) >= shown_.size()) return;
	picked_ = static_cast<int>(shown_[static_cast<size_t>(index)]);
	const clone::Repo& r = repos_[static_cast<size_t>(picked_)];
	if (!name_edited_) set_input(name_, clone::folder_name(r.name));
	set_input(branch_, "");
	Rtext_input_set_placeholder(branch_, r.default_branch.empty() ? "the default branch" : (r.default_branch + " (the default branch)").c_str());
	update_destination();
	const int generation = ++branch_generation_;
	branch_timer_.start(0.4, false, [this, generation] {
		if (generation == branch_generation_) fetch_branches();
	});
}

void CloneSheet::fetch_branches() {
	std::string url;
	ci::Forge via = ci::Forge::None;
	std::string host, full;
	if (source_ != Source::Url && picked_ >= 0 && static_cast<size_t>(picked_) < repos_.size()) {
		const clone::Repo& r = repos_[static_cast<size_t>(picked_)];
		via = r.forge;
		host = r.host;
		full = r.full;
	} else if (parsed_.ok()) {
		url = parsed_.url;
	} else {
		return;
	}
	const int generation = branch_generation_;
	run_async_slow([this, alive = std::weak_ptr<bool>(alive_), url, via, host, full, generation] {
		std::string def, error;
		auto names = std::make_shared<std::vector<std::string>>(clone::branches(url, via, host, full, def, error));
		post_ui([this, alive, names, def, generation] {
			if (const auto a = alive.lock(); !a || !*a) return;
			if (generation != branch_generation_) return;
			filling_ = true;
			Rcombo_box_clear_items(branches_);
			Rcombo_box_add_item(branches_, def.empty() ? "Default branch" : ("Default (" + def + ")").c_str());
			const std::string typed = text_of(branch_);
			int select = 0;
			for (const std::string& n : *names) {
				const int at = Rcombo_box_add_item(branches_, n.c_str());
				if (n == typed) select = at;
			}
			Rcombo_box_set_selected(branches_, select);
			filling_ = false;
			if (!def.empty()) Rtext_input_set_placeholder(branch_, (def + " (the default branch)").c_str());
		});
	});
}

// ---------------------------------------------------------------------------
//  the clone
// ---------------------------------------------------------------------------

void CloneSheet::show_error(const std::string& text) {
	set_text(error_, text);
	set_visible(error_box_, !text.empty());
}

void CloneSheet::set_running(bool running) {
	set_visible(go_, !running);
	set_text(cancel_, running ? "Stop Clone" : "Close");
	Rwidget_set_tooltip(cancel_, running ? "Stop git clone (the folder it started is removed)" : "");
	for (Rid input : { url_, search_, parent_, name_, branch_ })
		if (input != R_INVALID_ID) Rtext_input_set_read_only(input, running ? R_TRUE : R_FALSE);
	// while it clones, its progress takes the place of where it came from
	set_visible(url_page_, !running && source_ == Source::Url);
	set_visible(list_page_, !running && source_ != Source::Url);
	if (const Rid tabs = tab_url_ != R_INVALID_ID ? Rwidget_get_parent(tab_url_) : R_INVALID_ID; tabs != R_INVALID_ID) set_visible(Rwidget_get_parent(tabs), !running);
	if (running) set_text(status_, "Closing this sheet keeps the clone going (Background \xE2\x86\x92 Other jobs).");
}

void CloneSheet::publish_job(const std::string& line, bool ended, bool failed, bool stopped) {
	jobs::Job j;
	j.id = job_id_;
	j.name = "Clone " + job_name_;
	j.group_title = "Git clone";
	j.project = job_ ? job_->options().dest.filename().string() : std::string();
	if (job_) {
		const std::string key = files::remote_base(files::generic(job_->options().dest));
		if (!key.empty())
			if (const auto split = remote::split_path(fs::path(key + "/"))) j.badge = split->target.label();
	}
	j.last_line = line;
	j.since = job_since_;
	j.ended = ended ? jobs::now() : 0.0;
	j.failed = failed;
	j.stopped = stopped;
	auto alive = std::weak_ptr<bool>(alive_);
	if (!ended) j.stop = [this, alive] {
		if (const auto a = alive.lock(); a && *a) cancel();
	};
	j.open = [this, alive] {
		if (const auto a = alive.lock(); a && *a && modal_) modal_->open();
	};
	jobs::set(std::move(j));
}

void CloneSheet::start() {
	if (job_ && job_->running()) return;
	show_error("");
	clone::Options o;
	std::string label;
	if (source_ != Source::Url) {
		if (picked_ < 0 || static_cast<size_t>(picked_) >= repos_.size()) {
			show_error("Pick a repository in the list.");
			return;
		}
		const clone::Repo& r = repos_[static_cast<size_t>(picked_)];
		label = r.full;
		o.url = r.ssh_url;
		o.via = r.forge;
		o.via_host = r.host;
		o.via_full = r.full;
	} else {
		if (!parsed_.ok()) {
			show_error(text_of(url_).empty() ? "Type or paste the repository's URL." : "This is not a git URL: https://host/owner/repo.git or git@host:owner/repo.git.");
			Rwidget_focus(url_);
			return;
		}
		label = parsed_.path.empty() ? parsed_.name : parsed_.path;
		o.url = parsed_.url;
		if (o.url.starts_with("~/")) o.url = files::generic(files::home() / o.url.substr(2));
	}
	o.dest = destination();
	if (o.dest.empty()) {
		show_error(text_of(name_).empty() ? "Give the folder a name." : "Choose where to clone it (Clone into).");
		return;
	}
	const std::string name = text_of(name_);
	if (name == "." || name == ".." || name.find_first_of("/\\") != std::string::npos) {
		show_error("The folder name cannot hold / or \\.");
		return;
	}
	if (const auto bad = clone::check_destination(o.dest)) {
		show_error(bad->message);
		return;
	}
	// on a remote host: its own git and credentials (glab / gh there are not assumed)
	if (files::is_remote(o.dest)) o.via = ci::Forge::None;
	o.branch = text_of(branch_);
	o.shallow = Rcheckbox_is_checked(shallow_) != 0;
	o.submodules = Rcheckbox_is_checked(submodules_) != 0;
	// "Clone into" remembered for that host
	{
		const std::string key = target_key();
		const std::string value = files::generic(parent_path());
		auto it = std::find_if(parents_.begin(), parents_.end(), [&](const auto& p) { return p.first == key; });
		if (it == parents_.end()) parents_.emplace_back(key, value);
		else it->second = value;
		save_prefs();
	}
	job_ = std::make_shared<clone::Job>();
	job_id_ = "clone:" + files::generic(o.dest);
	job_name_ = label;
	job_since_ = jobs::now();
	job_request_ = request_;
	job_after_ = after_;
	job_ai_ = Rcheckbox_is_checked(ai_) != 0;
	set_running(true);
	set_visible(progress_box_, true);
	set_text(phase_, "Cloning " + label + "\xE2\x80\xA6");
	set_text(percent_, "0%");
	set_text(detail_, shown(o.dest));
	Rprogress_bar_set_value(bar_, 0.0f);
	publish_job("starting\xE2\x80\xA6", false, false, false);
	std::fprintf(stderr, "clone: start %s -> %s\n", o.via != ci::Forge::None ? (o.via_host + "/" + o.via_full).c_str() : o.url.c_str(), files::generic(o.dest).c_str());
	// the process starts off the UI thread (a remote parent is made first, over the connection)
	std::shared_ptr<clone::Job> job = job_;
	auto alive = std::weak_ptr<bool>(alive_);
	run_async_slow([this, job, o, alive] {
		job->start(o,
			[this, job, alive](const clone::Progress& p) {
				post_ui([this, job, alive, p] {
					if (const auto a = alive.lock(); a && *a && job == job_) on_progress(p);
				});
			},
			[this, job, alive](const clone::Job::Result& r) {
				post_ui([this, job, alive, r] {
					if (const auto a = alive.lock(); a && *a && job == job_) on_done(r);
				});
			});
	});
}

void CloneSheet::cancel() {
	if (!job_ || !job_->running()) return;
	set_text(status_, "Stopping\xE2\x80\xA6");
	job_->cancel();
}

void CloneSheet::on_progress(const clone::Progress& p) {
	set_text(phase_, p.phase == "Cloning" ? "Cloning " + job_name_ + "\xE2\x80\xA6" : p.phase + (p.percent >= 0 ? std::format(" \xC2\xB7 {}%", p.percent) : std::string()));
	set_text(percent_, percent_label(p));
	set_text(detail_, p.detail.empty() ? " " : p.detail);
	Rprogress_bar_set_value(bar_, static_cast<float>(p.fraction));
	publish_job(progress_line(p), false, false, false);
}

void CloneSheet::on_done(const clone::Job::Result& r) {
	set_running(false);
	const fs::path dest = r.dest;
	std::fprintf(stderr, "clone: done ok=%d kind=%d %s\n", r.ok ? 1 : 0, static_cast<int>(r.failure.kind), r.failure.message.c_str());
	if (r.failure.kind == clone::Error::Cancelled) {
		publish_job("stopped", true, false, true);
		set_visible(progress_box_, false);
		set_text(status_, "The clone was stopped; nothing was left behind.");
		return;
	}
	if (!r.ok) {
		publish_job(r.failure.message.substr(0, r.failure.message.find('\n')), true, true, false);
		set_visible(progress_box_, false);
		show_error(r.failure.message);
		set_text(status_, " ");
		if (!modal_->visible())
			app_.toast().show(Toast::Kind::Error, "Clone " + job_name_ + " failed: " + r.failure.message.substr(0, r.failure.message.find('\n')), "Show",
				[this] { modal_->open(); }, 10.0);
		return;
	}
	publish_job("cloned into " + shown(dest), true, false, false);
	Rprogress_bar_set_value(bar_, 1.0f);
	set_text(percent_, "100%");
	set_text(status_, "Cloned into " + shown(dest));
	modal_->close();
	const bool remote_dest = files::is_remote(dest);
	if (job_request_.on_cloned) {
		auto done = job_request_.on_cloned;
		post_ui([done, dest] { done(dest); });
		return;
	}
	switch (job_after_) {
	case After::Open:
		if (remote_dest) app_.remote().open_folder(dest);
		else app_.workspace().open_folder(dest);
		break;
	case After::Add: app_.workspace().add_folder(dest); break;
	case After::None: break;
	}
	if (job_ai_) {
		const std::string engine = job_request_.engine;
		post_ui([this, dest, engine] { app_.sessions().new_session(dest, "maestro", engine); });
	}
	app_.toast().show(Toast::Kind::Info, "Cloned " + job_name_ + " into " + shown(dest),
		job_after_ == After::None && !remote_dest ? "Open" : "", [this, dest] { app_.workspace().open_folder(dest); }, 6.0);
}

// ---------------------------------------------------------------------------
//  tests, screenshots
// ---------------------------------------------------------------------------

void CloneSheet::test(const std::string& what) {
	if (!modal_ || !modal_->visible()) {
		if (what == "dump") {
			std::fprintf(stderr, "clone-sheet: closed\n");
			return;
		}
		open();
	}
	if (what == "github") set_source(Source::GitHub);
	else if (what == "gitlab") set_source(Source::GitLab);
	else if (what.starts_with("url:")) {
		set_source(Source::Url);
		set_input(url_, what.substr(4));
		url_changed();
	} else if (what.starts_with("pick:")) {
		const int n = std::atoi(what.c_str() + 5);
		if (list_) list_->select(n, true);
	} else if (what == "start") start();
	else if (what == "cancel") cancel();
	else if (what == "dump") {
		std::fprintf(stderr, "clone-sheet: source=%d repos=%zu shown=%zu picked=%d url=\"%s\" name=\"%s\" dest=\"%s\" running=%d\n", static_cast<int>(source_),
			repos_.size(), shown_.size(), picked_, text_of(url_).c_str(), text_of(name_).c_str(), files::generic(destination()).c_str(),
			job_ && job_->running() ? 1 : 0);
	}
}

} // namespace ed
