#!/usr/bin/env python3
"""A fake `claude` CLI for the remote-development tests (docs/remote.md, phase 2). Nothing here
talks to a network or to the real Claude Code.

- `claude -p --input-format stream-json --output-format stream-json ...`: the stream-json
  protocol of the editor's sessions. The initialize control request gets its models; each user
  message is one turn: the system init, an Edit of README.md in the session's folder (written to
  the transcript under $HOME/.claude/projects/<slug>/<session>.jsonl, as Claude Code does), a call
  of the editor's MCP tool mark_for_review through the server given by --mcp-config (the remote's
  `odin-editor --mcp`, reaching the editor through the remote server's bridge), the answer, the
  result. A prompt with "permission" first asks the host to allow a Bash command (can_use_tool).
  Its answers carry usage (cache read / creation) and the result modelUsage's contextWindow (200k);
  "big" / "huge" in a prompt fill the context to 85% / 92% ("overflow": 214k, past the 200k it reports), and read README.md (~9k tokens),
  run a command that fails, read README.md again; "/compact" answers with a compact_boundary.
- `claude plugin ...`: recorded in $HOME/.fake-claude-plugin.log ("marketplace list" names the
  marketplaces added).
- `claude -p` with a prompt on stdin (drafts): a fixed answer.
FAKE_CLAUDE_LOG (a file) gets every line the host sent; FAKE_CLAUDE_ARGV_LOG every start's argv and cwd."""
import json, os, socket, subprocess, sys, time

args = sys.argv[1:]
home = os.environ.get("HOME", "/tmp")

# FAKE_CLAUDE_ARGV_LOG (a file): every start's arguments and folder, one JSON line each (the tests of
# a workspace of several folders read its --add-dir there)
if os.environ.get("FAKE_CLAUDE_ARGV_LOG"):
    with open(os.environ["FAKE_CLAUDE_ARGV_LOG"], "a") as f:
        f.write(json.dumps({"cwd": os.getcwd(), "argv": args}) + "\n")


def arg(name):
    return args[args.index(name) + 1] if name in args and args.index(name) + 1 < len(args) else None


if args and args[0] == "plugin":
    log = os.path.join(home, ".fake-claude-plugin.log")
    with open(log, "a") as f:
        f.write(" ".join(args) + "\n")
    if args[1:3] == ["marketplace", "list"]:
        try:
            for line in open(log):
                if line.startswith("plugin marketplace add"):
                    print("custom-editor-local (" + line.split()[-1] + ")")
        except OSError:
            pass
    sys.exit(0)

if "--input-format" not in args:
    sys.stdin.read()
    print("TITLE: Fake title\n\nA fake description.")
    sys.exit(0)

cwd = os.getcwd()
session = arg("--resume") or "fake-remote-%d" % os.getpid()
slug = "".join(c if c.isalnum() else "-" for c in cwd)
transcript_dir = os.path.join(home, ".claude", "projects", slug)
os.makedirs(transcript_dir, exist_ok=True)
transcript = os.path.join(transcript_dir, session + ".jsonl")
log_path = os.environ.get("FAKE_CLAUDE_LOG")
sys.stderr.write("fake claude: started in %s\n" % cwd)
sys.stderr.flush()


def send(obj):
    sys.stdout.write(json.dumps(obj) + "\n")
    sys.stdout.flush()


def keep(obj):
    obj = dict(obj, sessionId=session, cwd=cwd)
    with open(transcript, "a") as f:
        f.write(json.dumps(obj) + "\n")


def now():
    return time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime())


