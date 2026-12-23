import json, re, sys

SKIP = re.compile(r"\b(op|ed|opening|ending|intro|outro|credits|preview)\b", re.I)
done = set()  # skip each chapter once, so seeking back into it works

def send(**msg):
    print(json.dumps({"jsonrpc": "2.0", **msg}), flush=True)

for line in sys.stdin:
    msg = json.loads(line)
    match msg["method"]:
        case "initialize":
            send(id=msg["id"], result={"protocol": 1, "subscribe": ["player.chapter"]})
        case "player.chapter":
            c = msg["params"]
            key = (c["load"], c["index"])
            if key not in done and c["end"] and SKIP.search(c["title"]):
                done.add(key)
                send(method="player.seek", params={"to": c["end"], "load": c["load"]})
        case "shutdown":
            send(id=msg["id"], result=None)
            break
