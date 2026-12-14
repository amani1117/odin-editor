// What the composer of a Claude session sends besides its text: images
// (dropped, pasted) and the "@path" mentions dropped files become.
//
// Claude Code's stream-json input takes a user message whose content is an
// array of blocks: {"type":"image","source":{"type":"base64","media_type":
// "image/png","data":...}} and {"type":"text","text":...}; "@path" in the text
// (quoted when it has spaces: @"a b/c.txt") is read by Claude Code itself.
#pragma once

#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace ed::session {

namespace fs = std::filesystem;

struct ImageAttachment {
	std::string name;       // shown on its chip
	std::string media_type; // image/png, image/jpeg, image/gif, image/webp
	std::string data;       // the file's bytes
	int width = 0, height = 0; // 0 when not known
	// markdown sent with the next message's text (an element picked in the browser, its console
	// errors): the chip shows `name`; `data` may be empty then (no picture)
	std::string context;
};

// what the API takes per image
inline constexpr size_t kMaxImageBytes = 5u * 1024u * 1024u;
inline constexpr int kMaxImageSide = 8000;

// "image/png" for a.png ... ; "" when the extension is no image Claude reads
std::string image_media_type(const fs::path& path);
// an image file read for sending; nullopt with `error` set when it cannot be
std::optional<ImageAttachment> image_from_file(const fs::path& path, std::string& error);
// pixels (the clipboard) as a PNG, made smaller until it fits kMaxImageBytes
std::optional<ImageAttachment> image_from_rgba(const unsigned char* rgba, int width, int height, std::string name, std::string& error);

// "@src/a.go " for a path below `cwd`, "@/abs/path " outside it, quoted when it has spaces
std::string mention_for(const fs::path& path, const fs::path& cwd);

std::string base64(std::string_view bytes);

struct Extent {
	float width = 0.0f, height = 0.0f;
};
// `width` x `height` made to fit in max_w x max_h, its shape kept (never larger than it is)
Extent fit_extent(int width, int height, float max_w, float max_h);
// a thumbnail's width for a picture of `height` (0 when not known yet: a 4:3 box)
float thumbnail_width(int width, int height, float thumb_height);

// base64 text back to bytes (whitespace skipped); nullopt when it is not base64
std::optional<std::string> base64_decode(std::string_view text);
} // namespace ed::session
