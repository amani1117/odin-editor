#include "session/clips.hpp"

#include "session/session_workspace.hpp"
#include "core/files.hpp"
#include "core/json.hpp"

#include <algorithm>
#include <chrono>
#include <format>

namespace ed::session {

std::string Clip::title() const {
	if (!label.empty()) return label;
	size_t start = 0;
	while (start < text.size()) {
		size_t end = text.find('\n', start);
		if (end == std::string::npos) end = text.size();
		std::string_view line(text.data() + start, end - start);
		while (!line.empty() && (line.front() == ' ' || line.front() == '\t')) line.remove_prefix(1);
		while (!line.empty() && (line.back() == ' ' || line.back() == '\r' || line.back() == '\t')) line.remove_suffix(1);
		if (!line.empty() && line != "```" && !(line.starts_with("```") && line.find(' ') == std::string_view::npos)) return std::string(line);
		start = end + 1;
	}
	return {};
}

namespace {

// cut at a byte budget without splitting a UTF-8 character
std::string cut(std::string text, size_t max) {
	if (text.size() <= max) return text;
	size_t at = max;
	while (at > 0 && (static_cast<unsigned char>(text[at]) & 0xC0) == 0x80) --at;
	text.resize(at);
	return text;
}

int64_t now_seconds() {
	return std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count();
}

} // namespace

void ClipList::load() {
	items_.clear();
	std::string text;
	if (!file_.empty() && files::read(file_, text)) from_json(text);
}

bool ClipList::save() const {
	if (file_.empty()) return false;
	std::error_code error;
	std::filesystem::create_directories(file_.parent_path(), error);
	return files::write(file_, to_json());
}

std::string ClipList::add(Clip clip) {
	clip.text = cut(std::move(clip.text), kMaxBytes);
	if (clip.text.find_first_not_of(" \t\r\n") == std::string::npos) return {};
	if (clip.created == 0) clip.created = now_seconds();
	if (clip.id.empty() || find(clip.id)) clip.id = std::format("{}-{}", clip.created, next_++);
	while (find(clip.id)) clip.id = std::format("{}-{}", clip.created, next_++);
	items_.insert(items_.begin(), std::move(clip));
	if (items_.size() > kMaxClips) items_.resize(kMaxClips);
	return items_.front().id;
}

bool ClipList::edit(std::string_view id, std::string text, std::string label) {
	for (Clip& c : items_) {
		if (c.id != id) continue;
		text = cut(std::move(text), kMaxBytes);
		if (text.find_first_not_of(" \t\r\n") == std::string::npos) return false;
		c.text = std::move(text);
		c.label = std::move(label);
		return true;
	}
	return false;
}

bool ClipList::remove(std::string_view id) {
	const auto before = items_.size();
	std::erase_if(items_, [&](const Clip& c) { return c.id == id; });
	return items_.size() != before;
}

const Clip* ClipList::find(std::string_view id) const {
	for (const Clip& c : items_) {
		if (c.id == id) return &c;
	}
	return nullptr;
}

std::string ClipList::to_json() const {
	Json list = Json::array();
	for (const Clip& c : items_) {
		list.push(Json::object({ { "id", c.id }, { "text", c.text }, { "label", c.label }, { "source", c.source }, { "emoji", c.emoji },
			{ "created", static_cast<double>(c.created) }, { "block", c.block }, { "block_start", c.block_start } }));
	}
	return Json::object({ { "version", 1 }, { "clips", std::move(list) } }).dump() + "\n";
}

void ClipList::from_json(std::string_view text) {
	items_.clear();
	const auto root = Json::parse(text);
	if (!root || !root->is_object()) return;
	for (const Json& j : (*root)["clips"].items()) {
		if (!j.is_object() || !j["text"].is_string()) continue;
		Clip c;
		c.id = j["id"].as_string();
		c.text = cut(j["text"].as_string(), kMaxBytes);
		c.label = j["label"].as_string();
		c.source = j["source"].as_string();
		c.emoji = j["emoji"].as_string();
		c.created = static_cast<int64_t>(j["created"].as_number());
		c.block = j["block"].is_number() ? j["block"].as_int() : -1;
		c.block_start = j["block_start"].as_string();
		if (c.text.empty()) continue;
		if (c.id.empty() || find(c.id)) c.id = std::format("{}-{}", c.created, next_++);
		items_.push_back(std::move(c));
		if (items_.size() >= kMaxClips) break;
	}
}

std::filesystem::path clips_file(std::string_view session_key) {
	std::filesystem::path f = session_workspace_file(session_key);
	f.replace_extension(".clips.json");
	return f;
}

} // namespace ed::session
