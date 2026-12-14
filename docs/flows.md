# Multi-engine orchestration: delegation, flows, fan-out

Odin runs bots on **different engines and models** and connects their work: Maestro (on your
default engine) hands a review to a bot on Codex with the model `astra`, a flow file chains plan →
implement → review with a loop, two engines plan the same task side by side and you pick one (or a
judge merges them). Everything shows as a graph in the Bots Board.

Bots also message each other and have a queue each: §5 (`src/agentmsg/`).

Code: `src/flow/` — `flow_yaml` (the YAML reader), `flow_model` (specs, validation, graph, layout,
STATUS, handoff package, done signals, models), `orchestrator` (delegations, flow runs, fan-outs,
budgets; no UI, no processes), `worktrees` (git), `flow_center` (the editor's host and UI),
`flow_view` (the graph). Tests: `tests/unit_flows.cpp` with `tests/fakes/fake_flow_agent.py`.

![The Flow tab](images/flow-graph-dark.png)

Each card's title is what the node does (a subagent's task, a step's title, the session's name);
the small line under it says who: `general-purpose · background bot`, `Revi · Antigravity ·
gemini-low`, the session's `Claude · opus`. On top, the **team strip** has every bot of the team
(Maestro first): dimmed when it has no node in the graph, lit when it has one, ringed with a dot
while one of its nodes works. Click a bot to find its nodes (again: the next one), double-click to
open its form; `▾ TEAM` folds the strip to one line (remembered). Screenshots:
`EDITOR_RUN=flow:demo-subagents` / `flow:demo-bots`, `flow:strip:<bot>|fold|unfold|dump`.

## 1. Delegation across engines (`delegate`)

The editor's MCP server (the `odin` plugin for Claude Code; the same server goes to every ACP
engine in `session/new`) has:

| Tool | Arguments | What it does |
|---|---|---|
| `delegate` | `teammate`, `task`, `context?`, `files?`, `wait?` (true), `timeout_s?` (3600), `engine?`, `model?`, `worktree?`, `report?` (`auto` / `full` / `light`) | starts the bot as a headless session on **its** engine / model, in the caller's folder (or the worktree given), with a compact handoff prompt; returns its report |
| `delegation_status` | `id` | running / done, its current step, elapsed |
| `delegation_result` | `id`, `wait?` (true), `timeout_s?` | the report (waits by default) |
| `delegation_cancel` | `id` | stops it |
| `run_flow` | `flow?`, `input?`, `wait?` (false) | runs a flow (below); without a name, lists them |

