# Crash reports and logs

Odin keeps its own diagnostics **on your computer**. Sending anything to the developers is
only possible in builds that were given a Sentry DSN; in those, crash reports are sent by default
(scrubbed, see below) and can be turned off in Settings › Privacy.

## On this computer (always on, no network)

| What | Where | Notes |
|---|---|---|
| App log | `<config>/logs/odin.log` (`odin.log.1` … `.3`) | Levels, timestamps, thread numbers. Rotates at 2 MB, keeps 3 old files. `ODIN_LOG_LEVEL=debug\|info\|warn\|error`. |
| Remote server log | `<config>/logs/odin-server.log` on the host | Written by `odin-editor --remote-server` / `odin-server`. |
| Daemon log | `<config>/logs/daemon.log` | Unchanged; its lines also feed the crash report's ring. |
| Crash reports | `<config>/logs/crashes/<UTC time>_<editor\|server\|daemon>_<pid>.txt` | One per crash. On Windows, a minidump `<same name>.dmp` next to it, which stays on the computer. |

`<config>` is `~/.config/odin` (`$XDG_CONFIG_HOME/odin`), or `%APPDATA%\odin` on Windows.

What a crash report holds:

- what happened: the signal (`SIGSEGV`, `SIGABRT`…), the Windows exception (`EXCEPTION_ACCESS_VIOLATION`…),
  `std::terminate` with the uncaught exception's type and `what()`, or a fatal Raven / Vulkan error;
- the stack: every frame as `module + offset` (for `atos` / `addr2line`), with the symbol name when
  the binary has one (C++ names are demangled when the report is shown);
