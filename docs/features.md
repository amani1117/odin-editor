# Features in depth

The long version of the [README](../README.md). `Mod` is **Cmd** on macOS and **Ctrl** on Windows and Linux.

## What it does

**Sessions first.** A workspace is an AI session. "New Workspace" (and the start screen, when
the editor opens without a folder) is one sheet, like "AI: New Session…": "New session on
<default engine> in…" with the recent repositories and worktrees (Browse…, Clone…; "Change
default…" opens Settings › AI), then "Resume a session" with the past sessions of every engine,
newest first, each with its engine's name; one filter matches folders, prompts, projects,
engines and ids, ↑↓ move across both lists, Tab jumps between them. "AI: Switch Session (any
project, any engine)" (`Mod+Shift+R`) is the same sheet with only the sessions. The list also has
the sessions an engine's own CLI kept outside Odin where Odin can read them (Codex's
`~/.codex/sessions`, read only): opening one shows a copy of its conversation and the next message
resumes it. "AI: Resume Session by ID…" takes an id or the resume line an engine printed
(`claude --resume <id>`, `codex resume <id>`, `agy --conversation <id>`, `kiro-cli chat --resume-id
<id>`, `opencode --session <id>`): it finds the session in every engine's history (its folder and
engine) and opens it; one no history has is resumed by that engine in the current folder. A session resumes on its own engine; Mod+Enter (and the panel's and the tab's Terminal
button) continues it in a terminal with its engine's own CLI (`claude --resume`, `codex resume`,
`agy --conversation`, `kiro-cli chat --resume-id`, `opencode --session`: the profile's
`resume_args`), hidden for an engine without one (Gemini CLI). The sidebar shows the session's
TEAM, the file tree, the WORKSPACES (this window's workspaces), the AI SESSIONS, LIVE BOTS (sessions of any engine running outside
this window) and the current file's symbols. Settings › Sidebar switches each panel off (a
hidden panel does no work) and orders them by dragging; a right click on a panel's header
hides it, "+ Panels…" at the bottom brings it back (`[sidebar] order / hidden` in
editor.toml). Each panel keeps its rows inside its own height and scrolls them (a long team,
a 1x screen at the 1.15 scale Odin starts with there).

**Workspaces, in one window.** A workspace is a chosen set of folders with its own editor tabs and
its own AI sessions; a window has several and shows one at a time. Their names are "Workspace 1",
"Workspace 2"… (the smallest number free when it is made) until you rename one; the name shows in
the header and the window's title ("Workspace 2 › api"). The **WORKSPACES** section of the sidebar
(beside AI SESSIONS) lists this window's workspaces: the name, its first folder and how many more
("api + 2 folders"), how many AI sessions it has open and whether one is working or needs you (the
dot turns green / amber). A click on a row **switches the window to that workspace in place**: its
folders become the explorer's, its editor tabs come back, its AI session tabs show and AI SESSIONS
lists only its sessions. The sidebar's panels and their sizes stay exactly as they are (the same
window, the same panels). Double-click (or F2) renames in place; the right click has Switch to
Workspace, Rename…, Add Folder…, Remove Folder… (several folders) and Close Workspace (its sessions
stop, asked first when some are open). In the palette: "Workspace: Rename…", "Workspace: Close
Workspace", "Workspace: Next / Previous Workspace".
- **A workspace owns its sessions.** Every AI session belongs to one workspace (a `ws` line in
  sessions.tsv). The sessions of the workspaces not shown keep running in the background (never
  stopped by a switch: their tabs just leave the panes); their row in WORKSPACES shows "2 sessions ·
  needs you". The "needs you" toast's Open switches to that workspace and puts the session in front.
  An older record (before workspaces) belongs to the workspace whose folders hold its folder, else to
  the active one (listed there only while it is open).
- **New Workspace** ("+" of WORKSPACES, or the command): the New Workspace sheet asks for its folder
  (the list, Browse…, Clone…); a new workspace with that folder is made **in this window**, switched
  to, and its first AI session starts there. Resuming a past session from the sheet puts it in the
  workspace that holds its folder, else in a new one for it. Open Folder (and a recent project, Back
  to Project) does the same without a session: the workspace with exactly those folders is switched
  to, else a new one is made (a window without a folder yet just takes them).
- **Switching is cheap and safe.** Sessions are not reloaded or stopped. The editor tabs of the
  workspace left are saved (under its id in `<config>/workspaces/`) and closed, the other's
  reopened; unsaved files are never dropped: closing them asks to save as usual, and Cancel keeps
  you in the workspace you were in.
- **Kept across restarts** in `<config>/workspaces.json`: the workspaces (id, name, folders, its
  `.ced-workspace` file, its session tabs and the one in front) and the active one. Odin opened
  without arguments reopens on the last active workspace, its tabs and session tabs (those are
  reopened from their transcripts, the next message resumes them). A name given to a workspace saved
  as a `.ced-workspace` file is written there too (`"name"`) and comes back when the file is opened.
  The first Odin window keeps the list; another window open at the same time has its own for its
  life (not written).

**A session sees the whole workspace.** "AI: New Session" (the "+" of AI SESSIONS) starts in the
active workspace without asking for a folder: in its first folder, with its other folders beside it.
Only a window without a folder asks where (and that folder becomes its workspace). A session of a
workspace with several folders runs in one of them (its primary) and works in all: Claude Code gets
one `--add-dir <folder>` per other folder; an ACP engine (Codex, Gemini, Kiro, OpenCode…) gets them
as `additionalDirectories` on `session/new` / `load` / `resume` when it offers that capability
(`sessionCapabilities.additionalDirectories`), else its first turn starts with "This workspace also
includes these folders (…), you may read and edit them" (the chat shows only what you typed), and
the editor lets it write files there. The folders go with the session (`dir` lines in
sessions.tsv): resumed, or switched to another engine, it still has them, and its places keep them.

**Session places.** At the top of the FILE EXPLORER, a collapsible "SESSION PLACES" group
lists the repositories and worktrees the session works in (added by themselves as it edits,
creates a worktree or runs git, or by hand), each with its branch, a "principal" badge on the
main checkout and its +/− counts. A click on one searches only there (the search scope's
"Search Only Here" on its folder), shows it in the tree and groups GIT CHANGES / AI CHANGES on
it; "All places" brings back the scope it replaced. A right click opens it in a terminal,
reveals it, diffs it, keeps it, forgets it (removes it from the workspace) or removes a
worktree. It shows with two places or more. (Older versions had a separate PLACES panel: an
editor.toml whose `[sidebar]` lists still name "places" is read without it.)

**A chat that reads like a messenger.** Each bot speaks with its mascot, name and its own
color. While one works, its live bubble says what it is doing ("🛠 running go test · 12s",
"📖 reading PlanService.java"), shows Maestro's plan as a checklist, and lists the
background tasks it waits on. When the turn ends, the steps fold into a footer under the
answer ("🛠 9 steps · 💭 thought 6s · 48 s · $0.41 ▸"). Questions and permission requests
are answered with buttons inside the chat. Images can be dropped or pasted into the
message box and are previewed.

**What changed, two ways.**
- **AI CHANGES:** everything the agent's tools edited in the session, from its transcript:
  commits, pushes, branch switches and rebases do not hide it. Each file shows who changed
  it; the agent's review requests are flagged on top with their notes.
- **GIT CHANGES:** what git sees in the session's places against the base it started from
  (or the branch's merge-base with `develop`, `main`, `release/*`…), with "Hide tests",
  review checkboxes and diffs.

**Builds, Run and logs.**
- **Builds** (`Mod+Shift+B`): every build and test the agent runs (`go test`, `mvn`, `gradle`,
  `javac`, `make`, `npm`, `cargo`…) with its state, output and clickable errors.
- **Run** (`Mod+Alt+R`, `Mod+F5`): Docker Compose services, Go `main` packages and Spring Boot
  apps found in the project, with live logs per service, stop / restart / rebuild, and stack
  traces that open the file at the line (container paths mapped through the compose volumes).
- **Containers** (`Mod+Alt+D`, the 🐳 status item): every Docker container of the machine,
  grouped by compose project with problems first (unhealthy, restarting, failed), a filter and
  a "Problems" toggle; the selected one's log followed live with clickable stack frames (mapped
  to the host through its mounts), CPU / memory while it shows, its ports as links, and stop /
  start / restart / remove / a shell tab / inspect. What a session starts (`docker compose up`,
  `docker run`, `docker start`) shows as started by its bot, with one toast once it settles.
  Docker builds show in Builds with their step ("step 7/15 · cached 4"), the failing step, its
  error and the Dockerfile line. Claude reads them with `docker_containers` and `run_logs
  "container:<name>"`.
