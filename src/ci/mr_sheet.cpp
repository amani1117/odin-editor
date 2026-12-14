#include "ci/mr_sheet.hpp"

#include "app/editor_app.hpp"
#include "ci/ci_cli.hpp"
#include "session/agent_protocol.hpp"
#include "session/changes_tree.hpp"
#include "session/chat_view.hpp"
#include "session/sessions.hpp"
#include "core/config.hpp"
#include "core/files.hpp"
#include "core/modal_panel.hpp"
#include "core/process.hpp"
#include "core/toast.hpp"
#include "core/ui_kit.hpp"
#include "editor/document_manager.hpp"
#include "engine/engine_quick.hpp"
#include "remote/routing.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <format>
#include <map>
#include <mutex>

namespace ed {

using ci::Forge;

namespace {

std::string trim(std::string s) {
	while (!s.empty() && (s.back() == '\n' || s.back() == '\r' || s.back() == ' ' || s.back() == '\t')) s.pop_back();
	size_t i = 0;
	while (i < s.size() && (s[i] == ' ' || s[i] == '\n' || s[i] == '\t')) ++i;
	return s.substr(i);
}

std::string lower(std::string s) {
	for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
	return s;
}

double now_seconds() { return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count(); }

// git in the repository (worker threads): its output, "" when it fails
std::string git(const fs::path& dir, std::vector<std::string> args, bool* ok = nullptr) {
	std::vector<std::string> argv{ "git", "-C", dir.string() };
	argv.insert(argv.end(), args.begin(), args.end());
	const ProcessResult r = Process::run(argv, dir);
	const bool good = r.started && r.exit_code == 0;
	if (ok) *ok = good;
	return good ? r.out : std::string();
}

bool has_ref(const fs::path& dir, const std::string& ref) {
	bool ok = false;
	git(dir, { "rev-parse", "--verify", "--quiet", ref + "^{commit}" }, &ok);
	return ok;
}

// what the forge says of a project (members, labels, milestones), kept a while per project
struct ForgeLists {
	double at = 0.0;
	std::vector<ci::Person> people;
	std::vector<std::string> labels, milestones;
};
std::mutex g_lists_mutex;
std::map<std::string, ForgeLists> g_lists;
constexpr double kListsFor = 15 * 60.0;

std::string xml_escape(std::string_view text) {
	std::string out;
	for (char c : text) {
		switch (c) {
		case '&': out += "&amp;"; break;
		case '<': out += "&lt;"; break;
		case '>': out += "&gt;"; break;
		case '"': out += "&quot;"; break;
		default: out += c;
		}
	}
	return out;
}

std::string url_encoded(std::string_view s) {
	std::string out;
	for (unsigned char c : s) {
		if (std::isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') out += static_cast<char>(c);
		else out += std::format("%{:02X}", static_cast<unsigned>(c));
	}
	return out;
}

fs::path temp_file(std::string_view ext, const fs::path& repo_dir = {}) {
	static std::atomic<int> n{ 0 };
	// a remote repository: its glab / gh read the file there
	if (const std::optional<remote::Split> s = remote::split_path(repo_dir)) {
		const auto ticks = std::chrono::steady_clock::now().time_since_epoch().count();
		return fs::path(remote::join(s->target, std::format("/tmp/odin-mr-{}-{}{}", ticks, n++, ext)));
	}
	std::error_code ec;
	fs::path dir = fs::temp_directory_path(ec);
	if (ec || dir.empty()) dir = files::config_dir() / "cache";
	fs::create_directories(dir, ec);
	const auto ticks = std::chrono::steady_clock::now().time_since_epoch().count();
	return dir / std::format("odin-mr-{}-{}{}", ticks, n++, ext);
}

} // namespace

NewMrSheet::NewMrSheet(EditorApp& app, CiCenter& ci) : app_(app), ci_(ci) {}

NewMrSheet::~NewMrSheet() { *alive_ = false; }

bool NewMrSheet::visible() const { return modal_ && modal_->visible(); }

bool NewMrSheet::build() {
	if (modal_) return root_ != R_INVALID_ID;
	const Rid find_bar = app_.widget("findwidget");
	const Rid overlay = find_bar != R_INVALID_ID ? Rwidget_get_parent(find_bar) : R_INVALID_ID;
	if (overlay == R_INVALID_ID) return false;
	modal_ = std::make_unique<ModalPanel>(overlay, files::generic(app_.ui_dir()), "New Merge Request", "git", "mrn.content");
	modal_->set_size_policy("new-mr", 0.8f, 0.86f);
	const std::string path = files::generic(app_.ui_dir() / "panels" / "mr_new.xml");
	root_ = Rwidget_create_from_xml_file(path.c_str());
	if (root_ == R_INVALID_ID) return false;
	Rwidget_add_child(modal_->content(), root_);
	Rslot_set_fill(root_, 1.0f);
	auto w = [this](const char* name) { return find_widget(root_, name); };
	const Rid branch_list = w("mrn.branch.list");
	branch_pick_ = w("mrn.branch.pick");
	const struct {
		Kind kind;
		const char *input, *list, *chips;
	} fields[] = {
		{ kSource, "mrn.source", nullptr, nullptr },
		{ kTarget, "mrn.target", nullptr, nullptr },
		{ kReviewers, "mrn.reviewers.input", "mrn.reviewers.list", "mrn.reviewers.chips" },
		{ kAssignees, "mrn.assignees.input", "mrn.assignees.list", "mrn.assignees.chips" },
		{ kLabels, "mrn.labels.input", "mrn.labels.list", "mrn.labels.chips" },
	};
	for (const auto& f : fields) {
		Picker& p = pickers_[f.kind];
		p.self = this;
		p.kind = f.kind;
		p.input = w(f.input);
		p.list = f.list ? w(f.list) : branch_list;
		p.chips = f.chips ? w(f.chips) : R_INVALID_ID;
		Rtext_input_set_changed_callback(p.input, &NewMrSheet::on_input_changed, &p);
		Rwidget_set_event_callback(p.input, &NewMrSheet::on_input_event, &p);
		if (f.list) {
			Rlist_view_set_virtual_items(p.list, 0, &NewMrSheet::item_text, &p);
			Rlist_view_set_activated_callback(p.list, &NewMrSheet::on_list_activated, &p);
		}
	}
	Rlist_view_set_virtual_items(branch_list, 0, &NewMrSheet::item_text, &pickers_[kSource]);
	Rlist_view_set_activated_callback(branch_list, &NewMrSheet::on_list_activated, &pickers_[kSource]);
	title_ = w("mrn.title");
	Rtext_input_set_changed_callback(title_, &NewMrSheet::on_title_changed, this);
	template_ = w("mrn.template");
	Rcombo_box_set_changed_callback(template_, &NewMrSheet::on_template, this);
	milestone_ = w("mrn.milestone");
	draft_ = w("mrn.draft");
	Rcheckbox_set_changed_callback(draft_, &NewMrSheet::on_draft, this);
	remove_ = w("mrn.remove");
	squash_ = w("mrn.squash");
	create_ = w("mrn.create");
	cancel_ = w("mrn.cancel");
	ai_ = w("mrn.ai");
	send_ = w("mrn.send");
	tab_write_ = w("mrn.tab.write");
	tab_preview_ = w("mrn.tab.preview");
	tab_commits_ = w("mrn.tab.commits");
	tab_files_ = w("mrn.tab.files");
	warn_box_ = w("mrn.warn.box");
	warn_ = w("mrn.warn");
	warn_push_ = w("mrn.warn.push");
	warn_open_ = w("mrn.warn.open");
	error_box_ = w("mrn.error.box");
	error_ = w("mrn.error");
	status_ = w("mrn.status");
	where_ = w("mrn.where");
	stat_ = w("mrn.stat");
	commits_ = w("mrn.commits");
	files_ = w("mrn.files");
	desc_box_ = w("mrn.desc.box");
	preview_box_ = w("mrn.preview.box");
	for (Rid b : { create_, cancel_, ai_, send_, tab_write_, tab_preview_, tab_commits_, tab_files_, warn_push_, warn_open_ })
		Rbutton_set_clicked_callback(b, &NewMrSheet::on_button, this);
	// the description: Markdown, wrapped, in the code font
	desc_ = Rtext_editor_create(nullptr);
	Rtext_editor_set_line_numbers(desc_, R_FALSE);
	Rtext_editor_set_completion(desc_, R_FALSE);
	Rtext_editor_set_word_wrap(desc_, R_TRUE);
	Rtext_editor_set_placeholder(desc_, "Markdown: what changes, why, how it was tested\xE2\x80\xA6");
	if (app_.code_font() != R_INVALID_ID) Rtext_editor_set_font(desc_, app_.code_font(), std::max(10.0f, app_.config().font_size - 1.0f));
	Rwidget_add_child(desc_box_, desc_);
	Rslot_set_fill(desc_, 1.0f);
	// its preview, drawn as the chat draws Markdown
	conv_ = std::make_unique<session::Conversation>();
	view_ = std::make_unique<session::ChatView>(Rfont_get_default(), app_.code_font(), app_.config().font_size);
	Rwidget_add_child(preview_box_, view_->widget());
	Rslot_set_fill(view_->widget(), 1.0f);
	view_->set_conversation(conv_.get());
	view_->fold_steps = false;
	view_->document = true;
	tree_ = std::make_unique<session::ChangesTree>(app_, files_);
	tree_->on_open = [this](const session::ChangesTree::Target& t) {
		if (t.kind != session::ChangesTree::Target::Kind::File || t.files.empty()) return;
		app_.docs().open(repo_.dir / t.files.front()->rel);
	};
	modal_->on_close = [this] { hide_pickers(); };
	return true;
}

void NewMrSheet::open(const CiCenter::Repo& repo, bool draft) {
	if (!build()) return;
	const std::string key = files::generic(repo.dir) + "\n" + repo.branch;
	modal_->set_title(repo.remote.forge == Forge::GitHub ? "New Pull Request" : "New Merge Request");
	modal_->open();
	if (key != opened_for_ || created_) reset_for(repo, draft);
	else if (draft) Rcheckbox_set_checked(draft_, R_TRUE);
	Rwidget_focus(title_);
}

void NewMrSheet::reset_for(const CiCenter::Repo& repo, bool draft) {
	repo_ = repo;
	opened_for_ = files::generic(repo.dir) + "\n" + repo.branch;
	created_ = false;
	++gen_;
	branches_.clear();
	bases_.clear();
	templates_.clear();
	template_text_.clear();
	commit_rows_.clear();
	commits_text_.clear();
	diffstat_.clear();
	first_subject_.clear();
	ahead_ = -1;
	unpushed_ = 0;
	remote_branch_ = true;
	git_read_ = false;
	title_touched_ = false;
	existing_.reset();
	people_.clear();
	labels_.clear();
	milestones_.clear();
	reviewers_.clear();
	assignees_.clear();
	labels_sel_.clear();
	creating_ = false;
	filling_ = true;
	Rtext_input_set_text(pickers_[kSource].input, repo.branch == "HEAD" ? "" : repo.branch.c_str());
	Rtext_input_set_text(pickers_[kTarget].input, "");
	Rtext_input_set_text(title_, "");
	for (Kind k : { kReviewers, kAssignees, kLabels }) Rtext_input_set_text(pickers_[k].input, "");
	filling_ = false;
	Rtext_editor_set_text(desc_, "");
	Rcheckbox_set_checked(draft_, draft ? R_TRUE : R_FALSE);
	Rcheckbox_set_checked(remove_, R_TRUE);
	Rcheckbox_set_checked(squash_, R_FALSE);
	const bool gl = repo.remote.forge == Forge::GitLab;
	set_visible(remove_, gl);
	set_visible(squash_, gl);
	Rcombo_box_clear_items(template_);
	Rcombo_box_add_item(template_, "No template");
	Rcombo_box_set_selected(template_, 0);
	Rcombo_box_clear_items(milestone_);
	Rcombo_box_add_item(milestone_, "None");
	Rcombo_box_set_selected(milestone_, 0);
	Rlist_view_set_virtual_items(commits_, 0, &NewMrSheet::commit_text, this);
	tree_->set({}, {});
	for (Kind k : { kReviewers, kAssignees, kLabels }) render_chips(k);
	set_text(where_, std::format("{} \xC2\xB7 {}", repo.remote.path, repo.remote.forge == Forge::GitHub ? "GitHub (gh)" : "GitLab (glab)"));
	set_text(stat_, "");
	set_desc_tab(false);
	set_side_tab(false);
	hide_pickers();
	show_error("");
	set_status("Reading the branches\xE2\x80\xA6");
	update_warnings();
	update_create_button();
	load_git();
	load_forge(true);
}

// ---------------------------------------------------------------------------
//  Reading: git (branches, templates, the closest base), the diff, the forge
// ---------------------------------------------------------------------------

void NewMrSheet::load_git() {
	const fs::path dir = repo_.dir;
	const std::string source = field(pickers_[kSource].input);
	const Forge forge = repo_.remote.forge;
	const uint64_t gen = gen_;
	std::weak_ptr<bool> alive = alive_;
	run_async([this, alive, dir, source, forge, gen] {
		struct Read {
			std::vector<std::string> branches;
			std::string def;
			std::vector<ci::BaseCandidate> bases;
			std::vector<ci::MrTemplate> templates;
		};
		auto r = std::make_shared<Read>();
		r->branches = ci::branch_names(git(dir, { "for-each-ref", "--format=%(refname)", "refs/heads", "refs/remotes" }));
		std::string head = trim(git(dir, { "symbolic-ref", "--short", "refs/remotes/origin/HEAD" }));
		if (head.starts_with("origin/")) r->def = head.substr(7);
		std::vector<std::string> names;
		if (!r->def.empty()) names.push_back(r->def);
		for (const char* c : { "develop", "development", "main", "master", "staging" }) {
			if (std::find(names.begin(), names.end(), c) == names.end()) names.push_back(c);
		}
		const std::string tip = source.empty() ? std::string("HEAD") : source;
		for (const std::string& n : names) {
			if (n == source) continue;
			std::string base = "origin/" + n;
			if (!has_ref(dir, base)) base = n;
			if (!has_ref(dir, base)) continue;
			bool ok = false;
			const std::string count = trim(git(dir, { "rev-list", "--count", base + ".." + tip }, &ok));
			r->bases.push_back({ n, ok && !count.empty() ? std::atoi(count.c_str()) : -1 });
		}
		r->templates = ci::find_templates(dir, forge);
		post_ui([this, alive, r, gen] {
			const auto a = alive.lock();
			if (!a || !*a || gen != gen_) return;
			branches_ = std::move(r->branches);
			default_branch_ = r->def;
			bases_ = std::move(r->bases);
			templates_ = std::move(r->templates);
			Rcombo_box_clear_items(template_);
			Rcombo_box_add_item(template_, "No template");
			int preferred = 0;
			for (size_t i = 0; i < templates_.size(); ++i) {
				Rcombo_box_add_item(template_, templates_[i].name.c_str());
				if (templates_[i].preferred && !preferred) preferred = static_cast<int>(i) + 1;
			}
			Rcombo_box_set_selected(template_, preferred);
			if (preferred) apply_template(preferred);
			if (field(pickers_[kTarget].input).empty()) {
				filling_ = true;
				Rtext_input_set_text(pickers_[kTarget].input, ci::choose_target(default_branch_, bases_, field(pickers_[kSource].input)).c_str());
				filling_ = false;
			}
			load_diff();
		});
	});
}

void NewMrSheet::load_diff() {
	const fs::path dir = repo_.dir;
	const std::string source = field(pickers_[kSource].input), target = field(pickers_[kTarget].input);
	const uint64_t gen = ++gen_;
	set_status(std::format("Reading {} \xE2\x86\x92 {}\xE2\x80\xA6", source, target));
	std::weak_ptr<bool> alive = alive_;
	run_async([this, alive, dir, source, target, gen] {
		struct Read {
			std::vector<std::string> rows;
			std::string commits, stat, first;
			int ahead = -1, unpushed = 0;
			bool remote = false;
			std::vector<session::ChangesTree::File> files;
			int plus = 0, minus = 0;
		};
		auto r = std::make_shared<Read>();
		std::string tip = source;
		if (!has_ref(dir, tip) && has_ref(dir, "origin/" + source)) tip = "origin/" + source;
		std::string base = "origin/" + target;
		if (!has_ref(dir, base)) base = target;
		if (has_ref(dir, tip) && has_ref(dir, base)) {
			const std::string log = git(dir, { "log", "--max-count=200", "--format=%h%x1f%s%x1f%an%x1f%cr", base + ".." + tip });
			int n = 0;
			size_t start = 0;
			while (start < log.size()) {
				size_t end = log.find('\n', start);
				if (end == std::string::npos) end = log.size();
				const std::string line = log.substr(start, end - start);
				start = end + 1;
				std::vector<std::string> f;
				size_t s = 0;
				for (size_t u; (u = line.find('\x1f', s)) != std::string::npos; s = u + 1) f.push_back(line.substr(s, u - s));
				f.push_back(line.substr(s));
				if (f.size() < 4) continue;
				++n;
				r->rows.push_back(std::format("{}  {}   \xC2\xB7 {}, {}", f[0], f[1], f[2], f[3]));
				r->commits += std::format("- {} {}\n", f[0], f[1]);
				r->first = f[1]; // the oldest comes last
			}
			const std::string count = trim(git(dir, { "rev-list", "--count", base + ".." + tip }));
			r->ahead = count.empty() ? n : std::atoi(count.c_str());
			const std::string range = base + "..." + tip;
			r->stat = git(dir, { "diff", "--stat=100", "-M", range });
			std::map<std::string, char> states;
			{
				const std::string ns = git(dir, { "diff", "--name-status", "-M", range });
				size_t a = 0;
				while (a < ns.size()) {
					size_t e = ns.find('\n', a);
					if (e == std::string::npos) e = ns.size();
					const std::string line = ns.substr(a, e - a);
					a = e + 1;
					if (line.empty()) continue;
					const size_t last_tab = line.rfind('\t');
					if (last_tab == std::string::npos) continue;
					states[line.substr(last_tab + 1)] = line[0];
				}
			}
			const std::string num = git(dir, { "diff", "--numstat", "-M", range });
			size_t a = 0;
			while (a < num.size()) {
				size_t e = num.find('\n', a);
				if (e == std::string::npos) e = num.size();
				const std::string line = num.substr(a, e - a);
				a = e + 1;
				const size_t t1 = line.find('\t'), t2 = t1 == std::string::npos ? t1 : line.find('\t', t1 + 1);
				if (t2 == std::string::npos) continue;
				session::ChangesTree::File f;
				f.group = "mr";
				f.added = std::atoi(line.substr(0, t1).c_str());
				f.removed = std::atoi(line.substr(t1 + 1, t2 - t1 - 1).c_str());
				std::string p = line.substr(t2 + 1);
				// a rename: "src/{a => b}/x" or "a => b"
				if (const size_t arrow = p.find(" => "); arrow != std::string::npos) {
					const size_t open = p.rfind('{', arrow), close = p.find('}', arrow);
					if (open != std::string::npos && close != std::string::npos) {
						std::string to = p.substr(0, open) + p.substr(arrow + 4, close - arrow - 4) + p.substr(close + 1);
						size_t dbl;
						while ((dbl = to.find("//")) != std::string::npos) to.erase(dbl, 1);
						p = to;
					} else p = p.substr(arrow + 4);
					f.state = 'R';
				}
				f.rel = p;
				f.id = p;
				if (const auto s = states.find(p); s != states.end() && f.state != 'R') f.state = s->second;
				r->plus += f.added;
				r->minus += f.removed;
				r->files.push_back(std::move(f));
			}
		}
		r->remote = has_ref(dir, "refs/remotes/origin/" + source);
		if (r->remote && has_ref(dir, source)) r->unpushed = std::atoi(trim(git(dir, { "rev-list", "--count", "origin/" + source + ".." + source })).c_str());
		post_ui([this, alive, r, gen, source, target] {
			const auto a = alive.lock();
			if (!a || !*a || gen != gen_) return;
			git_read_ = true;
			commit_rows_ = std::move(r->rows);
			commits_text_ = std::move(r->commits);
			diffstat_ = std::move(r->stat);
			first_subject_ = r->first;
			ahead_ = r->ahead;
			unpushed_ = r->unpushed;
			remote_branch_ = r->remote;
			Rlist_view_set_virtual_items(commits_, static_cast<int>(commit_rows_.size()), &NewMrSheet::commit_text, this);
			std::vector<session::ChangesTree::Group> groups;
			const size_t nfiles = r->files.size();
			if (nfiles) {
				session::ChangesTree::Group g;
				g.key = "mr";
				g.title = std::format("{} file{} changed", nfiles, nfiles == 1 ? "" : "s");
				g.detail = std::format("{} \xE2\x86\x92 {}", source, target);
				groups.push_back(std::move(g));
			}
			tree_->set(std::move(groups), std::move(r->files));
			set_text(tab_commits_, std::format("Commits ({})", commit_rows_.size()));
			set_text(tab_files_, std::format("Files ({})", nfiles));
			set_text(stat_, nfiles ? std::format("+{} \xE2\x88\x92{}", r->plus, r->minus) : std::string());
			if (!title_touched_) {
				filling_ = true;
				Rtext_input_set_text(title_, ci::default_title(source, first_subject_).c_str());
				filling_ = false;
			}
			set_status(std::format("{} commit{} \xC2\xB7 {} file{} \xC2\xB7 +{} \xE2\x88\x92{}", commit_rows_.size(), commit_rows_.size() == 1 ? "" : "s", nfiles,
				nfiles == 1 ? "" : "s", r->plus, r->minus));
			update_warnings();
			update_create_button();
		});
	});
	load_forge(false); // an MR already open for this source
}

void NewMrSheet::load_forge(bool lists) {
	const CiCenter::Repo repo = repo_;
	const std::string source = field(pickers_[kSource].input);
	const bool gh = repo.remote.forge == Forge::GitHub;
	const std::string key = repo.remote.host + "/" + repo.remote.path;
	bool need_lists = false;
	if (lists) {
		std::lock_guard lock(g_lists_mutex);
		auto it = g_lists.find(key);
		need_lists = it == g_lists.end() || now_seconds() - it->second.at > kListsFor;
		if (!need_lists) {
			people_ = it->second.people;
			labels_ = it->second.labels;
			milestones_ = it->second.milestones;
		}
	}
	if (!need_lists) {
		Rcombo_box_clear_items(milestone_);
		Rcombo_box_add_item(milestone_, "None");
		for (const std::string& m : milestones_) Rcombo_box_add_item(milestone_, m.c_str());
		Rcombo_box_set_selected(milestone_, 0);
	}
	std::weak_ptr<bool> alive = alive_;
	// opening: the lists only (the diff read next asks for an MR of the branch)
	const bool need_lists_only = lists;
	run_async_slow([this, alive, repo, source, gh, key, need_lists, need_lists_only] {
		auto existing = std::make_shared<std::optional<ci::MergeRequest>>();
		auto fresh = std::make_shared<ForgeLists>();
		auto json = [&](std::vector<std::string> args) -> std::optional<Json> {
			const ProcessResult r = ci::forge_run(repo, std::move(args));
			if (!r.started || r.exit_code != 0) return std::nullopt;
			return Json::parse(r.out);
		};
		const std::string gh_host = repo.remote.host.empty() || repo.remote.host == "github.com" ? std::string() : repo.remote.host;
		auto gh_api = [&](const std::string& endpoint) {
			std::vector<std::string> a{ "api", endpoint };
			if (!gh_host.empty()) a.insert(a.end(), { "--hostname", gh_host });
			return json(std::move(a));
		};
		if (!source.empty() && !need_lists_only) {
			if (gh) {
				std::vector<std::string> a{ "pr", "list", "--head", source, "--state", "open", "--json", "number,title,url,headRefName,baseRefName,isDraft,state" };
				for (std::string& x : ci::gh_repo_args(repo)) a.push_back(std::move(x));
				if (auto j = json(std::move(a))) *existing = ci::existing_mr(*j, Forge::GitHub);
			} else if (auto j = json({ "api", std::format("projects/{}/merge_requests?state=opened&source_branch={}", repo.remote.encoded(), url_encoded(source)) })) {
				*existing = ci::existing_mr(*j, Forge::GitLab);
			}
		}
		if (need_lists) {
			if (gh) {
				if (auto j = gh_api(std::format("repos/{}/collaborators?per_page=100", repo.remote.path))) fresh->people = ci::people_of(*j);
				std::vector<std::string> a{ "label", "list", "--json", "name,color", "--limit", "200" };
				for (std::string& x : ci::gh_repo_args(repo)) a.push_back(std::move(x));
				if (auto j = json(std::move(a))) fresh->labels = ci::labels_of(*j);
				if (auto j = gh_api(std::format("repos/{}/milestones?state=open&per_page=50", repo.remote.path))) fresh->milestones = ci::milestones_of(*j);
			} else {
				const std::string p = repo.remote.encoded();
				if (auto j = json({ "api", std::format("projects/{}/members/all?per_page=100", p) })) fresh->people = ci::people_of(*j);
				if (auto j = json({ "api", std::format("projects/{}/labels?per_page=100", p) })) fresh->labels = ci::labels_of(*j);
				if (auto j = json({ "api", std::format("projects/{}/milestones?state=active&per_page=50", p) })) fresh->milestones = ci::milestones_of(*j);
			}
			fresh->at = now_seconds();
			std::lock_guard lock(g_lists_mutex);
			g_lists[key] = *fresh;
		}
		post_ui([this, alive, existing, fresh, need_lists, need_lists_only, source] {
			const auto a = alive.lock();
			if (!a || !*a) return;
			if (source != field(pickers_[kSource].input)) return;
			if (!need_lists_only) existing_ = *existing;
			if (need_lists) {
				people_ = fresh->people;
				labels_ = fresh->labels;
				milestones_ = fresh->milestones;
				Rcombo_box_clear_items(milestone_);
				Rcombo_box_add_item(milestone_, "None");
				for (const std::string& m : milestones_) Rcombo_box_add_item(milestone_, m.c_str());
				Rcombo_box_set_selected(milestone_, 0);
			}
			update_warnings();
			update_create_button();
		});
	});
}

// ---------------------------------------------------------------------------
//  Before creating
// ---------------------------------------------------------------------------

void NewMrSheet::update_warnings() {
	if (root_ == R_INVALID_ID) return;
	const std::string source = field(pickers_[kSource].input), target = field(pickers_[kTarget].input);
	std::vector<std::string> lines;
	bool push = false, open_it = false;
	const bool gh = repo_.remote.forge == Forge::GitHub;
	if (existing_) {
		lines.push_back(std::format("{}{} is already open for {}: \xE2\x80\x9C{}\xE2\x80\x9D", gh ? "#" : "!", existing_->iid, source, existing_->title));
		open_it = true;
	}
	if (git_read_ && !source.empty()) {
		if (!remote_branch_) {
			lines.push_back(std::format("{} is not on the remote yet.", source));
			push = true;
		} else if (unpushed_ > 0) {
			lines.push_back(std::format("{} commit{} of {} not pushed yet.", unpushed_, unpushed_ == 1 ? " is" : "s are", source));
			push = true;
		}
		if (ahead_ == 0) lines.push_back(std::format("{} has no commit ahead of {}: nothing to merge.", source, target));
	}
	if (!source.empty() && source == target) lines.push_back("The source and the target are the same branch.");
	std::string text;
	for (const std::string& l : lines) text += (text.empty() ? "" : "\n") + l;
	set_text(warn_, text);
	set_visible(warn_box_, !text.empty());
	set_visible(warn_push_, push && !existing_ && ahead_ != 0);
	set_visible(warn_open_, open_it);
}

void NewMrSheet::update_create_button() {
	if (root_ == R_INVALID_ID) return;
	const bool draft = Rcheckbox_is_checked(draft_) != 0;
	const bool gh = repo_.remote.forge == Forge::GitHub;
	std::string text = creating_ ? std::string("Creating\xE2\x80\xA6") : draft ? std::string(gh ? "Create Draft Pull Request" : "Create Draft Merge Request")
																				  : std::string(gh ? "Create Pull Request" : "Create Merge Request");
	Rbutton_set_text(create_, text.c_str());
	const std::string source = field(pickers_[kSource].input), target = field(pickers_[kTarget].input);
	const bool ok = !creating_ && !existing_ && !source.empty() && !target.empty() && source != target && ahead_ != 0 && !field(title_).empty();
	Rwidget_set_enabled(create_, ok ? R_TRUE : R_FALSE);
	Rwidget_set_enabled(warn_push_, creating_ ? R_FALSE : R_TRUE);
	Rbutton_set_text(ai_, ai_running_ ? "\xE2\x9C\xA6 Writing\xE2\x80\xA6" : "\xE2\x9C\xA6 Write with AI");
	Rwidget_set_enabled(ai_, ai_running_ ? R_FALSE : R_TRUE);
}

// ---------------------------------------------------------------------------
//  The fields
// ---------------------------------------------------------------------------

std::string NewMrSheet::field(Rid input) const {
	const char* t = input != R_INVALID_ID ? Rtext_input_get_text(input) : nullptr;
	return trim(t ? t : "");
}

std::string NewMrSheet::description() const {
	const char* t = Rtext_editor_get_text(desc_);
	return t ? std::string(t) : std::string();
}

void NewMrSheet::set_description(const std::string& text) {
	Rtext_editor_set_text(desc_, text.c_str());
	if (preview_) show_preview();
}

std::vector<std::string>& NewMrSheet::selected(Kind kind) { return kind == kReviewers ? reviewers_ : kind == kAssignees ? assignees_ : labels_sel_; }

void NewMrSheet::fill_picker(Picker& p, bool show) {
	const std::string q = lower(field(p.input));
	p.values.clear();
	p.texts.clear();
	if (p.kind == kSource || p.kind == kTarget) {
		for (const std::string& b : branches_) {
			if (!q.empty() && lower(b).find(q) == std::string::npos) continue;
			p.values.push_back(b);
			const bool def = b == default_branch_;
			p.texts.push_back(def ? b + "   (default)" : b);
			if (p.values.size() >= 300) break;
		}
		branch_active_ = p.kind;
		Rlist_view_set_virtual_items(p.list, static_cast<int>(p.values.size()), &NewMrSheet::item_text, &p);
		Rlist_view_set_activated_callback(p.list, &NewMrSheet::on_list_activated, &p);
		set_visible(branch_pick_, show && !p.values.empty());
	} else {
		const std::vector<std::string>& chosen = selected(p.kind);
		auto taken = [&](const std::string& v) { return std::find(chosen.begin(), chosen.end(), v) != chosen.end(); };
		if (p.kind == kLabels) {
			for (const std::string& l : labels_) {
				if (taken(l) || (!q.empty() && lower(l).find(q) == std::string::npos)) continue;
				p.values.push_back(l);
				p.texts.push_back(l);
			}
		} else {
			for (const ci::Person& person : ci::filter_people(people_, q, 40)) {
				if (taken(person.login)) continue;
				p.values.push_back(person.login);
				p.texts.push_back(person.name.empty() ? "@" + person.login : std::format("{}  \xC2\xB7 @{}", person.name, person.login));
			}
		}
		// what is typed, as it is (a login / a label the lists do not have)
		const std::string typed = field(p.input);
		if (!typed.empty() && std::find(p.values.begin(), p.values.end(), typed) == p.values.end() && !taken(typed)) {
			p.values.push_back(typed);
			p.texts.push_back(std::format("Add \xE2\x80\x9C{}\xE2\x80\x9D", typed));
		}
		Rlist_view_set_virtual_items(p.list, static_cast<int>(p.values.size()), &NewMrSheet::item_text, &p);
		set_visible(p.list, show && !p.values.empty());
	}
	Rlist_view_set_selected(p.list, p.values.empty() ? -1 : 0);
}

void NewMrSheet::hide_pickers(const Picker* except) {
	if (root_ == R_INVALID_ID) return;
	const bool branch = except && (except->kind == kSource || except->kind == kTarget);
	if (!branch) set_visible(branch_pick_, false);
	for (Kind k : { kReviewers, kAssignees, kLabels }) {
		if (&pickers_[k] != except) set_visible(pickers_[k].list, false);
	}
}

void NewMrSheet::accept_branch(Kind kind, const std::string& name) {
	filling_ = true;
	Rtext_input_set_text(pickers_[kind].input, name.c_str());
	filling_ = false;
	set_visible(branch_pick_, false);
	if (kind == kSource) {
		existing_.reset();
		title_touched_ = false;
	}
	load_diff();
}

void NewMrSheet::pick(Picker& p, int index) {
	if (index < 0 || static_cast<size_t>(index) >= p.values.size()) return;
	const std::string v = p.values[static_cast<size_t>(index)];
	if (p.kind == kSource || p.kind == kTarget) {
		accept_branch(p.kind, v);
		return;
	}
	auto& chosen = selected(p.kind);
	if (std::find(chosen.begin(), chosen.end(), v) == chosen.end()) chosen.push_back(v);
	filling_ = true;
	Rtext_input_set_text(p.input, "");
	filling_ = false;
	set_visible(p.list, false);
	render_chips(p.kind);
}

void NewMrSheet::render_chips(Kind kind) {
	const Rid box = pickers_[kind].chips;
	if (box == R_INVALID_ID) return;
	Rwidget_clear_children(box);
	chip_ctx_[kind].clear();
	for (const std::string& v : selected(kind)) {
		std::string inner;
		if (kind == kLabels) inner = std::format(R"X(<Label Class="t-violet" FontSize="11.5" Slot.VAlign="Center" Wrap="false">{}</Label>)X", xml_escape(v));
		else {
			std::string name = v;
			for (const ci::Person& p : people_)
				if (p.login == v && !p.name.empty()) name = p.name;
			inner = std::format(R"X(<Border Class="chip-cyan" Padding="4,0" Slot.VAlign="Center"><Label Class="t-cyan" FontSize="10" Wrap="false">{}</Label></Border><Label FontSize="11.5" Slot.VAlign="Center" Wrap="false" Tooltip="@{}">{}</Label>)X",
				xml_escape(ci::initials(name)), xml_escape(v), xml_escape(name));
		}
		const std::string xml = std::format(R"X(<Border Class="{}" Padding="4,1,2,1"><HBox Spacing="4">{}<Button Name="x" Style="Flat" Tooltip="Remove"><Label Class="dim" FontSize="10">✕</Label></Button></HBox></Border>)X",
			kind == kLabels ? "chip-violet" : "chip", inner);
		const Rid chip = Rwidget_create_from_xml(xml.c_str(), xml.size());
		if (chip == R_INVALID_ID) continue;
		Rwidget_add_child(box, chip);
		auto ctx = std::make_unique<ChipCtx>();
		ctx->self = this;
		ctx->kind = kind;
		ctx->value = v;
		if (const Rid x = Rwidget_find(chip, "x"); x != R_INVALID_ID) Rbutton_set_clicked_callback(x, &NewMrSheet::on_chip_remove, ctx.get());
		chip_ctx_[kind].push_back(std::move(ctx));
	}
	set_visible(box, !selected(kind).empty());
}

void NewMrSheet::apply_template(int index) {
	const std::string current = description();
	std::string text;
	if (index > 0 && static_cast<size_t>(index) <= templates_.size()) {
		std::string raw;
		files::read(templates_[static_cast<size_t>(index) - 1].path, raw);
		text = ci::template_body(raw);
	}
	// the user's own text is not thrown away without asking
	if (!trim(current).empty() && current != template_text_ &&
		!confirm(app_.window(), "Use the template", "Replace the description with the template? What is written now is lost."))
		return;
	template_text_ = text;
	set_description(text);
}

void NewMrSheet::set_desc_tab(bool preview) {
	preview_ = preview;
	set_class(tab_write_, "active", !preview);
	set_class(tab_preview_, "active", preview);
	set_visible(desc_box_, !preview);
	set_visible(preview_box_, preview);
	if (preview) show_preview();
	else Rwidget_focus(desc_);
}

void NewMrSheet::set_side_tab(bool files) {
	set_class(tab_commits_, "active", !files);
	set_class(tab_files_, "active", files);
	set_visible(commits_, !files);
	set_visible(files_, files);
}

void NewMrSheet::show_preview() {
	if (!conv_ || !view_) return;
	view_->set_link_roots({ repo_.dir });
	conv_->clear();
	std::string text = description();
	if (trim(text).empty()) text = "*Nothing written yet.*";
	Json content = Json::array();
	content.push(Json::object({ { "type", "text" }, { "text", text } }));
	conv_->apply(Json::object({ { "type", "assistant" }, { "message", Json::object({ { "id", "mr-preview" }, { "role", "assistant" }, { "content", std::move(content) } }) } }));
	conv_->settle();
	for (size_t i = 0; i < conv_->size(); ++i) conv_->block(i).revision = ++revision_;
	view_->refresh();
	view_->scroll_to_top();
}

void NewMrSheet::show_error(const std::string& text) {
	if (root_ == R_INVALID_ID) return;
	set_text(error_, text);
	set_visible(error_box_, !text.empty());
}

void NewMrSheet::set_status(const std::string& text) { set_text(status_, text); }

ci::NewMr NewMrSheet::collect() const {
	ci::NewMr mr;
	mr.source = field(pickers_[kSource].input);
	mr.target = field(pickers_[kTarget].input);
	mr.title = field(title_);
	mr.description = description();
	mr.draft = Rcheckbox_is_checked(draft_) != 0;
	mr.remove_source = repo_.remote.forge == Forge::GitLab && Rcheckbox_is_checked(remove_) != 0;
	mr.squash = repo_.remote.forge == Forge::GitLab && Rcheckbox_is_checked(squash_) != 0;
	mr.reviewers = reviewers_;
	mr.assignees = assignees_;
	mr.labels = labels_sel_;
	const int m = Rcombo_box_get_selected(milestone_);
	if (m > 0 && static_cast<size_t>(m) <= milestones_.size()) mr.milestone = milestones_[static_cast<size_t>(m) - 1];
	return mr;
}

// ---------------------------------------------------------------------------
//  Creating it (the slow lane), the AI draft, a teammate
// ---------------------------------------------------------------------------

void NewMrSheet::create(bool push_first) {
	if (creating_) return;
	const ci::NewMr mr = collect();
	const bool gh = repo_.remote.forge == Forge::GitHub;
	if (mr.source.empty() || mr.target.empty() || mr.source == mr.target) {
		show_error("Pick a source and a different target branch.");
		return;
	}
	if (mr.title.empty()) {
		show_error("Write a title first.");
		return;
	}
	if (existing_) {
		show_error(std::format("{}{} is already open for {}: Open It shows it.", gh ? "#" : "!", existing_->iid, mr.source));
		return;
	}
	if (ahead_ == 0) {
		show_error(std::format("{} has no commit ahead of {}.", mr.source, mr.target));
		return;
	}
	if (!push_first && git_read_ && (!remote_branch_ || unpushed_ > 0)) {
		show_error(std::format("{} is not pushed: Push & Create pushes it first.", mr.source));
		return;
	}
	show_error("");
	creating_ = true;
	update_create_button();
	set_status(push_first ? std::format("Pushing {}\xE2\x80\xA6", mr.source) : std::string("Creating\xE2\x80\xA6"));
	const CiCenter::Repo repo = repo_;
	std::vector<long long> reviewer_ids, assignee_ids;
	for (const ci::Person& p : people_) {
		if (std::find(mr.reviewers.begin(), mr.reviewers.end(), p.login) != mr.reviewers.end() && p.id) reviewer_ids.push_back(p.id);
		if (std::find(mr.assignees.begin(), mr.assignees.end(), p.login) != mr.assignees.end() && p.id) assignee_ids.push_back(p.id);
	}
	std::weak_ptr<bool> alive = alive_;
	run_async_slow([this, alive, repo, mr, gh, push_first, reviewer_ids, assignee_ids] {
		std::string error;
		ci::Created made;
		if (push_first) {
			const ProcessResult p = Process::run({ "git", "-C", repo.dir.string(), "push", "-u", "origin", mr.source }, repo.dir);
			if (!p.started || p.exit_code != 0) error = "git push failed: " + trim(p.err.empty() ? p.out : p.err);
		}
		if (error.empty()) {
			fs::path tmp;
			ProcessResult r;
			if (gh) {
				tmp = temp_file(".md", repo.dir);
				files::write(tmp, mr.description);
				r = ci::forge_run(repo, ci::gh_create_args(mr, remote::host_path(tmp), ci::gh_repo_args(repo)));
			} else if (ci::glab_inline_ok(mr.description, is_remote_cwd(repo.dir) ? std::string("glab") : Process::which("glab"))) {
				r = ci::forge_run(repo, ci::glab_create_args(mr, true));
				if (r.started && r.exit_code != 0 && ci::unknown_flag(r.err + r.out, "--no-editor")) r = ci::forge_run(repo, ci::glab_create_args(mr, false));
			} else {
				// too long for a command line / glab through cmd.exe: the REST API, the text from a file
				tmp = temp_file(".md", repo.dir);
				files::write(tmp, mr.description);
				r = ci::forge_run(repo, ci::glab_api_create_args(mr, repo.remote.encoded(), remote::host_path(tmp), reviewer_ids, assignee_ids));
			}
			if (!tmp.empty() && is_remote_cwd(tmp)) {
				Process::run({ "rm", "-f", tmp.generic_string() }, repo.dir);
			} else if (!tmp.empty()) {
				std::error_code ec;
				fs::remove(tmp, ec);
			}
			if (!r.started || r.exit_code != 0) error = ci::forge_error(r, repo);
			else {
				made = ci::created_of(r.out + "\n" + r.err);
				if (auto j = Json::parse(r.out); j && j->is_object()) { // the API's answer
					made.url = (*j)["web_url"].as_string();
					made.iid = static_cast<long long>((*j)["iid"].as_number());
				}
			}
		}
		post_ui([this, alive, repo, mr, gh, error, made] {
			const auto a = alive.lock();
			if (!a || !*a) return;
			creating_ = false;
			update_create_button();
			if (!error.empty()) {
				set_status("");
				show_error(error);
				if (repo.dir == repo_.dir) load_diff(); // a push that went through: what the sheet knows again
				return;
			}
			created_ = true;
			const std::string what = std::format("{}{}", gh ? "#" : "!", made.iid);
			const std::string url = made.url;
			app_.toast().show(Toast::Kind::Info, std::format("Created {} \xC2\xB7 {}", made.iid ? what : std::string(gh ? "the pull request" : "the merge request"), mr.title),
				url.empty() ? std::string() : std::string("Open in Browser"), [url] { if (!url.empty()) Ropen_url(url.c_str()); }, 12.0);
			if (modal_) modal_->close();
			ci_.show_created_mr(repo, made.iid, mr.source);
		});
	});
}

void NewMrSheet::write_with_ai() {
	if (ai_running_) return;
	if (!git_read_) {
		set_status("Still reading the commits\xE2\x80\xA6");
		return;
	}
	const int t = Rcombo_box_get_selected(template_);
	std::string tpl;
	if (t > 0 && static_cast<size_t>(t) <= templates_.size()) files::read(templates_[static_cast<size_t>(t) - 1].path, tpl);
	engine::QuickRequest request;
	request.prompt = ci::ai_prompt(field(pickers_[kSource].input), field(pickers_[kTarget].input), commits_text_, diffstat_, tpl);
	request.tier = engine::Tier::Cheap;
	const fs::path cwd = files::config_dir() / "cache" / "mr-draft";
	std::weak_ptr<bool> alive = alive_;
	// the default engine's one-shot mode (Claude Code when it has none): no tools, no MCP, nothing kept
	const engine::QuickCommand command = engine::quick_prompt_async({}, request, cwd, [this, alive](engine::QuickResult r) {
		const auto a = alive.lock();
		if (!a || !*a) return;
		ai_running_ = false;
		update_create_button();
		const auto reply = r.ok ? ci::parse_ai_reply(r.text) : std::pair<std::string, std::string>{};
		if (!r.ok || (reply.first.empty() && reply.second.empty())) {
			set_status("");
			show_error("Write with AI: no draft came back." + (r.error.empty() ? std::string() : " " + r.error.substr(0, 300)));
			return;
		}
		if (!reply.first.empty()) {
			filling_ = true;
			Rtext_input_set_text(title_, reply.first.c_str());
			filling_ = false;
			title_touched_ = true;
		}
		if (!reply.second.empty()) {
			set_description(reply.second);
			template_text_ = reply.second; // a template picked now may replace it without asking
		}
		show_error("");
		set_status(std::format("{}'s draft: read it, change what is wrong, then create.", r.name));
		update_create_button();
	});
	if (!command.error.empty()) {
		show_error("Write with AI: " + command.error);
		return;
	}
	ai_running_ = true;
	update_create_button();
	set_status(std::format("{} is writing the title and the description\xE2\x80\xA6", command.name));
}

void NewMrSheet::send_to_agent() {
	const std::string source = field(pickers_[kSource].input), target = field(pickers_[kTarget].input);
	std::string text = std::format("Write the title and the description of a merge request of `{}` into `{}` in {} ({}). Read the commits and the diff "
								   "(git log {}..{}, git diff {}...{}). Reply in the chat with a `TITLE:` line, then the Markdown description; "
								   "do not create the merge request (I create it from the editor's New Merge Request sheet).\n",
		source, target, repo_.remote.path, files::generic(repo_.dir), target, source, target, source);
	const int t = Rcombo_box_get_selected(template_);
	if (t > 0 && static_cast<size_t>(t) <= templates_.size()) {
		std::string tpl;
		files::read(templates_[static_cast<size_t>(t) - 1].path, tpl);
		text += "\nFollow the repository's template (" + files::relative_to(templates_[static_cast<size_t>(t) - 1].path, repo_.dir) + "), its sections in order:\n" +
				ci::template_body(tpl);
	}
	app_.sessions().draft_prompt(text, repo_.dir);
	if (modal_ && !modal_->pinned()) modal_->close(); // what was typed stays: the next opening shows it
	app_.status("Drafted in the session's composer: review it, then send. Git: New Merge Request\xE2\x80\xA6 brings the sheet back.");
}

// ---------------------------------------------------------------------------
//  Callbacks
// ---------------------------------------------------------------------------

void NewMrSheet::on_button(Rid button, void* user_data) {
	auto* self = static_cast<NewMrSheet*>(user_data);
	post_ui([self, button] {
		auto& s = *self;
		if (button == s.create_) s.create(false);
		else if (button == s.warn_push_) s.create(true);
		else if (button == s.cancel_) s.modal_->close();
		else if (button == s.ai_) s.write_with_ai();
		else if (button == s.send_) s.send_to_agent();
		else if (button == s.tab_write_) s.set_desc_tab(false);
		else if (button == s.tab_preview_) s.set_desc_tab(true);
		else if (button == s.tab_commits_) s.set_side_tab(false);
		else if (button == s.tab_files_) s.set_side_tab(true);
		else if (button == s.warn_open_ && s.existing_) {
			const CiCenter::Repo repo = s.repo_;
			const long long iid = s.existing_->iid;
			s.modal_->close();
			s.ci_.show_created_mr(repo, iid, {});
		}
	});
}

void NewMrSheet::on_input_changed(Rid, const char*, void* user_data) {
	auto* p = static_cast<Picker*>(user_data);
	if (p->self->filling_) return;
	p->self->hide_pickers(p);
	p->self->fill_picker(*p, true);
	if (p->kind == kSource || p->kind == kTarget) {
		p->self->update_warnings();
		p->self->update_create_button();
	}
}

int NewMrSheet::on_input_event(Rid, const REvent* event, void* user_data) {
	auto* p = static_cast<Picker*>(user_data);
	NewMrSheet& s = *p->self;
	const bool branch = p->kind == kSource || p->kind == kTarget;
	const Rid shown = branch ? s.branch_pick_ : p->list;
	if (event->type == R_EVENT_FOCUS_GAINED) {
		post_ui([p] {
			p->self->hide_pickers(p);
			p->self->fill_picker(*p, true);
		});
		return R_FALSE;
	}
	if (event->type != R_EVENT_KEY_DOWN) return R_FALSE;
	const bool open = Rwidget_get_visibility(shown) == R_VISIBLE;
	const int n = static_cast<int>(p->values.size());
	switch (event->key) {
	case R_KEY_UP:
	case R_KEY_DOWN: {
		if (!open) {
			s.fill_picker(*p, true);
			return R_TRUE;
		}
		const int at = std::clamp(Rlist_view_get_selected(p->list) + (event->key == R_KEY_UP ? -1 : 1), 0, std::max(0, n - 1));
		Rlist_view_set_selected(p->list, at);
		return R_TRUE;
	}
	case R_KEY_ENTER:
	case R_KEY_KP_ENTER: {
		const int at = open ? Rlist_view_get_selected(p->list) : -1;
		if (at >= 0 && at < n) {
			post_ui([p, at] { p->self->pick(*p, at); });
			return R_TRUE;
		}
		if (branch) { // a branch typed as it is
			const std::string typed = s.field(p->input);
			post_ui([p, typed] { p->self->accept_branch(p->kind, typed); });
			return R_TRUE;
		}
		return R_FALSE;
	}
	case R_KEY_ESCAPE:
		if (!open) return R_FALSE; // Esc again closes the sheet
		set_visible(shown, false);
		return R_TRUE;
	case R_KEY_TAB:
		set_visible(shown, false);
		return R_FALSE;
	default: return R_FALSE;
	}
}

void NewMrSheet::on_list_activated(Rid list, int index, void* user_data) {
	auto* p = static_cast<Picker*>(user_data);
	NewMrSheet* self = p->self;
	// the branch list serves both fields: the one it was filled for
	if (list == self->pickers_[kSource].list) p = &self->pickers_[self->branch_active_];
	post_ui([p, index] { p->self->pick(*p, index); });
}

const char* NewMrSheet::item_text(Rid, int index, void* user_data) {
	const auto* p = static_cast<const Picker*>(user_data);
	if (!p || index < 0 || static_cast<size_t>(index) >= p->texts.size()) return "";
	return p->texts[static_cast<size_t>(index)].c_str();
}

const char* NewMrSheet::commit_text(Rid, int index, void* user_data) {
	const auto* self = static_cast<const NewMrSheet*>(user_data);
	if (!self || index < 0 || static_cast<size_t>(index) >= self->commit_rows_.size()) return "";
	return self->commit_rows_[static_cast<size_t>(index)].c_str();
}

void NewMrSheet::on_template(Rid, int index, void* user_data) {
	auto* self = static_cast<NewMrSheet*>(user_data);
	post_ui([self, index] { self->apply_template(index); });
}

void NewMrSheet::on_title_changed(Rid, const char*, void* user_data) {
	auto* self = static_cast<NewMrSheet*>(user_data);
	if (self->filling_) return;
	self->title_touched_ = true;
	self->update_create_button();
}

void NewMrSheet::on_draft(Rid, int, void* user_data) { static_cast<NewMrSheet*>(user_data)->update_create_button(); }

void NewMrSheet::on_chip_remove(Rid, void* user_data) {
	auto* ctx = static_cast<ChipCtx*>(user_data);
	NewMrSheet* self = ctx->self;
	const Kind kind = ctx->kind;
	const std::string value = ctx->value;
	post_ui([self, kind, value] {
		auto& v = self->selected(kind);
		v.erase(std::remove(v.begin(), v.end(), value), v.end());
		self->render_chips(kind);
	});
}

// ---------------------------------------------------------------------------
//  Tests
// ---------------------------------------------------------------------------

void NewMrSheet::test_action(const std::string& what) {
	if (root_ == R_INVALID_ID) return;
	auto arg = [&](size_t n) {
		std::string v = what.substr(n);
		for (char& c : v)
			if (c == '~') c = '\n';
		return v;
	};
	if (what == "ai") write_with_ai();
	else if (what == "send") send_to_agent();
	else if (what == "create") create(false);
	else if (what == "push") create(true);
	else if (what == "preview") set_desc_tab(true);
	else if (what == "write") set_desc_tab(false);
	else if (what == "files") set_side_tab(true);
	else if (what == "commits") set_side_tab(false);
	else if (what.starts_with("reviewer:")) {
		reviewers_.push_back(arg(9));
		render_chips(kReviewers);
	} else if (what.starts_with("assignee:")) {
		assignees_.push_back(arg(9));
		render_chips(kAssignees);
	} else if (what.starts_with("label:")) {
		labels_sel_.push_back(arg(6));
		render_chips(kLabels);
	} else if (what.starts_with("target:")) accept_branch(kTarget, arg(7));
	else if (what.starts_with("title:")) {
		Rtext_input_set_text(title_, arg(6).c_str());
		title_touched_ = true;
	} else if (what.starts_with("desc:")) set_description(arg(5));
	else if (what.starts_with("type:")) { // type:reviewers:al (the list under the field)
		const std::string rest = what.substr(5);
		const size_t colon = rest.find(':');
		const std::string f = rest.substr(0, colon), text = colon == std::string::npos ? std::string() : rest.substr(colon + 1);
		Kind k = f == "source" ? kSource : f == "target" ? kTarget : f == "assignees" ? kAssignees : f == "labels" ? kLabels : kReviewers;
		hide_pickers(&pickers_[k]);
		filling_ = true;
		Rtext_input_set_text(pickers_[k].input, text.c_str());
		filling_ = false;
		fill_picker(pickers_[k], true);
	} else if (what == "dump") {
		const ci::NewMr mr = collect();
		std::fprintf(stderr, "[newmr] source=%s target=%s title=%s draft=%d ahead=%d remote=%d unpushed=%d existing=%lld templates=%zu people=%zu labels=%zu commits=%zu\n",
			mr.source.c_str(), mr.target.c_str(), mr.title.c_str(), mr.draft ? 1 : 0, ahead_, remote_branch_ ? 1 : 0, unpushed_, existing_ ? existing_->iid : 0LL,
			templates_.size(), people_.size(), labels_.size(), commit_rows_.size());
	}
}

} // namespace ed
