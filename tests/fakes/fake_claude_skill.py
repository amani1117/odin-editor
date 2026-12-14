#!/usr/bin/env python3
"""A stand-in for `claude -p --input-format stream-json --output-format stream-json` whose turns
use skills, with the lines Claude Code 2.1 writes for them (ODIN_CLAUDE_CMD="python3
fake_claude_skill.py"), for the skill cards of the chat (session/agent_protocol, session/skill_use).

Each user message is one turn:
- "/name args": the user's slash command: the skill's body as a synthetic user message
  ("Base directory for this skill: <dir>" first), then an answer.
- anything else: the main agent calls the Skill tool (release-notes, args "v2.1"): the streamed
  tool_use, the whole assistant message, the tool_result "Launching skill: release-notes", the
  body (isSynthetic, nothing else ties it to the call); then a subagent (Agent, subagent_type
  "reviewer") that calls the plugin skill "lint-kit:check-style" (the same lines with its
  parent_tool_use_id); an unknown skill that fails; the answer; the result.
The skills' folders are under $FAKE_SKILLS_HOME (default $HOME): <home>/.claude/skills/<name>.
The turns are also kept as a transcript ($HOME/.claude/projects/<slug>/<session>.jsonl, isMeta and
sourceToolUseID as Claude Code writes them), so the session can be opened again.
Nothing here talks to a network."""
import json, os, sys, time

args = sys.argv[1:]
home = os.environ.get("HOME", "/tmp")
skills_home = os.environ.get("FAKE_SKILLS_HOME", home)
cwd = os.getcwd()
session = args[args.index("--resume") + 1] if "--resume" in args and args.index("--resume") + 1 < len(args) else os.environ.get("FAKE_SESSION", "fake-skill-session")
slug = "".join(c if c.isalnum() else "-" for c in cwd)
transcript = os.path.join(home, ".claude", "projects", slug, session + ".jsonl")
counter = [0]

if "--input-format" not in args:
    sys.stdin.read()
    print("A fake answer.")
    sys.exit(0)


def uid(prefix):
    counter[0] += 1
    return "%s_%04d" % (prefix, counter[0])


def now():
    return time.strftime("%Y-%m-%dT%H:%M:%S.000Z", time.gmtime())


def send(obj):
    sys.stdout.write(json.dumps(obj) + "\n")
    sys.stdout.flush()


def keep(obj):
    if os.environ.get("FAKE_NO_TRANSCRIPT") == "1":
        return
    os.makedirs(os.path.dirname(transcript), exist_ok=True)
    with open(transcript, "a") as f:
        f.write(json.dumps(dict(obj, sessionId=session, cwd=cwd, timestamp=now())) + "\n")


def skill_dir(name):
    return os.path.join(skills_home, ".claude", "skills", name.split(":")[-1])


BODIES = {
    "release-notes": "# Release notes\n\nWrite the notes of a release from the merged changes.\n\n1. List the merge commits since the last tag.\n2. Group them: **Features**, **Fixes**, **Internal**.\n3. Keep one line per change, the issue number at the end.\n\nThe template is `templates/notes.md`.",
    "lint-kit:check-style": "# Check style\n\nRun the formatter in check mode and report the files it would change.",
    "tidy": "# Tidy\n\nRemove dead code and unused includes in the folder given as argument.",
}


def body(name, arguments=""):
    text = "Base directory for this skill: %s\n\n%s" % (skill_dir(name), BODIES.get(name, "# " + name))
    if arguments:
        text += "\n\nARGUMENTS: " + arguments
    return text


def user(content, parent=None, synthetic=False, result=None, source=None):
    line = {"type": "user", "message": {"role": "user", "content": content}, "parent_tool_use_id": parent,
            "session_id": session, "uuid": uid("u"), "timestamp": now()}
    if synthetic:
        line["isSynthetic"] = True
    if result is not None:
        line["tool_use_result"] = result
    send(line)
    if parent is None:
        kept = {"type": "user", "message": {"role": "user", "content": content}, "uuid": line["uuid"]}
        if synthetic:
            kept["isMeta"] = True
            kept["turnCompanion"] = True
        if source:
            kept["sourceToolUseID"] = source
        if result is not None:
            kept["toolUseResult"] = result
        keep(kept)


