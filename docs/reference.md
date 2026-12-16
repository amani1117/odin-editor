# Reference

Running, keys, configuration, external panels, architecture and tests. `Mod` is **Cmd** on macOS and **Ctrl** on Windows and Linux.

## Run

```
odin-editor [folder] [files...]
```

Without arguments the editor starts on its session picker: start a new AI session (pick a
folder), resume one, or open a folder without an AI session. A folder argument opens it as the
workspace; files open as tabs. Folders and files can also be dropped on the window.

### Remote folders

`odin-editor ssh://host/abs/path` (or the header's target selector, *Connect to Host…*, *Open
Remote Folder…*) opens a folder of another machine over SSH (or WSL on Windows): a small server is
installed there on first use and the explorer, editor, search and terminal work on it. See
[remote development](remote.md).

## Keys

The command palette (`Mod+Shift+P`) lists every command with its keys.

| Keys | Command |
|---|---|
| `Mod+P`, `Mod+K` | Find file, quick switcher (`:` line, `@` symbol, `>` command) |
| `Mod+Shift+P` | Command palette |
| `Mod+Shift+R` | Switch to an AI session (any project) |
| `Mod+Shift+T` | Team |
| `Mod+Shift+C`, `Mod+Alt+J` | AI sessions, show the agent tab |
| `Mod+Shift+B` | Builds |
| `Mod+Alt+R`, `Mod+F5` | Run…, run the last target |
| `Mod+Alt+D` | Containers… (Docker) |
| `Mod+Alt+I` | Pipelines & MRs… (GitLab / GitHub) |
| `Mod+Shift+G`, `Mod+Enter`, `Mod+Alt+L` | Git Studio, commit, blame |
| `Mod+Shift+A` | Open tabs |
| `Mod+,` | Settings |
| `Mod+N`, `Mod+S`, `Mod+Shift+S`, `Mod+Alt+S` | New, save, save as, save all |
| `Mod+Alt+P`, `Mod+Shift+K` | Open file, open a folder without an AI session |
| `Mod+W`, `Mod+Q` | Close the sheet / drawer in front (else the tab), quit |
| `Mod+Alt+E` | Switch the default engine (also a click on the engine in the status bar) |
| `Mod+F`, `Mod+H`, `F3`, `Shift+F3` | Find, replace, next, previous |
| `Mod+Shift+F` | Search in files |
| `Mod+G` | Go to line |
| `F12`, `Shift+F12`, `Mod+[`, `Mod+]` | Definition, references, back, forward |
| `Mod+Shift+O`, `Mod+T` | Symbols in file, workspace symbols |
| `F2`, `Mod+.`, `Mod+Shift+I` | Rename, code actions, format |
| `Mod+Shift+M` | Problems |
| `Mod+D`, `Shift+Alt+Up` / `Down` | Delete line, move lines |
| `Ctrl+Space` | Completion |
| `Mod+\`, `Mod+Shift+W`, `Mod+O` | Split, close split, next pane |
| `Mod+PgUp` / `PgDn`, `Ctrl+Tab` | Previous / next tab, recent tab |
| `Mod+B`, `Mod+;`, `Mod+Alt+O`, `Mod+J` | Toggle sidebar, explorer, outline, bottom panel |
| `` Ctrl+` ``, `` Ctrl+Shift+` `` | Toggle terminal, new terminal |
| `F5`, `F9`, `F10`, `F11`, `Shift+F5` | Debug: start / continue, breakpoint, step over, step in, stop |
| `Mod+=`, `Mod+-`, `Mod+0` | Zoom |
| `Alt+Z`, `Mod+Shift+L`, `Mod+Shift+V` | Word wrap, line numbers, Markdown preview |

Vim and Emacs keymaps are chosen in Settings or with `keymap_mode` in `editor.toml`.

### Customizing shortcuts

Every shortcut above can be changed in **Settings → Keyboard Shortcuts** (or the palette's
*Keyboard Shortcuts...*). The list groups every command, shows its keys as key caps and marks
the ones you changed; search by name, id or keys, or press **Record Keys** and type the
combination to find what runs it. Click a row (or one of its key caps) and press the new keys:
Esc cancels, Backspace / Delete removes that shortcut, `+` adds another one. When another
command already uses the keys you choose Replace (it loses them), Keep Both (yours wins) or
Cancel; keys the system keeps for itself (⌘Q, ⌘Tab, Alt+F4, Ctrl+Alt+Del...) are flagged.
Each row can be reset, or all of them with *Reset All*.

Only what differs from the defaults is saved, in `<config>/keybindings.json`: command id → list
of keys, `[]` unbinds the command.

```json
{
  "view.zen": ["Mod+Alt+Shift+Z", "F11"],
  "view.bottom": []
}
```

`Mod` is Cmd on macOS and Ctrl elsewhere (keys are shown as ⌘⇧⌥⌃ on macOS). Changes apply at once
(palette, menus, tooltips, hints), with no restart, and so does the file edited by hand: *Open
keybindings.json* opens it in a tab and saving it reloads the shortcuts. Import / Export copy it
to or from another machine. One key combination per shortcut (no chords). Overrides apply to the
editor's commands; the Vim and Emacs keymaps keep their own keys inside the text.

## Configuration

Everything is editable in the Settings window (`Mod+,`), which writes `editor.toml` keeping its
comments and order. Layers: built-in defaults, then the user's file, then
`<workspace>/editor.toml`.

| Platform | User file |
|---|---|
| macOS, Linux | `~/.config/odin/editor.toml` (`$XDG_CONFIG_HOME` when set) |
| Windows | `editor.toml` beside `odin-editor.exe` when it can be written there, else `%APPDATA%\odin\editor.toml` |

```toml
theme = "System"          # follow the system appearance, or one theme (picked in Settings)
theme_light = "CupertinoLight"
theme_dark = "MidnightCupertino"