def call_mcp(tool, arguments):
    """initialize + tools/call on the editor's MCP server given by --mcp-config, as Claude Code does"""
    config = arg("--mcp-config")
    if not config:
        return "no --mcp-config"
    try:
        servers = json.loads(config)["mcpServers"]
        server = servers["odin"] if "odin" in servers else servers["custom-editor"]
    except (ValueError, KeyError):
        return "bad --mcp-config"
    env = dict(os.environ)
    env.update(server.get("env") or {})
    p = subprocess.Popen([server["command"]] + server.get("args", []), stdin=subprocess.PIPE, stdout=subprocess.PIPE, env=env)
    msgs = [
        {"jsonrpc": "2.0", "id": 1, "method": "initialize", "params": {"protocolVersion": "2025-06-18", "capabilities": {}, "clientInfo": {"name": "fake"}}},
        {"jsonrpc": "2.0", "method": "notifications/initialized"},
        {"jsonrpc": "2.0", "id": 2, "method": "tools/call", "params": {"name": tool, "arguments": arguments}},
    ]
    out, _ = p.communicate(("\n".join(json.dumps(m) for m in msgs) + "\n").encode(), timeout=60)
    for line in out.decode().splitlines():
        try:
            m = json.loads(line)
        except ValueError:
            continue
        if m.get("id") == 2:
            r = m.get("result") or {}
            text = " ".join(c.get("text", "") for c in r.get("content", []))
            return ("error: " if r.get("isError") else "") + text
    return "no answer"


pending = []  # lines read while waiting for a control_response


def read_line():
    if pending:
        return pending.pop(0)
    line = sys.stdin.readline()
    if not line:
        sys.exit(0)
    if log_path:
        with open(log_path, "a") as f:
            f.write(line)
    return line


context = [24000]  # what the fake's context window holds (its usage lines say it)


def usage_now(prompt):
    # the context grows each turn; "big" fills it to 85% of 200k, "huge" to 92%; "/compact" empties it
    if "overflow" in prompt:
        context[0] = 214000  # more than the 200k it reports: a 1M-context model
    elif "huge" in prompt:
        context[0] = 184000
    elif "big" in prompt:
        context[0] = 170000
    else:
        context[0] += 6000
    return {"input_tokens": 12, "cache_read_input_tokens": context[0] - 2012, "cache_creation_input_tokens": 2000, "output_tokens": 40}


