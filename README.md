<p align="center"><picture>
  <source media="(prefers-color-scheme: dark)" srcset="assets/branding/odin-app-dark.svg">
  <img src="assets/branding/odin-app-light.svg" width="128" alt="Odin's icon: a valknut, three interlocked triangles">
</picture></p>

# Odin

**A native code editor for AI coding agents: one cross-engine core, any engine (Claude Code, Codex, Antigravity, Kiro, OpenCode, any ACP agent), and a team of bots.**

> Formerly **Custom Editor**. The program is now `odin-editor` (not `odin`: that is the Odin
> language's compiler); the repository keeps its name. On its first start Odin copies the old
> settings folder (`~/.config/custom_editor`, `%APPDATA%\custom_editor`) to the new one and
> leaves the old one as a backup; the Claude Code plugin, the background service and the
> `CUSTOM_EDITOR_*` variables keep working through the change (see
> [Renamed from Custom Editor](docs/reference.md#renamed-from-custom-editor)).

Odin is not tied to one AI tool. Its **engine core** speaks to every agent CLI through one
abstraction: sessions, models, MCP servers, agents, skills and permissions look and work the same
whichever engine runs them. You pick a **default engine** once (`Mod+Alt+E`, or a click on the
engine in the status bar) and everything new runs on it; a bot can run on another engine, and a
session can continue on another one with a handoff.

You talk to **Maestro**, an orchestrator that knows every bot, skill and MCP server of every
installed engine (and follows your own workflow file, such as `CLAUDE.md`, when you have one). It
hands each step to the bot made for it, on the engine made for it, while the editor shows who is
doing what, what changed, what was built, which pipeline failed and what is waiting for you.

It is a single native executable written in C++20 on [Raven](https://github.com/oscar-soirey/Raven)
(a Vulkan GUI toolkit), for macOS, Windows and Linux. Nothing is drawn while nothing changes:
idle CPU is zero, and a 170k-file repository opens from a cached index.

> Status: early and moving fast. It is used daily on macOS and Windows; Linux builds and runs,
> with less mileage. See the [roadmap](ROADMAP.md).

<picture>
  <source media="(prefers-color-scheme: dark)" srcset="docs/images/hero-dark.png">
  <img src="docs/images/hero-light.png" alt="Odin: Maestro hands the work to Testa and Revi; the plan, live bubbles and background tasks">
</picture>

<sub>Every screenshot follows your system's appearance (light or dark) on GitHub.</sub>

<table>
<tr>
<td width="50%"><b>Changes drawer</b><br>
<picture>
  <source media="(prefers-color-scheme: dark)" srcset="docs/images/changes-dark.png">
  <img src="docs/images/changes-light.png" alt="The changes drawer: AI CHANGES and GIT CHANGES of the session">
</picture>
</td>
<td width="50%"><b>Git Studio</b><br>
<picture>
  <source media="(prefers-color-scheme: dark)" srcset="docs/images/git-studio-dark.png">
  <img src="docs/images/git-studio-light.png" alt="Git Studio: changes as a tree and the diff of a file">
</picture>
</td>
</tr>
<tr>
<td width="50%"><b>Pipelines & MRs</b><br>
<picture>
  <source media="(prefers-color-scheme: dark)" srcset="docs/images/pipelines-dark.png">
  <img src="docs/images/pipelines-light.png" alt="Pipelines & MRs: GitLab-style stages, the failed job's tree">
</picture>
</td>
<td width="50%"><b>Bots Board</b><br>
<picture>
  <source media="(prefers-color-scheme: dark)" srcset="docs/images/board-dark.png">
  <img src="docs/images/board-light.png" alt="Bots Board: what runs now and every task done today">
</picture>
</td>
</tr>
<tr>
<td width="50%"><b>Background bots</b><br>
<picture>
  <source media="(prefers-color-scheme: dark)" srcset="docs/images/background-dark.png">
  <img src="docs/images/background-light.png" alt="Background bots: Fixo waits for permission, Revi works with its own test shell, Testa is done">
</picture>
</td>
<td width="50%"><b>Embedded browser + element picker</b><br>
<picture>
  <source media="(prefers-color-scheme: dark)" srcset="docs/images/browser-dark.png">
  <img src="docs/images/browser-light.png" alt="The embedded browser beside the chat, an element picked for the agent">
</picture>
</td>
</tr>
<tr>
<td width="50%"><b>Engine picker</b><br>
<picture>
  <source media="(prefers-color-scheme: dark)" srcset="docs/images/engines-new-session-dark.png">
  <img src="docs/images/engines-new-session-light.png" alt="New session on the default engine">
</picture>
</td>
<td width="50%"><b>Waiting for you</b><br>
<picture>
  <source media="(prefers-color-scheme: dark)" srcset="docs/images/inbox-dark.png">
  <img src="docs/images/inbox-light.png" alt="Waiting for you: a permission, a review, a failed pipeline and a routine draft">
</picture>
</td>
</tr>
<tr>
<td width="50%"><b>Skill cards</b><br>
<picture>
  <source media="(prefers-color-scheme: dark)" srcset="docs/images/skill-bubble-dark.png">
  <img src="docs/images/skill-bubble-light.png" alt="A skill's card in the chat (loaded, by whom, its arguments)">
</picture>
</td>
<td width="50%"><b>Remote (SSH / WSL / Dev Containers)</b><br>
<picture>
  <source media="(prefers-color-scheme: dark)" srcset="docs/images/remote-session-dark.png">
  <img src="docs/images/remote-session-light.png" alt="A session on an SSH host, with the target menu">
</picture>
</td>
</tr>
</table>

## Contents

- [Features](#features)
- [How it works](#how-it-works)
- [Install and build](#install-and-build)
- [Configuration](#configuration)
- [Engines](#engines)
- [Remote development](#remote-development)
- [Privacy and security](#privacy-and-security)
- [Contributing](#contributing) · [Roadmap](ROADMAP.md) · [License](#license)

More: [features in depth](docs/features.md) · [reference: keys, configuration, panels,
architecture, tests](docs/reference.md) · [AI engines](docs/engines.md) · [remote development](docs/remote.md).

## Features

`Mod` is **Cmd** on macOS and **Ctrl** on Windows and Linux.

### Sessions and the team

- **Sessions first.** A workspace is an AI session. "New Workspace" (also the start screen, when Odin opens
  without a folder) is one sheet: a new session on the default engine in a recent repository, worktree or any
  folder (Browse…, Clone…), above the past sessions of every engine (Claude Code, Codex, OpenCode, Kiro…) to
  resume. `Mod+Shift+R` switches to any session of any project and engine. Claude Code sessions started in a
  terminal resume in the editor and the other way round.
- **Workspaces, in one window.** A workspace is a set of folders with its own editor tabs and its own AI
  sessions, named "Workspace 1", "Workspace 2"… until you rename it. The WORKSPACES section lists this
  window's workspaces (folders, open sessions, working / needs you); a click switches the window to one in
  place (its folders, tabs and sessions; the same panels), while the others' sessions keep running in the
  background. "+" makes a new workspace (its folder, a first session); the list and the last active one
  come back on restart. A new session starts in the active workspace's folders without asking: in the
  first, with the others added (Claude Code `--add-dir`, ACP `additionalDirectories` or a note in its first turn).
- **A chat that reads like a messenger.** Each bot speaks with its mascot, name and color;
  its live bubble says what it does ("running go test · 12s"), Maestro's plan shows as a
  checklist, and a finished turn folds its steps into a footer (steps, thinking time, cost).
  Questions and permission prompts are answered with buttons in the chat.
- **Sessions have names.** A session is named after what it is about (the name you gave it, else the engine's own title, else one made from the first prompt), the same in the tabs, AI SESSIONS, the switcher, the Bots Board, the inbox and notifications; rename it in place (double-click, F2 or the header title).
- **Auto-resume after a usage limit.** A session that hits the 5-hour or weekly limit pauses and continues by itself when the limit resets (`[ai] auto_resume`).
- **Your agents are the team.** The agents of the engine in use (Claude Code's `~/.claude/agents`,
  the project's `.claude/agents` and your plugins'; Antigravity's, OpenCode's and Kiro's own) and the
  editor's own bots, read without being changed; switch engines and the team follows. Maestro's instructions are regenerated at every session start from what
  the engines have right now, with each engine's skills (a bot's skills missing on its engine are
  flagged).
- **Maestro adapts to your workflow.** When your `CLAUDE.md` (or the engine in use's own
  instructions: `AGENTS.md`, `GEMINI.md`, Kiro's steering) already defines an orchestration,
  the editor follows it instead of imposing its own (`[team] orchestrator`).
- **A bot keeps its persona on any engine.** On Antigravity, OpenCode or Kiro it runs as that
  engine's own agent of its name (or the one you pick); elsewhere its definition (instructions,
  purpose, tools) is carried in the session's first prompt.
- **Bots remember** (a notes file per bot, written with the `remember` tool), and a
  starter pack (reviewer, build fixer, conflict resolver, test writer...) can be turned on.

### What changed, and what waits for you

- **Changes drawer:** AI CHANGES (everything the agent's tools edited, from the transcript, even
  across commits and rebases, with who changed it and review requests on top) and GIT CHANGES
  (what git sees against the branch's base), with review checkboxes and diffs.
- **Waiting for you** (`Mod+Alt+W`): every permission prompt, review request, stalled session,
  conflict, failed pipeline, routine draft and approval in one inbox, with desktop notifications.
- **Bots Board** (`Mod+Alt+B`, ▦ in the toolbar): every bot at work across workspaces and
  engines (subagents, background commands, routine runs, remote sessions) and a reviewable history
  of every task done, with its files, commits, builds, MRs, tokens and outcome; CSV / Markdown export.
- **Multi-engine orchestration** ([docs/flows.md](docs/flows.md)): Maestro hands work to a bot
  on another engine or model with the `delegate` MCP tool (a code reviewer on Codex with model
  `astra`, say): it runs as its own session there, speaks in your chat as its own bubble with an
  engine badge and returns its report. Declarative flows in `.odin/flows/*.yml` (steps, `after:`,
  review loops on the STATUS line, parallel fan-outs in git worktrees merged by you or a judge,
  approval gates, budgets) run from *Flows: Run…*, `/flow <name> <task>` or Maestro; every
  delegation, step and bot is a live graph in the Bots Board's **Flow** tab.
- **Bot messages and queues** ([docs/flows.md](docs/flows.md#5-bot-messages--queues)): bots
  talk to each other with the `message_agent` / `reply` MCP tools (Claude ↔ Codex ↔ Gemini): a
  message goes into the bot's running session, else into its **queue**, which starts a session
  for it on its own engine and model when it is free. Threads show in the chat as one compact card
  ("Revi → Backend: …"); each bot's FIFO queue (`queue_task`, priorities, `after:`) is
  persisted crash-safe and controlled from the Bots Board's **Queue** tab (drag to reorder,
  pause / resume / cancel / reassign / archive), with counts in TEAM; chain depth, a budget per
  conversation, ping-pong detection and a rate limit stop bots from looping.

- **Background bots** (`⚙ N bots working` in the status bar, `Mod+Alt+G`): every bot working
  out of sight (subagents and bots, sessions not in front, routines, usage-limit pauses) as a
  card with its face, task, state and current step, live; unfolded, its steps, files, latest message
  or report, and the shells it started; Open / Stop bot / Copy id, a toast when one ends. Builds,
  pipelines and Run targets sit folded under "Other jobs".
- **Approval rules:** "Always allow..." opens a rule editor; the editor answers matching prompts
  for you. Dangerous commands are never allowed by a rule.

### Git, CI and the rest of the loop

- **Git Studio** (`Mod+Shift+G`): changes as a tree, history graph, stashes, tags, branches,
  commit and push.
- **Conflicts** resolved in an IntelliJ-style 3-way merge (yours · result · theirs, apply /
  ignore per change, "resolve simple conflicts").
- **Pipelines & MRs** (`Mod+Alt+I`): GitLab (`glab`, self-hosted included) and GitHub (`gh`)
  through the CLIs you are already logged in with. Pipelines as a tree with downstream / child
  pipelines nested under their trigger jobs, live job logs with clickable `file:line`, run /
  retry / cancel / play manual jobs, merge requests with badges and threads. "To bot" drafts
  a failing job or an MR's threads into the composer.
- **Containers** (`Mod+Alt+D`): Docker containers grouped by compose project, problems first,
  live logs with stack frames mapped to the host, stats, actions.
- **Run** (`Mod+Alt+R`): Docker Compose services, Go `main` packages, Spring Boot apps and your
  own targets, with live logs. **Builds** (`Mod+Shift+B`): every build and test the agent runs,
  with clickable errors.
- **Browser** (*Browser: Open…*, *Open Browser for This Session*): your app (Angular, React, Vue,
  Svelte, Spring…) in an editor tab, a headless Chrome / Edge / Chromium drawn by the editor.
  **Pick an element** (`Mod+Shift+C` in the page), type "make this bigger": the session gets the
  element, its selector, styles, a picture of it and the file:line of the component / template
  that renders it. Console errors and failed requests (source-mapped) go to the session in one
  click; the agent checks its work with `browser_open` / `browser_screenshot` / `browser_console`.

### Keyboard first

Everything is a command in the palette (`Mod+Shift+P`) and most have a key: `Mod+Shift+R` switch session, `Mod+Alt+K` the session's changes, `Mod+Alt+W` waiting for you, `Mod+Alt+B` Bots Board, `Mod+Alt+G` Background, `Mod+Shift+G` Git Studio, `Mod+Alt+I` Pipelines & MRs, `Mod+Alt+D` Containers, `Mod+Alt+R` Run. Every key can be rebound ([docs/reference.md](docs/reference.md#keys)).

### Routines in the background

Bots that run by themselves: on a schedule, a failed pipeline, an MR comment, an unhealthy
container. They run in a detached background service (`odin-editor --daemon`) that keeps going
after the editor closes, can start at login, and stops itself when idle. Results, drafts and
approval requests go to the inbox.

### A real editor underneath

Tabs in two panes, quick open, command palette, find / replace, search in files, outline, LSP
(`gopls`, `clangd`, `rust-analyzer`...), debugger (DAP), embedded terminal, Vim and Emacs keymaps,
Fira Code with ligatures, color emoji, image preview, Markdown preview, Zen mode.

### Hub and looks

Connectors (MCP servers), skills, memory, team packs and templates in one hub. macOS-style themes
(Cupertino Light, Midnight Cupertino) that follow the system appearance, plus Obsidian Glass,
Dracula, Gruvbox Dark and Handmade Hero.

## How it works

```
                 +-------------------------------- Odin -------------------------------+
   you  <----->  |  chat · changes drawer · inbox · Git Studio · Pipelines & MRs · ... |
                 +---------+----------------------------------------------+------------+
                           | engine core (engine::Engine / engine::Setup) | IPC (socket / named pipe)
                           v                                              |
          Claude Code (stream-json) · Codex · Antigravity ·   odin-editor --mcp  (MCP server)
          Kiro · OpenCode · any ACP agent  ----------------> editor_state, open_file, mark_for_review,
          (your settings, agents, skills, plugins)            pipeline_status, job_log, run_logs, ...
```

- **One engine core.** Every session goes through the engine interfaces (`src/engine`): Claude
  Code runs as `claude -p` in stream-json mode (`ODIN_CLAUDE_CMD` overrides it); Codex,
  Antigravity, Kiro, OpenCode and any Agent Client Protocol agent run over ACP. Each keeps your
  own settings, permissions, agents, skills and plugins.
- **An MCP server for the agents.** The same executable, started as `odin-editor --mcp`, gives
  the agent the editor: `editor_state`, `open_file`, `show_diff`, `mark_for_review`, `set_status`,
  `ask_user`, `add_place`, `run_*`, `docker_containers`, `pipeline_status`, `job_log`, `mr_list`,
  `mr_detail`, `mr_threads`, `remember`, `request_approval`, `save_clip`.
- **Per-engine integration.** "AI: Install Odin Integration (*engine*)" acts on the engine in use. For Claude Code it writes a local marketplace in the
  editor's config folder and installs the `odin` plugin with `claude plugin ...` (an install from before the rename, `custom-editor-events`, is replaced the same way):
  the MCP server, hooks (Stop, SubagentStop, Notification, SessionStart) and Maestro and the
  bots as agents, so they also exist in a terminal `claude`. "Uninstall Odin Integration" removes
  it. Codex, Antigravity and Kiro get Odin's MCP server through their own CLI (the same command, or
  the Engines window's *Integration*).
- **Engines.** The UI talks to engine interfaces, not to a CLI. The default engine is switched with
  "AI: Switch Engine…" (`Mod+Alt+E`, or the engine in the status bar), and every open session follows
  it in place, conversation included ([Engines](#engines)).
- **Engines window** ("AI: Engines…"): a tab per engine with its status, models, MCP servers (added /
  removed through the engine's own CLI), its own agents and skills, Odin's integration and the
  permission mode its new sessions start in ([docs/engines.md](docs/engines.md#engines-window)).

## Install and build

There are no prebuilt packages yet ([#17](https://github.com/guilhermefmotta/custom-editor/issues/17),
[#18](https://github.com/guilhermefmotta/custom-editor/issues/18),
[#19](https://github.com/guilhermefmotta/custom-editor/issues/19)); build from source.

Requirements: CMake 3.21+, a C++20 compiler with `<format>` (MSVC 2022, Clang 17+ / Apple
Clang 15+, GCC 13+), Git. Raven is a submodule; the editor's patches to it (`patches/raven/`)
are applied at configure time. The Vulkan SDK is optional: without it Raven downloads the Vulkan
headers, and nothing of Vulkan is linked (the driver's loader is opened at run time).

At run time you want at least one engine on the PATH ([Claude Code](https://docs.claude.com/en/docs/claude-code),
Codex, Antigravity `agy`, Kiro `kiro-cli`, OpenCode...), and optionally `git`, `glab` / `gh`, `docker` and language servers.

```sh
git clone --recursive https://github.com/guilhermefmotta/custom-editor.git
cd custom-editor          # the repository keeps its name; or: git submodule update --init --recursive
```

### macOS

```sh
xcode-select --install          # compilers
brew install cmake molten-vk    # MoltenVK: Vulkan on Metal (run time)
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --parallel
./build/odin-editor ~/some/project
```

Homebrew's MoltenVK is keg-only; if it is not found, run with
`DYLD_LIBRARY_PATH=/opt/homebrew/opt/molten-vk/lib`. `scripts/package_macos.sh build dist` makes
`Odin.app` with MoltenVK inside.

### Linux

```sh
sudo apt install build-essential g++-13 cmake git libx11-dev ninja-build   # Debian / Ubuntu 24.04
sudo dnf install gcc-c++ cmake git libX11-devel ninja-build                # Fedora
CXX=g++-13 cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build
./build/odin-editor
```

At run time: the Vulkan loader (`libvulkan1` / `vulkan-loader`) and your GPU's Vulkan driver.
X11 and Wayland both work. `scripts/package_linux.sh build dist` makes a `.tar.gz` with a
`.desktop` file.

### Windows

Visual Studio 2022 with *Desktop development with C++*, then in the *Developer PowerShell*:

```powershell
cmake -S . -B build -A x64
cmake --build build --config Release --parallel
.\build\Release\odin-editor.exe
```

The result is one self-contained `odin-editor.exe` (static runtime, interface and fonts
compiled in). The Vulkan loader ships with the GPU driver.

**Cross-compiling from macOS or Linux** with MinGW-w64 (GCC 13+, `brew install mingw-w64` or
your distribution's package):

```sh
scripts/build_windows_mingw.sh          # -> dist/windows/odin-editor.exe
```

### Run

```
odin-editor [folder] [files...]
```

Without arguments the editor starts on its session picker. `odin-editor --daemon-status` /
`--daemon-stop` manage the routines service. Debug builds (`-DCMAKE_BUILD_TYPE=Debug`) read
`ui/` from the source tree and reload the window when a layout or theme file is saved.

## Configuration

Everything is editable in Settings (`Mod+,`), which writes `editor.toml` keeping its comments and
order. Layers: built-in defaults, the user file, then `<workspace>/editor.toml`.

| Platform | User file |
|---|---|
| macOS, Linux | `~/.config/odin/editor.toml` (`$XDG_CONFIG_HOME` when set) |
| Windows | `editor.toml` beside `odin-editor.exe` when writable, else `%APPDATA%\odin\editor.toml` |

The most used keys:

| Key | Default | What it does |
|---|---|---|
| `theme`, `theme_light`, `theme_dark` | `"System"`, Cupertino Light / Midnight Cupertino | follow the system appearance, or pin one theme |
| `[editor] keymap_mode` | `"default"` | `default`, `vim`, `emacs` |
| `[font] size`, `ligatures`, `path` | 14, true | the code font |
| `[review] base_branches` | `origin/master`, `origin/main`, `origin/develop`, `origin/release/*`, `origin/HEAD` | what GIT CHANGES compares a branch with |
| `[team] orchestrator` | `"auto"` | `auto`, `claude-md` (your `CLAUDE.md` workflow), `maestro` |
| `[ai] engine` | `"claude"` | the engine of new sessions: `claude`, `codex`, `gemini`, `opencode`, `kiro` or an `[ai.engines.<id>]` (Settings › AI) |
| `[ai] keep_awake`, `stall_minutes` | true, 10 | keep the computer awake while a session works; stall detection |
| `[ai] auto_resume`, `resume_message` | true, "" | resume a session by itself when its usage limit resets; what it is told |
| `[agents] queue_concurrency`, `max_depth`, `messages_per_thread`, `messages_per_minute`, `ping_pong` | 1, 4, 24, 12, 10 | bot messages and queues: tasks at once per bot, loop protection |
| `[routines] background` | true | routines run in the background service |
| `[builds] patterns` | built-in list | the commands Builds tracks |
| `[remote] ssh`, `ssh_args`, `server_dir` | "", [], "" | the ssh program and extra options; where the server goes on a host (`~/.odin-server`) |
| `[remote] keep_terminals_minutes`, `auto_forward`, `control_master`, `devcontainer_cli` | 30, true, false, true | terminals kept across a drop; ports forwarded; one ssh connection per host; `devcontainer up` when installed |
| `[[run]]`, `[[lsp.servers]]`, `[[panels]]` | none | your own Run targets, language servers, external panels |

The full example, every key and the external panels format are in
[docs/reference.md](docs/reference.md#configuration).

## Engines

Sessions run on the **default engine**: **Claude Code** out of the box, or **Codex**,
**Antigravity**, **Kiro**, **OpenCode**, **Gemini CLI** or any [ACP](https://agentclientprotocol.com)
agent you add. Everything in the editor follows it. To switch:

- **The default engine:** "AI: Switch Engine…" (`Mod+Alt+E`), or a click on the engine in the
  status bar (`✦ Claude`): one card per engine, *Use* switches it. **Every session follows in
  place**: same tab, same name, the conversation stays, and the new engine gets the **whole
  conversation** with your next message (a busy session moves once its turn ends; a bot with an
  engine of its own keeps it). Also Settings › AI.
- **How much is left:** next to the engine, the share of its plan's limit used (`✦ Claude · 50%`,
  amber from 80 %, red from 95 %; the tooltip says which window and when it resets). It follows
  the default engine. Claude Code reports it in its sessions' stream; Codex in its own session
  files; engines that report nothing show no percentage. Nothing is asked over the network.
  The card says whether the engine is installed, where, its version, and whether it needs a login,
  with the command to copy.
- **A new session:** the **+** of AI SESSIONS (or "AI: New Session...") always runs on the
  default engine; its sheet shows that engine's status and the folder list. No command per engine.
- **For a running session:** the engine pill in its header (`Codex ▾`) → *Continue in Gemini CLI…*
  starts a new session in the same folder, with a short handoff of the conversation drafted in its
  composer. Nothing is sent until you press Send.

<table>
<tr>
<td><img src="docs/images/engines-settings-light.png" alt="Settings › AI: the default engine and one card per engine"></td>
<td><img src="docs/images/engines-new-session-dark.png" alt="New session: the default engine and the folder"></td>
</tr>
<tr>
<td colspan="2"><img src="docs/images/engines-header-light.png" alt="A Codex session: the engine pill next to the model and the permission mode"></td>
</tr>
</table>

| Engine | How it runs | Status |
|---|---|---|
| Claude Code | `claude -p` stream-json; plugin, hooks, MCP server | built in; the default out of the box |
| Antigravity | `agy acp`; its own agents and skills (`~/.gemini/config/skills`) | built in |
| Codex | the ACP adapter [`codex-acp`](https://github.com/agentclientprotocol/codex-acp) (on the PATH, else `npx -y @agentclientprotocol/codex-acp`) | built in; tested with a scripted adapter, not yet with the real one |
| Gemini CLI | `gemini --acp` | built in; flag checked on gemini 0.58, no real session tested |
| OpenCode | `opencode acp` | built in; not tested against the real CLI |
| Kiro | `kiro-cli acp`, plus the Kiro tab (specs, steering, agents) | built in; needs verification ([#4](https://github.com/guilhermefmotta/custom-editor/issues/4)) |
| Any ACP agent | `[ai.engines.<id>]` with `command`, `args`, `env`, `model`, `client_fs` | generic |

```toml
[ai]
engine = "codex"            # new sessions start on Codex

[ai.engines.codex]
model = "…"                 # a model the adapter lists (else its default)
env = ["CODEX_API_KEY=…"]   # or log in once with `codex login`

[ai.engines.qwen]           # an agent of your own
name = "Qwen Code"
command = "qwen"
args = ["--acp"]
```

The chat, the plan, AI CHANGES (from the diffs the agent reports), permissions with approval
rules and the inbox, stall detection and notifications work the same on every engine. The
editor's MCP server is passed to every ACP session, and the editor's permission modes map onto
the agent's own (Codex: read-only / auto / full access; Gemini: default / auto_edit / yolo / plan).
A bot can have an engine of its own (`engine:` in its file, or the bot form). How
engines plug in, and how to add one: [docs/engines.md](docs/engines.md).

## Remote development

Work on files of another machine as if they were local: the editor stays here, a small server
(`odin-editor --remote-server`) runs next to the files. Targets: **SSH** hosts (your keys and
`~/.ssh/config`; no password is ever stored), **WSL** distributions on Windows, and **Dev
Containers** (`.devcontainer/devcontainer.json`: image, Dockerfile or Docker Compose) on this
computer's docker or an SSH host's. The explorer, editor, search, terminals, git, AI sessions,
language servers, Run targets, the debugger, Docker and port forwarding all work there.

- **Connect**: the target pill in the header (`Local ▾`), *Connect to Host…*, *Open Remote
  Folder…*, `odin-editor ssh://host/path`, *Dev Containers: Reopen in Container*.
- **One target per window**: *New Window* / *New Window with Target…*; *Open Recent…* lists the
  folders of every target with its badge (SSH / WSL / Container / Local).
- **Terminals survive a dropped connection** (30 min by default): the host keeps them, the editor
  attaches them again with what they printed meanwhile.
- **Routines on the host** (*Remote: Run Routines on This Host*): they go on with your computer
  off; their results come back to the inbox when you connect.
- The latency in the pill's tooltip, a reconnect banner, *Update Server* when the host's server is
  another build, *Settings › Remote*.

The server binaries for Linux hosts come from `scripts/package_remote_server.sh` (linux-x86_64 and
linux-arm64 with zig or docker buildx; `dist/remote/<os>-<arch>/odin-server`, found next to the
editor). Design, protocol and status: [docs/remote.md](docs/remote.md).

## Privacy and security

- **No telemetry.** The editor has no analytics and no network calls of its own, except a
  download you ask for (a pack from a URL in the hub), the pages you open in the embedded
  browser (its own profile, never your browser's) and crash reports you agree to send (below). It runs the CLIs you installed (`claude`,
  `kiro-cli`, `glab`, `gh`, `git`, `docker`) with your own logins; it stores no tokens.
- **Your engines' setup is yours.** The editor **never writes `~/.claude/settings.json`** nor
  another tool's config files. Odin's integration goes through each engine's own CLI: a regular
  plugin installed and removed with `claude plugin ...` for Claude Code, its MCP server added with
  `codex mcp add`, `agy mcp add`, `kiro-cli mcp add` for the others. Your agents'
  `.md` files are only written back after you confirm an edit in the Team window; plugin agents
  are read-only.
- **Permissions are never bypassed by the editor's automation.** Routines run with permission
  mode `default`, never `bypassPermissions`; a prompt is answered only by an approval rule you
  wrote, or waits in the inbox (an hour) for you. A routine draft never edits; dangerous commands
  are never allowed by a rule. A new session record never starts in bypass mode.
- **Read-only CI access for agents.** `pipeline_status`, `job_log`, `mr_list`, `mr_detail` and
  `mr_threads` only read. Running pipelines, replying or merging are actions you take in the UI.
- **ACP agents stay in their folder.** With `client_fs = true`, writes through the editor are
  refused outside the session's folder.
- **Local data only.** Sessions, bots, inbox, logs and the routines service's files live in
  the editor's config folder (see [Configuration](#configuration)).
- **The account is optional.** Odin works fully offline without signing in. Signing in
  (Settings › Account) is only for the company features (Team Workspace) and sends only your
  account (e-mail, the sign-in provider's id), your plan, a random install id and this computer
  (a one-way SHA-256 hash of the OS's machine id with an Odin salt — never the id itself — plus
  the name you give it, the OS, the CPU type and Odin's version) to Odin Cloud (Firebase) — never
  code, prompts, answers, file names or files. A paid plan works on up to 3 computers. Odin Cloud
  keeps a coarse country per device and the full IP address for 7 days at most, against abuse.
  The refresh token is kept in the
  OS secure store (Keychain, Credential Manager, Secret Service; else a 0600 file). The Team
  Workspace uploads only what a team admin chooses to publish. See [docs/cloud.md](docs/cloud.md).

### Crash reports and logs

- **Local, always on, nothing sent.** The editor, the remote server and the daemon write
  `<config>/logs/odin.log` (rotating, 2 MB × 3) and, when they crash, a text report in
  `<config>/logs/crashes/` (what happened, the stack, version / commit, OS, arch, GPU, the last
  commands and log lines; a minidump too on Windows). The next launch shows *Odin closed
  unexpectedly last time* with View / Copy / Open Folder / Send. **Help: Report a Problem…** zips
  the logs and the latest reports into Downloads for you to send by hand.
- **Scrubbed before it is written.** Home paths become `~`; e-mails and tokens (`glpat-`, `ghp_`,
  `sk-ant-`…) are removed. No prompt, no answer, no file content, no environment variable.
- **Sentry: on by default, opt-out.** Only a build given a DSN at configure time
  (`-DODIN_SENTRY_DSN=…`, the `ODIN_SENTRY_DSN` environment variable, or a gitignored
  `cmake/sentry.local.cmake`) contains the Sentry SDK; open-source builds have none and send
  nothing. In those builds crash reports are sent unless you turn off *Settings › Privacy › Send
  crash reports automatically* (on by default); events carry an anonymous random install id, never a name,
  e-mail, host name or IP. See [docs/crash-reporting.md](docs/crash-reporting.md), including how to
  upload debug symbols (`scripts/upload_symbols.sh`).

Found a security issue? Please open a private
[security advisory](https://github.com/guilhermefmotta/custom-editor/security/advisories/new)
instead of a public issue.

## Contributing

Contributions are welcome: issues labeled
[`good first issue`](https://github.com/guilhermefmotta/custom-editor/labels/good%20first%20issue)
are a good start, and the [roadmap](ROADMAP.md) lists what is planned.

- Build with tests: `cmake -S . -B build-tests -DEDITOR_BUILD_TESTS=ON && cmake --build build-tests`,
  then `ctest --test-dir build-tests -LE gpu` (the `gpu` label needs a Vulkan driver).
- The editor runs headless for UI tests and screenshots: `EDITOR_FRAMES`, `EDITOR_CAPTURE`,
  `EDITOR_RUN` ([docs/reference.md](docs/reference.md#tests)).
- Code layout and the module pattern: [docs/reference.md](docs/reference.md#architecture).
- Changes to Raven go in `patches/raven/` as numbered patches.
- Commits follow [Conventional Commits](https://www.conventionalcommits.org/)
  (`feat(ci): ...`, `fix(claude): ...`).
- Test fixtures use neutral names (`acme`, `jane.doe`, `ISSUE-123`), never real people,
  companies or paths.

## License

[MIT](LICENSE) © 2026 guilhermefmotta.

Third-party code and assets (Raven under Apache 2.0, libvterm, stb, Fira Code and Inter under the
SIL OFL 1.1, Twemoji under CC-BY 4.0...) keep their own licenses: see
[THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md).

Odin is an independent project, not affiliated with Anthropic, Amazon (Kiro), GitLab or
GitHub.
