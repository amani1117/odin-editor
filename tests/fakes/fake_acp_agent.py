#!/usr/bin/env python3
"""A scripted ACP agent (Agent Client Protocol over stdio) for the editor's end-to-end tests.

One turn: a thought, the plan, a streamed answer, an edit of hello.go in the session's folder
(asking permission first), a command, then "Done.". It reports the context window (usage_update
used / size, 272k; "big" in the prompt fills it to 90%) and the turn's usage (cached tokens too).
`FAKE_ACP_LOG` (a file) gets what the client sent. Nothing here talks to a network."""
import json, os, sys, time

log_path = os.environ.get("FAKE_ACP_LOG")
cwd = os.getcwd()
session = "fake-sess-1"
next_id = [1000]
used = [30000]


def send(obj):
    sys.stdout.write(json.dumps(obj) + "\n")
    sys.stdout.flush()


def log(obj):
    if log_path:
        with open(log_path, "a") as f:
            f.write(json.dumps(obj) + "\n")


def update(u):
    send({"jsonrpc": "2.0", "method": "session/update", "params": {"sessionId": session, "update": u}})


def read():
    line = sys.stdin.readline()
    if not line:
        sys.exit(0)
    msg = json.loads(line)
    log(msg)
    return msg


def wait_response(rid):
    while True:
        msg = read()
        if msg.get("id") == rid and "method" not in msg:
            return msg


def turn(pid, text=""):
    used[0] = 245000 if "big" in text else used[0] + 8000
    update({"sessionUpdate": "usage_update", "used": used[0] - 4000, "size": 272000, "cost": {"amount": 0.03, "currency": "USD"}})
    update({"sessionUpdate": "agent_thought_chunk", "content": {"type": "text", "text": "The user wants hello.go fixed."}})
    update({"sessionUpdate": "plan", "entries": [
        {"content": "Fix hello.go", "priority": "high", "status": "in_progress"},
        {"content": "Run the tests", "priority": "medium", "status": "pending"}]})
    for piece in ["I'll fix ", "**hello.go** ", "and run the tests."]:
        update({"sessionUpdate": "agent_message_chunk", "content": {"type": "text", "text": piece}})
        time.sleep(0.05)
    path = os.path.join(cwd, "hello.go")
    old = open(path).read() if os.path.exists(path) else None
    new = (old or "package main\n").replace("Hello", "Hello, Kiro") if old else "package main\n\nfunc main() { println(\"Hello, Kiro\") }\n"
    update({"sessionUpdate": "tool_call", "toolCallId": "t-edit", "title": "Edit hello.go", "kind": "edit", "status": "pending",
            "locations": [{"path": path}]})
    next_id[0] += 1
    rid = next_id[0]
    send({"jsonrpc": "2.0", "id": rid, "method": "session/request_permission", "params": {"sessionId": session,
          "toolCall": {"toolCallId": "t-edit", "content": [{"type": "diff", "path": path, "oldText": old, "newText": new}]},
          "options": [{"optionId": "allow", "name": "Allow", "kind": "allow_once"},
                      {"optionId": "always", "name": "Always allow", "kind": "allow_always"},
                      {"optionId": "reject", "name": "Reject", "kind": "reject_once"}]}})
    answer = wait_response(rid)
    outcome = answer.get("result", {}).get("outcome", {})
    if outcome.get("optionId") in ("allow", "always"):
        with open(path, "w", newline="\n") as f:
            f.write(new)
        update({"sessionUpdate": "tool_call_update", "toolCallId": "t-edit", "status": "completed",
                "content": [{"type": "diff", "path": path, "oldText": old, "newText": new}]})
    else:
        update({"sessionUpdate": "tool_call_update", "toolCallId": "t-edit", "status": "failed",
                "content": [{"type": "content", "content": {"type": "text", "text": "The user rejected the edit."}}]})
    update({"sessionUpdate": "tool_call", "toolCallId": "t-test", "title": "Run the tests", "kind": "execute", "status": "in_progress",
            "rawInput": {"command": "go test ./..."}})
    time.sleep(float(os.environ.get("FAKE_ACP_DELAY", "0.2")))
    update({"sessionUpdate": "tool_call_update", "toolCallId": "t-test", "status": "completed", "rawOutput": {"output": "ok  \tfake\t0.01s"}})
    update({"sessionUpdate": "plan", "entries": [
        {"content": "Fix hello.go", "priority": "high", "status": "completed"},
        {"content": "Run the tests", "priority": "medium", "status": "completed"}]})
    update({"sessionUpdate": "agent_message_chunk", "content": {"type": "text", "text": "\n\nDone: `hello.go` greets Kiro and the tests pass."}})
    update({"sessionUpdate": "usage_update", "used": used[0], "size": 272000, "cost": {"amount": 0.05, "currency": "USD"}})
    send({"jsonrpc": "2.0", "id": pid, "result": {"stopReason": "end_turn", "usage": {"inputTokens": used[0], "outputTokens": 700,
          "cachedReadTokens": used[0] - 6000, "cachedWriteTokens": 3000, "thoughtTokens": 200, "totalTokens": used[0] + 700}}})


while True:
    msg = read()
    method = msg.get("method")
    mid = msg.get("id")
    if method == "initialize":
        send({"jsonrpc": "2.0", "id": mid, "result": {"protocolVersion": 1, "agentInfo": {"name": "fake-kiro", "title": "Fake Kiro", "version": "0"},
              "agentCapabilities": {"loadSession": True, "promptCapabilities": {"image": True}}, "authMethods": []}})
    elif method in ("session/new", "session/load"):
        if method == "session/load":
            session = msg["params"]["sessionId"]
            update({"sessionUpdate": "agent_message_chunk", "content": {"type": "text", "text": "(replayed history)"}})
        send({"jsonrpc": "2.0", "id": mid, "result": {"sessionId": session,
              "modes": {"currentModeId": "vibe", "availableModes": [{"id": "vibe", "name": "Vibe"}, {"id": "spec", "name": "Spec"}]},
              "configOptions": [{"id": "model", "category": "model", "type": "select", "currentValue": "auto",
                                 "options": [{"value": "auto", "name": "Auto"}, {"value": "claude-sonnet-4.5", "name": "Claude Sonnet 4.5"}]}]}})
    elif method == "session/prompt":
        prompt = msg.get("params", {}).get("prompt") or []
        turn(mid, " ".join(b.get("text", "") for b in prompt if isinstance(b, dict)))
    elif method in ("session/set_mode", "session/set_config_option", "session/set_model"):
        send({"jsonrpc": "2.0", "id": mid, "result": {}})
    elif method == "session/cancel":
        pass
    elif mid is not None:
        send({"jsonrpc": "2.0", "id": mid, "error": {"code": -32601, "message": "unknown " + str(method)}})