[editor]
tab_size = 4
use_spaces = false
format_on_save = false
keymap_mode = "default"   # default, vim, emacs

[font]
size = 14
ligatures = true          # -> != === drawn as one sign (Fira Code)
# path = "/path/to/font.ttf"

[review]
base_branches = ["origin/develop", "origin/main", "origin/release/*"]   # what a branch is compared with

[team]
orchestrator = "auto"     # auto, claude-md (follow your own workflow: CLAUDE.md, Kiro steering), maestro
review_model = "haiku"    # the model that reviews your setup once, on Claude Code only; other engines use their cheapest

[ai]
engine = "claude"         # or "kiro", or an [ai.engines.<id>] agent: what new sessions run on
bypass_permissions = false # Settings › AI "Bypass permissions": every engine's sessions start in
                          # bypass and Odin allows their tool prompts itself (questions, plan mode
                          # and destructive commands such as git reset --hard / push --force still ask)
keep_awake = true
stall_minutes = 10
auto_resume = true        # a session stopped by a usage limit goes on by itself once it resets
resume_message = ""       # what it is told then ("" the default message)

[ai.engines.codex]        # one engine's changes (Settings › AI, the Engines window)
permission_mode = "plan"  # the mode its new sessions start in ("" the engine's default; never bypass)

[routines]
background = true         # routines keep running after the editor closes (a background service)

[builds]
# patterns = ["go build|test|vet", "mvn", "gradle", "make"]   # commands Builds tracks

[[run]]                   # a target of your own in Run…
name = "api (dev)"
command = ["make", "run"]
cwd = "backend"

[[lsp.servers]]
id = "clangd"
command = "clangd"
args = ["--background-index"]
languages = ["c", "cpp"]
```

The editor's own data (sessions, bots, workspace state, logs) lives in the same folder.

## Renamed from Custom Editor

The editor was called Custom Editor (program `custom_editor`). What changed, and what still works:

| | Now | Before (still honoured) |
|---|---|---|
| Program | `odin-editor` (`odin-editor.exe`); remote server `odin-server` | `custom_editor`, `custom_editor_server` |
| Settings folder | `<config>/odin` | `<config>/custom_editor`: copied once (below) |
| Environment | `ODIN_IPC`, `ODIN_SESSION`, `ODIN_EVENTS`, `ODIN_NO_NOTIFY`, `ODIN_CLAUDE_CMD`, `ODIN_REMOTE_TRANSPORT`, ... | `CUSTOM_EDITOR_*`: read when the `ODIN_*` one is not set; the editor sets both for what it starts |
| Claude Code plugin | `odin@odin` (MCP server `odin`, agents `odin:<id>`) | `custom-editor-events@custom-editor`: uninstalled by the next install / quiet update |
| Kiro agents | `~/.kiro/agents/odin-<id>.json` | `custom-editor-<id>.json`: still used until the team is published again, which removes them |
| Background service | LaunchAgent `com.odin-editor.daemon`, task "Odin routines", unit `odin-routines.service` | the old one is replaced at the next start |
| Notification links | `odin://inbox/<id>` | `customeditor://inbox/<id>` |
| Remote server folder | `~/.odin-server/<version>/` | `~/.custom-editor-server` is left alone (delete it when no older editor connects) |
| Launch configurations | `<workspace>/.odin/launch.toml` | `<workspace>/.custom_editor/launch.toml` |