- **Pipelines & MRs** (`Mod+Alt+I`, the pipeline status item): GitLab (`glab`) and GitHub (`gh`)
  through the CLIs you are already logged in with, self-hosted GitLab included. The branch's
  pipelines, the selected one as a tree: stages, jobs, and the downstream / child pipelines of
  a monorepo nested under their trigger jobs (what failed or runs open, your folds kept). A
  job's log, live while it runs, with its `file:line` errors opened in the worktree. ▶ Run
  pipeline (ref, variables; GitHub: workflow and inputs), run again, retry failed / a job, play a
  manual job, cancel. What a session's agent starts (`git push`, `glab ci run`, `gh workflow run`)
  and what you run is watched, then a toast and a desktop notification with the bot's
  face ("✕ pipeline #123 failed in unit · 12m"). Merge requests (the repository's, mine, to
  review) with draft / approvals / unresolved threads / conflicts / pipeline / behind badges;
  threads opened at the file:line, reply, mark ready, create a draft MR, resolve conflicts
  locally in the 3-way resolver. "To bot" drafts an MR's threads, a thread, a failing job or
  the conflicts into the session's composer for the bot you pick. The agent reads it with the
  read-only `pipeline_status`, `job_log`, `mr_list`, `mr_detail` and `mr_threads`.

**Git.** Git Studio (`Mod+Shift+G`), and merge / rebase / cherry-pick conflicts resolved in
an IntelliJ-style 3-way merge (yours · result · theirs, with per-change apply / ignore and
"resolve simple conflicts"). A conflict in progress shows in the status bar, Git Studio and
the session's changes. `scripts/make_conflict_demo.sh` (`.ps1` on Windows) builds a demo
repository to try it. A folder of many repositories (`~/dev` with 80 microservices) gets every
repository's status in the explorer: found 1-2 levels down and cached per folder
(`<config>/repo-index/`), read in process with libgit2 (no `git` process; `git status` only
for what libgit2 cannot read: sparse checkout, split index, fsmonitor, partial clones), and
computed again only when its git files or top-level entries moved (`tests/bench_git_status`).

**A real editor underneath.** Tabs in up to two panes, quick open (`Mod+P`), command palette
(`Mod+Shift+P`), find / replace, search in files, outline, LSP (`gopls`, `clangd`,
`rust-analyzer`… found on PATH or configured), debugger (DAP), embedded terminal, Vim and Emacs
keymaps, Fira Code with ligatures, color emoji, image files opened as pictures, and a Settings
window (`Mod+,`).

## Bots and Maestro

A **bot** is an agent with a face, on any engine: the same Markdown file Claude Code uses
(`name`, `description`, `tools`, `model`, instructions), plus a mascot, a color and a tone
the editor keeps.

**Your agents are the team.** The team is read from **the engine in use** (the one Odin's
sessions start on): its own agents, skills and MCP servers, as that engine's setup
(`engine::Setup`) knows them, without changing them. Switch engines and the team follows; Odin
never falls back to `~/.claude` for another engine.

| Engine in use | Your agents | The project's | Also |
|---|---|---|---|
| Claude Code | `~/.claude/agents/*.md` (or `$CLAUDE_CONFIG_DIR/agents`) | `<repository>/.claude/agents/*.md` | the enabled plugins' agents, as `plugin:agent` |
| Kiro | `~/.kiro/agents` | `<repository>/.kiro/agents` | |
| Antigravity | `~/.gemini/config/agents`, `~/.agents/agents` | `<repository>/.agents/agents` (or `.agent`, `_agents`, `_agent`) | |
| OpenCode | `~/.config/opencode/agent(s)` | `<repository>/.opencode/agent(s)` | |
| Codex, Gemini CLI, your own ACP agent | (none of their own) | | |
| every engine | the editor's personal bots in `<config>/teammates/*.md` | Odin's project bots: `.claude/agents` on Claude Code, `.kiro/agents` on Kiro, else `<repository>/.odin/agents` | |

When names collide, the project wins over yours, which wins over a plugin's (Claude Code's
own order). The Team window (`Mod+Shift+T`) shows them as cards: **New Bot…**, the starter pack
switch, and each card's **Edit…** (or a click on it) opens **the same bot form** used to create one —
name, role, what it is for, mascot and color, tone, engine → model, **persona** (who it is on an
engine other than Claude Code: one of that engine's own agents, or its definition carried in the
first prompt — see [engines.md](engines.md#persona-who-a-bot-is-on-another-engine)), where it is kept,
tools, instructions, checks and **Draft with AI**. For your own agent files, a project's or a
plugin's, the definition fields are read-only and greyed ("Defined in ~/.claude/agents/x.md —
Open file"; an agent found in another engine's folders is named as that engine's): Odin never edits those files; their look, engine, model and persona are Odin's
override (`<config>/teammates/looks.json`). The card's **Runs on ▾** is a shortcut for engine and model.

**Your workflow stays under the hood.** Maestro reads how you work (the instructions of the engine in
use — CLAUDE.md, Codex's AGENTS.md, Antigravity's GEMINI.md / AGENTS.md, Kiro's steering — your bots:
which bot does which step, loops, the words reports end with, git rules) on its own, refreshed
when your setup changes, and adapts to it; there is nothing to fill in. The Odin Assistant can
show or change it when you ask in chat (`workflow_get` / `workflow_set`), and *Developer: Show
Maestro's workflow profile* opens a read-only copy for debugging.

**Maestro is generated, not hand-maintained.** At every session start the editor writes its
instructions from what you have right now: every enabled agent with its
description, your skills and your MCP servers. Maestro plans, gives each step to the ONE agent
whose description fits (yours first), runs independent steps in parallel, checks results,
records decisions and asks you only what is yours to decide. Add an agent or a skill and the
next session uses it, without touching Maestro. A good `description` is what makes an agent
get picked: the New Bot form lints it (one responsibility, a clear description, few tools).

**A starter pack** (Revi reviews, Fixo fixes builds, Nó resolves conflicts, Bugsy reproduces
bugs, Testa writes tests, Lancha prepares releases) can be turned on in the Team window; it is
off by default. A personal bot looks like this:

```markdown
---
name: gito
description: "Commits and pushes the work that is done: reads the git context, stages only
  what belongs to the change, writes the commit message in the repository's style and pushes.
  Use it whenever changes must be committed or pushed. It never edits code, never tags."
tools: Bash, Read, Grep, Glob
display-name: "Gito"
emoji: "🐸"
mascot: frog
color: "#f05033"
tone: animated
---

You are Gito. Your only job is to commit and push finished work...
```

Bots remember: each has a notes file it updates with the `remember` tool, read back in
its next session.

## Session names

Sessions are named after what they are about, never after the folder they run in. The name is
the same everywhere: the session tab and its header, AI SESSIONS and Live Bots, the session
switcher (Mod+Shift+R), the Bots Board, the inbox, toasts and desktop notifications.

| Light | Dark |
|---|---|
| ![Session names, light](images/session-names-light.png) | ![Session names, dark](images/session-names-dark.png) |
| ![Inline rename, light](images/session-rename-light.png) | ![Inline rename, dark](images/session-rename-dark.png) |

Where a name comes from, first match wins:

1. **The name you gave it.** Double-click it (or F2) in AI SESSIONS / Live Bots, click the title in
   the session header, right click a row or the session's tab → *Rename…*, or *Session: Rename...*
   in the palette. The field opens in place: Enter keeps it, Esc cancels, a click elsewhere keeps
   it; an empty name goes back to the automatic one (*Use Automatic Title* in the menu too).
2. **The engine's own title.** Claude Code names a session itself after its first exchange (an
   `ai-title` line in its transcript; a `custom-title` line for a name given with `/rename`). The
   editor reads them from the head and tail of the transcript (the session index keeps them) and,
   once after the first turn, asks the running CLI with the `generate_session_title` control
   request (`persist: true`: it answers with the title it already made, so normally no extra model
   call; nothing waits for it). An ACP agent's `session_info_update` title is used the same way.
3. **A title from the first prompt**, made locally: mentions (`@path`), attachments, code blocks,
   tags, links and Markdown dropped, a polite opening ("please", "por favor") skipped, the first
   sentence, at most 8 words, sentence case (accents included).

*Generate Title* (row / tab menu, *Session: Generate Title*) drops your name and asks the session's
engine for a fresh title, only when you ask: Claude Code with `generate_session_title`
(`persist: false`: one small tool-free model call); an engine with no title request of its own with
its quick prompt (its one-shot mode, see *Quick AI calls* below). A session that is not open gets
the quick prompt too; when it fails, the title from its first prompt stays.

The line under a name is **project · branch · state or time** (the branch read from the folder's
`.git`), with the remote host badge as before.

**Where names are kept.** In the editor's `sessions.tsv` (a `names` line after the session's: your
name, the engine's, the first prompt), so they survive restarts; a session found only in Claude
Code's history is kept there once you name it. When the session's Claude Code process runs, a name
you give is also sent with the CLI's own `rename_session` control request (or as soon as it runs
next), so Claude Code writes its `custom-title` and `claude --resume` shows the same name. The
editor never edits transcript files. Clearing a name is editor-side only (Claude Code takes no
empty name): its last name stays in the transcript but the editor no longer shows it. ACP engines
keep no names: their names are editor-side only.

