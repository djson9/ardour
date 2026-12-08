#!/usr/bin/env python3
"""Checks the MCP "lua_run" tool, the named script actions and the Origin check.

Needs a running Ardour (with its window, not the headless runner) that has a
session open, the MCP HTTP server enabled and lua/scripts linked as the user
scripts folder.

    python3 lua/tests/mcp_lua_test.py [PORT]      (default port 4820)

Prints PASS or FAIL per check and ends with ALL PASS; exit status 0 only then.
"""
import json, sys, time, urllib.error, urllib.request

PORT = int(sys.argv[1]) if len(sys.argv) > 1 else 4820
URL = "http://127.0.0.1:%d/mcp" % PORT
fails = 0


def check(name, cond, detail=""):
    global fails
    print(("PASS " if cond else "FAIL ") + name + (("   <- " + str(detail)[:300]) if not cond and detail != "" else ""))
    if not cond:
        fails += 1


def post(body, headers=None, timeout=60):
    """Returns (HTTP status, parsed JSON or None)."""
    h = {"Content-Type": "application/json"}
    h.update(headers or {})
    req = urllib.request.Request(URL, json.dumps(body).encode(), h)
    try:
        with urllib.request.build_opener(urllib.request.ProxyHandler({})).open(req, timeout=timeout) as r:
            return r.status, json.loads(r.read())
    except urllib.error.HTTPError as e:
        return e.code, None


def call(tool, args=None, timeout=60):
    status, reply = post({"jsonrpc": "2.0", "id": 1, "method": "tools/call", "params": {"name": tool, "arguments": args or {}}}, timeout=timeout)
    return reply


def run(code, **kw):
    """The structuredContent of a lua_run call, or {} when the call itself was refused."""
    reply = call("lua_run", dict(code=code, **kw))
    return ((reply or {}).get("result") or {}).get("structuredContent") or {}


def listed_tools():
    status, reply = post({"jsonrpc": "2.0", "id": 1, "method": "tools/list", "params": {}})
    return {t["name"]: t for t in reply["result"]["tools"]}


print("== lua_run")
tools = listed_tools()
check("lua_run is listed with a required code argument", "lua_run" in tools and tools.get("lua_run", {}).get("inputSchema", {}).get("required") == ["code"], tools.get("lua_run"))

r = run("return 1 + 1")
check("returns a value", r.get("ok") is True and r.get("result") == [2], r)

r = run('print ("hello", 3) return "x", true, nil, { a = 1, b = { 2, 3 } }')
check("print output is captured", r.get("output") == "hello\t3\n", r)
check("strings, booleans, nil and nested tables come back as JSON", r.get("result") == ["x", True, None, {"a": 1, "b": [2, 3]}], r)

r = run("return")
check("no return value gives an empty result", r.get("ok") is True and r.get("result") == [], r)

r = run("return Session:name ()")
check("the session is available", r.get("ok") is True and isinstance(r.get("result"), list) and len(r["result"]) == 1 and isinstance(r["result"][0], str) and r["result"][0] != "", r)

r = run("return Editor ~= nil, LuaDialog ~= nil, ARDOUR.LuaAPI ~= nil, ARDOUR.GroupTracks ~= nil")
check("the editor, dialogs and our bindings are available", r.get("result") == [True, True, True, True], r)

r = run("return Session")
check("an Ardour object comes back as a string", r.get("ok") is True and isinstance((r.get("result") or [None])[0], str), r)

r = run("return os == nil, io == nil, loadfile == nil, require == nil, dofile == nil")
check("the state is sandboxed: no os, io, loadfile, require, dofile", r.get("result") == [True, True, True, True, True], r)

r = run('print ("before") error ("boom")')
check("a runtime error is reported, with the output so far", r.get("ok") is False and "boom" in r.get("error", "") and r.get("output") == "before\n", r)
reply = call("lua_run", {"code": 'error ("boom")'})
check("a failed run is marked isError", ((reply or {}).get("result") or {}).get("isError") is True, reply)