- the version (`git describe` at configure time) and commit, the OS, the CPU architecture, the GPU
  (the Vulkan device's name and driver);
- the **breadcrumbs**: the last 100 commands run (their ids), panels opened (their titles) and Claude
  session events (ready, tool name, task started / ended, turn done, engine exited);
- the last 80 lines of the log.

It never holds a prompt, an answer, a file's content or a tool's input. Home folder paths are
written as `~`; e-mail addresses and tokens are removed (see [Scrubbing](#scrubbing)).

How it works (`src/core/crash.cpp`): the handler is installed first thing in `main()` of the
editor, `--remote-server`, `--daemon` and `odin-server`. On macOS / Linux it is a signal handler on
an alternate stack (`SIGSEGV`, `SIGBUS`, `SIGILL`, `SIGFPE`, `SIGABRT`, `SIGTRAP`, `SIGSYS`) that
writes with `write()` from buffers prepared at startup, resolves frames with `backtrace()` +
`dladdr()` and is guarded by `alarm(10)`; then the previous handler runs (the process ends as it
would have). On Windows, `SetUnhandledExceptionFilter` walks the stack with DbgHelp
(`StackWalk64`, `SymFromAddr`) and writes `MiniDumpWriteDump`; `abort()` and `std::terminate` are
caught too. An exception escaping a task of the editor's worker pool no longer ends the process: it
is logged (and sent as a non-fatal event when Sentry is on).

### After a crash

The next launch of the editor shows a sheet, once per report: **Odin closed unexpectedly last
time**, with *View Report* (a tab), *Copy*, *Open Folder* and *Send Report*. In a build without
Sentry, *Send Report* becomes *Save for Sending…*: the zip below.

**Help: Report a Problem…** (palette, or Settings › Privacy) writes
`~/Downloads/odin-problem-report-<time>.zip`: a README (version, OS, GPU, what is in the zip), the
logs (`odin.log`, `odin-server.log`, `daemon.log`, scrubbed again) and the 5 latest crash reports. It
leaves out `activity.log` (Claude's background-task events), minidumps and transcripts. Read it, then
send it by hand.

Other commands: *Help: Show the Last Crash Report*, *Help: Open the Crash Reports Folder*.

### Trying it

Always in an isolated home:

```sh
I="env -u ODIN_IPC -u ODIN_SESSION -u CUSTOM_EDITOR_IPC -u CUSTOM_EDITOR_SESSION HOME=/tmp/crx/home XDG_CONFIG_HOME=/tmp/crx/home/.config ODIN_NO_NOTIFY=1"
# only with ODIN_ALLOW_CRASH_TEST=1 (else the flag / commands do nothing);
# ODIN_CRASH_TEST_QUIET=1: _exit() after the report, no system "quit unexpectedly" dialog
$I ODIN_ALLOW_CRASH_TEST=1 ODIN_CRASH_TEST_QUIET=1 build/odin-editor --crash-test   # =abort | =terminate
$I ODIN_ALLOW_CRASH_TEST=1 ODIN_CRASH_TEST_QUIET=1 EDITOR_FRAMES=60 EDITOR_RUN=debug:crash build/odin-editor
$I build/odin-editor                          # the sheet
```

Hidden commands (no palette title; the crash ones exist only with `ODIN_ALLOW_CRASH_TEST=1`): `debug:crash`, `debug:crash-abort`, `debug:crash-terminate`,
`debug:worker-exception`. `odin-server --crash-test[=how]` does the same for the server; the test
`crash_end_to_end` (`tests/crash_end_to_end.cmake`) runs it for each kind.

## Sending to Sentry (on by default, opt-out)

Two conditions, both needed:

1. **The build has a DSN.** Without one (every open-source build) the Sentry SDK is not even
   downloaded and `src/core/crash_upload.cpp` compiles to stubs.
2. **The user did not turn it off**: Settings › Privacy › *Help improve Odin: send crash reports
   automatically* (on by default, so every crash can be analyzed and fixed). A build with a DSN says
   so once, at the first launch, with a toast pointing there. The choice is `<config>/privacy.json`
   (`send_crash_reports`, `chosen`, `install_id`); a file without `chosen: true` (written in the
   opt-in days, when `false` was only the default) counts as on. It is read by the editor, the daemon and the remote server alike:
   each only sends when it is `true` on its own machine. *Send Report* on the crash sheet sends that
   one report when the user clicks it, with or without the automatic consent.

### Setting it up

In [sentry.io](https://sentry.io): an organization, a project of platform **Native** (e.g. `odin`),
and its DSN (Project Settings › Client Keys). In the project's settings turn on *Data Scrubber* and
*Prevent Storing of IP Addresses*.

Build with the DSN, first one found wins:

```sh
cmake -S . -B build -DODIN_SENTRY_DSN=https://<key>@o<org-id>.ingest.sentry.io/<project-id>
ODIN_SENTRY_DSN=https://... cmake -S . -B build        # the environment variable at configure time
echo 'set(ODIN_SENTRY_DSN "https://...")' > cmake/sentry.local.cmake   # gitignored
```

The DSN is never printed by the configure step; never commit it (`cmake/sentry.local.cmake` and
`.sentry.local` are in `.gitignore`).

The SDK is [sentry-native](https://github.com/getsentry/sentry-native) 0.17.7 (MIT), its release
archive pinned by SHA-256 in `cmake/sentry.cmake`, linked statically.

**Backend:** `inproc` by default on every platform (`-DODIN_SENTRY_BACKEND=` to change):

| Backend | Platforms | What is sent | Why (not) the default |
|---|---|---|---|
| `inproc` | all, MinGW included (links `synchronization`) | a JSON event: stack, modules, tags, breadcrumbs, the log attachment | Every part goes through `before_send`, which scrubs it. No memory. One file to ship. |
| `crashpad` | macOS, Windows (MSVC) | a **minidump** + the event | The minidump holds thread stacks (which may contain fragments of prompts or files) and, on macOS, the **process environment** (seen in testing: `HOME`, `PATH`, every variable). `before_send` does not run on it. Needs `crashpad_handler` beside the program (the build copies it; `scripts/package_macos.sh` bundles it). Not available with MinGW. |
| `breakpad` | Linux | a minidump | Same concern (Linux minidumps include `/proc/self/environ`). |

Choose `crashpad` / `breakpad` only knowingly, and say so in your privacy notice.

What an event carries: `release` = `odin-editor@<version>`, `environment` = `production`
(`development` for a `dev` / `-dirty` version; `ODIN_SENTRY_ENVIRONMENT` overrides), `user.id` = the
anonymous install id (a random UUID, no e-mail, no host name), tags `process`, `arch`, `commit`, the
breadcrumbs (the same ring as the local report), and `odin.log` as an attachment (already scrubbed
when written). Release health (sessions) is off. `ODIN_SENTRY_DEBUG=1` prints the SDK's own log.

Non-fatal events: an exception caught on a worker thread is sent as an `error` event (10 per
process at most), when the consent is on.

### Scrubbing

`src/core/scrub.cpp`, applied to every log line when written, to the breadcrumbs, to the problem
zip, and in `before_send` to every string of a Sentry event (the event is turned into JSON, each
string scrubbed, the keys `server_name`, `ip_address`, `email`, `username`, `env` / `environ`
dropped):

- the home folder (and its real path behind a symlink) and any `/Users/<name>`, `/home/<name>`,
  `C:\Users\<name>` → `~`;
- e-mail addresses → `<email>`;
- tokens → their prefix + `[redacted]`: GitLab `glpat-` `gldt-` `glptt-` `glrt-` `glsoat-`, GitHub
  `ghp_` `gho_` `ghu_` `ghs_` `ghr_` `github_pat_`, Anthropic `sk-ant-`, OpenAI `sk-`, Slack
  `xox?-`, AWS `AKIA`, Google `AIza`, JWTs `eyJ…`;
- `Bearer x` / `Basic x`, and the value of a key ending in `token`, `secret`, `password`, `passwd`,
  `pwd`, `apikey`, `api_key`, `access_key`, `private_key`, `authorization`, `auth`, `credentials`,
  `cookie` (`key=value`, `key: value`, `"key": "value"`).

### Testing without a real Sentry

Use a local endpoint, never a real project:

```sh
cmake -S . -B /tmp/odin-sentry -DEDITOR_SERVER_ONLY=ON -DODIN_SENTRY_DSN=http://0123456789abcdef0123456789abcdef@127.0.0.1:8977/1
cmake --build /tmp/odin-sentry -j4 --target odin-server
# a tiny HTTP server on 127.0.0.1:8977 that saves each POST body, then in an isolated home:
#   privacy.json {"send_crash_reports": true}, odin-server --crash-test, then any start
#   (odin-server --remote-server </dev/null) sends the crash event stored by the previous run
```

## Debug symbols

Release builds carry no debug information (MinGW's are stripped with `-s`), so frames show
`module + offset` and, on macOS / Linux, exported names. For full names and lines in Sentry, build
with `-DODIN_SEPARATE_DEBUG_INFO=ON` (adds `-g`, keeps MinGW from stripping), split the debug
information off, and upload it with the release:

- **macOS**: `dsymutil build/odin-editor -o build/odin-editor.dSYM` (the script does it).
- **Linux**: `objcopy --only-keep-debug odin-editor odin-editor.debug && strip --strip-debug odin-editor && objcopy --add-gnu-debuglink=odin-editor.debug odin-editor`.
- **Windows (MinGW)**: MinGW produces DWARF, not PDB. `JOBS=4 ODIN_SYMBOLS=1 scripts/build_windows_mingw.sh`
  writes `dist/windows/odin-editor.exe.debug` (`objcopy --only-keep-debug`) and strips the `.exe`
  with a debuglink to it. Sentry reads PE + DWARF debug files, but symbolication of MinGW
  binaries is less complete than with PDBs (inlined frames, some line info); offline,
  `x86_64-w64-mingw32-addr2line -f -C -e odin-editor.exe.debug 0x140000000+<offset>` works with the
  `module + offset` of the local report. DbgHelp in the local report cannot read DWARF: Windows
  reports show offsets only.

Then:

```sh
scripts/upload_symbols.sh --org <org> --project <project> [--version <v>] [--dry-run] [files...]
# a Windows build (the .exe cannot run here: give the version its configure step printed)
scripts/upload_symbols.sh --version <v> dist/windows/odin-editor.exe dist/windows/odin-editor.exe.debug
```

It uses **sentry-cli's own login** (`~/.sentryclirc` or `SENTRY_AUTH_TOKEN`, an org token with
`project:releases` / `org:ci` is enough) and handles no token itself. The organization and project
come from the flags, `SENTRY_ORG` / `SENTRY_PROJECT`, or a gitignored `.sentry.local` at the root
(`SENTRY_ORG=...` / `SENTRY_PROJECT=...` lines, read as data). It creates the release
`odin-editor@<version>` (the version the binary reports), runs
`sentry-cli debug-files upload --include-sources` on the binaries / dSYM / `.debug` files, and
finalizes the release. Without sentry-cli, an organization or a project it does nothing.

The version must match: upload the symbols of the exact binary you ship (same configure, same
`git describe`).

## Limits

- A stack overflow on a thread other than the main one has no alternate stack: the process ends
  without a report on macOS / Linux.
- Symbol lookup in the POSIX handler (`dladdr`) is not async-signal-safe in theory; the report's
  header is written first and `alarm(10)` ends a stuck handler.
- The Windows handler, the minidump and Sentry with MinGW (`inproc`, WinHTTP) are verified to build
  (`scripts/build_windows_mingw.sh`) but have not been run on Windows yet.
- The `--mcp` process (started by Claude Code) installs no handler: its stdout is the protocol.
