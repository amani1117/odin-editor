#!/usr/bin/env python3
"""A fake `claude` / `codex` / `agy` / `kiro-cli` for the engines' setup (src/engine/engine_setup):
only their `mcp list / add / remove`, as the real CLIs take them (claude 2.x, codex-cli 0.6x,
agy, kiro-cli). Nothing real is touched: the servers live in <state>/<tool>.json.

    python fake_mcp_cli.py <state dir> <tool> <the tool's arguments...>

Every call is appended to <state>/calls.jsonl ({"tool", "argv", "cwd"}). A server named "bad"
fails (exit 1, a message on stderr), as a CLI that refuses it does."""
import json, os, sys

state, tool, args = sys.argv[1], sys.argv[2], sys.argv[3:]
os.makedirs(state, exist_ok=True)
with open(os.path.join(state, "calls.jsonl"), "a") as f:
    f.write(json.dumps({"tool": tool, "argv": args, "cwd": os.getcwd()}) + "\n")

store = os.path.join(state, tool + ".json")
servers = json.load(open(store)) if os.path.exists(store) else {}


def save():
    json.dump(servers, open(store, "w"))


def fail(message):
    sys.stderr.write(message + "\n")
    sys.exit(1)


if args[:1] != ["mcp"]:
    fail("fake: only `mcp` is known")
verb, rest = args[1] if len(args) > 1 else "", args[2:]

if tool == "codex":
    if verb == "list":
        out = []
        for name, s in sorted(servers.items()):
            if "url" in s:
                t = {"type": "streamable_http", "url": s["url"], "bearer_token_env_var": None}
            else:
                t = {"type": "stdio", "command": s["command"], "args": s["args"], "env": s["env"] or None, "env_vars": [], "cwd": None}
            out.append({"name": name, "enabled": True, "disabled_reason": None, "transport": t, "auth_status": "unsupported"})
        print(json.dumps(out, indent=2) if "--json" in rest else "\n".join(out_name["name"] for out_name in out))
    elif verb == "add":
        name, i, s = rest[0], 1, {"env": {}, "args": []}
        if name == "bad":
            fail("Error: invalid server")
        while i < len(rest):
            if rest[i] == "--env":
                k, v = rest[i + 1].split("=", 1)
                s["env"][k] = v
                i += 2
            elif rest[i] == "--url":
                s["url"] = rest[i + 1]
                i += 2
            elif rest[i] == "--":
                s["command"], s["args"] = rest[i + 1], rest[i + 2:]
                break
            else:
                fail("unexpected argument '%s'" % rest[i])
        servers[name] = s
        save()
        print("Added global MCP server '%s'." % name)
    elif verb == "remove":
        if rest[0] not in servers:
            fail("No MCP server named '%s' found." % rest[0])
        del servers[rest[0]]
        save()
        print("Removed global MCP server '%s'." % rest[0])
    else:
        fail("unknown verb")
elif tool in ("claude", "agy", "kiro-cli"):
    # the arguments are what the test checks (calls.jsonl); a name "bad" fails
    if "bad" in rest or "--name=bad" in rest:
        fail("error: bad server")
    print("ok")
else:
    fail("fake: unknown tool " + tool)