def turn(prompt):
    if prompt.strip().startswith("/compact"):
        pre = context[0]
        context[0] = 9000
        send({"type": "system", "subtype": "init", "session_id": session, "cwd": cwd, "model": "claude-opus-5-5", "permissionMode": "default",
              "tools": ["Edit", "Bash"], "mcp_servers": [{"name": "odin", "status": "connected"}]})
        send({"type": "system", "subtype": "compact_boundary", "session_id": session, "compact_metadata": {"trigger": "manual", "pre_tokens": pre}})
        send({"type": "result", "subtype": "success", "is_error": False, "duration_ms": 900, "num_turns": 1, "result": "", "session_id": session,
              "total_cost_usd": 0.01, "usage": {"input_tokens": 3, "cache_read_input_tokens": 0, "cache_creation_input_tokens": 0, "output_tokens": 900},
              "modelUsage": {"claude-opus-5-5": {"inputTokens": 3, "outputTokens": 900, "contextWindow": 200000}}})
        return
    send({"type": "system", "subtype": "init", "session_id": session, "cwd": cwd, "model": "claude-opus-5-5", "permissionMode": "default",
          "tools": ["Edit", "Bash"], "mcp_servers": [{"name": "odin", "status": "connected"}]})
    keep({"type": "user", "timestamp": now(), "message": {"role": "user", "content": prompt}})
    if "permission" in prompt:
        send({"type": "control_request", "request_id": "perm-1", "request": {"subtype": "can_use_tool", "tool_name": "Bash",
              "input": {"command": "make test", "description": "Run the tests"}, "tool_use_id": "toolu_bash_1"}})
        while True:
            m = json.loads(read_line())
            if m.get("type") == "control_response" and m.get("response", {}).get("request_id") == "perm-1":
                break
            pending.append(json.dumps(m) + "\n")
    readme = os.path.join(cwd, "README.md")
    if any(w in prompt for w in ("big", "huge", "overflow")) and os.path.exists(readme):
        # what fills a context: a big read (~9k tokens), a command that fails, the same file read again
        steps = [("toolu_read_1", "Read", {"file_path": readme}, ("README line\n" * 3000), False),
                 ("toolu_bash_fail", "Bash", {"command": "make test", "description": "Run the tests"}, "make: *** No rule to make target 'test'.  Stop.", True),
                 ("toolu_read_2", "Read", {"file_path": readme}, ("README line\n" * 3000), False)]
        for tid, name, tinput, out, failed in steps:
            use = {"type": "assistant", "message": {"id": "msg_" + tid, "role": "assistant", "model": "claude-opus-5-5", "content": [
                {"type": "tool_use", "id": tid, "name": name, "input": tinput}]}}
            res = {"type": "user", "timestamp": now(), "message": {"role": "user", "content": [
                {"type": "tool_result", "tool_use_id": tid, "content": out, "is_error": failed}]}}
            send(dict(use, session_id=session))
            keep(dict(use, timestamp=now()))
            send(dict(res, session_id=session))
            keep(res)
    if os.path.exists(readme):
        before = open(readme).read()
        lines = before.splitlines()
        after = before + "Edited on the remote by Claude.\n"
        open(readme, "w", newline="\n").write(after)
        use = {"type": "assistant", "message": {"id": "msg_edit", "role": "assistant", "model": "claude-opus-5-5", "content": [
            {"type": "tool_use", "id": "toolu_edit_1", "name": "Edit", "input": {"file_path": readme, "old_string": lines[-1] if lines else "",
                                                                                 "new_string": "Edited on the remote by Claude."}}]}}
        n = len(lines)
        result = {"filePath": readme, "originalFile": before, "structuredPatch": [
            {"oldStart": n, "oldLines": 1, "newStart": n, "newLines": 2, "lines": [" " + (lines[-1] if lines else ""), "+Edited on the remote by Claude."]}]}
        done = {"type": "user", "timestamp": now(), "message": {"role": "user", "content": [
            {"type": "tool_result", "tool_use_id": "toolu_edit_1", "content": "The file was updated."}]}, "toolUseResult": result}
        send(dict(use, session_id=session))
        keep(dict(use, timestamp=now()))
        send(dict(done, session_id=session))
        keep(done)
    marked = call_mcp("mark_for_review", {"files": [{"path": readme, "note": "edited on the remote"}], "summary": "README on " + socket.gethostname()})
    text = "Done on the remote host in %s. mark_for_review: %s" % (cwd, marked)
    usage = usage_now(prompt)
    answer = {"type": "assistant", "message": {"id": "msg_answer", "role": "assistant", "model": "claude-opus-5-5", "content": [{"type": "text", "text": text}],
                                               "usage": usage}}
    send(dict(answer, session_id=session))
    keep(dict(answer, timestamp=now()))
    send({"type": "result", "subtype": "success", "is_error": False, "duration_ms": 1200, "num_turns": 1, "result": text, "session_id": session,
          "total_cost_usd": 0.04, "usage": usage,
          "modelUsage": {"claude-opus-5-5": {"inputTokens": usage["input_tokens"], "cacheReadInputTokens": usage["cache_read_input_tokens"],
                                             "outputTokens": usage["output_tokens"], "contextWindow": 200000}}})


while True:
    line = read_line().strip()
    if not line:
        continue
    try:
        msg = json.loads(line)
    except ValueError:
        continue
    kind = msg.get("type")
    if kind == "control_request":
        sub = msg.get("request", {}).get("subtype")
        body = {}
        if sub == "initialize":
            body = {"models": [{"value": "default", "displayName": "Default (Opus 5.5)", "resolvedModel": "claude-opus-5-5"},
                               {"value": "haiku", "displayName": "Haiku", "resolvedModel": "claude-haiku"}],
                    "current_permission_mode": "default", "commands": []}
        send({"type": "control_response", "response": {"subtype": "success", "request_id": msg.get("request_id"), "response": body}})
    elif kind == "user":
        content = msg.get("message", {}).get("content")
        if isinstance(content, list):
            prompt = " ".join(c.get("text", "") for c in content if isinstance(c, dict))
        else:
            prompt = str(content)
        turn(prompt)