def assistant(content, parent=None):
    msg = {"id": uid("msg"), "type": "message", "role": "assistant", "model": "claude-opus-5-5", "content": content}
    send({"type": "assistant", "message": msg, "parent_tool_use_id": parent, "session_id": session, "uuid": uid("a")})
    if parent is None:
        keep({"type": "assistant", "message": msg, "uuid": uid("a")})
    return msg["id"]


def skill_call(name, arguments, parent=None, fail=False):
    """the Skill tool, as the main agent (parent None) or a subagent calls it"""
    tid = uid("toolu")
    inp = {"skill": name}
    if arguments:
        inp["args"] = arguments
    if parent is None:
        mid = uid("msg")
        send({"type": "stream_event", "event": {"type": "message_start", "message": {"id": mid}}, "session_id": session})
        send({"type": "stream_event", "event": {"type": "content_block_start", "index": 0, "content_block": {"type": "tool_use", "id": tid, "name": "Skill", "input": {}}}, "session_id": session})
        send({"type": "stream_event", "event": {"type": "content_block_delta", "index": 0, "delta": {"type": "input_json_delta", "partial_json": json.dumps(inp)}}, "session_id": session})
        time.sleep(float(os.environ.get("FAKE_SKILL_DELAY", "0")))
    assistant([{"type": "tool_use", "id": tid, "name": "Skill", "input": inp, "caller": {"type": "direct"}}], parent)
    if fail:
        user([{"type": "tool_result", "tool_use_id": tid, "content": "<tool_use_error>Unknown skill: %s</tool_use_error>" % name, "is_error": True}],
             parent, result="Error: Unknown skill: %s" % name)
        return tid
    user([{"type": "tool_result", "tool_use_id": tid, "content": "Launching skill: %s" % name}], parent,
         result={"success": True, "commandName": name})
    user([{"type": "text", "text": body(name, arguments)}], parent, synthetic=True, source=tid)
    return tid


def turn(text):
    send({"type": "system", "subtype": "init", "session_id": session, "cwd": cwd, "model": "claude-opus-5-5",
          "permissionMode": "default", "tools": ["Skill", "Agent", "Bash"], "slash_commands": ["release-notes", "tidy"]})
    keep({"type": "user", "message": {"role": "user", "content": text}, "uuid": uid("u")})
    if text.startswith("/"):
        name, _, rest = text[1:].partition(" ")
        user([{"type": "text", "text": body(name, rest)}], synthetic=True)
        assistant([{"type": "text", "text": "Tidied `%s`: 3 unused includes removed." % (rest or ".")}])
    else:
        skill_call("release-notes", "v2.1")
        aid = uid("toolu")
        assistant([{"type": "tool_use", "id": aid, "name": "Agent", "input": {"description": "Check the style", "subagent_type": "reviewer", "prompt": "Check the style of the notes."}}])
        send({"type": "system", "subtype": "task_started", "task_id": "ag1", "tool_use_id": aid, "description": "Check the style", "subagent_type": "reviewer", "task_type": "local_agent", "session_id": session})
        skill_call("lint-kit:check-style", "", parent=aid)
        assistant([{"type": "text", "text": "Style checked: nothing to change."}], parent=aid)
        user([{"type": "tool_result", "tool_use_id": aid, "content": [{"type": "text", "text": "Style checked: nothing to change."}]}])
        skill_call("does-not-exist", "", fail=True)
        assistant([{"type": "text", "text": "The release notes of **v2.1** are in `NOTES.md`: 4 features, 6 fixes."}])
    send({"type": "result", "subtype": "success", "is_error": False, "num_turns": 3, "duration_ms": 8200, "total_cost_usd": 0.042,
          "usage": {"input_tokens": 1200, "output_tokens": 340}, "session_id": session})


for raw in sys.stdin:
    raw = raw.strip()
    if not raw:
        continue
    try:
        line = json.loads(raw)
    except ValueError:
        continue
    if line.get("type") == "control_request":
        send({"type": "control_response", "response": {"subtype": "success", "request_id": line.get("request_id"), "response": {}}})
        continue
    if line.get("type") != "user":
        continue
    content = line.get("message", {}).get("content")
    if isinstance(content, list):
        content = "".join(c.get("text", "") for c in content if c.get("type") == "text")
    turn(content or "")
