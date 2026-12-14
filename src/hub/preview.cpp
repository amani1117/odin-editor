#include "hub/preview.hpp"

#include "app/editor_app.hpp"
#include "session/agent_protocol.hpp"
#include "session/chat_view.hpp"
#include "core/files.hpp"
#include "core/modal_panel.hpp"
#include "core/raven.hpp"
#include "core/rich_list.hpp"
#include "core/toast.hpp"
#include "editor/document_manager.hpp"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <format>

namespace ed::hub {

namespace {

std::string lower(std::string s) {
	std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
	return s;
}

std::string cell_text(const std::string& s) {
	std::string out;
	for (char c : s) out += (c == '\n' || c == '\r' || c == '\t') ? ' ' : c;
	return out;
}

} // namespace

Preview::Preview(EditorApp& app) : app_(app) {}

Preview::~Preview() { *alive_ = false; }

bool Preview::is_open() const { return modal_ && modal_->visible(); }

bool Preview::build() {
	if (root_ != R_INVALID_ID) return true;
	const Rid find = app_.widget("findwidget");
	const Rid overlay = find != R_INVALID_ID ? Rwidget_get_parent(find) : R_INVALID_ID;
	if (overlay == R_INVALID_ID) return false;
	modal_ = std::make_unique<ModalPanel>(overlay, files::generic(app_.ui_dir()), "Preview", "file", "preview.content");
	modal_->set_size_policy("preview", 0.8f, 0.85f);
	root_ = Rwidget_create_from_xml_file(files::generic(app_.ui_dir() / "panels" / "preview.xml").c_str());
	if (root_ == R_INVALID_ID) return false;
	Rwidget_add_child(modal_->content(), root_);
	Rslot_set_fill(root_, 1.0f);
	filter_ = Rwidget_find(root_, "pv.filter");
	info_ = Rwidget_find(root_, "pv.info");
	html_box_ = Rwidget_find(root_, "pv.html");
	table_box_ = Rwidget_find(root_, "pv.table");
	browser_ = Rwidget_find(root_, "pv.browser");
	as_text_ = Rwidget_find(root_, "pv.text");
	copy_ = Rwidget_find(root_, "pv.copy");
	for (Rid b : { browser_, as_text_, copy_ }) Rbutton_set_clicked_callback(b, &Preview::on_button, this);
	Rtext_input_set_changed_callback(filter_, &Preview::on_filter, this);

	conv_ = std::make_unique<session::Conversation>();
	view_ = std::make_unique<session::ChatView>(Rfont_get_default(), app_.code_font(), app_.config().font_size);
	view_->set_conversation(conv_.get());
	view_->fold_steps = false;
	view_->document = true;
	Rwidget_add_child(html_box_, view_->widget());
	Rslot_set_fill(view_->widget(), 1.0f);

	table_ = std::make_unique<RichList>();
	Rwidget_add_child(table_box_, table_->widget());
	Rslot_set_fill(table_->widget(), 1.0f);
	table_->on_action = [this](int, const std::string& action) {
		if (action.starts_with("sort:")) test_sort(static_cast<size_t>(std::atoi(action.c_str() + 5)));
	};
	return true;
}

bool Preview::open(const fs::path& path) {
	const PreviewKind kind = preview_kind(path);
	if (kind != PreviewKind::Html && kind != PreviewKind::Table) return false;
	if (!build()) return false;
	path_ = path;
	kind_ = kind;
	modal_->set_title("Preview \xC2\xB7 " + path.filename().string());
	set_visible(filter_, kind == PreviewKind::Table);
	set_visible(html_box_, kind == PreviewKind::Html);
	set_visible(table_box_, kind == PreviewKind::Table);
	Rbutton_set_text(browser_, kind == PreviewKind::Html ? "Open in browser" : "Open with app");
	Rtext_input_set_text(filter_, "");
	set_text(info_, "Reading " + path.filename().string() + "\xE2\x80\xA6");
	rows_.clear();
	order_.clear();
	markdown_.clear();
	sort_column_ = -1;
	modal_->open();
	const uint64_t generation = ++generation_;
	std::weak_ptr<bool> alive = alive_;
	run_async([this, alive, path, kind, generation] {
		std::string text, error;
		std::error_code ec;
		const auto size = fs::file_size(path, ec);
		if (ec) error = "Cannot read " + files::generic(path) + ".";
		else if (size > (64u << 20)) error = std::format("{} is {} MB: too large to preview (open it as text or with its program).", path.filename().string(), size >> 20);
		else if (!files::read(path, text)) error = "Cannot read " + files::generic(path) + ".";
		std::string markdown;
		std::vector<std::vector<std::string>> rows;
		if (error.empty()) {
			if (kind == PreviewKind::Html) markdown = html_to_markdown(text);
			else rows = parse_csv(text, sniff_delimiter(text, path.extension().string()));
		}
		post_ui([this, alive, generation, error, markdown = std::move(markdown), rows = std::move(rows)]() mutable {
			const auto a = alive.lock();
			if (!a || !*a || generation != generation_) return;
			if (!error.empty()) {
				set_text(info_, error);
				return;
			}
			if (kind_ == PreviewKind::Html) show_html(markdown);
			else {
				rows_ = std::move(rows);
				show_table();
			}
		});
	});
	return true;
}

void Preview::show_html(const std::string& markdown) {
	markdown_ = markdown;
	view_->set_link_roots({ path_.parent_path() });
	conv_->clear();
	Json content = Json::array();
	content.push(Json::object({ { "type", "text" }, { "text", markdown } }));
	conv_->apply(Json::object({ { "type", "assistant" },
		{ "message", Json::object({ { "id", "preview" }, { "role", "assistant" }, { "content", std::move(content) } }) } }));
	conv_->settle();
	for (size_t i = 0; i < conv_->size(); ++i) conv_->block(i).revision = ++revision_;
	view_->refresh();
	view_->scroll_to_top();
	set_text(info_, "HTML shown as Markdown: scripts, styles and forms left out, nothing fetched. \"Open in browser\" shows it as it is.");
}

void Preview::show_table() {
	size_t cols = 0;
	for (const auto& r : rows_) cols = std::max(cols, r.size());
	fill_table();
	if (rows_.size() >= 200000) set_text(info_, std::format("The first {} rows · {} columns", rows_.size(), cols));
}

void Preview::test_sort(size_t column) {
	if (static_cast<int>(column) == sort_column_) sort_down_ = !sort_down_;
	else {
		sort_column_ = static_cast<int>(column);
		sort_down_ = false;
	}
	fill_table();
}

void Preview::fill_table() {
	if (!table_) return;
	const char* raw = Rtext_input_get_text(filter_);
	const std::string query = lower(raw ? raw : "");
	order_.clear();
	for (size_t r = 1; r < rows_.size(); ++r) {
		if (!query.empty()) {
			bool hit = false;
			for (const std::string& c : rows_[r])
				if (lower(c).find(query) != std::string::npos) {
					hit = true;
					break;
				}
			if (!hit) continue;
		}
		order_.push_back(r);
	}
	if (sort_column_ >= 0) {
		const size_t c = static_cast<size_t>(sort_column_);
		const bool numeric = numeric_column(rows_, c);
		auto value = [&](size_t r) -> const std::string& {
			static const std::string empty;
			return c < rows_[r].size() ? rows_[r][c] : empty;
		};
		std::stable_sort(order_.begin(), order_.end(), [&](size_t a, size_t b) {
			bool less;
			if (numeric) less = std::strtod(value(a).c_str(), nullptr) < std::strtod(value(b).c_str(), nullptr);
			else less = lower(value(a)) < lower(value(b));
			if (sort_down_) {
				if (numeric) return std::strtod(value(b).c_str(), nullptr) < std::strtod(value(a).c_str(), nullptr);
				return lower(value(b)) < lower(value(a));
			}
			return less;
		});
	}
	size_t cols = 0;
	for (const auto& r : rows_) cols = std::max(cols, r.size());
	// column widths from the first rows (in characters), bounded
	std::vector<float> width(cols, 4.0f);
	for (size_t r = 0; r < rows_.size() && r < 200; ++r)
		for (size_t c = 0; c < rows_[r].size(); ++c) width[c] = std::max(width[c], std::min(40.0f, static_cast<float>(rows_[r][c].size())));
	const float char_w = app_.config().font_size * 0.6f;
	std::vector<RichList::Row> rows;
	rows.reserve(order_.size() + 1);
	if (!rows_.empty()) {
		RichList::Row head;
		head.key = "head";
		head.header = true;
		for (size_t c = 0; c < cols; ++c) {
			RichList::Seg s;
			std::string label = c < rows_[0].size() ? cell_text(rows_[0][c]) : std::string();
			if (static_cast<int>(c) == sort_column_) label += sort_down_ ? " \xE2\x96\xBC" : " \xE2\x96\xB2";
			s.text = label;
			s.bold = true;
			s.width = (width[c] + 3.0f) * char_w;
			s.action = std::format("sort:{}", c);
			s.tip = "Sort by this column (again: the other way)";
			head.line1.push_back(std::move(s));
		}
		rows.push_back(std::move(head));
	}
	for (size_t r : order_) {
		RichList::Row row;
		row.key = std::to_string(r);
		for (size_t c = 0; c < cols; ++c) {
			RichList::Seg s;
			s.text = c < rows_[r].size() ? cell_text(rows_[r][c]) : std::string();
			s.width = (width[c] + 3.0f) * char_w;
			s.tone = c == 0 ? RichList::Tone::Text : RichList::Tone::Dim;
			row.line1.push_back(std::move(s));
		}
		rows.push_back(std::move(row));
	}
	table_->set_rows(std::move(rows));
	const size_t data = rows_.empty() ? 0 : rows_.size() - 1;
	set_text(info_, query.empty() ? std::format("{} rows \xC2\xB7 {} columns \xC2\xB7 a click on a header sorts by it", data, cols)
								  : std::format("{} of {} rows", order_.size(), data));
}

void Preview::on_filter(Rid, const char*, void* user_data) {
	auto* self = static_cast<Preview*>(user_data);
	if (self->kind_ == PreviewKind::Table) self->fill_table();
}

void Preview::on_button(Rid button, void* user_data) {
	auto* self = static_cast<Preview*>(user_data);
	if (button == self->browser_) {
		Ropen_url(files::generic(self->path_).c_str());
	} else if (button == self->as_text_) {
		const fs::path p = self->path_;
		self->modal_->close();
		self->app_.docs().open(p);
	} else if (button == self->copy_) {
		std::string text;
		if (self->kind_ == PreviewKind::Html) text = self->markdown_;
		else {
			auto line = [&](size_t r) {
				std::string out;
				for (size_t c = 0; c < self->rows_[r].size(); ++c) out += (c ? "\t" : "") + cell_text(self->rows_[r][c]);
				return out + "\n";
			};
			if (!self->rows_.empty()) text += line(0);
			for (size_t r : self->order_) text += line(r);
		}
		Rclipboard_set_text(text.c_str());
		self->app_.toast().show(Toast::Kind::Info, self->kind_ == PreviewKind::Html ? "Copied as Markdown" : std::format("Copied {} rows (TSV)", self->order_.size()), {}, {}, 2.0);
	}
}

std::string Preview::test_dump() const {
	std::string out = std::format("preview kind={} rows={} shown={} sort={}{}\n", static_cast<int>(kind_), rows_.size(), order_.size(), sort_column_,
		sort_down_ ? " down" : "");
	for (size_t i = 0; i < order_.size() && i < 5; ++i) {
		const auto& r = rows_[order_[i]];
		out += "  " + (r.empty() ? std::string() : r[0]) + "\n";
	}
	if (kind_ == PreviewKind::Html) out += markdown_.substr(0, 400);
	return out;
}

} // namespace ed::hub
