#include "core/modal_panel.hpp"

#include "core/draggable.hpp"
#include "core/files.hpp"
#include "core/json.hpp"
#include "core/log.hpp"
#include "core/raven.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <format>

namespace ed {

std::vector<ModalPanel*> ModalPanel::all_;
unsigned long long ModalPanel::opened_seq_ = 0;
std::vector<std::pair<const void*, std::function<bool()>>> ModalPanel::escape_hooks_;

void ModalPanel::add_escape_hook(const void* owner, std::function<bool()> hook) {
	escape_hooks_.emplace_back(owner, std::move(hook));
}

void ModalPanel::remove_escape_hook(const void* owner) {
	std::erase_if(escape_hooks_, [owner](const auto& h) { return h.first == owner; });
}
ModalPanel* ModalPanel::resizing_ = nullptr;
Rid ModalPanel::backdrop_ = R_INVALID_ID;

namespace {

constexpr float kTop = 40.0f;      // below the top of the editor area
constexpr float kMinWidth = 380.0f, kMinHeight = 240.0f;

std::string xml_escape(const std::string& text) {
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

bool usable(Rid widget) { return widget != R_INVALID_ID && Ris_initialized() && Rwidget_is_valid(widget); }

} // namespace

ModalPanel::ModalPanel(Rid overlay, const std::string& ui_dir, const std::string& title, const std::string& icon,
	const std::string& content_name)
	: overlay_(overlay) {
	// float over the whole window, not only the editor area: free to move over the sidebar
	if (overlay_ != R_INVALID_ID) {
		Rid top = overlay_;
		for (Rid up = Rwidget_get_parent(top); up != R_INVALID_ID; up = Rwidget_get_parent(top)) top = up;
		if (const Rid layer = Rwidget_find(top, "window.overlay"); layer != R_INVALID_ID) overlay_ = layer;
	}
	std::string upper = title;
	std::transform(upper.begin(), upper.end(), upper.begin(), [](unsigned char c) { return static_cast<char>(std::toupper(c)); });
	const std::string icons = xml_escape(ui_dir) + "/icons/";
	const std::string xml = std::format(
		R"xml(<Border Class="overlay" Padding="0" Visibility="Collapsed" Slot.HAlign="Center" Slot.VAlign="Top" Slot.Padding="0,{0},0,0">
			<HBox>
			<!-- a drawer's left edge: drag it to make the drawer wider -->
			<Border Name="modal.lgrip" Width="6" Visibility="Collapsed" Tooltip="Drag to resize"/>
			<VBox Slot.Fill="1">
				<HBox Name="modal.header" Spacing="10" Slot.Padding="14,10,10,10">
					<Border Name="modal.icon" Class="chip-cyan" Width="26" Height="26" Slot.VAlign="Center">
						<Image Source="{1}{2}.svg" TintText="true" Width="15" Height="15" Slot.HAlign="Center" Slot.VAlign="Center"/>
					</Border>
					<VBox Spacing="2" Slot.VAlign="Center">
						<Label Name="modal.caption" Class="caption" Visibility="Collapsed">{3}</Label>
						<Label Name="modal.title" Class="sheet-title" Slot.VAlign="Center">{3}</Label>
					</VBox>
					<Border Name="modal.badge.box" Class="chip" Padding="8,2" Visibility="Collapsed" Slot.VAlign="Center">
						<Label Name="modal.badge" Class="muted" FontSize="11"/>
					</Border>
					<Label Name="modal.subtitle" Class="muted" Visibility="Collapsed" Slot.VAlign="Center"/>
					<Spacer Slot.Fill="1"/>
					<Button Name="modal.pin" Style="Flat" Tooltip="Pin: keep it open while you work"><Image Source="{1}pin.svg" TintText="true" Width="14" Height="14"/></Button>
					<Button Name="modal.close" Style="Flat" Tooltip="Close (Esc)"><Image Source="{1}close.svg" TintText="true" Width="13" Height="13"/></Button>
				</HBox>
				<Separator/>
				<VBox Name="{4}" Slot.Fill="1" Slot.Padding="2,4,2,0"/>
				<HBox Height="14" Slot.Padding="0,0,8,6">
					<Spacer Slot.Fill="1"/>
					<Border Name="modal.grip" Width="16" Height="12" Tooltip="Drag to resize"><Label Class="dim" FontSize="9">◢</Label></Border>
				</HBox>
			</VBox>
			</HBox>
		</Border>)xml",
		kTop, icons, xml_escape(icon), xml_escape(upper), xml_escape(content_name));
	box_ = Rwidget_create_from_xml(xml.c_str(), xml.size());
	if (box_ == R_INVALID_ID) return;
	if (overlay_ != R_INVALID_ID) Rwidget_add_child(overlay_, box_);
	content_ = find_widget(box_, content_name.c_str());
	pin_ = find_widget(box_, "modal.pin");
	close_ = find_widget(box_, "modal.close");
	title_ = find_widget(box_, "modal.title");
	title_text_ = title;
	upper_title_ = upper;
	badge_box_ = find_widget(box_, "modal.badge.box");
	badge_ = find_widget(box_, "modal.badge");
	grip_ = find_widget(box_, "modal.grip");
	Rbutton_set_clicked_callback(pin_, &ModalPanel::on_button, this);
	Rbutton_set_clicked_callback(close_, &ModalPanel::on_button, this);
	Rwidget_set_hit_testable(grip_, R_TRUE);
	Rwidget_set_cursor(grip_, R_CURSOR_RESIZE_NWSE);
	Rwidget_set_event_callback(grip_, &ModalPanel::on_grip_event, this);
	lgrip_ = find_widget(box_, "modal.lgrip");
	Rwidget_set_hit_testable(lgrip_, R_TRUE);
	Rwidget_set_cursor(lgrip_, R_CURSOR_RESIZE_H);
	Rwidget_set_event_callback(lgrip_, &ModalPanel::on_grip_event, this);
	drag_ = std::make_unique<Draggable>(Draggable::Kind::Overlay, box_, std::initializer_list<Rid>{ find_widget(box_, "modal.header") },
		Draggable::Home{ R_HALIGN_CENTER, R_VALIGN_TOP, 0.0f, kTop, 0.0f, 0.0f });
	all_.push_back(this);
}

ModalPanel::~ModalPanel() {
	std::erase(all_, this);
	if (resizing_ == this) resizing_ = nullptr;
}

void ModalPanel::apply_size() {
	float ox = 0, oy = 0, ow = 0, oh = 0;
	Rwidget_get_rect(overlay_, &ox, &oy, &ow, &oh);
	if (drawer_) {
		// a drawer: the window's whole height at its right edge; its width the user's (else ~38%)
		int ww = 0, wh = 0;
		Rwindow_get_size(Rwidget_get_window(box_), &ww, &wh);
		if (!sized_ && ww > 0) {
			width_ = std::clamp(static_cast<float>(ww) * (width_fraction_ > 0.0f ? width_fraction_ : 0.38f), 420.0f, 900.0f);
			std::string text;
			if (!size_key_.empty() && files::read(files::config_dir() / "modal-sizes.json", text)) {
				if (auto j = Json::parse(text); j && j->is_object() && (*j)[size_key_].is_array() && (*j)[size_key_].size() == 2)
					width_ = static_cast<float>((*j)[size_key_][0].as_number());
			}
			sized_ = true;
		}
		width_ = std::clamp(width_, 360.0f, std::max(360.0f, static_cast<float>(ww) - 120.0f));
		height_ = static_cast<float>(wh);
		if (ww > 0) Rwidget_set_size(box_, width_, height_);
		return;
	}
	if (!sized_ && ow > 0.0f && !size_key_.empty()) {
		// a size of its own: the one the user gave it last time, else most of the window
		int ww = 0, wh = 0;
		Rwindow_get_size(Rwidget_get_window(box_), &ww, &wh);
		const float base_w = ww > 0 ? static_cast<float>(ww) : ow, base_h = wh > 0 ? static_cast<float>(wh) : oh;
		width_ = base_w * width_fraction_;
		height_ = base_h * height_fraction_;
		std::string text;
		if (files::read(files::config_dir() / "modal-sizes.json", text)) {
			if (auto j = Json::parse(text); j && j->is_object() && (*j)[size_key_].is_array() && (*j)[size_key_].size() == 2) {
				width_ = static_cast<float>((*j)[size_key_][0].as_number());
				height_ = static_cast<float>((*j)[size_key_][1].as_number());
			}
		}
		sized_ = true;
	}
	if (!sized_ && ow > 0.0f) {
		// first time: most of the editor area, never huge on a wide screen
		int ww = 0, wh = 0;
		Rwindow_get_size(Rwidget_get_window(box_), &ww, &wh);
		const float base_w = ww > 0 ? static_cast<float>(ww) : ow, base_h = wh > 0 ? static_cast<float>(wh) : oh;
		width_ = std::min(base_w * 0.7f, 1180.0f);
		// narrow enough to sit in the middle of the window without crossing the sidebar
		if (ww > 0) width_ = std::min(width_, std::max(640.0f, static_cast<float>(ww) - 2.0f * (ox + 8.0f)));
		height_ = std::min(base_h * 0.75f, 860.0f);
		sized_ = true;
	}
	if (ow > 0.0f) {
		width_ = std::clamp(width_, std::min(kMinWidth, ow), std::max(kMinWidth, ow - 16.0f));
		height_ = std::clamp(height_, std::min(kMinHeight, oh), std::max(kMinHeight, oh - 16.0f));
	}
	if (width_ > 0.0f && height_ > 0.0f) Rwidget_set_size(box_, width_, height_);
}

void ModalPanel::set_drawer(bool on) {
	drawer_ = on;
	if (box_ == R_INVALID_ID) return;
	set_class(box_, "overlay", !on);
	set_class(box_, "inspector", on);
	set_visible(lgrip_, on);
	set_visible(grip_, !on);
	set_visible(find_widget(box_, "modal.caption"), on);
	set_visible(find_widget(box_, "modal.icon"), !on);
	if (title_ != R_INVALID_ID) {
		set_class(title_, "sheet-title", !on);
		set_class(title_, "drawer-title", on);
		// a drawer's title: as written (its caption above says it in capitals)
		Rlabel_set_text(title_, on ? title_text_.c_str() : upper_title_.c_str());
	}
	sized_ = false;
}

void ModalPanel::center_in_window() {
	if (drawer_) {
		// a drawer sits at the window's right edge, the whole height
		Rslot_set_halign(box_, R_HALIGN_RIGHT);
		Rslot_set_valign(box_, R_VALIGN_TOP);
		Rslot_set_padding(box_, 0.0f, 0.0f, 0.0f, 0.0f);
		return;
	}
	float ox = 0, oy = 0, ow = 0, oh = 0;
	Rwidget_get_rect(overlay_, &ox, &oy, &ow, &oh);
	int ww = 0, wh = 0;
	Rwindow_get_size(Rwidget_get_window(box_), &ww, &wh);
	if (ow <= 0.0f || ww <= 0 || width_ <= 0.0f || height_ <= 0.0f) return;
	// the window's middle, in the overlay's coordinates, kept inside the overlay
	float left = (static_cast<float>(ww) - width_) * 0.5f - ox;
	float top = (static_cast<float>(wh) - height_) * 0.5f - oy;
	// too wide for the window's middle (sidebar open, small window): the editor area's middle
	if (left < 8.0f || left + width_ > ow - 8.0f) left = (ow - width_) * 0.5f;
	left = std::max(0.0f, left);
	top = std::clamp(top, 8.0f, std::max(8.0f, oh - height_ - 8.0f));
	drag_->set_home(Draggable::Home{ R_HALIGN_LEFT, R_VALIGN_TOP, left, top, 0.0f, 0.0f });
	drag_->reset();
}

void ModalPanel::set_title(const std::string& title) {
	std::string upper = title;
	std::transform(upper.begin(), upper.end(), upper.begin(), [](unsigned char c) { return static_cast<char>(std::toupper(c)); });
	title_text_ = title;
	upper_title_ = upper;
	if (title_ != R_INVALID_ID) Rlabel_set_text(title_, drawer_ ? title.c_str() : upper.c_str());
	set_text(find_widget(box_, "modal.caption"), upper);
}

void ModalPanel::set_badge(const std::string& text) {
	if (badge_ != R_INVALID_ID) Rlabel_set_text(badge_, text.c_str());
	set_visible(badge_box_, !text.empty());
}

void ModalPanel::set_subtitle(const std::string& text) {
	const Rid label = find_widget(box_, "modal.subtitle");
	set_text(label, text);
	set_visible(label, !text.empty());
}

// the dim layer under an unpinned sheet (macOS sheets darken what is behind them); shared, one per overlay
void ModalPanel::update_backdrop() {
	ModalPanel* top = nullptr;
	for (ModalPanel* m : all_) {
		if (m->visible_ && !m->pinned_) top = m;
	}
	if (!top) {
		if (backdrop_ != R_INVALID_ID) set_visible(backdrop_, false);
		return;
	}
	if (backdrop_ == R_INVALID_ID || Rwidget_get_parent(backdrop_) != top->overlay_) {
		static const char kXml[] = R"xml(<Border Class="backdrop"/>)xml";
		backdrop_ = Rwidget_create_from_xml(kXml, sizeof(kXml) - 1);
		if (backdrop_ == R_INVALID_ID) return;
		Rwidget_set_hit_testable(backdrop_, R_TRUE);
		Rwidget_add_child(top->overlay_, backdrop_);
	}
	// a drawer: the window dimmed and blurred behind it; a sheet: only dimmed
	set_class(backdrop_, "drawer-backdrop", top->drawer_);
	set_class(backdrop_, "backdrop", !top->drawer_);
	// just under the sheet in front
	Rwidget_remove_child(top->overlay_, backdrop_);
	Rwidget_remove_child(top->overlay_, top->box_);
	Rwidget_add_child(top->overlay_, backdrop_);
	Rwidget_add_child(top->overlay_, top->box_);
	set_visible(backdrop_, true);
}

void ModalPanel::raise() {
	// the last child of an overlay is drawn on top
	Rwidget_remove_child(overlay_, box_);
	Rwidget_add_child(overlay_, box_);
}

void ModalPanel::open(bool pin) {
	if (box_ == R_INVALID_ID) return;
	opened_at_ = ++opened_seq_;
	// one unpinned panel at a time: the one open gives way
	for (ModalPanel* other : all_) {
		if (other != this && other->visible_ && !other->pinned_) other->close();
	}
	if (!visible_) {
		const Rid focused = Rwindow_get_focused_widget(Rwidget_get_window(box_));
		focus_back_ = contains(focused) ? R_INVALID_ID : focused;
	}
	const bool was_visible = visible_;
	if (!was_visible) log::breadcrumb("panel", title_text_); // what was open before a crash
	if (pin) set_pinned(true);
	apply_size();
	raise();
	set_visible(box_, true);
	visible_ = true;
	// an unpinned panel always opens in the middle of the WINDOW (not of the editor area, not
	// where it was dragged last time); a pinned one stays where it was put
	if (pinned_ && was_visible) drag_->restore();
	else center_in_window();
	update_backdrop();
	if (on_open) on_open();
}

void ModalPanel::close() {
	if (!visible_) return;
	visible_ = false;
	if (resizing_ == this) resizing_ = nullptr;
	set_visible(box_, false);
	update_backdrop();
	if (usable(focus_back_)) Rwidget_focus(focus_back_);
	focus_back_ = R_INVALID_ID;
	if (on_close) on_close();
}

void ModalPanel::toggle() {
	if (visible_) close();
	else open();
}

void ModalPanel::set_pinned(bool pinned) {
	pinned_ = pinned;
	set_class(pin_, "active", pinned);
	if (visible_) update_backdrop();
	Rwidget_set_attribute(pin_, "Tooltip", pinned ? "Unpin: close it like any modal" : "Pin: keep it open while you work");
}

bool ModalPanel::contains(Rid widget) const {
	for (Rid w = widget; w != R_INVALID_ID; w = Rwidget_get_parent(w)) {
		if (w == box_) return true;
	}
	return false;
}

bool ModalPanel::any_visible() {
	return std::any_of(all_.begin(), all_.end(), [](const ModalPanel* m) { return m->visible_; });
}

void ModalPanel::on_button(Rid button, void* user_data) {
	auto* self = static_cast<ModalPanel*>(user_data);
	if (button == self->close_) {
		self->close();
	} else if (button == self->pin_) {
		// unpinned: a plain modal again (Esc or a click outside closes it)
		self->set_pinned(!self->pinned_);
	}
}

void ModalPanel::set_size_policy(const std::string& key, float width_fraction, float height_fraction) {
	size_key_ = key;
	width_fraction_ = std::clamp(width_fraction, 0.3f, 1.0f);
	height_fraction_ = std::clamp(height_fraction, 0.3f, 1.0f);
	sized_ = false;
}

void ModalPanel::save_size() const {
	if (size_key_.empty() || width_ <= 0.0f || height_ <= 0.0f) return;
	const fs::path path = files::config_dir() / "modal-sizes.json";
	std::string text;
	Json j = Json::object();
	if (files::read(path, text)) {
		if (auto old = Json::parse(text); old && old->is_object()) j = std::move(*old);
	}
	Json size = Json::array();
	size.push(Json(static_cast<double>(std::round(width_))));
	size.push(Json(static_cast<double>(std::round(height_))));
	j.set(size_key_, std::move(size));
	std::error_code error;
	fs::create_directories(files::config_dir(), error);
	files::write(path, j.dump());
}

int ModalPanel::on_grip_event(Rid, const REvent* event, void* user_data) {
	auto* self = static_cast<ModalPanel*>(user_data);
	if (event->type != R_EVENT_MOUSE_DOWN || event->button != R_MOUSE_LEFT) return R_FALSE;
	resizing_ = self;
	self->grab_x_ = event->x;
	self->grab_y_ = event->y;
	self->start_w_ = self->width_;
	self->start_h_ = self->height_;
	return R_TRUE;
}

bool ModalPanel::on_window_event(Rid window, const REvent& event) {
	if (resizing_) {
		ModalPanel* self = resizing_;
		if (!usable(self->box_)) {
			resizing_ = nullptr;
			return false;
		}
		if (event.type == R_EVENT_MOUSE_MOVE) {
			if (!Rwindow_is_mouse_button_down(window, R_MOUSE_LEFT)) {
				resizing_ = nullptr;
				return false;
			}
			if (self->drawer_) {
				// its left edge: wider to the left
				self->width_ = self->start_w_ - (event.x - self->grab_x_);
			} else {
				self->width_ = self->start_w_ + (event.x - self->grab_x_);
				self->height_ = self->start_h_ + (event.y - self->grab_y_);
			}
			self->apply_size();
			return true;
		}
		if (event.type == R_EVENT_MOUSE_UP && event.button == R_MOUSE_LEFT) {
			resizing_ = nullptr;
			self->save_size();
			return true;
		}
	}
	if (event.type == R_EVENT_KEY_DOWN && event.key == R_KEY_ESCAPE && !Rwindow_has_popup(window)) {
		// (Mod+W: close_front, which closes a pinned one too)
		// a drawer of a view (the changes drawer) first: it floats over everything
		for (auto it = escape_hooks_.rbegin(); it != escape_hooks_.rend(); ++it) {
			if (it->second && it->second()) return true;
		}
		// Esc closes the panel that has the keyboard, else the unpinned one in front
		// (a pinned panel stays unless it has the keyboard: Esc belongs to the editor then)
		const Rid focused = Rwindow_get_focused_widget(window);
		for (auto it = all_.rbegin(); it != all_.rend(); ++it) {
			if ((*it)->visible_ && (*it)->contains(focused)) {
				(*it)->close();
				return true;
			}
		}
		for (ModalPanel* m : all_) {
			if (m->visible_ && !m->pinned_) {
				m->close();
				return true;
			}
		}
		return false;
	}
	if (event.type == R_EVENT_MOUSE_DOWN && !Rwindow_has_popup(window)) {
		// a click outside closes the unpinned panel (pinned ones stay)
		for (ModalPanel* m : all_) {
			if (m->visible_ && !m->pinned_ && !m->contains(event.target)) m->close();
		}
	}
	return false;
}

bool ModalPanel::close_front(Rid window) {
	for (auto it = escape_hooks_.rbegin(); it != escape_hooks_.rend(); ++it) {
		if (it->second && it->second()) return true;
	}
	const Rid focused = Rwindow_get_focused_widget(window);
	for (auto it = all_.rbegin(); it != all_.rend(); ++it) {
		if ((*it)->visible_ && (*it)->contains(focused)) {
			(*it)->close();
			return true;
		}
	}
	ModalPanel* last = nullptr;
	for (ModalPanel* m : all_) {
		if (m->visible_ && (!last || m->opened_at_ > last->opened_at_)) last = m;
	}
	if (!last) return false;
	last->close();
	return true;
}

} // namespace ed