## Context window and usage log

Every session header has a **context meter** next to the engine pill: a small bar and
"64% · 128k/200k", how full the session's context window is. It moves while the bot works (Claude
Code: each answer's usage; an ACP agent: each `usage_update`), turns amber from 80% and red from
90%. Its tooltip has the last turn's tokens (fresh input, cache read, cache write, output), the cache
hit rate, the compactions so far, this session's tool calls and the files it read again (with the
tokens that cost), and what Odin added to the prompts (handoff, instructions, persona, skills: an
estimate, characters / 4). From 80% a button frees the window: **Compact** sends `/compact` with a
short instruction (files touched, decisions, the current task) on an engine that has it (Claude
Code, or an ACP agent listing `compact`); elsewhere **Continue fresh** starts the same engine anew
with a short handoff of the session (the whole conversation kept in a file it can read). A
compaction shows in the chat as "Context compacted (auto) · 142k → summary".

The window's size is the engine's when it says it (Claude Code's `modelUsage.contextWindow`, ACP's
`usage_update.size`); otherwise an estimate from the model's name (`src/engine/context_window`:
Claude 200k, `[1m]` models 1M, GPT-5 codex 272k, other GPT-5 400k, Gemini 1M), said so in the
tooltip. Unknown: the meter shows only the tokens.

### Edit Context…

