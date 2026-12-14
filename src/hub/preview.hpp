// A deliverable Claude made, shown instead of its source: an HTML report as Markdown (sanitized:
// no script runs, nothing is fetched) with "Open in browser"; a CSV / TSV file as a table that
// sorts by a column (a click on its header) and filters as you type. Read off the UI thread;
// a large table only paints the rows in view (core/rich_list).
#pragma once

#include "hub/hub_model.hpp"

#include <Raven.h>

#include <memory>
#include <string>
#include <vector>

namespace ed {

class EditorApp;
class ModalPanel;
class RichList;
namespace session {
class ChatView;
class Conversation;
}

namespace hub {

class Preview {
public:
	explicit Preview(EditorApp& app);
	~Preview();
	Preview(const Preview&) = delete;
	Preview& operator=(const Preview&) = delete;

	// HTML or a table: read in the background, then shown; false when it is neither
	bool open(const fs::path& path);
	bool is_open() const;
	// tests
	std::string test_dump() const;
	void test_sort(size_t column);

private:
	bool build();
	void show_html(const std::string& markdown);
	void show_table();
	void fill_table();
	static void on_button(Rid button, void* user_data);
	static void on_filter(Rid input, const char* text, void* user_data);

	EditorApp& app_;
	std::unique_ptr<ModalPanel> modal_;
	std::unique_ptr<RichList> table_;
	std::unique_ptr<session::Conversation> conv_;
	std::unique_ptr<session::ChatView> view_;
	Rid root_ = R_INVALID_ID, filter_ = R_INVALID_ID, info_ = R_INVALID_ID, html_box_ = R_INVALID_ID, table_box_ = R_INVALID_ID;
	Rid browser_ = R_INVALID_ID, as_text_ = R_INVALID_ID, copy_ = R_INVALID_ID;
	fs::path path_;
	PreviewKind kind_ = PreviewKind::None;
	std::string markdown_;
	std::vector<std::vector<std::string>> rows_;
	std::vector<size_t> order_; // the data rows shown (filtered, sorted): indexes into rows_
	int sort_column_ = -1;
	bool sort_down_ = false;
	uint32_t revision_ = 0;
	uint64_t generation_ = 0;
	std::shared_ptr<bool> alive_ = std::make_shared<bool>(true);
};

} // namespace hub
} // namespace ed