r = run("return +")
check("a syntax error is reported", r.get("ok") is False and r.get("error", "") != "", r)

run("leaked = 5")
r = run("return leaked")
check("nothing carries over between runs", r.get("ok") is True and r.get("result") == [None], r)

start = time.time()
r = run("while true do end", timeoutSeconds=1)
took = time.time() - start
check("a runaway script is stopped at its time limit", r.get("ok") is False and "timed out" in r.get("error", "") and took < 5, (r, took))
r = run("return 7")
check("Ardour still answers afterwards", r.get("result") == [7], r)

reply = call("lua_run", {})
check("a missing code argument is a JSON-RPC error", reply is not None and "error" in reply and reply["error"].get("code") == -32602, reply)

r = run("local n = 0 for route in Session:get_routes ():iter () do n = n + 1 end return n")
before = (r.get("result") or [None])[0]
r = run('local t = Session:new_audio_track (2, 2, ARDOUR.RouteGroup (), 1, "Lua Run Probe", ARDOUR.PresentationInfo.max_order, ARDOUR.TrackMode.Normal, true) '
        'return t:front ():name ()')
check("a script can change the session", r.get("ok") is True and (r.get("result") or [""])[0].startswith("Lua Run Probe"), r)
r = run("local n = 0 for route in Session:get_routes ():iter () do n = n + 1 end return n")
check("and the change is there on the next run", isinstance(before, int) and (r.get("result") or [None])[0] == before + 1, (before, r))
run('local r = Session:route_by_name ("Lua Run Probe") if not r:isnil () then Session:remove_route (r) end')

print("== named script actions")


def state(**args):
    reply = call("ui_get_state", args)
    return ((reply or {}).get("result") or {}).get("structuredContent") or {}


for action in ("LuaScript/instrument_stack", "LuaScript/set_key_range"):
    s = state(action=action)
    check(action + " exists", s.get("actionExists") is True, {k: s.get(k) for k in ("action", "actionExists", "sensitive")})
s = state(action="LuaScript/key_range")
check("a plugin script (key_range.lua) gets no action", s.get("actionExists") is False, s.get("actionExists"))


def window_titles():
    return [w.get("title") for w in state().get("windows", [])]


# With no track selected, "Set Key Range" only shows a message titled "Key Range".
run('Editor:access_action ("Editor", "deselect-all")')
before_windows = window_titles()
reply = call("ui_activate_action", {"action": "LuaScript/set_key_range"}, timeout=20)
activated = ((reply or {}).get("result") or {}).get("structuredContent") or {}
check("activating a script action succeeds and returns at once", reply is not None and "error" not in reply and "error" not in activated, reply)
seen = False
for _ in range(30):
    if "Key Range" in window_titles():
        seen = True
        break
    time.sleep(0.2)
check("the script ran: its message window is open", seen, (before_windows, window_titles()))
call("ui_close_dialog", {"window": "Key Range"})
gone = False
for _ in range(30):
    if "Key Range" not in window_titles():
        gone = True
        break
    time.sleep(0.2)
check("the message window closes", gone, window_titles())

print("== Origin check")
ping = {"jsonrpc": "2.0", "id": 1, "method": "tools/list", "params": {}}
check("no Origin header is accepted", post(ping)[0] == 200)
check("a localhost Origin is accepted", post(ping, {"Origin": "http://localhost:6274"})[0] == 200)
check("a 127.0.0.1 Origin is accepted", post(ping, {"Origin": "http://127.0.0.1:%d" % PORT})[0] == 200)
check("another site's Origin is refused with 403", post(ping, {"Origin": "https://example.com"})[0] == 403)
check("a look-alike Origin is refused with 403", post(ping, {"Origin": "http://localhost.example.com"})[0] == 403)

print("ALL PASS" if fails == 0 else "FAILURES: %d" % fails)
sys.exit(0 if fails == 0 else 1)