A wrong context makes the AI keep failing: **Edit Context…** (the meter's menu, or the palette's
"AI: Edit Context of This Session…", `claude.edit_context`) lets you curate what the model carries,
on every engine. A modal lists the conversation as the model carries it, grouped by turn: your
messages, the answers (a bot's report too), each tool call with its result, and the points where the
context was reset (a compaction, an engine switch / fresh restart / earlier edit). Each item has its
tokens (an estimate, characters / 4; a turn whose growth the engine measured counts that) and flags:
**LARGE** (a tool result over 5k tokens), **RE-READ** (a file read again with nothing written to it
since), **FAILED**, **RETRY**. A checkbox keeps or drops an item or a whole turn; nothing is dropped by
default. Quick actions: **Drop large tool results**, **Drop failed attempts**, **Keep all**. On a
message, **Rewind to here** drops everything after it, **Rewind & edit** drops the message too and puts
it back in the composer. On the right, **Pinned notes** ("Facts the model must keep": "the right file
is X", "don't use Y"), kept per session in `~/.config/odin/sessions-notes/<key>.md` and sent again on
every later fresh restart and engine switch; and an optional **Summary**, prefilled from what is kept
(it follows your choices until you write in it; Refill writes it again). The footer says what stays:
"Keeps ~42k of ~214k tokens · 12 of 15 items · window 200k".

**Apply** restarts the same engine in the same tab with a fresh context: before your next message it
gets only the kept items (each kept tool call with the head of its result), the notes and the summary,
inline (a copy under `~/.config/odin/handoffs/<time>-<key>-edited.md`, referenced only when too big to go
inline). The chat stays on screen with a line "Context edited: kept N of M items (~Xk tokens), notes:
…". Nothing is deleted: the engine's old history (Claude Code's transcript, an ACP agent's session)
stays on disk, the model just no longer sees it. Apply is disabled while a turn runs (the modal says
why; a conversation that grew while it was open is read again, your choices kept). Cancel, Esc and
Mod+W change nothing. The model is `src/session/context_edit` (tests: `tests/unit_context_edit.cpp`),
the modal `src/session/context_editor` + `ui/panels/context_edit.xml`, the handoff
`handoff_from_selection` in `src/session/handoff`.

Each finished turn and each compaction is appended as one JSON line to
`~/.config/odin/usage/turns.jsonl` (rotated to `turns-<date>.jsonl` at ~20 MB): session, title,
engine, model, folder, bot, origin (chat, flow, routine, background, assistant), tokens (fresh
input, cache read, cache write, output), cost, seconds, context used / size, Odin's injected
tokens and how the turn used its tools (`tools`: calls by tool, result tokens, files read again,
reads after a compaction, repeated searches, errors and retries, edit churn, delegations, the
biggest results). The contract is at the top of `src/session/usage_log.hpp`; the analytics read it.

## Token usage

**AI: Token Usage…** (the palette; **Token Usage…** in the Bots Board's header; **Token usage…** in
the engine switcher the status bar's engine opens) is a modal of what the AI sessions spent, on every
engine, read from the usage log above (on a worker; at most the last 60 days). At the top: the range
(Today hour by hour, 7 days, 30 days), the scope (all projects, or only the sessions that ran in this
workspace's folders) and the engine (one chip per engine seen in the range).

- **Tiles**: tokens (fresh input, cache read, cache write, output), cost (only what the engines
  reported: "n/a for Gemini, Kiro…", never guessed), turns and sessions, the cache hit rate
  (cache read / (fresh + read + write)), the context occupancy at a turn's end, compactions
  (automatic / manual), the share of the input Odin added (handoffs, instructions, personas, skills),
  the change against the period before, tool calls per turn.
- **Tokens per day** (per hour for Today): a stacked bar per day, one colour per series from the
  theme (fresh input blue, cache read green, cache write purple, output orange); a bar's tooltip has
  its numbers and cost.
- **Workflow health** and **Workflow efficiency**: findings computed from the numbers
  (`src/analytics/usage_model`, unit tested), each with the numbers behind it, ranked by the tokens
  they could save, "could save ~Xk tokens (~$Y)" only when it can be estimated, **Open** on the ones
  about a session:
  - a low cache hit rate (< 50%) on an engine or a session with many turns, on an engine that caches
    at all: the prompt's beginning changes every turn;
  - a session compacted automatically twice or more: compact by hand earlier, or start fresh;
  - a session whose turns end above 80% of the window: every turn is expensive;
  - Odin's own context above 15% of the input, naming its largest source;
  - a bot / flow / routine using more than twice its peers' median tokens per turn ("spends a lot"),
    or far less with errors ("may be under-specified"); one making 2.5× the median tool calls;
  - a file read again and again in a session; a tool whose results average 8k tokens or more (Bash:
    pipe through head / grep); tool calls failing or retried (15% or more); repeated searches;
    files read again after compactions;
  - the trend against the period before (±25% or more).
- **Tables**: by engine, model, origin (chat, flows, routines, background, assistant), bot, project,
  the largest sessions (a click opens or resumes one), and for efficiency: calls per turn, tokens per
  call, the input's share from tool results, re-read tokens, repeated searches, failed + retried
  calls, edit churn, subagents, and a **score** 0-100 (100 minus four penalties: re-reads up to −30,
  failed calls up to −25, calls per turn above the median up to −20, a cache hit below 80% up to −25;
  its tooltip shows each part). Then the files read again most and the heaviest tool results.
- **Get Feedback** sends the aggregated numbers and the findings (no conversation, no file names,
  no session titles; projects by name) to the engine in use through its one-shot mode (another
  installed engine when it has none) and shows its 3-6 recommendations as Markdown, with who answered
  and when; the last answer is kept in `~/.config/odin/usage/feedback.md`.

History from before the log: Claude Code's transcripts (`~/.claude/projects`) are read for the time
before the log's first line, as **estimated** turns (no cost; the window guessed from the model; tool
calls from the `tool_use` / `tool_result` blocks), marked "(estimated)". `editor_usage_tests
--fixture <file>` writes a made-up month (several engines, bots, flows, compactions) to try it.

## Bots Board

`Mod+Alt+B` (the toolbar's ▦, or ▦ beside TEAM & BOTS in the sidebar) opens a large sheet with
every bot at work and every task they did.

![Bots Board, light](images/board-light.png)
![Bots Board, dark](images/board-dark.png)

**Live.** Every open session of every workspace and engine: its main agent, the subagents and
background commands it started, routine runs (a `routine` badge), remote sessions (a host badge).
Each card says who (the bot), what it does now (the current step from the session's activity),
for how long, the tokens its task used so far, and its state: working, waiting for you (each
permission prompt is its own card, with **Allow / Deny** on it), paused until HH:MM (a usage limit,
**Resume**), stalled (**Resume / Stop**). **Open** shows the session, **Stop** interrupts it (or stops
that one subagent / command).

**Board / Timeline.** Board: four columns, Running · Waiting for you · Done · Failed / Stopped.
Timeline: what runs now on top, then every task grouped by day. Filters: when (today, 7 days,
30 days, all time), project, bot, engine, outcome and a search over titles, summaries,
files, branches and commit hashes.

**History.** A task is one prompt and what the main agent did for it, a subagent's job, or a
background command. It is read from the sessions' transcripts on every engine: Claude Code's
(`~/.claude/projects`, subagents' own transcripts included) and the ones Odin keeps for the other
engines' sessions (`<config>/acp-sessions/<engine>/`): its title (the prompt / the agent's description), the agent, the
project, branch and session, start / end / duration, the outcome (✓ done, ✕ failed, ■ stopped by
you, ⏸ usage limit, ● running), the files it changed (+/−), commits (`git commit` output, marked
*pushed* after a successful `git push`), builds and tests and their result (the `[builds]`
patterns), pipelines it started or watched, merge requests it opened (`gh pr create` /
`glab mr create`), tokens (input + cache writes / output, each message once). A cost is shown only
where the editor saw it (the results of its own sessions, kept in `<config>/board/costs.json`):
transcripts carry no cost, and nothing is estimated.

**The selected task.** Summary (its final words, then files, commits, builds, pipelines, MRs, the
prompt), **Files** (each with its review box, the same state as the session's GIT CHANGES, a
⚑ when the bot asked for a review, and **Diff**: the session's own diff when its tab is open,
else Claude's steps on that file from the transcript), **Steps** (every tool call, condensed, read
on demand). **Open session** opens it at that task, **Continue…** opens it with "continue this
task" drafted in the composer, **Re-run…** drafts its prompt in a session in the same folder
(nothing is sent), **Copy as Markdown**. **Export CSV…** writes the tasks shown.

![Timeline](images/board-timeline-light.png)
![Files of a task](images/board-files-dark.png)

**Stats.** Tasks today and this week, the success rate of the tasks shown (done vs failed, stopped
or limit), tokens, the cost where known, lines added / removed, commits, and tasks per bot.

**Performance.** The history is an index in `<config>/board/index.json`, keyed by each
transcript's size and write time: it shows at once, and a worker reads only new or changed
transcripts, a grown one from where it was left (only its appended lines are parsed). The live
part follows the sessions' activity signal (coalesced); the elapsed times tick once a second only
while the sheet is open and something runs; nothing polls when it is closed. The lists are
virtualized. Remote hosts' and ACP engines' sessions show live; their history is not indexed.

### Background bots (`⚙ N bots working`)

The bots working out of sight are always in sight. The status bar's **⚙ N bots working** (plus
`· M jobs` only when other jobs run; amber when a bot waits for you; its tooltip names them)
counts, across every open session of every workspace: the subagents and bots an `Agent` call
started (in the background, or while their parent turn goes on), Maestro's delegated bots,
the main agent of a session working while another one is in front, routine sessions, sessions
paused by a usage limit and cloud sessions the CLI reports.

A click (or `Mod+Alt+G`) opens the **Background bots** drawer: one card per bot, under its
session's title, with its mascot and color, its name (the bot's, else the `subagent_type`), the
task it was given, elapsed time, tokens and tool calls, its state (working, waiting for your
permission, stalled, paused until HH:MM, ✓ done, ✕ failed) and its current step as the live bubble
says it ("Editing src/x.go", "Running go test ./..."), moved by the stream's own events. A click on
a card (or Space / →) unfolds its trail: the steps it took (the newest ten, with the files touched),
its latest message (or, once finished, the first lines of its report), the background shells **it**
started nested under it (command, last output line, exit code, Stop / Log), and **Open** (its own
conversation in the subagent viewer, else the session), **Stop bot** (Claude Code's `stop_task`;
asks first) and **Copy id**. (Steering a running subagent is not offered: Claude Code 2.1 rejects
`send_task_message` from a stream-json host.) A finished bot stays 10 minutes with ✓ / ✕ and its
report, then the **Bots Board ›** has it.

What is no bot (a shell of the session in front, builds and tests, pipelines watched, Run targets,
the service's routines) is under **Other jobs** at the bottom, folded by default (the fold is
remembered); **Log** shows a job's output below, followed.

A background bot that finishes or fails while its session is not in front says so: a toast with
its face and its report's first line and, when the editor is not in front, a desktop notification
(`ODIN_NO_NOTIFY` turns them off); its permission prompts are told by the session like the main
agent's. Nothing polls: the sessions' activity, CI's watches, Run's states and the routines' runs
say when to look again; the elapsed times move once a second only while the drawer is open.

![Background drawer, light](images/background-light.png)
![Background drawer, dark](images/background-dark.png)

## Multi-engine orchestration (delegation, flows, fan-out)

The full guide is [flows.md](flows.md). In short:

- **`delegate`** (MCP tool): Maestro (or any session, on any engine) hands a task to a bot that
  runs on its own engine and model (`engine: codex`, `model: astra` in its frontmatter or the
  bot form: Engine first, then Models ▾ from that engine's own list). It appears in the
  caller's chat as that bot's bubble with an engine / model badge, in the Background panel
  and the graph; its report (files, cost, STATUS) is the tool's result.
- **Flows** (`.odin/flows/*.yml`, `<config>/flows/*.yml`, templates `feature`, `compare-plans`,
  `dual-review`, `bugfix`): steps with `after:`, loops on the STATUS line (`loop_until`, `on:`,
  `max_rounds`), parallel fan-outs (`parallel:` with `merge: user | judge | all`, `worktrees:`),
  approval gates in the inbox, budgets. *Flows: Run…*, `/flow <name> <task>`, `run_flow`.
- **Flow tab** of the Bots Board (and the **⇶ flow** button of a session's header): the session's
  delegations, steps and bots as a live left-to-right graph, each node with its handoff package
  ("Context sent").

## Routines in the background

Routines (`Routines...` in the command palette) are bots that run by themselves: on a
schedule, a failed pipeline, a merge request comment, a container that stopped. They run in a
background service, `odin-editor --daemon`, so they **keep working after the editor is closed**.
Yours are kept in `<config>/routines.toml`, a project's (shared through git) in
`<repository>/.odin/routines.toml` (an older `.claude/editor-routines.toml` is still read while the
new file does not exist; it is never moved or deleted).

**Which engine.** A routine runs on its bot's engine (the bot's `engine:`), else on the engine in
use (Settings › AI; a bot with no engine follows it when it changes). On **every engine** it is a
full headless session of that engine, the same one a session tab runs (Claude Code's stream-json, an
ACP agent's session): its tools and MCP servers (the editor's included), the bot as its persona
(Claude Code's `--agent`, the engine's own agent, else the bot's definition before the prompt),
permission prompts answered by the approval rules or turned into inbox cards (a draft never edits),
paused by a usage limit and resumed after the reset on the engine it ran on, its session opened
from the result. A routine can edit files on any engine. An engine that is not installed hands the
run to the engine in use, else to Claude Code; the routine's result says so ("Codex is not
installed: Claude ran it"). (A host's service, `odin-server --daemon`, still runs Claude Code's
session there and the other engines' one-shot mode.) Opening a run's session from the inbox works
for Claude Code runs; another engine's run shows its answer.

- When the editor starts, or a routine is turned on, and no service runs, the editor starts one as
  a detached process: it is not the editor's child, not in its process group or job, and does not
  inherit its handles or its IPC variables. Closing (or crashing) the editor never stops it.
- One service per user (a lock file): two editors never start two.
- With no routine on for 10 minutes (and nothing running or waiting for an approval), the service
  stops by itself; turning a routine on starts it again.
- Results, drafts and approval requests go to the inbox, with a desktop notification whose click
  opens the editor on them.
- `<config>/logs/daemon.log` is its log; `odin-editor --daemon-status` / `--daemon-stop` from a
  terminal.

| Command | What it does |
|---|---|
| Routines: Keep Running After the Editor Closes | the default (`[routines] background = true`) |
| Routines: Start at Login | also starts the service with your session, with no editor (it then never stops by itself) |
| Routines: Stop Running in the Background | stops the service; the editor runs routines only while it is open, until turned on again |
| Routines: Background Service Status | which mode, whether it runs, runs today |

| Platform | Detached service | Start at Login |
|---|---|---|
| macOS | double fork + `setsid` (re-parented to launchd, SIGHUP ignored) | a LaunchAgent in `~/Library/LaunchAgents` |
| Linux | double fork + `setsid` (re-parented to init / the user's subreaper) | a systemd user unit (`systemctl --user`) |
| Windows | `DETACHED_PROCESS`, new process group, no window, out of the editor's job | a logon task of the Task Scheduler |

The computer must be on: nothing runs while it sleeps or is off. When it wakes, a schedule
missed today runs once (`catch_up = true`, the default); runs are never repeated for every missed
slot. On Linux, where logind kills a user's processes at logout (`KillUserProcesses=yes`), a service
started by the editor ends with the session; "Start at Login" brings it back at the next one.

## Odin integration

What Odin installs into an engine so its sessions (Odin's, and the ones you run in a terminal) get
Odin's tools, through `engine::setup_of(id)->install_integration`, always with the engine's own CLI
(Odin never edits another tool's files):

| Engine | What Odin installs | How |
|---|---|---|
| Claude Code | the Odin plugin: Odin's MCP server, hooks for LIVE BOTS, the bots and skills | `claude plugin install odin@odin` |
| Codex | Odin's MCP server (`<odin> --mcp`) | `codex mcp add odin -- <odin> --mcp` |
| Antigravity (agy) | Odin's MCP server | `agy mcp add` |
| Kiro | Odin's MCP server | `kiro-cli mcp add` |
| OpenCode, Gemini CLI, a user's ACP agent | nothing to install (Odin's own sessions get its tools from Odin) | |

**AI: Install Odin Integration (*engine*)** / **AI: Uninstall Odin Integration (*engine*)** act on
the engine in use; they show where Odin has an integration for it and its CLI is installed. The
first run with an engine asks once ("Give Codex Odin's tools?"); switching to another engine asks
again for that one at the next start (the offers are kept in `<config>/integration-offers.txt`,
Claude Code's in `claude-integration.json`). Every engine's Integration section in the Engines
window installs or removes it too, and Settings › Sessions lists **ENGINE INTEGRATIONS**, one line per
installed engine (installed / not installed / not available) with an **Engines…** button. The
ids of before (`claude.integration.install`, `.uninstall`, `.install_remote`) stay as aliases of
Claude Code's plugin.

**LIVE BOTS** shows sessions running outside this window: Odin's own in its other windows (every
engine, each with its engine as a badge) and Claude Code's in a terminal, through the plugin's
hooks. Codex, Gemini CLI and Kiro have hooks of their own, but Odin's integration does not install
any (it would mean editing their config files): their sessions in a terminal do not show there.
The panel's "not installed" row is about Claude Code's plugin and shows only while Claude Code is
the engine in use. Its settings are `[sessions] integration_panel` and `show_in_explorer` in
`editor.toml` (the older `[claude]` section is still read; `[sessions]` wins).

### Claude Code

**Sessions.** The editor runs `claude -p` in stream-json mode for each session tab (the
`claude` on your PATH, or the command, arguments and environment of `[ai.engines.claude]` /
Settings › AI; `ODIN_CLAUDE_CMD` overrides both), with your own settings,
`CLAUDE.md`, permissions and plugins. Sessions started elsewhere can be resumed in the editor
and the other way round.

**Skills in the chat.** A skill Claude loads (the `Skill` tool, a subagent's too, or your own
`/name`) is a compact card in the speaker's flow, not a tool row nor the injected text: 🧩
"Using skill *name*", its source as a badge (user, project, plugin *x*, editor, built-in), its
description, its arguments, loading → loaded / failed, a subagent's in its bot's color. The
skill's body stays in the session (Mod+F finds it and opens it under the card); a click opens
its sheet: folder, SKILL.md rendered, the files beside it, allowed tools, Open SKILL.md, Copy
name, Open in Skills browser. A skill not on this machine shows what the stream said. The turn's
footer counts them ("🧩 2 skills").

![A skill's card](images/skill-bubble-light.png) ![Its sheet](images/skill-sheet-dark.png)

**The editor's plugin.** "AI: Install Odin Integration (Claude)" (offered once when `claude` is on
PATH and Claude Code is the engine in use) writes a local marketplace in `<config>/claude-plugin/` and runs
`claude plugin marketplace add` / `claude plugin install odin@odin`; the plugin of before the rename (`custom-editor-events@custom-editor`) is uninstalled the same way;
"Uninstall Integration" removes both. **The editor never edits `~/.claude/settings.json`.**
The plugin brings:

- **An MCP server** (`odin-editor --mcp`, the same executable without a window) that gives
  Claude the editor:

  | Tool | What it does |
  |---|---|
  | `editor_state` | open files, the active one, cursor and selection, places |
  | `open_file` | opens a file at a line range |
  | `show_diff` | the diff of a file, a place or everything |
  | `mark_for_review` | flags files on top of AI CHANGES with a note |
  | `set_status` | a few words shown in the session header and AI SESSIONS |
  | `ask_user` | a question in a dialog; waits for the answer |
  | `add_place` | adds a repository / worktree to the session |
  | `run_targets`, `run_logs`, `run_start`, `run_stop`, `run_restart` | the Run targets and their logs |
  | `remember` | a line in the calling bot's notes |

- **Hooks** (Stop, SubagentStop, Notification, SessionStart) that feed the sidebar's LIVE BOTS
  panel with sessions that ended or wait for you (with the editor's own sessions of every engine
  in other windows, each with its engine as a badge; this workspace's are in AI SESSIONS), and
  tell Claude at session start that the editor is attached.
- **Maestro and the editor's bots as agents**, so they also exist in a terminal `claude`
  (as `odin:maestro`…).

Desktop notifications say which bot finished or needs you (with its mascot on Windows
and Linux).

**Auto-resume after a usage limit.** When a session hits a limit (the 5-hour or weekly window,
the Opus limit, out of usage credits, an API rate limit or an overloaded API that Claude Code
gave up retrying), the editor pauses it and goes on by itself once the limit resets:

- **What it reads.** Claude Code's `rate_limit_event` (`status: "rejected"`, `resetsAt` as a Unix
  time) when it sends one; else the words of its error ("You've hit your 5-hour limit · resets
  8:40pm (America/Sao_Paulo)", "resets Dec 3, 9am", "try again in 2h 15m", "retry after 30
  seconds", the older "usage limit reached|<epoch>"), with the time zone they name. Context and
  output-length limits are not usage limits. A limit without a known reset waits a backoff
  (5 min, then 10, 20... up to an hour; an overloaded API a minute, doubling up to 15).
- **The card.** In the chat: "⏸ Usage limit reached — resumes automatically at 20:40 (in 1h
  12m)" with **Resume now**, **Don't resume** and **Edit message**. The tab, AI SESSIONS, the TEAM
  row and the status bar say "paused until 20:40"; "Waiting for you" has it too.
- **What it remembers.** The session, the background bots and commands that were running, the
  last request. At the reset (plus 75 s and a little jitter) it sends "The usage limit has
  reset. Continue exactly where you stopped; check the state of any background work first.",
  followed by what was in progress. A process still running gets it on stdin; one that ended is
  started again with `--resume <session>`. Bots and background bots belong to the same
  session: the message covers them.
- **The user decides.** One resume per limit; a resume that hits the limit again is rescheduled
  (at most 8 times in a row). A session the user stopped (Stop, Esc, Stop on a stall), or one
  they wrote to meanwhile, is never resumed by itself. `[ai] auto_resume = false` turns it off;
  `[ai] resume_message` changes the words (Settings › Sessions).
- **Sleep.** One timer per paused session on the wall clock, no polling. A computer asleep at the
  reset resumes when it wakes (macOS tells the editor; elsewhere the timer looks at the clock at
  least every 15 minutes). Waiting for a reset does not keep the computer awake.
- **Routines** run by the background service are resumed the same way, on every engine (their
  session on the engine they ran on, after the reset; "paused until 20:40" as the routine's last
  result). Kiro and ACP agents are read from the words of their errors.
- Tests: `ODIN_LIMIT_RESUME_SECONDS=N` resumes N seconds after the limit;
  `tests/fakes/fake_claude_limit.py` is a `claude` that hits one.

## Browser

An embedded browser for the app you are building, tied to your AI sessions. It drives a
**Chromium-based browser installed on the computer** (Google Chrome, Microsoft Edge, Chromium or
Brave: the macOS app bundles, Windows' Program Files and registry *App Paths*, Linux's `PATH`; a
path of your own in `<config>/browser.json` → `"chrome"`, or `ODIN_CHROME`) through the
**Chrome DevTools Protocol**, headless, with **its own profile** (`<config>/browser-profile`,
never your browser's). The editor draws the page itself (no native child window): the page's
screencast frames go into a texture of the tab; the mouse, the wheel and the keys go back as
input events. Nothing is downloaded: without a browser the tab says so and links to Chrome's
download page.

- **Open it**: *Browser: Open…* (a tab, the URL field takes the keyboard, history completion),
  *Browser: Open Browser for This Session* (the tab belongs to the AI session in front), a
  link of the chat (setting below), or the toast a **Run target** shows when it prints its
  address (`Local: http://localhost:4200/`, Vite, Next, Spring's `Tomcat started on port 8080`).
  On a **remote workspace** `localhost:PORT` is the remote's: the editor forwards the port
  (remote/port_forward) and opens the local end.
- **Toolbar**: back / forward / reload (Shift: without the cache), the URL, *⌖ Pick*, the errors
  badge, the device (*Desktop* fits the tab, *Tablet* 820×1180, *Mobile* 390×844), zoom, the
  session chip, *↗* (the system browser) and *⋯* (link / unlink the session, the settings).
  Keys in the page: `Mod+Shift+C` pick, `Mod+R` reload, `Mod+L` URL, `Mod+[` / `Mod+]` history,
  `Mod+=` / `Mod+-` / `Mod+0` zoom; `Mod+C` / `Mod+V` go through the system clipboard; the
  editor's other shortcuts stay the editor's.
- **Element picker**: *⌖ Pick* (or `Mod+Shift+C`) puts the page in DevTools' inspect mode (the
  highlight follows the pointer); a click picks. The page reports the element (tag, classes,
  ancestors, text, trimmed HTML, the computed styles that matter, its box), a **selector**
  (`#id`, a test id, else a short `tag.class:nth-of-type` path from the nearest anchor, checked
  to be unique in the page) and a **picture** of it. Where it is written, best first: **Angular**
  dev mode (`ng.getOwningComponent` → the component's class, selector and inputs; the workspace
  searched for `selector: 'app-x'`, then its `templateUrl` (the element's line in the template),
  the class and its `styleUrls`; a production build: the `_nghost` host's tag), **React**
  (`_debugSource` up to 18, the creation stack since 19), **Vue** (`__file`, the line located in
  its `<template>`), **Svelte** (`__svelte_meta.loc`), source attributes (`data-inspector-*`,
  `data-v-inspector`, `data-source`), else the element's text, then its class, in the templates.
  Each candidate has a confidence. The pick becomes a **chip in the session's composer**
  (`<h1.title> · orders.component.html:3`): the next message carries a markdown block (element,
  selector, styles, inputs, candidates, HTML) and the picture.
- **Console and network** (per tab, kept for its session): console messages and uncaught
  exceptions (with their stack; the bundled location mapped back through the script's **source
  map** when the page has one) and failed requests (HTTP ≥ 400, network errors). The session's
  composer shows a strip (*⚠ 2 console errors · 1 failed request*) with **Attach to Message**;
  the toolbar's badge and *Send Console Errors to the Session* do the same. When the page reloads
  while (or right after) the session's agent worked and new errors appear, the strip says *after
  the agent's edits*, and a notification offers to send them if *Notify About Errors After the
  Agent's Edits* is on.
- **Agent tools** (MCP, `odin-editor --mcp`): `browser_open` (navigation), `browser_reload`,
  `browser_screenshot` (an image; the page or one element), `browser_console`,
  `browser_network_errors`, `browser_dom_query`; they act on **the session's own browser tab**
  (else the one in front). `browser_click` / `browser_type` only when *Let Agents Control the
  Browser* is on (off by default).
- **Settings** (the tab's *⋯*, saved in `<config>/browser.json`): *Open links in* automatic
  (`http(s)://localhost` / `127.0.0.1` in the embedded browser, the rest in the system's; `Mod`+click
  the other way), embedded, or system; *Reload on Save*; *Notify About Errors After the Agent's
  Edits*; *Let Agents Control the Browser*.
- **Cost**: one browser process for every tab, started with the first tab and ended with the
  last one (and with the editor, its whole process tree). Frames stream only for the tab in
  front, at most one per displayed frame (each is acknowledged once drawn); a page that does not
  change sends none.
- Limits: no native widgets of the page (file pickers, `<select>` popups draw inside the page,
  print dialogs do not open); IME composition is sent as text; DRM video does not play headless.
- Tests: `tests/unit_browser.cpp` (framing, the protocol, selectors, payloads, source maps, links)
  and, with a browser installed, the picker end to end against a page served by `python3 -m
  http.server` (`EDITOR_NO_BROWSER=1` skips it). Screenshots: `EDITOR_RUN=browser:open:URL`,
  `browser:session:URL`, `browser:hover:SELECTOR`, `browser:pick:SELECTOR`, `browser:device:mobile`.

## Engines window

"AI: Engines…" (or **Engines…** / **Setup…** in Settings › AI) opens one modal with a tab per engine:
Claude · Codex · Antigravity · Kiro · OpenCode (the legacy Gemini CLI when it is installed, an ACP
agent of yours), the installed ones first. Every tab shows the same sections, filled by the engine's
own setup — a section an engine does not have is left out:

- **Status:** installed, where, its version, logged in; the install / log-in command to copy.
- **Models:** its default and the models it listed (↻ Refresh asks it again).
- **MCP servers:** the engine's own (name, transport, command or URL, scope, on / off, the status a
  session reported); **Add…** and **Remove** through the engine's own CLI (`claude mcp`, `codex mcp`,
  `agy mcp`, `kiro-cli mcp`). OpenCode and the Gemini CLI are shown read only.
- **Agents** and **Skills:** the engine's own (the ones a bot can run as on it).
- **Integration:** the Claude Code plugin, or whether Odin's MCP server is registered in that tool
  (registered / removed through its CLI where it has one).
- **Permissions:** the mode new sessions on it start in — Odin's own setting, the tool's config
  untouched.

**MCP Servers and Skills across engines.** "AI: MCP Servers (Connectors)…" opens the hub's **MCP
Servers** view: every installed engine's servers in one list, one row per server with a badge per
engine that has it (the default engine's in the accent color), filtered by name, engine, command or
scope. Its detail shows, per engine, the scope, the command or URL, the file it is declared in and
the names of its environment variables; **Remove from <engine>…** takes it out of that engine through
its CLI (asks first, says the command), **Add…** opens a form (name, command or URL, arguments,
environment, every project or this project only) with a checkbox per engine that can add one
(the default engine ticked). A read-only engine (OpenCode, Gemini CLI) is listed and said read only.
Every engine's rows show what that engine's sessions reported (kept per engine: connected, failed,
needs sign-in, its tools); **Authenticate** / **Sign In…** / **Reconnect** / **Enable** go through an
open session of that engine when its capabilities allow it, else the engine's own sign-in command in a
terminal; **View Tools**; **Logs** (`claude mcp get`, Claude Code only). **Refresh status** asks the
session in front, whatever its engine, when it reports its servers. Empty: "No MCP server in any
engine yet." "AI: Skills…" opens the **Skills** view: Odin's own skills first, then each engine's
(Claude Code's yours / the project's / the plugins', Codex's, Antigravity's) in a group of its own,
all read on a worker through each engine's Setup, each row with its engine as a badge and a copy of
Odin's marked "from Odin". A skill saved from a turn goes into the places ticked
under the draft (**Save into**): Claude · this project (`.claude/skills`), Claude · yours
(`~/.claude/skills`), Odin's skills, Codex (`$CODEX_HOME/skills`), Antigravity
(`~/.gemini/config/skills`) — only the engines installed or configured, the default engine's place
ticked. **Publish** is offered for the default engine: Claude Code when it is installed with its integration
(Odin's plugin carries the skills); Codex or Antigravity get a copy of Odin's skills in their skills
folder, each copied folder marked `.odin-skill` so publishing again rewrites only what changed, drops
what Odin no longer has and never touches a skill of yours of the same name. **Packs & templates** works for every engine too: **Export…** lists every
engine's own skills, and **Into the project** writes in the format of the engines ticked under *Into
the project for* (Claude Code `.claude/agents` and `.claude/skills`, Codex `.agents/skills`, OpenCode
`.opencode/skill`, the default engine ticked); **Import git…** reads a repository's `.claude`,
`.agents`, `.opencode` and `.kiro` folders (then plain `agents/` and `skills/`). The Engines window keeps the
per-engine view. The
assistant has the same: `engine_setup_get {engine}`, and `engine_mcp_add` / `engine_mcp_remove`
behind an Apply / Cancel card (Undo removes an added server). Details: [engines.md](engines.md#engines-window).

**Quick AI calls follow the default engine.** The one-shot helpers — **✦ Write with AI** in the New
Merge Request sheet, **Draft with AI** in the bot form, **Improve with AI** on a skill drafted from a
turn, and Maestro's review of your workflow — ask the default engine once, in its non-interactive
mode, with no tools, no MCP servers and nothing kept. The program is the engine's configured command
(`[ai.engines.<id>] command`; Codex runs its `codex` CLI): `claude -p --model haiku` (Claude Code),
`codex exec --ephemeral --sandbox read-only` with low reasoning effort (Codex), `agy --print`
(Antigravity), `kiro-cli chat --no-interactive` (Kiro), `opencode run` (OpenCode), `gemini -p`
(Gemini CLI). The status says who writes ("Codex is writing the title and the description…"). An
engine without such a mode (an ACP agent of yours) or not installed hands the call on: the default
engine first, then the others in the registry's order, the first installed one with such a mode; the
status names who answers. Else the button says it is not available on that engine. Routines in
the background service run a full session of their bot's engine or the engine in use, not a
one-shot call (see
[Routines in the background](#routines-in-the-background)).

## Kiro and other ACP agents

A session can also run on **Kiro** (`kiro-cli acp`) or on any agent that speaks the
[Agent Client Protocol](https://agentclientprotocol.com) (Gemini CLI, OpenCode...). The chat,
the plan, the steps, AI CHANGES (from the diffs the agent reports), permissions with the
approval rules and the inbox, stall detection, keep-awake and notifications work the same.

- **Start one:** "AI: New Session..." runs on the default engine; there is no command per engine. `[ai] engine = "kiro"` makes Kiro the default for new sessions.
- **Sign in once** with `kiro-cli login` (or set `KIRO_API_KEY`). The editor stores nothing.
- **The editor's MCP server** goes into every session (`session/new` `mcpServers`), so the agent
  has `open_file`, `mark_for_review`, `pipeline_status`, `docker_containers`...
- **History:** the editor keeps each session's transcript in
  `<config>/acp-sessions/<engine>/`; reopening one resumes it with `session/resume` or
  `session/load` when the agent offers them (else it goes on in a new agent session).
- **Kiro's files** (read only): the Kiro tab of the hub ("Kiro: Specs, Steering & Agents...")
  lists the specs of your projects (`.kiro/specs/<name>/`: requirements, design, tasks with
  their progress; "Run with agent" drafts a task into the composer), the steering files and
  the Kiro agents; Kiro's MCP servers (`~/.kiro/settings/mcp.json`, `.kiro/settings/mcp.json`)
  show in MCP Servers with a Kiro badge.
- **The team in Kiro:** "Kiro: Publish the Team as Kiro Agents" writes Maestro and your enabled
  bots as `~/.kiro/agents/odin-<id>.json` (those files only; "Remove the Team's
  Kiro Agents" deletes them). A Kiro session started as Maestro then asks for that agent.

Another ACP agent, in `editor.toml`:

```toml
[ai.engines.gemini]
name = "Gemini CLI"
command = "gemini"
args = ["--experimental-acp"]
# env = ["NAME=value"]
# client_fs = true    # let the agent read / write files through the editor (inside the session's folder only)

[ai.engines.kiro]     # optional: Kiro's command when it is not on the PATH
command = "C:/Users/me/AppData/Local/Kiro/kiro-cli.exe"
args = ["acp"]
```


## Search scope

With a workspace of ~90 repositories (`~/dev`), searching everything is noise. Every folder row
of the FILE EXPLORER has a checkbox: checked folders are searched, unchecked ones are not —
quick open (`Mod+P`), Search in Files (`Mod+Shift+F`), symbol search, `@file` mentions in the
composer and the explorer's filter all skip them. An excluded folder stays in the tree, dimmed
with an `excluded` pill, so it is one click to bring it back; a folder that is partly in (a
folder included inside an excluded one) shows a mixed checkbox. The top of the tree says
"87 of 90 folders in scope" with **Include All**.

- **Several at once:** `Mod+click` (Cmd on macOS) toggles a row's selection, `Shift+click`
  selects a range; `Space` toggles every selected folder (all in → all out, else all in).
- **Context menu:** Include in Search · Exclude from Search · Only These (exclude everything
  else) · Search Only Here · Include All.
- **Chips:** quick open and Search in Files show the active scope ("Scope: 3 folders · Clear").
- **Kept per workspace** in `<config>/scope/<hash of the workspace>.json`.
- **Fast:** the index never walks an excluded folder (its row is listed, nothing inside it is
  read). Changing the scope drops what went out and reads only the folders that came back in —
  no full rescan. `.gitignore` and the always-skipped folders work as before. On a remote
  workspace the server's index walks everything; the scope filters what is searched.

AI sessions change it too, through Odin's MCP tools: `search_scope_get` and `search_scope_set`
`{only?, include?, exclude?, reset?}` — folder paths (relative or absolute), globs (`"*-worker"`)
or a word that matches every folder whose name holds it, accents and case ignored
(`"apuracao"` matches `apuracao-api` and `Apuração`).

### The scope is the agents' reach too

A scope narrower than everything also bounds the AI sessions of that workspace, on every engine
(`src/workspace/scope_reach.*`, `src/session/session_scope.cpp`):

1. **Where a session runs.** A new session runs in the first in-scope top folder — the folder
   chosen when it is one of them (or inside one), else the one holding the current file — and
   gets the other in-scope top folders as extra folders (Claude Code `--add-dir`; ACP
   `additionalDirectories`, else the first turn names them). Excluded folders are never passed.
   With `~/dev` as the root and `repoA`, `repoB`, `repoC` in scope: cwd `~/dev/repoA`, extra
   folders `repoB`, `repoC`. The "top in-scope folders": each root in scope, else the included
   folders whose parents are out (an include inside an excluded parent counts; nested includes
   collapse into the outermost). A resumed session keeps its folder (moving it would break the
   resume): only its extra folders, its map and the approver follow the scope; so does a session
   continued on another engine or restarted fresh. A session working elsewhere (a worktree outside
   the roots) is not touched. No scope: everything as before.
2. **The workspace map.** The first-turn instructions (Claude Code: `--append-system-prompt`;
   ACP engines: the first turn's `<instructions>`) get a short `## Workspace` section: each
   in-scope folder (absolute path + one line from its README's first heading / sentence, else its
   package.json / Cargo.toml / go.mod / pyproject.toml / pom.xml name; at most 40, "+N more"),
   the excluded ones summed up ("Out of scope, do not search or read (in ~/dev): repoD, repoE
   (2 folders)") and a line to prefer Odin's `search` / `find_files`. The lines are read on a
   worker when the scope is set and cached. It counts as "instructions" in the usage log's
   injected tokens. Maestro's prompt says to use it to delegate each part to the right folder
   (`delegate` with `worktree`) and never into an excluded one.
3. **Enforcement** (Settings › AI › **Keep agents inside the search scope**, `[ai] enforce_scope`,
   on by default). Odin's approver denies a `Read`, `Grep`, `Glob`, `LS`, `Edit`, `Write`,
   `MultiEdit`, `NotebookEdit` (and the ACP tools mapped onto these names: read, search, edit,
   delete, move) whose path — `file_path`, `path`, an absolute `Glob` pattern; relative ones
   against the session's folder; symbolic links resolved — is in an excluded folder: "outside the
   workspace's search scope (<folder>); change it in the Explorer" (Claude Code is told that
   reason). `Grep` / `Glob` on the parent of the included folders (the root) are denied too;
   listing or reading it is not. `Grep` / `Glob` without a path (the session's folder) and `Bash`
   are never denied. This applies before the approval rules and in bypass mode, to every prompt
   that reaches Odin; tools an engine runs WITHOUT asking (its own bypass / auto-approve, its
   allow lists) never reach the approver, so for those only 1 and 2 keep the agent inside.
4. **Odin's MCP tools `search` and `find_files`** (`src/features/index_search.*`), offered to
   every session (Claude Code through the plugin / `--mcp-config`, ACP engines through
   `mcpServers`) and auto-approved (they read only in-scope files). `search {query, regex?,
   case_sensitive?, path?, glob?, max_results? (50), context? (1)}` greps the workspace's INDEX —
   what Search in Files searches: in scope, without `.git`, `node_modules`, build folders — and
   answers `path:line: text` lines (context `path-line- text`, `--` between groups), paths
   relative to the session's folder, capped at ~8k tokens with "N more matches, narrow the query".
   `find_files {query, path?, max_results? (30)}` is quick open's fuzzy match over the same files.
   A session of a workspace not shown has its folders scanned on a worker (scope applied).

| | |
|---|---|
| ![Search scope, light](images/search-scope-explorer-light.png) | ![Search scope, dark](images/search-scope-explorer-dark.png) |
| ![Scope chip in quick open, light](images/search-scope-quick-open-light.png) | ![Scope chip in quick open, dark](images/search-scope-quick-open-dark.png) |

## Odin Assistant

A chat about the APP itself: the sparkle beside the Settings gear (palette "Ask Odin…",
`Mod+Alt+A` — `Mod+Shift+A` is Show Open Tabs) opens it in a drawer. It runs one session of
its own on your default engine (Settings › AI; Claude Code unless changed) in the workspace's
root, with a system prompt that explains Odin and tells it to act through Odin's MCP tools. It
is not one of your AI SESSIONS (never listed, never restored with them); **New Chat** starts over.

- "filtra no file explorer só as pastas da apuração" → `search_scope_set {"only": ["apuracao"]}`
- "abre o git merge da branch feature/x" → `open_git {"view": "merge", "branch": "feature/x"}`:
  the repository is found among the workspace's by its branch (checked out first, else a local
  branch) or its name; the conflict resolver opens when a merge is in progress, Git Studio otherwise
- "abre os pipelines" → `open_view {"name": "pipelines"}`; "where do I set the default engine?" →
  `open_view {"name": "settings:ai"}`
- anything else of the palette: `editor_commands {query?}` then `run_editor_command {id}`
- "abre o projeto billing e o git studio" → `open_workspace {"name": "billing"}` then `open_git`.
  With no folder open, `open_git {repo}` looks among every workspace Odin knows (its repository
  index) and opens that workspace first; several fit: it lists them and the assistant asks

Its tools always come from the RUNNING editor: the session gets its own MCP server
(`--mcp-config`, server `odin-assistant`: this program's `--mcp` with this editor's IPC endpoint),
whatever Claude Code plugin is installed, and the plugin's `mcp__plugin_odin_odin__*` tools are
hidden (`--disallowedTools`): an installed plugin may run another, older copy of Odin without the
app's tools. A self-check runs when the drawer opens (the session's MCP status, then each turn's
init line): when Odin's tools are missing, an amber card "Odin tools unavailable … · Reconnect"
shows above the composer. Plain AI sessions do the same when the plugin's server is not this
program at this version (another build, an older plugin): this editor's server as `odin`, the
plugin's tools hidden; the plugin version is raised with the tool list, so the quiet update at
startup reinstalls it.

Its permission mode is the default one: tools that change something show an approval card in
its chat; Odin's tools that only read or show something (`editor_state`, `editor_commands`,
`search_scope_get`, `open_file`, `open_view`, `open_git`, the CI / run / container readers) are
allowed by rule. A palette command that quits, deletes, resets or discards asks again with a
**Run / Cancel** card (from another session: a card in Waiting for You). What its tools did
shows under the chat as compact cards — "✓ Search scope: only 4 folders matching 'apuracao' ·
Undo" — and Undo puts the previous scope back.

| | |
|---|---|
| ![Odin Assistant, light](images/odin-assistant-light.png) | ![Odin Assistant, dark](images/odin-assistant-dark.png) |

### The team and the workflow, in words

The assistant also configures the TEAM and, when you ask, Maestro's reading of your WORKFLOW
(otherwise kept under the hood):

- "mostra como está o time" → `team_list` (who, from where, on / off, the engine and model each
  runs on) and `workflow_get` (the stages in order, where each one runs)
- "põe o Maestro no Opus 5.5" → `teammate_set {"id": "maestro", "engine": "claude", "model": "Opus 5.5"}`
- "substitui o Revi pelo agy com o modelo gemini-4-hydrogen-low no review" → `workflow_set {"ops":
  [{"op": "replace_agent", "stage": "review", "agent": "revi", "engine": "agy", "model": "gemini-4-hydrogen-low"}]}`
- "cria um bot de testes no Codex astra" → `teammate_create {name, role, description, engine, model, tools}`
- "adiciona uma etapa de review dupla: Claude Fable e Codex astra" → two `add_stage` ops (a stage runs on one engine)
- "quais MCP servers o Codex tem?" → `engine_setup_get {"engine": "codex"}`; "adiciona o MCP do GitHub no agy" →
  `engine_mcp_add {"engine": "agy", "name": "github", "command": "npx", "args": ["-y", "@modelcontextprotocol/server-github"]}`
  (through `agy mcp add`, after Apply)

Names are matched tolerantly: a bot by its id or name ("o Revi"), an engine by its id, name
or command ("agy", "antigravity"), a model against the engine's own list (`engines_list`, from the
models cache; `refresh` asks the engines again in the background) — "gemini 4 hydrogen low",
"gemini low" and "Opus 5.5" find `gemini-4-hydrogen-low` and `opus`; when several fit, the tool
returns the candidates and the assistant asks. `workflow_set` takes `ops` (`replace_agent`,
`add_agent`, `remove_agent`, `add_stage`, `remove_stage`, `rename_stage`, `move_stage`, `set_stage`,
`set_vocab`, `set`: all or none) or the whole list of `stages`.

A change is never silent: the tool shows a card in the drawer with its diff ("~ stage "review":
runs on each bot's own engine → Antigravity · gemini-4-hydrogen-low") and waits for **Apply /
Cancel**; applied, the card keeps the diff with **Undo**. It saves through the Team window's own
paths: Odin's bots (and the built-in ones) in `<config>/teammates/<id>.md`; the user's,
a project's or a plugin's agents get Odin's override in `looks.json`, their own file untouched
(its description / tools only with `write_file` after the user said yes; a plugin's never). The
Team window shows the change at once.

| | |
|---|---|
| ![Team change approval, light](images/odin-assistant-team-card-light.png) | ![Team change approval, dark](images/odin-assistant-team-card-dark.png) |
| ![Team change applied, light](images/odin-assistant-team-result-light.png) | ![Team change applied, dark](images/odin-assistant-team-result-dark.png) |
