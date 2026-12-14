// Pictures of the images a Claude session sends: small textures for the composer's
// chips and the chat (decoded and made smaller on a worker, a bounded cache), and a
// modal that shows one image fitted to the window.
#pragma once

#include "session/agent_protocol.hpp"

#include <Raven.h>

#include <functional>
#include <list>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace ed {
class ModalPanel;
}

namespace ed::session {

// the bytes of an image (decoded when it came as base64)
std::string image_bytes(const BlockImage& image);

// Small textures of images, shared by the composer and the chat (UI thread only).
class Thumbnails {
public:
	static Thumbnails& get();
	// the texture of `image`'s thumbnail, R_INVALID_ID while it is made (then `ready` runs once,
	// on the UI thread) or when it cannot be (failed: true). width / height: the picture's own size.
	Rid texture(const BlockImageRef& image, const std::function<void()>& ready, int* width = nullptr, int* height = nullptr,
		bool* failed = nullptr);
	void clear();

private:
	struct Entry {
		std::weak_ptr<const BlockImage> image;
		Rid texture = R_INVALID_ID;
		int width = 0, height = 0;
		bool pending = false, failed = false;
		std::vector<std::function<void()>> waiting;
		std::list<const BlockImage*>::iterator lru;
	};
	void touch(Entry& e, const BlockImage* key);
	void trim();
	std::unordered_map<const BlockImage*, Entry> entries_;
	std::list<const BlockImage*> lru_; // most recent first
	std::shared_ptr<bool> alive_ = std::make_shared<bool>(true);
};

// One image fitted to the window, in a modal (Esc closes).
class ImagePreview {
public:
	explicit ImagePreview(Rid overlay, const std::string& ui_dir);
	~ImagePreview();
	void open(const BlockImageRef& image);

private:
	std::unique_ptr<ModalPanel> modal_;
	Rid image_ = R_INVALID_ID, caption_ = R_INVALID_ID, box_ = R_INVALID_ID;
	Rid texture_ = R_INVALID_ID;
	BlockImageRef shown_;
	int width_ = 0, height_ = 0;
	std::shared_ptr<bool> alive_ = std::make_shared<bool>(true);
	void fit();
	void release();
};

} // namespace ed::session