**Which engine and model.** The `engine:` / `model:` given in the call, else the bot's own
(its frontmatter, or the bot form), else the caller session's engine. A model is matched
against the engine's own list (read from its sessions, cached in `<config>/models.json`): any case,
by value, label or a word of it (`astra` → the adapter's `astra`; `fable` → `claude-fable-5-2`). A
model the engine does not offer (with your account) fails with the list it has. An engine id
nobody configured fails with how to add it (see docs/engines.md, "Adding a custom ACP engine").

**What the user sees.** The delegated session is a background session of the editor (its tab opens
from AI SESSIONS, the Background panel lists it with its `Codex · astra` badge), so its permission
requests go through the approval cards, the approval rules and the inbox, a usage limit pauses it
and it resumes by itself, a stall is reported. In the caller's chat the bot appears as its own
bubble — mascot, color, "via Maestro · on Codex · astra · <task>", its STATUS word — and its live
step on the agent card. The graph records it.

The report contract adapts: a question with no files and no worktree (`report: auto`) gets the
light one (a natural answer, the sections only when they apply, then the `STATUS:` line); code work
gets the full one (Summary / Files changed / Risks / Open questions + `STATUS:`). The caller always
receives the whole report; the user's bubble, the Background card and the Flow node show it
friendly (`flow_model`'s `friendly_report` / `report_view`): the answer, then "▸ details" with chips
("2 files · 1 risk · 1 question"); the chevron (a click, Enter / Space on the bubble, the menu's
*Show Details*) opens in place the files changed with their diff links, the risks, the questions and
the raw report, and "▾" folds them again (kept per bubble / per node while the editor runs). Sections
that say "none" are left out; the STATUS is the header's badge. *Copy Raw Report* is in the menu.

![A delegated bot's bubble](images/delegated-bubble-dark.png)

**Waiting.** With `wait` (default) the MCP server asks the editor in 25-second slices and sends
`notifications/progress` (with the bot's current step) between them when the client gave a
`progressToken`, so the client's timeout does not run out; after `timeout_s` it returns "still
running, ask delegation_result later" (the bot goes on). `wait=false` returns the id at once.

**Limits.** `[flows] max_parallel` (default 3) bots run at once, the others are queued (shown
on their node). Delegations nest (a delegated bot may delegate) up to 3 levels. Stop: the
node's Stop in the Flow tab, the session's Stop, or `delegation_cancel`.

**Maestro** gets a "Delegating across engines" section in its prompt (team/claude_config's
`delegation_section`), with every bot's `[engine: …, model: …]` in its roster: same engine →
the native Agent tool; another engine or model → `delegate`; several engines on one task →
`delegate` with `wait=false` to each, or `run_flow`. With the user's own CLAUDE.md orchestration
(adaptive Maestro) the tools are listed and their workflow decides.

## 2. The execution graph (Bots Board › Flow)

Every delegation, flow step, fan-out branch, judge, subagent (the Agent tool) and background agent
of a session is a **node** {id, parent, kind, bot, engine, model, task, start, end, state,
STATUS word, files, tokens, cost, rounds, session, report, context sent}; **edges** are
`spawned-by`, `handoff-after` and `review-of` (a loop going back, with its count). A delegated
session's own subagents and delegations land in the caller's graph, under its node. The graph is
kept per session in `<config>/flows/<session>.json` and updated live.

The **Flow** tab of the Bots Board (Mod+Alt+B, then Flow; or the **⇶ flow** button a session's
header shows once it delegated or ran a flow; or "Flows: Show the Flow Graph") draws it left to
right in layers: cards with the mascot, the engine / model badge, a state stripe and color (blue
running, amber waiting / stalled, green done, red failed, gray queued / skipped), elapsed and cost,
the STATUS chip, a round counter (×2) on a loop's step; edges as curves with labels, loops as an arc
under the cards ("↻ review ×2"). Drag pans, ⌘ / Ctrl + wheel zooms, Fit (or 0) fits; a click shows
the node on the right (task, report, files, the note, **Context sent**: the handoff package), a
double click opens its session. It paints only on a change; the elapsed times tick once a second
only while a node runs and the tab is open.

## 3. Declarative flows (`.odin/flows/*.yml`)

Flows live in the project (`.odin/flows/*.yml`), in `<config>/flows/*.yml` (yours, every project),
and four templates come built in (a file of the same name replaces one). **Run**: "Flows: Run…"
(the palette: pick, then type the task), `/flow <name> <task>` in a session's composer, or Maestro's
`run_flow`. "Flows: New Flow from a Template…" writes one into `.odin/flows/` to edit.

```yaml
name: feature
description: Plan, implement, review until approved
inputs:
  input: { description: What to build, required: true }
budget: { max_cost_usd: 10, max_tokens: 3000000, max_steps: 30 }
steps:
  - id: plan
    teammate: maestro
    prompt: "Plan this change (no code yet): {{input}}"
    approve: true                 # an approval card in the inbox before the steps after it
  - id: implement
    teammate: fixo
    engine: claude
    after: [plan]
    prompt: |
      Implement this plan:
      {{steps.plan.report}}
      {{feedback}}
  - id: review
    teammate: revi
    engine: codex                 # any configured engine id
    model: astra                  # any model that engine lists
    after: [implement]
    prompt: "Review {{steps.implement.files}}; end with STATUS: APPROVED or CHANGES_REQUESTED"
    loop_until: APPROVED          # any other STATUS goes back (on:, else the step it comes after)
    max_rounds: 3
    on: { CHANGES_REQUESTED: implement, BLOCKED: stop }
```

| Key | Meaning |
|---|---|
| `name`, `description`, `inputs` | `inputs` as a mapping (or a list); the first one is what follows `/flow <name>`; `required`, `default` |
| `budget` | `max_cost_usd`, `max_tokens`, `max_steps` (default 50; a loop's rounds count): the run stops when one is passed |
| `steps[].id`, `title` | letters, digits, `-`, `_` |
| `teammate`, `engine`, `model` | who runs it; engine / model override the bot's |
| `prompt` (or `task`) | `{{input}}`, `{{input.<name>}}`, `{{steps.<id>.report|files|status}}`, `{{previous.report}}` / `{{feedback}}` (the report that sent the flow back here) |
| `after` | the steps it waits for (they must be done, and approved when `approve:`) |
| `loop_until` | the STATUS that lets the flow go on; any other goes back to `on[STATUS]`, else to its first `after` step; the target and every step after it run again |
| `max_rounds` | how many times the step may run (default 3 with a loop); then the run fails with the last STATUS |
| `on` | `STATUS: <step>` / `stop` / `continue`; an error STATUS (ERROR…) with no rule stops the run |
| `approve` | `true`: an approval card ("Continue" / Decline) in the inbox after the step |
| `parallel` | a fan-out: a list of branches `{ label, teammate, engine, model }` running the same prompt at once |
| `merge` | `user` (side by side, you pick, or ask the judge), `judge` (the `judge:` bot decides), `all` (the reports together; the STATUS every branch agrees on, else the worst one) |
| `judge` | a bot (`judge: revi` or `{ teammate, engine, model }`) |
| `worktrees` | `true`: each branch in its own git worktree (code changes compared as diffs) |
| `cwd`, `timeout_s` | a folder relative to the flow's; a step's time limit |

**Validation** happens when flows are listed (palette, `run_flow`) and before a run, with the file
and line: an unknown key ("did you mean `prompt`?"), an `after:` / `on:` naming no step ("did you
mean `plan`?"), a cycle in `after:`, a loop with nothing to go back to, `merge: judge` without a
judge, an unknown bot, an engine nobody configured (with the setup it needs), `max_rounds`
out of 1–20. An invalid flow is listed with ⚠ and opens in the editor.

**Templates**: `feature` (plan → implement → review loop), `compare-plans` (two plans, Codex and
Claude, side by side, then implement the chosen one), `dual-review` (implement, then Claude/Fable
and Codex/Astra review in parallel; it goes on only when both approve, else back to the
implementation with both reviews), `bugfix` (triage → fix → verify; a blocked fix goes back).

A typical setup: Maestro on Claude Code; a code-review bot (`revi`) with `engine: codex` and
`model: astra` (the bot form: Engine first, then Models ▾ lists that engine's models; ↻ asks
the engine again). Then `delegate` or the `dual-review` flow.

## 4. Fan-out and merge

A step with `parallel:` runs the same prompt on every branch at once (through the concurrency
cap). With `worktrees: true` each branch gets a **git worktree** in `<config>/worktrees/` made from
your **current state** — `git stash create` captures your uncommitted tracked changes as a commit
without touching your tree, index or stash list — so branches never step on each other or on your
checkout. When they end, each branch's diff against that base (`git add -A` in the worktree,
`git diff --cached --binary`) is its result.

Then the merge: **user** opens "Compare results" — the branches side by side (report as markdown,
the diff, files; engine / model and STATUS on top) with *Use this*, *Ask the judge*, *Stop the flow*
— and puts the same choice in the inbox (the first answer wins). **judge** gives every report and
diff to the judge bot (read-only mode): for code it must end with `CHOICE: <letter>`; for plans
its synthesis is the result. The chosen branch's patch is applied to the flow's folder with
`git apply` (checked first: all or nothing; it refuses rather than overwrite your edits), its
report goes on as `{{steps.<id>.report}}`, and the worktrees are removed. When a patch does not
apply, nothing is changed, the run fails with the reason and **the worktrees are kept** (their paths
on the flow's node). Only folders under `<config>/worktrees/` are ever removed.

## 5. Bot messages & queues

Bots also talk to each other directly and each one has a **queue** of work. Code:
`src/agentmsg/` — `agent_queue` (the per-teammate FIFO and its files), `messages` (the router: routing,
replies, the inbox, loop protection; no UI, no processes), `agentmsg_tools.hpp` (the MCP tools'
definitions), `agentmsg_center` (the editor's host and UI). Tests: `tests/unit_agentmsg.cpp`.

![A thread between bots in the chat](images/agentmsg-thread-dark.png)

| Tool | Arguments | What it does |
|---|---|---|
| `message_agent` | `to`, `text`, `files?`, `expect_reply?` (false) | a message to a bot (by id, agent type or name) |
| `reply` | `message_id`, `text` | the answer to a message you got (only its addressee answers) |
| `inbox_agent` | — | your messages: the ones waiting for your reply first, then the newest others, with ids |
| `queue_task` | `to`, `task`, `priority?` (`low` / `normal` / `high` / `urgent`), `after?` (a task id) | a task in the bot's queue; its id (`q4`) |
| `queue_status` | `teammate?` | what runs and waits in the queues (ids, priority, who queued it, the owner, results) |

**Routing.** A message goes to the target bot's **running session** when it has one: as a turn
of that session, headed `✉ Message m3 from Revi (revi) — thread m1` (with the files and how to
answer). A session in the middle of a turn (or waiting for a permission, paused by a usage limit,
or still being judged as a delegation) gets it when that turn ends ("held"). With no running
session, the message waits in the bot's **queue** as a task; when the bot is free the
queue starts a session for it through the delegation path (§1): **its** engine and model (Claude,
Codex, Gemini…), a background session with the approval cards, the approval rules and the inbox,
its bubble in the sender's chat and a node in the flow graph. An answer (`reply`) goes back to the
sender's session the same way (or to its queue, first in line, when that session ended). A message
sent with `expect_reply` whose queued task ends without a `reply` gets the task's report as its
answer, so an engine that never calls the tool still answers.

**In the chat**, a conversation between bots is one compact card in every session it touches
— the sender's mascot, "✉ Revi → Backend: …", each message with its time, whether it was delivered,
waits, is queued, answered or refused — updated in place; the message itself is the receiving
session's turn.

**Queues.** One FIFO per bot, persisted in `<config>/queues/<teammate>.json` (`<config>` is
`~/.config/odin`, `%APPDATA%\odin`), the messages in `<config>/queues/messages.json`. Each task has
`id`, `from` (a bot, or `user`), `task`, `priority`, `created`, `state` (`queued` / `running` /
`paused` / `done` / `failed` / `cancelled`), `owner` (the bot whose queue it is in), `after`,
the thread and depth, the session that ran it and its result. Order: a new task goes after the last
unfinished one of the same or a higher priority (FIFO among equals; never ahead of one that runs);
a drag overrides it. One task runs per bot at a time (`[agents] queue_concurrency`, or a
queue's own `concurrency` in its file); a paused task or a paused queue is skipped; `after` holds a
task until the one it names is done (it fails when that one failed or was cancelled).

**Crash-safe.** Every change writes the queue's file to a sibling `.tmp`, flushes it to the disk
(`fsync` / `_commit`), then renames it over the old one: a crash leaves the old file or the new one,
never half of one (a stray `.tmp` is ignored). An unreadable file is set aside as `.corrupt-<time>`,
never deleted, and the other queues load. A task that was running when the editor went away comes
back **paused** with a note ("interrupted…"): Resume runs it again, so nothing is done twice without
you seeing it. A message waiting for a session of before goes to the queue.

**The Queue view** (the Bots Board's **Queue** tab; *Bots: Show the Queues*; the Background
panel's **Queue ›**; a bot's **Queue** button in the Team window): a group per bot (its
engine / model badge, the count, Pause / Resume queue, + Task), its tasks with their state, priority,
who queued them and the owner, the note or the result; **drag** a task to reorder it, onto another
bot's group to reassign it; Pause / Resume / Cancel / Reassign ▾ / Retry / Archive / Open;
*Clear finished* archives the finished ones. TEAM in the sidebar shows "N queued" on a bot's row,
the Team window's card its count and next task.

![The Queue view](images/agentmsg-queue-dark.png)

**Loop protection**, per conversation (a first message and everything it led to: a message sent by
a session that is handling a message, or a task it queues, belongs to that message's thread):

| Limit | Default (`[agents]`) | Then |
|---|---|---|
| chain depth (hops of bots messaging bots) | `max_depth = 4` | refused: "finish your part and report" |
| messages + tasks in one conversation | `messages_per_thread = 24` | refused, and an inbox card asks you: *Let them go on* (24 more) / *Stop* |
| back-and-forth between the same two in a row | `ping_pong = 10` | the same card |
| messages / tasks a minute from one bot | `messages_per_minute = 12` | refused for now |
| a message to oneself | — | refused |

A refused message is kept in the thread (the card shows it as not sent, with why); the bot gets
the reason as a tool error. A queued task's own delegation also counts toward flow's nesting limit
(3 levels).

```toml
[agents]
queue_concurrency = 1     # queued tasks at once per bot
max_depth = 4
messages_per_thread = 24
messages_per_minute = 12
ping_pong = 10
```

Tested (`tests/unit_agentmsg.cpp`, no network, no model): the queue's order (FIFO, priorities, a
running one never overtaken, reorder), the controls, `after`, concurrency and a paused queue; the
files read back (a running task paused), a stray `.tmp` ignored, a corrupt file set aside, the
atomic write; routing to an idle / busy / ended session or the queue, the delegation it starts, the
report as the reply, failures and retry, the inbox; depth, budget (asked, declined), ping-pong
(asked, allowed), rate, self; the MCP tools' schemas and calls; and cross-engine with the fake
engines behind flow's orchestrator: a Claude session messages a Codex bot (queued, started on
ACP, its report back in the Claude session), a second message goes into Codex's running session and
is answered with `reply`, then a task queued from the Codex session runs on Gemini.

Not verified against the real engines yet: Claude Code / Codex / Gemini choosing to call these tools
on their own, and a real session's turn being handed a held message at its end (the editor's host
is exercised by screenshots only).

## How handoffs work

### Knowing a step is done (per engine, never guessed)

`flow_model`'s `judge_turn` decides from the session's signals (unit tested):

| Signal | Phase |
|---|---|
| a permission / question waits for you | **waiting** ("waiting for your permission") |
| a usage limit paused it | **waiting** (it resumes by itself; never done) |
| no word for `[ai] stall_minutes` | **stalled** (resume or stop it from the session / inbox) |
| Claude Code: the turn's `result` line came **and** no background task of the session still runs (a `task_started` without its `task_notification`) | done |
| Claude Code: `result` with background tasks running | running ("waiting for N background tasks") |
| ACP (Codex, Gemini, OpenCode, Kiro…): `session/prompt` answered with `stopReason: end_turn` | done |
| ACP: `max_tokens`, `max_turn_requests`, `refusal`, `cancelled`; an error result; the process exiting mid-turn | **failed** with the reason |
| you stopped it | stopped |

Then the report's **STATUS line** (your CLAUDE.md's words when it has some — the workflow profile —
else READY / BLOCKED / ERROR) is the semantic outcome. A report without one is asked **once**, in
the same session: "end with `STATUS: …`"; still none → the step fails ("no STATUS line, even after
a reminder").

### Context for the next agent: a handoff package, never the raw transcript

1. **The shared workspace.** Every step works in the same checkout (or its branch's worktree): the
   code there is the source of truth. The package gives the branch and `git diff --stat` since the
   flow started (from a `git stash create` snapshot at its start, untracked files listed too); the
   agent reads the files itself.
2. **The flow notebook** `.odin/runs/<started>-<run>/notebook.md` (at the top of the repository;
   `.odin/runs/.gitignore` ignores it all): the goal, the steps, then every step's structured report
   appended (summary, files, risks, open questions, STATUS; fan-out branches too). Each prompt
   includes it trimmed to a budget (~6k tokens): the newest entries whole, older ones reduced to
   their heading, the first summary lines and STATUS, the oldest left out with a note.
3. **The project's rules** the step's engine does not read itself: the nearest instructions file of
   another engine (`CLAUDE.md` for Codex or Antigravity, `AGENTS.md` for Claude Code; each engine's
   own are its profile's `instructions_files`) is included (bounded), and the engine is told that its
   own file next to it applies too. Nothing is carried when its own file has it already (`@`-imported,
   the same text or a link).
   **The bot's skills on its engine** too: skills are per engine (Claude Code's `~/.claude/skills`,
   Antigravity's `~/.gemini/config/skills`, Codex's `$CODEX_HOME/skills`), so the step is told
   "Skills available to you on <engine>" (the ones its `skills:` frontmatter declares first) and,
   for a declared skill its engine lacks, to do that part another way or say so in its report. On
   an engine that lists its skills itself (Claude Code, Codex, Antigravity: its profile's
   `lists_skills`) only the declared ones are named. A bot whose
   definition is carried to its engine gets the same lines inside the carried definition instead.
4. **The report contract**: every step must answer with `## Summary`, `## Files changed`,
   `## Risks`, `## Open questions` and a last `STATUS: <word>` line, so the notebook and the next
   prompt read them reliably.
5. **Loops resume the same session**: round 2+ of a step goes to the session of its last round
   (Claude Code's or the ACP agent's session), which remembers its earlier comments, with the
   diff stat since its last round and the newest notebook entries only.

The exact package a node got is its **Context sent** in the Flow tab, so you can audit it.

A delegation's prompt (`delegate`) is the same idea in short: the task, the context the caller
gave, the files to start from, the folder, the project's rules for a non-Claude engine, the bot's
skills on its engine, the report contract with your STATUS words. Maestro's roster lists the skills
by engine (Claude Code's, then each engine an enabled bot runs on) and each bot's declared skills on
its line, a missing one marked "(not on <engine>)".

## Settings

```toml
[flows]
max_parallel = 3   # delegated bots / flow steps at once
```

## What is tested, what is not

Tested (`tests/unit_flows.cpp`, no network, no model): the YAML reader; flow parsing and every
validation message; STATUS parsing; the graph from event streams, its JSON and its layout; the
handoff package and the notebook trimming; every done signal; model matching (astra, fable); the
orchestrator with a scripted host (review loop with resume, round limit, budgets, approval declined,
concurrency cap and cancel, nested delegations, fan-out with user / judge / all merges, the dual
review); the MCP long-poll with its progress keepalive; and real processes with the fake engines:
a Claude-shaped caller delegating through the MCP tool to a Codex-shaped ACP callee with model
astra, a missing STATUS reminded once, a Claude background task holding the step, an ACP
`max_tokens` failing it, a flow whose review loop resumes the same session, and a fan-out in git
worktrees of a temporary repository (the chosen patch applied, the user's own edit kept, worktrees
removed; a patch that no longer applies keeps them).

Not verified against the real engines yet: the real `codex-acp` / Gemini / Kiro adapters behind a
delegation (their model lists, whether `astra` is offered to your account), Claude Code calling
`delegate` and honouring the progress keepalive over a long wait, and the cost each engine reports
(Claude's `total_cost_usd` and ACP's `usage_update` are used as given).
