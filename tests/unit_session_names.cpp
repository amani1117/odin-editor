// Session names (session/session_model): titles derived from a first prompt (mentions, attachments,
// code blocks, Markdown, long prompts, pt-BR with accents), the precedence of the user's name over
// the engine's over the derived one, Claude Code's own title lines in a transcript (read through
// the session index), and the names kept in sessions.tsv across a restart (old files too).
#include "session/session_model.hpp"
#include "session/session_index.hpp"
#include "session/agent_protocol.hpp"
#include "core/files.hpp"

#include <cstdio>
#include <filesystem>
#include <string>
#include <vector>

namespace {

int g_failures = 0;
int g_checks = 0;

#define CHECK(condition)                                                    \
	do {                                                                    \
		++g_checks;                                                         \
		if (!(condition)) {                                                 \
			++g_failures;                                                   \
			std::printf("FAILED %s:%d: %s\n", __FILE__, __LINE__, #condition); \
		}                                                                   \
	} while (0)

#define CHECK_STR(a, b)                                                                                              \
	do {                                                                                                             \
		++g_checks;                                                                                                  \
		const std::string va = (a), vb = (b);                                                                       \
		if (va != vb) {                                                                                              \
			++g_failures;                                                                                            \
			std::printf("FAILED %s:%d: %s\n  got:  \"%s\"\n  want: \"%s\"\n", __FILE__, __LINE__, #a, va.c_str(), vb.c_str()); \
		}                                                                                                            \
	} while (0)

using namespace ed;
using namespace ed::session;
namespace fs = std::filesystem;

const std::string kEllipsis = "\xE2\x80\xA6";

void test_derive_basic() {
	CHECK_STR(derive_title("fix the crash when the sidebar is resized"), "Fix the crash when the sidebar is resized");
	// the first sentence only
	CHECK_STR(derive_title("Add a dark theme. Then update the screenshots and the docs."), "Add a dark theme");
	// a question keeps its mark
	CHECK_STR(derive_title("why does the build fail on windows?"), "Why does the build fail on windows?");
	// too short a first sentence: the next one too
	CHECK_STR(derive_title("Hi. Rename the config loader"), "Rename the config loader");
	// nothing to say
	CHECK_STR(derive_title(""), "");
	CHECK_STR(derive_title("   \n\t "), "");
	CHECK_STR(derive_title("```\nint x = 1;\n```"), "");
}

void test_derive_mentions_and_attachments() {
	CHECK_STR(derive_title("@src/app/editor_app.cpp fix the startup order"), "Fix the startup order");
	CHECK_STR(derive_title("look at @src/a.cpp and @src/b.cpp for the leak"), "Look at and for the leak");
	CHECK_STR(derive_title("[image: shot.png]\nthe button is cut off"), "The button is cut off");
	CHECK_STR(derive_title("[Image #1] the button is cut off"), "The button is cut off");
	CHECK_STR(derive_title("see https://example.com/issue/12 and fix the parser"), "See and fix the parser");
	CHECK_STR(derive_title("<command-name>/review</command-name> the open merge request"), "/review the open merge request");
	CHECK_STR(derive_title("<system-reminder>ignore this</system-reminder>write the tests"), "Write the tests");
}

void test_derive_markdown_and_code() {
	CHECK_STR(derive_title("# Plan\n\n- **refactor** the `Parser` class"), "Refactor the Parser class");
	CHECK_STR(derive_title("## refactor the `Parser` class\nmore text here"), "Refactor the Parser class");
	CHECK_STR(derive_title("this fails:\n```cpp\nint main() { return 1; }\n```\nmake it pass"), "Make it pass");
	CHECK_STR(derive_title("rename [the helper](https://x.y/z) to `load_config`"), "Rename the helper to load_config");
	CHECK_STR(derive_title("> quoted line about the cache layer"), "Quoted line about the cache layer");
	CHECK_STR(derive_title("1. split the module into two files"), "Split the module into two files");
	// e.g. / v1.2. are no sentence ends
	CHECK_STR(derive_title("bump e.g. v1.2.3 in the manifest"), "Bump e.g. v1.2.3 in the manifest");
}

void test_derive_long() {
	const std::string long_prompt = "refactor the session index so that it reads the head and the tail of every transcript only once and keeps the result";
	const std::string t = derive_title(long_prompt);
	CHECK_STR(t, "Refactor the session index so that it reads" + kEllipsis);
	CHECK_STR(derive_title(long_prompt, 6), "Refactor the session index so that" + kEllipsis);
	// one endless word: cut by characters
	const std::string word(200, 'a');
	const std::string w = derive_title(word);
	CHECK(w.size() <= 64 + kEllipsis.size());
	CHECK(w.ends_with(kEllipsis));
}

void test_derive_ptbr() {
	CHECK_STR(derive_title("por favor, corrija a exibição das sessões na barra lateral"), "Corrija a exibição das sessões na barra lateral");
	CHECK_STR(derive_title("você pode ajustar o título da sessão?"), "Ajustar o título da sessão?");
	// an accented first letter upper case
	CHECK_STR(derive_title("é preciso validar a configuração antes de salvar"), "É preciso validar a configuração antes de salvar");
	CHECK_STR(derive_title("ótimo. agora revise as notificações do inbox"), "Agora revise as notificações do inbox");
	CHECK_STR(derive_title("ação rápida: limpar o cache"), "Ação rápida: limpar o cache");
	// a long one is cut between words, never inside a character
	const std::string t = derive_title("implementar a migração do índice de sessões com verificação de integridade e recuperação automática");
	CHECK_STR(t, "Implementar a migração do índice de sessões com" + kEllipsis);
}

void test_clean_title() {
	CHECK_STR(clean_title("  Fix   login\n flow \t"), "Fix login flow");
	CHECK_STR(clean_title("a\xE2\x80\x8B" "b"), "a b"); // a zero-width space is a space
	CHECK_STR(clean_title(""), "");
	CHECK(clean_title(std::string(300, 'x')).size() == 200);
}

void test_precedence() {
	SessionRecord r;
	r.prompt = "please add the export button to the board";
	refresh_title(r);
	CHECK_STR(r.title, "Add the export button to the board");
	r.auto_title = "Board export button";
	refresh_title(r);
	CHECK_STR(r.title, "Board export button");
	r.custom_title = "My export work";
	refresh_title(r);
	CHECK_STR(r.title, "My export work");
	// empty: back to automatic
	r.custom_title.clear();
	refresh_title(r);
	CHECK_STR(r.title, "Board export button");
	r.auto_title.clear();
	r.prompt.clear();
	refresh_title(r);
	CHECK_STR(r.title, "");
	CHECK_STR(shown_title(r), "New session");
	CHECK_STR(session_subtitle("app", "main", "2 h ago"), "app \xC2\xB7 main \xC2\xB7 2 h ago");
	CHECK_STR(session_subtitle("app", "", "2 h ago"), "app \xC2\xB7 2 h ago");
}

void test_transcript_titles() {
	const std::string jsonl =
		"{\"type\":\"user\",\"message\":{\"role\":\"user\",\"content\":\"hello\"}}\n"
		"{\"type\":\"ai-title\",\"aiTitle\":\"First idea\",\"sessionId\":\"s\"}\n"
		"{\"type\":\"summary\",\"summary\":\"A summary\",\"leafUuid\":\"u\"}\n"
		"{\"type\":\"ai-title\",\"aiTitle\":\"Session names in the sidebar\",\"sessionId\":\"s\"}\n";
	TranscriptTitles t = transcript_titles(jsonl);
	CHECK_STR(t.ai, "Session names in the sidebar");
	CHECK_STR(t.custom, "");
	t = transcript_titles(jsonl + "{\"type\":\"custom-title\",\"customTitle\":\"Named by hand\",\"sessionId\":\"s\"}\n");
	CHECK_STR(t.custom, "Named by hand");
	// a summary alone stands for the AI title; a cut first line is skipped
	t = transcript_titles("tle\":\"cut\"}\n{\"type\":\"summary\",\"summary\":\"Only a summary\"}\n");
	CHECK_STR(t.ai, "Only a summary");
}

void test_index_titles(const fs::path& dir) {
	// Claude Code writes its title lines again and again: the tail's newest wins over the head's
	const fs::path folder = dir / "projects" / "-work-sample";
	fs::create_directories(folder);
	std::string body = "{\"type\":\"user\",\"cwd\":\"/work/sample\",\"message\":{\"role\":\"user\",\"content\":\"make the list faster\"}}\n";
	body += "{\"type\":\"ai-title\",\"aiTitle\":\"Faster list\",\"sessionId\":\"x\"}\n";
	const std::string filler = "{\"type\":\"assistant\",\"message\":{\"role\":\"assistant\",\"content\":[{\"type\":\"text\",\"text\":\"" + std::string(900, 'z') + "\"}]}}\n";
	for (int i = 0; i < 120; ++i) body += filler; // beyond the head (64 KB) and the tail (16 KB)
	body += "{\"type\":\"custom-title\",\"customTitle\":\"List speed-up\",\"sessionId\":\"x\"}\n";
	CHECK(files::write(folder / "11111111-2222-3333-4444-555555555555.jsonl", body));
	TranscriptIndex index(dir / "index");
	const auto metas = index.scan(folder);
	CHECK(metas.size() == 1);
	if (metas.size() == 1) {
		CHECK_STR(metas[0].ai_title, "Faster list");
		CHECK_STR(metas[0].custom_title, "List speed-up");
		CHECK_STR(derive_title(metas[0].title), "Make the list faster");
	}
	// read back from the index file (a new index: nothing in memory)
	TranscriptIndex again(dir / "index");
	const auto cached = again.cached(folder);
	CHECK(cached.size() == 1 && cached[0].custom_title == "List speed-up" && cached[0].ai_title == "Faster list");
}

// a session of a workspace of several folders: its other folders kept with it ("dir" lines) and given
// to Claude Code (one --add-dir each)
void test_workspace_dirs(const fs::path& dir) {
	const fs::path file = dir / "sessions_dirs.tsv";
	std::vector<SessionRecord> records(2);
	records[0].key = "200-1";
	records[0].repo = "/work/api";
	records[0].cwd = "/work/api";
	records[0].add_dirs = { "/work/web", "/work/docs with space" };
	records[1].key = "200-2";
	records[1].repo = "/work/api";
	save_records(file, records);
	const auto loaded = load_records(file);
	CHECK(loaded.size() == 2);
	if (loaded.size() == 2) {
		CHECK(loaded[0].add_dirs == records[0].add_dirs);
		CHECK(loaded[1].add_dirs.empty());
	}
	const auto argv = ed::session::agent_argv("", "", "default", "", "", { "/work/web", "", "/work/docs" });
	std::vector<std::string> dirs;
	for (size_t i = 0; i + 1 < argv.size(); ++i)
		if (argv[i] == "--add-dir") dirs.push_back(argv[i + 1]);
	CHECK((dirs == std::vector<std::string>{ "/work/web", "/work/docs" }));
	const auto plain = ed::session::agent_argv("", "", "default");
	bool any = false;
	for (const std::string& a : plain) any = any || a == "--add-dir";
	CHECK(!any);
}

void test_persistence(const fs::path& dir) {
	const fs::path file = dir / "sessions.tsv";
	std::vector<SessionRecord> records(3);
	records[0].key = "100-1";
	records[0].repo = "/work/app";
	records[0].prompt = "corrija o login\tcom tab";
	records[0].custom_title = "Login (manual)";
	records[0].auto_title = "Login fix";
	records[0].claude_seen = "Login fix";
	refresh_title(records[0]);
	records[1].key = "100-2";
	records[1].repo = "/work/app";
	records[1].prompt = "add the export button";
	refresh_title(records[1]);
	// a session found on disk, named by the user: kept (its name only)
	records[2].key = "h-abc";
	records[2].repo = "/work/app";
	records[2].history = true;
	records[2].custom_title = "Old investigation";
	refresh_title(records[2]);
	save_records(file, records);
	const auto loaded = load_records(file);
	CHECK(loaded.size() == 3);
	if (loaded.size() == 3) {
		CHECK_STR(loaded[0].title, "Login (manual)");
		CHECK_STR(loaded[0].custom_title, "Login (manual)");
		CHECK_STR(loaded[0].auto_title, "Login fix");
		CHECK_STR(loaded[0].claude_seen, "Login fix");
		CHECK_STR(loaded[0].prompt, "corrija o login\tcom tab");
		CHECK_STR(loaded[1].title, "Add the export button");
		CHECK_STR(loaded[1].custom_title, "");
		CHECK_STR(loaded[2].title, "Old investigation");
	}
	// a file of an older editor (no "names" line): its title was the first prompt
	CHECK(files::write(file, "session\t1-1\t/work/app\tid\t\tstopped\t1\t2\tplease fix the flaky test in the runner\t\t\n"));
	const auto old = load_records(file);
	CHECK(old.size() == 1);
	if (old.size() == 1) {
		CHECK_STR(old[0].prompt, "please fix the flaky test in the runner");
		CHECK_STR(old[0].title, "Fix the flaky test in the runner");
	}
}

void test_head_branch(const fs::path& dir) {
	const fs::path repo = dir / "repo";
	fs::create_directories(repo / ".git");
	CHECK(files::write(repo / ".git" / "HEAD", "ref: refs/heads/feat/session-names\n"));
	fs::create_directories(repo / "sub" / "dir");
	CHECK_STR(head_branch(repo / "sub" / "dir"), "feat/session-names");
	// a worktree: its .git file names its git folder
	const fs::path wt = dir / "wt";
	fs::create_directories(dir / "gitdirs" / "wt");
	fs::create_directories(wt);
	CHECK(files::write(dir / "gitdirs" / "wt" / "HEAD", "ref: refs/heads/fix/branch\n"));
	CHECK(files::write(wt / ".git", "gitdir: " + (dir / "gitdirs" / "wt").string() + "\n"));
	CHECK_STR(head_branch(wt), "fix/branch");
	// detached
	CHECK(files::write(repo / ".git" / "HEAD", "0123456789abcdef0123456789abcdef01234567\n"));
	CHECK_STR(head_branch(repo), "");
}

} // namespace

// "AI: Resume Session by ID…": the id out of what the user pasted, and its engine
static void test_resume_ref() {
	std::vector<engine::EngineProfile> profiles(3);
	profiles[0].id = "claude";
	profiles[0].command = "claude";
	profiles[0].resume_args = { "claude", "--resume", "{id}" };
	profiles[1].id = "codex";
	profiles[1].command = "codex-acp";
	profiles[1].resume_args = { "codex", "resume", "{id}" };
	profiles[2].id = "kiro";
	profiles[2].command = "kiro-cli";
	profiles[2].resume_args = { "kiro-cli", "chat", "--resume-id", "{id}" };
	auto ref = parse_resume_ref("claude --resume 3f2a9c1e-77b0-4d2e-9a11-0c5b8f1d2e3a", profiles);
	CHECK(ref && ref->engine == "claude" && ref->id == "3f2a9c1e-77b0-4d2e-9a11-0c5b8f1d2e3a");
	ref = parse_resume_ref("  $ codex resume 019a7c2e-1111-7222-8333-444455556666\n", profiles);
	CHECK(ref && ref->engine == "codex" && ref->id == "019a7c2e-1111-7222-8333-444455556666");
	ref = parse_resume_ref("C:\\Users\\me\\AppData\\Roaming\\npm\\codex.cmd resume abcd-1234", profiles);
	CHECK(ref && ref->engine == "codex" && ref->id == "abcd-1234");
	ref = parse_resume_ref("kiro-cli chat --resume-id=sess-42abc", profiles);
	CHECK(ref && ref->engine == "kiro" && ref->id == "sess-42abc");
	ref = parse_resume_ref("claude -r 'abc12345'", profiles); // another flag: the last word
	CHECK(ref && ref->engine == "claude" && ref->id == "abc12345");
	ref = parse_resume_ref("019a7c2e-1111", profiles); // the id alone: any engine
	CHECK(ref && ref->engine.empty() && ref->id == "019a7c2e-1111");
	CHECK(!parse_resume_ref("codex resume", profiles));
	CHECK(!parse_resume_ref("   ", profiles));
}

// a session that went on to another engine session keeps the old ids: never a second row
static void test_past_ids() {
	using namespace ed::session;
	std::vector<SessionRecord> records(1);
	records[0].key = "h-old";
	records[0].claude_id = "old";
	retire_engine_id(records[0]);
	CHECK(records[0].claude_id.empty() && records[0].past_ids.count("old"));
	records[0].claude_id = "new";
	CHECK(record_of_engine_id(records, "new") == &records[0]);
	CHECK(record_of_engine_id(records, "old") == &records[0]);
	CHECK(record_of_engine_id(records, "other") == nullptr);
	records[0].past_ids.clear();
	CHECK(record_of_engine_id(records, "old") == &records[0]); // the key it was made with
	// saved and read back
	const ed::fs::path file = ed::fs::temp_directory_path() / "odin-past-ids.tsv";
	records[0].past_ids = { "a1", "b2" };
	records[0].custom_title = "kept";
	save_records(file, records);
	const std::vector<SessionRecord> back = load_records(file);
	CHECK(back.size() == 1 && back[0].past_ids.size() == 2 && back[0].past_ids.count("a1"));
	std::error_code ec;
	ed::fs::remove(file, ec);
}

int main() {
	test_past_ids();
	const fs::path dir = fs::temp_directory_path() / "editor_session_names_test";
	std::error_code error;
	fs::remove_all(dir, error);
	fs::create_directories(dir);
	test_resume_ref();
	test_derive_basic();
	test_derive_mentions_and_attachments();
	test_derive_markdown_and_code();
	test_derive_long();
	test_derive_ptbr();
	test_clean_title();
	test_precedence();
	test_transcript_titles();
	test_index_titles(dir);
	test_persistence(dir);
	test_workspace_dirs(dir);
	test_head_branch(dir);
	fs::remove_all(dir, error);
	std::printf("%d checks, %d failures\n", g_checks, g_failures);
	return g_failures == 0 ? 0 : 1;
}