**The settings folder.** The first time Odin starts and `<config>/odin` does not exist while
`<config>/custom_editor` does, everything in it is copied (sessions, routines, keybindings, approval
rules, inbox, bots and their notes, the board's index, remote hosts, browser profile...),
except what belongs to a running editor or is made again: `logs/`, `lsp-logs/`, `ipc/`, `cache/`,
`backup-*`, the generated `claude-plugin/` and the daemon's logs. Paths into the old folder inside
the copied `.json` / `.toml` / `.txt` / `.md` files are rewritten. The copy goes to a temporary
folder first and is renamed at the end, so an interrupted copy starts over next time. The old
folder is never changed or deleted: it gets a `README-MOVED-TO-ODIN.txt` note and stays as a
backup. Once `<config>/odin` exists nothing is copied again.

## External panels

A program writes a JSON file; the editor shows it as a section of the sidebar and runs a
command when you click one of its actions. The editor never interprets ids or labels.

```toml
[[panels]]
id = "tickets"
title = "Tickets"
source = "/path/to/tickets-state.json"
action = ["node", "/path/to/tickets-action.js"]   # + <action.id> <item.id>
shortcut = "Mod+Shift+E"   # optional: toggles the section
```

The file (format version 1; only `version`, `items[].id`, `items[].label` and `items[].state`
are required, unknown fields are ignored):

```json
{ "version": 1, "title": "Tickets", "generated_at": "2026-11-23T14:02:11Z",
  "items": [ { "id": "opaque", "label": "main text", "subtitle": "second line", "detail": "status",
               "state": "attention", "message": "what is expected of you",
               "actions": [ { "id": "decide", "label": "Decide" } ],
               "files": [ { "label": "X.java", "path": "C:/abs/X.java", "line": 212, "line_end": 230 } ],
               "scope_paths": [ "C:/abs/work-folder" ],
               "link": { "label": "MR 412", "url": "https://..." }, "updated_at": "..." } ],
  "footer": { "label": "done today: 2", "entries": [ { "label": "13:40 ...", "path": "C:/abs/e.md" } ] } }
```

- `state`: attention, error, running, idle, done (shown in that order). The header counts
  `attention`; the status bar sums them across panels.
- The file is watched and read on a worker 200 ms after its last change; a missing file shows
  "No state".
- An action runs `action` + `<action.id> <item.id>` (no shell) in `scope_paths[0]`:
  exit 0 shows a toast with the last line of stdout; exit 3 puts stdout in the prompt of the
  Claude session working in `scope_paths[0]` (not sent); any other exit shows an error with
  "View output".
- Commands: `panels.toggle.<id>`, `panels.refresh`, `panels.next_attention`.

## Architecture

```
src/
  main.cpp       EditorApp().run(), or `--mcp`: the MCP server
  app/           EditorApp (Raven, the window, the modules), Layout, Settings, StatusBar,
                 Session, EditorBridge (the IPC server the MCP server talks to)
  core/          Raven helpers (post_ui, run_async, Timer), CommandRegistry, Config, Process,
                 files, IPC (Unix socket / named pipe), file watcher
  editor/        Document (a Raven TextEditor), DocumentManager (tabs, panes), keymaps, languages
  workspace/     Workspace (places, async index), Explorer, file looks
  session/       sessions of every engine, stream-json protocol, chat view, activity, AI CHANGES, Builds,
                 attachments, image previews, question dialog
  team/          bots, Claude Code config discovery, Maestro's prompt, mascots, presence
  run/           Run targets (Compose, Go, Spring Boot, [[run]]) and their logs
  mcp/           the MCP server (JSON-RPC over stdio)
  git/ lsp/ debug/ terminal/ panels/ features/
ui/              workspace.xml, panels/*.xml, themes, icons (and mascots), fonts — compiled in
patches/raven/   the editor's patches to Raven, applied at configure time
```

- **Modules.** Every feature is a `Module` owned by `EditorApp`; modules reach each other
  through it. `init()` registers commands; `shutdown()` stops threads and child processes.
- **One command path.** Every operation is a command: an id (also a Raven action, so XML
  buttons fire it), a title for the palette and default keys.
- **Event-driven loop.** `Rwait_frame(-1)` sleeps until input, a timer or a posted task;
  animations run on one timer and only while something is active.
- **Worker threads.** Index, search, git, language servers, Claude's streams and the terminal
  run off the UI thread and post results back with `post_ui`.

## Tests

```sh
cmake -S . -B build -DEDITOR_BUILD_TESTS=ON && cmake --build build
ctest --test-dir build -LE gpu     # unit tests and the MCP tests (no window)
ctest --test-dir build -L gpu      # paste stress test (needs a Vulkan driver)
```

The editor also runs headless for screenshots and UI tests: `EDITOR_FRAMES=N` renders N frames
and exits, `EDITOR_CAPTURE=shot.ppm` saves the last one, and `EDITOR_RUN="cmd.id,wait,type:x,key:Enter"`
drives it with commands, typing and keys. `EDITOR_PROFILE=1` prints timings.

## CI

`.github/workflows/build.yml` builds Windows (MSVC x64), macOS (arm64 `.app` with MoltenVK)
and Linux (GCC 13) and runs the tests; `.github/workflows/windows.yml` builds the single
`odin-editor.exe`. A `v*` tag publishes the packages as a release. The workflows do not run at the moment (an account billing limit, see [#28](https://github.com/guilhermefmotta/custom-editor/issues/28)).

