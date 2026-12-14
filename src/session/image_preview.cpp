#include "session/image_preview.hpp"

#include "core/modal_panel.hpp"
#include "core/raven.hpp"
#include "core/ui_kit.hpp"

#include <algorithm>
#include <cmath>
#include <format>

namespace ed::session {

namespace {

constexpr size_t kMaxThumbnails = 96;     // textures kept (each at most kThumbPixels wide / high)
constexpr int kThumbPixels = 320;          // the longest side of a thumbnail's texture

// rgba `w` x `h` averaged down to fit in `max` x `max` (box filter)
std::vector<uint8_t> shrink(const uint8_t* rgba, int w, int h, int max, int& out_w, int& out_h) {
	const Extent e = fit_extent(w, h, static_cast<float>(max), static_cast<float>(max));
	out_w = std::max(1, static_cast<int>(std::lround(e.width)));
	out_h = std::max(1, static_cast<int>(std::lround(e.height)));
	std::vector<uint8_t> out(static_cast<size_t>(out_w) * static_cast<size_t>(out_h) * 4u);
	for (int y = 0; y < out_h; ++y) {
		const int y0 = y * h / out_h, y1 = std::max(y0 + 1, (y + 1) * h / out_h);
		for (int x = 0; x < out_w; ++x) {
			const int x0 = x * w / out_w, x1 = std::max(x0 + 1, (x + 1) * w / out_w);
			unsigned sum[4] = { 0, 0, 0, 0 };
			for (int sy = y0; sy < y1; ++sy) {
				const uint8_t* row = rgba + (static_cast<size_t>(sy) * static_cast<size_t>(w) + static_cast<size_t>(x0)) * 4u;
				for (int sx = x0; sx < x1; ++sx, row += 4) {
					for (int c = 0; c < 4; ++c) sum[c] += row[c];
				}
			}
			const unsigned n = static_cast<unsigned>((y1 - y0) * (x1 - x0));
			uint8_t* px = &out[(static_cast<size_t>(y) * static_cast<size_t>(out_w) + static_cast<size_t>(x)) * 4u];
			for (int c = 0; c < 4; ++c) px[c] = static_cast<uint8_t>(sum[c] / n);
		}
	}
	return out;
}

} // namespace

std::string image_bytes(const BlockImage& image) {
	if (!image.base64) return image.data;
	auto bytes = base64_decode(image.data);
	return bytes ? std::move(*bytes) : std::string();
}

// ---------------------------------------------------------------------------
//  Thumbnails
// ---------------------------------------------------------------------------

Thumbnails& Thumbnails::get() {
	static Thumbnails instance;
	return instance;
}

void Thumbnails::touch(Entry& e, const BlockImage* key) {
	lru_.erase(e.lru);
	lru_.push_front(key);
	e.lru = lru_.begin();
}

void Thumbnails::trim() {
	// the least recently shown ones, and those whose image is gone
	while (lru_.size() > kMaxThumbnails) {
		const BlockImage* key = lru_.back();
		auto it = entries_.find(key);
		if (it != entries_.end() && it->second.pending) break; // still on its way: kept
		lru_.pop_back();
		if (it == entries_.end()) continue;
		if (it->second.texture != R_INVALID_ID && Ris_initialized()) Rtexture_destroy(it->second.texture);
		entries_.erase(it);
	}
}

Rid Thumbnails::texture(const BlockImageRef& image, const std::function<void()>& ready, int* width, int* height, bool* failed) {
	if (failed) *failed = false;
	if (!image) return R_INVALID_ID;
	const BlockImage* key = image.get();
	auto it = entries_.find(key);
	if (it != entries_.end() && it->second.image.expired()) {
		// another image now lives at this address
		if (it->second.texture != R_INVALID_ID && Ris_initialized()) Rtexture_destroy(it->second.texture);
		lru_.erase(it->second.lru);
		entries_.erase(it);
		it = entries_.end();
	}
	if (it == entries_.end()) {
		Entry e;
		e.image = image;
		lru_.push_front(key);
		e.lru = lru_.begin();
		it = entries_.emplace(key, std::move(e)).first;
		Entry& entry = it->second;
		if (image->data.empty()) {
			entry.failed = true; // not kept (too many images in the transcript)
		} else {
			entry.pending = true;
			if (ready) entry.waiting.push_back(ready);
			std::weak_ptr<bool> alive = alive_;
			run_async([this, alive, image] {
				const std::string bytes = image_bytes(*image);
				int w = 0, h = 0, tw = 0, th = 0;
				std::vector<uint8_t> small;
				if (uint8_t* rgba = bytes.empty() ? nullptr : Rimage_decode(bytes.data(), bytes.size(), &w, &h)) {
					small = shrink(rgba, w, h, kThumbPixels, tw, th);
					Rpixels_free(rgba);
				}
				post_ui([this, alive, key = image.get(), weak = std::weak_ptr<const BlockImage>(image), small = std::move(small), w, h, tw, th] {
					if (!alive.lock()) return;
					auto found = entries_.find(key);
					if (found == entries_.end() || found->second.image.lock() != weak.lock()) return;
					Entry& e = found->second;
					e.pending = false;
					e.width = w;
					e.height = h;
					if (small.empty() || !Ris_initialized()) e.failed = true;
					else {
						e.texture = Rtexture_create_from_pixels(small.data(), tw, th);
						if (e.texture == R_INVALID_ID) e.failed = true;
					}
					auto waiting = std::move(e.waiting);
					trim();
					for (auto& done : waiting) done();
				});
			});
		}
		trim();
		it = entries_.find(key);
		if (it == entries_.end()) return R_INVALID_ID;
	} else {
		touch(it->second, key);
		if (it->second.pending && ready) it->second.waiting.push_back(ready);
	}
	const Entry& e = it->second;
	if (width) *width = e.width;
	if (height) *height = e.height;
	if (failed) *failed = e.failed;
	return e.texture;
}

void Thumbnails::clear() {
	for (auto& [key, e] : entries_) {
		if (e.texture != R_INVALID_ID && Ris_initialized()) Rtexture_destroy(e.texture);
	}
	entries_.clear();
	lru_.clear();
}

// ---------------------------------------------------------------------------
//  The preview modal
// ---------------------------------------------------------------------------

ImagePreview::ImagePreview(Rid overlay, const std::string& ui_dir) {
	modal_ = std::make_unique<ModalPanel>(overlay, ui_dir, "Image", "file", "image.preview");
	const char xml[] = R"(<VBox Spacing="8" Slot.Padding="12,8,12,10">
		<Border Name="image.box" Slot.Fill="1"><Image Name="image.view" Slot.HAlign="Center" Slot.VAlign="Center"/></Border>
		<Label Name="image.caption" Class="dim" Wrap="false"/>
	</VBox>)";
	const Rid root = Rwidget_create_from_xml(xml, sizeof(xml) - 1);
	if (root == R_INVALID_ID || modal_->content() == R_INVALID_ID) return;
	Rwidget_add_child(modal_->content(), root);
	Rslot_set_fill(root, 1.0f);
	box_ = Rwidget_find(root, "image.box");
	image_ = Rwidget_find(root, "image.view");
	caption_ = Rwidget_find(root, "image.caption");
	Rimage_set_stretch(image_, R_STRETCH_FIT);
	Rimage_set_corner_radius(image_, 6.0f);
	modal_->on_close = [this] { release(); };
}

