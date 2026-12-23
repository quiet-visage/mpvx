# A plugin that provides one video from a web server, for tests/test_plugin_video.cpp.
#
# video.json next to it: {"url": …, "size": …, "name": …, "suggest": bool, "dies-on-renew": bool}.
# Every address it gives out has the header X-Key with a number that grows. What it was asked is in
# <state>/asked, one method per line.
import json, os, pathlib, sys

here = pathlib.Path(__file__).parent
config = json.loads((here / "video.json").read_text())
state = None
number = 0


def send(**msg):
    sys.stdout.write(json.dumps({"jsonrpc": "2.0", **msg}) + "\n")
    sys.stdout.flush()


def http():
    global number
    number += 1
    return {"url": config["url"], "headers": {"X-Key": f"{os.getpid()}-{number}"}}


def answer(method, params):
    if method == "library.sync":
        nodes = [
            {"id": "a", "parents": ["t"], "name": config["name"], "kind": "video", "size": config["size"], "tag": "1"},
            {"id": "s", "parents": ["t"], "name": config["name"].rsplit(".", 1)[0] + ".en.srt", "kind": "subtitle"},
            {"id": "d", "parents": ["t"], "name": "Deep", "kind": "folder"},
        ]
        send(id=1, method="library.page", params={"space": params["space"], "reset": True, "upsert": nodes, "cursor": "1", "done": True})
        return {"result": None}
    if method == "source.open":
        if params["uri"].endswith("/a"):
            return {"result": {"name": "The name", "size": config["size"], "http": http()}}
        return {"error": {"code": -32002, "message": "no such file", "data": {"user_message": "This video is gone.", "action": {"label": "Look again", "command": "look"}}}}
    if method == "source.renew":
        if config.get("dies-on-renew") and not (state / "died").exists():
            (state / "died").touch()
            os.abort()
        return {"result": {"http": http()}}
    if method == "source.resolve_link":
        return {"result": {"uri": "foo://1/file/" + params["url"].rsplit("/", 1)[1], "kind": "file", "name": "Linked"}}
    if method == "source.sidecars":
        return {"result": {"files": [{"uri": u, "name": "x.srt", "kind": "subtitle"} for u in ("foo://1/file/x", "gdrive://1/file/x", "/etc/passwd")]}}
    return {"result": None}


for line in sys.stdin:
    msg = json.loads(line)
    method = msg.get("method")
    if method is None or "id" not in msg:
        continue
    if method == "initialize":
        state = pathlib.Path(msg["params"]["paths"]["state"])
        send(id=msg["id"], result={"protocol": 1})
        root = {"uri": "foo://1/top", "space": "1", "folder": "t", "name": "Foo videos", "detail": "me", "state": "ready", "add": config.get("suggest", False)}
        send(id=0, method="source.roots", params={"roots": [root]})
        continue
    with open(state / "asked", "a") as f:
        f.write(method + "\n")
    send(id=msg["id"], **answer(method, msg.get("params", {})))
    if method == "shutdown":
        break
