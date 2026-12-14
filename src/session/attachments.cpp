#include "session/attachments.hpp"

#include "core/files.hpp"
#include "core/png_encode.hpp"

#include <algorithm>
#include <cmath>
#include <cctype>
#include <format>
#include <vector>

namespace ed::session {

std::string image_media_type(const fs::path& path) {
	std::string ext = path.extension().string();
	std::transform(ext.begin(), ext.end(), ext.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
	if (ext == ".png") return "image/png";
	if (ext == ".jpg" || ext == ".jpeg") return "image/jpeg";
	if (ext == ".gif") return "image/gif";
	if (ext == ".webp") return "image/webp";
	return {};
}

std::optional<ImageAttachment> image_from_file(const fs::path& path, std::string& error) {
	ImageAttachment image;
	image.media_type = image_media_type(path);
	image.name = path.filename().string();
	if (image.media_type.empty()) {
		error = std::format("{}: not an image the agent reads (png, jpg, gif, webp)", image.name);
		return std::nullopt;
	}
	std::error_code ec;
	const auto size = fs::file_size(path, ec);
	if (ec) {
		error = std::format("{}: cannot be read", image.name);
		return std::nullopt;
	}
	if (size > kMaxImageBytes) {
		error = std::format("{} is {:.1f} MB: the agent takes images up to 5 MB", image.name, static_cast<double>(size) / (1024.0 * 1024.0));
		return std::nullopt;
	}
	if (!files::read(path, image.data) || image.data.empty()) {
		error = std::format("{}: cannot be read", image.name);
		return std::nullopt;
	}
	return image;
}

namespace {

// half the size: each pixel the mean of 2 x 2
std::vector<unsigned char> halve(const unsigned char* src, int w, int h, int& nw, int& nh) {
	nw = std::max(1, w / 2);
	nh = std::max(1, h / 2);
	std::vector<unsigned char> out(static_cast<size_t>(nw) * static_cast<size_t>(nh) * 4);
	for (int y = 0; y < nh; ++y) {
		for (int x = 0; x < nw; ++x) {
			for (int c = 0; c < 4; ++c) {
				int sum = 0;
				for (int dy = 0; dy < 2; ++dy) {
					for (int dx = 0; dx < 2; ++dx) {
						const int sx = std::min(w - 1, x * 2 + dx), sy = std::min(h - 1, y * 2 + dy);
						sum += src[(static_cast<size_t>(sy) * static_cast<size_t>(w) + static_cast<size_t>(sx)) * 4 + static_cast<size_t>(c)];
					}
				}
				out[(static_cast<size_t>(y) * static_cast<size_t>(nw) + static_cast<size_t>(x)) * 4 + static_cast<size_t>(c)] = static_cast<unsigned char>(sum / 4);
			}
		}
	}
	return out;
}

} // namespace

std::optional<ImageAttachment> image_from_rgba(const unsigned char* rgba, int width, int height, std::string name, std::string& error) {
	if (!rgba || width <= 0 || height <= 0) {
		error = "the clipboard has no image";
		return std::nullopt;
	}
	std::vector<unsigned char> smaller;
	const unsigned char* pixels = rgba;
	int w = width, h = height;
	for (int round = 0; round < 8; ++round) {
		if (w <= kMaxImageSide && h <= kMaxImageSide) {
			std::string png = encode_png(pixels, w, h);
			if (png.empty()) break;
			if (png.size() <= kMaxImageBytes) {
				ImageAttachment image;
				image.name = std::move(name);
				image.media_type = "image/png";
				image.data = std::move(png);
				image.width = w;
				image.height = h;
				return image;
			}
		}
		int nw = 0, nh = 0;
		std::vector<unsigned char> next = halve(pixels, w, h, nw, nh);
		smaller = std::move(next);
		pixels = smaller.data();
		w = nw;
		h = nh;
	}
	error = "the image could not be made small enough for the agent (5 MB)";
	return std::nullopt;
}

std::string mention_for(const fs::path& path, const fs::path& cwd) {
	std::string rel = cwd.empty() ? files::generic(path) : files::relative_to(path, cwd);
	if (rel.empty() || rel.starts_with("..")) rel = files::generic(path);
	// a remote file outside the session's folder: its path on that host (what Claude there reads)
	if (const std::string base = files::remote_base(rel); !base.empty()) rel = files::remote_canonical(rel).substr(base.size());
	std::error_code ec;
	if (fs::is_directory(path, ec) && !rel.ends_with('/')) rel += '/';
	if (rel.find(' ') != std::string::npos) rel = "\"" + rel + "\"";
	return "@" + rel + " ";
}

std::string base64(std::string_view bytes) {
	static constexpr char kTable[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
	std::string out;
	out.reserve((bytes.size() + 2) / 3 * 4);
	auto byte = [&](size_t i) { return static_cast<unsigned>(static_cast<unsigned char>(bytes[i])); };
	size_t i = 0;
	for (; i + 2 < bytes.size(); i += 3) {
		const unsigned v = (byte(i) << 16) | (byte(i + 1) << 8) | byte(i + 2);
		out += kTable[(v >> 18) & 63];
		out += kTable[(v >> 12) & 63];
		out += kTable[(v >> 6) & 63];
		out += kTable[v & 63];
	}
	if (i < bytes.size()) {
		unsigned v = byte(i) << 16;
		if (i + 1 < bytes.size()) v |= byte(i + 1) << 8;
		out += kTable[(v >> 18) & 63];
		out += kTable[(v >> 12) & 63];
		out += i + 1 < bytes.size() ? kTable[(v >> 6) & 63] : '=';
		out += '=';
	}
	return out;
}

Extent fit_extent(int width, int height, float max_w, float max_h) {
	if (width <= 0 || height <= 0) return { 0.0f, 0.0f };
	const float scale = std::min({ 1.0f, max_w / static_cast<float>(width), max_h / static_cast<float>(height) });
	return { static_cast<float>(width) * scale, static_cast<float>(height) * scale };
}

float thumbnail_width(int width, int height, float thumb_height) {
	if (width <= 0 || height <= 0) return std::round(thumb_height * 4.0f / 3.0f);
	const float aspect = std::clamp(static_cast<float>(width) / static_cast<float>(height), 0.4f, 3.0f) /* very long or tall: cut */;
	return std::round(thumb_height * aspect);
}

std::optional<std::string> base64_decode(std::string_view text) {
	auto value = [](char c) -> int {
		if (c >= 'A' && c <= 'Z') return c - 'A';
		if (c >= 'a' && c <= 'z') return c - 'a' + 26;
		if (c >= '0' && c <= '9') return c - '0' + 52;
		if (c == '+' || c == '-') return 62;
		if (c == '/' || c == '_') return 63;
		return -1;
	};
	std::string out;
	out.reserve(text.size() / 4 * 3);
	unsigned buffer = 0;
	int bits = 0;
	for (const char c : text) {
		if (c == '=') break;
		if (c == ' ' || c == '\n' || c == '\r' || c == '\t') continue;
		const int v = value(c);
		if (v < 0) return std::nullopt;
		buffer = (buffer << 6) | static_cast<unsigned>(v);
		bits += 6;
		if (bits >= 8) {
			bits -= 8;
			out += static_cast<char>((buffer >> bits) & 0xFFu);
		}
	}
	return out;
}

} // namespace ed::session