ImagePreview::~ImagePreview() {
	*alive_ = false;
	release();
}

void ImagePreview::release() {
	if (texture_ != R_INVALID_ID && Ris_initialized()) {
		if (image_ != R_INVALID_ID && Rwidget_is_valid(image_)) Rimage_set_texture(image_, R_INVALID_ID);
		Rtexture_destroy(texture_);
	}
	texture_ = R_INVALID_ID;
	shown_.reset();
}

void ImagePreview::fit() {
	// the picture as large as the modal allows, never larger than it is
	if (image_ == R_INVALID_ID || width_ <= 0) return;
	float x = 0, y = 0, w = 0, h = 0;
	Rwidget_get_rect(box_, &x, &y, &w, &h);
	if (w <= 0.0f || h <= 0.0f) {
		w = 900.0f;
		h = 600.0f;
	}
	const Extent e = fit_extent(width_, height_, w, h);
	Rwidget_set_size(image_, std::max(16.0f, e.width), std::max(16.0f, e.height));
}

void ImagePreview::open(const BlockImageRef& image) {
	if (!image || !modal_ || image_ == R_INVALID_ID) return;
	release();
	shown_ = image;
	width_ = height_ = 0;
	const double kb = static_cast<double>(image->base64 ? image->data.size() * 3 / 4 : image->data.size()) / 1024.0;
	const std::string size = kb >= 1024.0 ? std::format("{:.1f} MB", kb / 1024.0) : std::format("{:.0f} KB", kb);
	set_text(caption_, image->data.empty() ? image->name + " \xC2\xB7 not kept (too many images in this session)" : image->name + " \xC2\xB7 " + size);
	modal_->open();
	if (image->data.empty()) return;
	// the whole picture, decoded on a worker
	std::weak_ptr<bool> alive = alive_;
	run_async([this, alive, image] {
		const std::string bytes = image_bytes(*image);
		int w = 0, h = 0;
		uint8_t* rgba = bytes.empty() ? nullptr : Rimage_decode(bytes.data(), bytes.size(), &w, &h);
		std::vector<uint8_t> pixels;
		if (rgba) {
			pixels.assign(rgba, rgba + static_cast<size_t>(w) * static_cast<size_t>(h) * 4u);
			Rpixels_free(rgba);
		}
		post_ui([this, alive, image, pixels = std::move(pixels), w, h] {
			if (!alive.lock() || !*alive.lock() || shown_ != image || !modal_->visible()) return;
			if (pixels.empty()) {
				set_text(caption_, image->name + " \xC2\xB7 this format cannot be shown here");
				return;
			}
			texture_ = Rtexture_create_from_pixels(pixels.data(), w, h);
			if (texture_ == R_INVALID_ID) return;
			Rtexture_set_filter(texture_, R_FILTER_LINEAR);
			width_ = w;
			height_ = h;
			Rimage_set_texture(image_, texture_);
			const std::string caption = Rlabel_get_text(caption_) ? std::string(Rlabel_get_text(caption_)) : std::string();
			set_text(caption_, std::format("{} \xC2\xB7 {}\xC3\x97{}", caption, w, h));
			fit();
			// the modal's size is known after its first layout
			post_ui([this, alive] {
				if (alive.lock() && *alive.lock()) fit();
			});
		});
	});
}

} // namespace ed::session
