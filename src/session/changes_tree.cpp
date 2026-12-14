#include "session/changes_tree.hpp"

#include "app/editor_app.hpp"
#include "core/raven.hpp"
#include "workspace/file_kind_ui.hpp"

#include <algorithm>
#include <format>
#include <map>

namespace ed::session {

namespace {

void rgb(uint32_t c, float& r, float& g, float& b) {
	r = static_cast<float>((c >> 16) & 0xFF) / 255.0f;
	g = static_cast<float>((c >> 8) & 0xFF) / 255.0f;
	b = static_cast<float>(c & 0xFF) / 255.0f;
}

struct Dir {
	std::map<std::string, Dir> dirs;
	std::vector<const ChangesTree::File*> files;
	int count = 0, added = 0, removed = 0, reviewed = 0;
};

void sum(Dir& d) {
	d.count = static_cast<int>(d.files.size());
	d.added = d.removed = d.reviewed = 0;
	for (const auto* f : d.files) {
		d.added += std::max(0, f->added);
		d.removed += std::max(0, f->removed);
		d.reviewed += f->reviewed ? 1 : 0;
	}
	for (auto& [n, sub] : d.dirs) {
		sum(sub);
		d.count += sub.count;
		d.added += sub.added;
		d.removed += sub.removed;
		d.reviewed += sub.reviewed;
	}
}

void collect(const Dir& d, std::vector<const ChangesTree::File*>& out) {
	out.insert(out.end(), d.files.begin(), d.files.end());
	for (const auto& [n, sub] : d.dirs) collect(sub, out);
}

std::string counts(int added, int removed) {
	std::string s;
	if (added > 0) s += std::format("+{}", added);
	if (removed > 0) s += (s.empty() ? "" : " ") + std::format("\xE2\x88\x92{}", removed);
	return s;
}

} // namespace

ChangesTree::ChangesTree(EditorApp& app, Rid tree) : app_(app), tree_(tree) {
	if (tree_ == R_INVALID_ID) return;
	Rtree_view_set_style(tree_, R_TREE_STYLE_GUIDES | R_TREE_STYLE_GLOW);
	Rtree_view_set_activated_callback(tree_, &ChangesTree::on_activated, this);
	Rtree_view_set_context_callback(tree_, &ChangesTree::on_context, this);
	Rwidget_set_event_callback(tree_, &ChangesTree::on_event, this);
	Rtree_view_set_selection_changed_callback(tree_, &ChangesTree::on_selected, this);
}

const ChangesTree::Target* ChangesTree::target_of(Rid item) const {
	for (const Node& n : nodes_) {
		if (n.item == item) return &n.target;
	}
	return nullptr;
}

std::vector<ChangesTree::Target> ChangesTree::selection() const {
	std::vector<Target> out;
	const int count = Rtree_view_get_selection_count(tree_);
	for (int i = 0; i < count; ++i) {
		if (const Target* t = target_of(Rtree_view_get_selection(tree_, i))) out.push_back(*t);
	}
	if (out.empty()) {
		if (const Target* t = target_of(Rtree_view_get_selected_item(tree_))) out.push_back(*t);
	}
	return out;
}

void ChangesTree::select_ids(const std::vector<std::string>& ids) {
	for (const Node& n : nodes_) {
		if (n.target.kind != Target::Kind::File || n.target.files.empty()) continue;
		const std::string key = n.target.group + "\x1f" + n.target.files.front()->id;
		if (std::find(ids.begin(), ids.end(), key) != ids.end()) Rtree_item_set_selected(n.item, R_TRUE);
	}
}

void ChangesTree::on_selected(Rid, Rid, void* user_data) {
	auto* self = static_cast<ChangesTree*>(user_data);
	if (self->on_select) self->on_select();
}

ChangesTree::Target* ChangesTree::target_of(Rid item) {
	for (Node& n : nodes_) {
		if (n.item == item) return &n.target;
	}
	return nullptr;
}

void ChangesTree::set(std::vector<Group> groups, std::vector<File> files) {
	// the folders the user opened or closed stay so
	for (const Node& n : nodes_) {
		if (n.target.kind == Target::Kind::File || !Rtree_item_is_valid(n.item)) continue;
		if (Rtree_item_is_expanded(n.item)) {
			collapsed_.erase(n.key);
			opened_.insert(n.key);
		} else {
			opened_.erase(n.key);
			collapsed_.insert(n.key);
		}
	}
	groups_ = std::move(groups);
	files_ = std::move(files);
	build();
}

void ChangesTree::build() {
	Rtree_view_clear_items(tree_);
	nodes_.clear();
	nodes_.reserve(files_.size() * 2 + groups_.size());
	const bool dark = Rtheme_is_dark() != 0;
	float ar = 0, ag = 0, ab = 0, aa = 1;
	Rtheme_get_color(R_COLOR_ACCENT, &ar, &ag, &ab, &aa);
	const Rid folder_icon = app_.icons().get("folder_fill"), open_icon = app_.icons().get("folder_open_fill");
	float wr, wg, wb;
	rgb(dark ? 0xF2B33D : 0xF0A020, wr, wg, wb); // Finder's folders, warm
	auto badge = [&](Rid item, int added, int removed) {
		const std::string c = counts(added, removed);
		float r, g, b;
		rgb(added > 0 && removed > 0 ? (dark ? 0xFBBF24 : 0xB45309) : added > 0 ? (dark ? 0x4ADE80 : 0x15803D) : (dark ? 0xF87171 : 0xC81E1E), r, g, b);
		Rtree_item_set_badge(item, c.empty() ? nullptr : c.c_str(), r, g, b, 1.0f);
	};
	for (const Group& g : groups_) {
		Dir root;
		for (const File& f : files_) {
			if (f.group != g.key) continue;
			Dir* d = &root;
			size_t start = 0;
			for (size_t slash = f.rel.find('/'); slash != std::string::npos; slash = f.rel.find('/', start)) {
				d = &d->dirs[f.rel.substr(start, slash - start)];
				start = slash + 1;
			}
			d->files.push_back(&f);
		}
		sum(root);
		if (root.count == 0) continue;
		const std::string gkey = g.key + "\x1f";
		const Rid gi = Rtree_view_add_item(tree_, R_INVALID_ID, g.title.c_str());
		Node gn;
		gn.item = gi;
		gn.key = gkey;
		gn.target.kind = Target::Kind::Group;
		gn.target.group = g.key;
		gn.target.g = &g;
		collect(root, gn.target.files);
		nodes_.push_back(std::move(gn));
		if (folder_icon != R_INVALID_ID) {
			Rtree_item_set_icon(gi, folder_icon, 0, 0, 1, 1);
			Rtree_item_set_icon_tint(gi, ar, ag, ab, 1.0f);
		}
		Rtree_item_set_hint(gi, std::format("{}{} file{}{}", g.detail.empty() ? "" : g.detail + " \xC2\xB7 ", root.count, root.count == 1 ? "" : "s",
									root.reviewed == root.count ? " \xC2\xB7 \xE2\x9C\x93" : "")
									.c_str());
		badge(gi, root.added, root.removed);
		// big places open only their first level (700 files stay a short list of folders)
		const bool small = root.count <= 80;
		// the folders, single-child chains compacted ("src/core"), then the files
		std::function<void(Rid, const Dir&, const std::string&)> add = [&](Rid parent, const Dir& d, const std::string& prefix) {
			for (const auto& [name0, sub0] : d.dirs) {
				std::string name = name0;
				const Dir* sub = &sub0;
				while (sub->files.empty() && sub->dirs.size() == 1) {
					name += "/" + sub->dirs.begin()->first;
					sub = &sub->dirs.begin()->second;
				}
				const std::string rel = prefix.empty() ? name : prefix + "/" + name;
				const std::string key = gkey + rel;
				const Rid it = Rtree_view_add_item(tree_, parent, name.c_str());
				Node n;
				n.item = it;
				n.key = key;
				n.target.kind = Target::Kind::Folder;
				n.target.group = g.key;
				n.target.folder = rel;
				n.target.g = &g;
				collect(*sub, n.target.files);
				nodes_.push_back(std::move(n));
				const bool open = opened_.count(key) || (small && !collapsed_.count(key));
				if (folder_icon != R_INVALID_ID) {
					Rtree_item_set_icon(it, open && open_icon != R_INVALID_ID ? open_icon : folder_icon, 0, 0, 1, 1);
					if (open) Rtree_item_set_icon_tint(it, ar, ag, ab, 1.0f);
					else Rtree_item_set_icon_tint(it, wr, wg, wb, 1.0f);
				}
				Rtree_item_set_hint(it, std::format("{}{}", sub->count, sub->reviewed == sub->count ? " \xC2\xB7 \xE2\x9C\x93" : "").c_str());
				badge(it, sub->added, sub->removed);
				add(it, *sub, rel);
				Rtree_item_set_expanded(it, open ? R_TRUE : R_FALSE);
			}
			std::vector<const File*> files = d.files;
			std::sort(files.begin(), files.end(), [](const File* a, const File* b) { return a->rel < b->rel; });
			for (const File* f : files) {
				const std::string name = f->rel.substr(f->rel.rfind('/') == std::string::npos ? 0 : f->rel.rfind('/') + 1);
				const Rid it = Rtree_view_add_item(tree_, parent, name.c_str());
				Node n;
				n.item = it;
				n.key = gkey + f->rel;
				n.target.kind = Target::Kind::File;
				n.target.group = g.key;
				n.target.files = { f };
				n.target.g = &g;
				nodes_.push_back(std::move(n));
				set_tree_file_kind(it, name);
				if (!file_kind(name).word && folder_icon != R_INVALID_ID) Rtree_item_set_icon(it, app_.icons().get("file"), 0, 0, 1, 1);
				// its name says its state: created green, deleted red, outside the session violet, flagged amber; reviewed: dim
				uint32_t c = 0;
				if (f->flagged) c = dark ? 0xFBBF24 : 0xB45309;
				else if (f->state == 'A' || f->state == 'U' || f->state == '?') c = f->state == '?' ? (dark ? 0xB197FC : 0x7C3AED) : (dark ? 0x4ADE80 : 0x15803D);
				else if (f->state == 'D') c = dark ? 0xF87171 : 0xC81E1E;
				float r = 0, gg = 0, b = 0;
				if (c) rgb(c, r, gg, b);
				else Rtheme_get_color(R_COLOR_TEXT, &r, &gg, &b, &aa);
				Rtree_item_set_text_color(it, r, gg, b, f->reviewed ? 0.45f : 1.0f);
				if (!f->hint.empty()) Rtree_item_set_hint(it, f->hint.c_str());
				else Rtree_item_set_hint(it, f->reviewed ? "\xE2\x9C\x93" : f->flagged ? "\xE2\x9A\x91" : nullptr);
				if (!f->pill.empty()) {
					float pr, pg, pb;
					rgb(dark ? f->pill_dark : f->pill_light, pr, pg, pb);
					Rtree_item_set_badge(it, f->pill.c_str(), pr, pg, pb, 1.0f);
				} else {
					badge(it, f->added, f->removed);
				}
			}
		};
		add(gi, root, "");
		Rtree_item_set_expanded(gi, collapsed_.count(gkey) ? R_FALSE : R_TRUE);
	}
}

void ChangesTree::expand_all() {
	collapsed_.clear();
	for (const Node& n : nodes_)
		if (n.target.kind != Target::Kind::File) opened_.insert(n.key);
	build();
}

void ChangesTree::on_activated(Rid, Rid item, void* user_data) {
	auto* self = static_cast<ChangesTree*>(user_data);
	Target* t = self->target_of(item);
	if (!t) return;
	if (t->kind == Target::Kind::File) {
		if (self->on_open) self->on_open(*t);
	} else {
		Rtree_item_set_expanded(item, Rtree_item_is_expanded(item) ? R_FALSE : R_TRUE);
	}
}

void ChangesTree::on_context(Rid, Rid item, float x, float y, void* user_data) {
	auto* self = static_cast<ChangesTree*>(user_data);
	Target* t = self->target_of(item);
	if (!t || !self->on_menu) return;
	self->menu_target_ = *t;
	if (self->menu_ != R_INVALID_ID && Rwidget_is_valid(self->menu_)) Rwidget_destroy(self->menu_);
	self->menu_ = Rwidget_create(R_WIDGET_MENU);
	self->on_menu(self->menu_target_, self->menu_);
	(void)x;
	(void)y;
	float mx = 0, my = 0;
	Rwindow_get_mouse_position(self->app_.window(), &mx, &my);
	Rmenu_open(self->menu_, self->app_.window(), mx, my);
}

int ChangesTree::on_event(Rid, const REvent* event, void* user_data) {
	auto* self = static_cast<ChangesTree*>(user_data);
	if (self->on_hover && (event->type == R_EVENT_MOUSE_MOVE || event->type == R_EVENT_MOUSE_LEAVE || event->type == R_EVENT_MOUSE_WHEEL)) {
		const Target* t = nullptr;
		float top = 0.0f, h = 0.0f;
		if (event->type == R_EVENT_MOUSE_MOVE) {
			const Rid item = Rtree_view_get_item_at(self->tree_, event->local_x, event->local_y);
			t = item != R_INVALID_ID ? self->target_of(item) : nullptr;
			if (t) {
				// the row's edges: where the item under the pointer changes (rows are ~24 units)
				float up = event->local_y, down = event->local_y;
				for (int i = 0; i < 48 && up > 0.0f && Rtree_view_get_item_at(self->tree_, event->local_x, up - 1.0f) == item; ++i) up -= 1.0f;
				for (int i = 0; i < 48 && Rtree_view_get_item_at(self->tree_, event->local_x, down + 1.0f) == item; ++i) down += 1.0f;
				top = up;
				h = down - up + 1.0f;
			}
		}
		self->on_hover(t, top, h);
		return R_FALSE;
	}
	if (event->type == R_EVENT_KEY_DOWN && self->on_key && self->on_key(*event)) return R_TRUE;
	if (event->type != R_EVENT_KEY_DOWN || event->key != R_KEY_SPACE || !self->on_review) return R_FALSE;
	Target* t = self->target_of(Rtree_view_get_selected_item(self->tree_));
	if (!t) return R_FALSE;
	const bool all = std::all_of(t->files.begin(), t->files.end(), [](const File* f) { return f->reviewed; });
	self->on_review(*t, !all);
	return R_TRUE;
}

} // namespace ed::session
