# A plugin that misbehaves on request, for tests/test_plugin_host.cpp.
#
# fake.json next to it says how: {"mode": "…", "subscribe": […], "send": [messages to send once it
# runs], "command": {"result": …} or {"error": …}}. Everything it receives is written to
# <state>/received, one JSON object per line.
#
# With arguments (mpvx --plugin-exec) it isn't a plugin: it prints them, repeats its input in
# capitals, and exits with 7.
import json, os, pathlib, subprocess, sys, time

here = pathlib.Path(__file__).parent
config = json.loads((here / "fake.json").read_text())
mode = config.get("mode", "good")
received = None


def write(line):
    sys.stdout.write(line)
    sys.stdout.flush()


def send(**msg):
    write(json.dumps({"jsonrpc": "2.0", **msg}) + "\n")


def ask_again():
    """The next dialog, however the user has answered the last one."""
    ask_again.id += 1
    send(id=ask_again.id, method="ui.confirm", params={"title": "Really?", "text": "?", "confirm": "Yes"})


ask_again.id = 100


def forever():
    while True:
        time.sleep(60)


def begin(msg):
    global received
    state = pathlib.Path(msg["params"]["paths"]["state"])
    received = open(state / "received", "a", buffering=1)
    with open(state / "starts", "a") as f:
        f.write("x")
    (state / "flags").write_text(f"{sys.flags.ignore_environment}{sys.flags.no_user_site}")
    if mode == "asks-early":
        send(id=1, method="player.status")
        send(method="player.stop")
    if mode == "exits-early":
        sys.exit(3)
    if mode == "never-answers":
        forever()
    if mode == "answers-late":
        time.sleep(config["seconds"])
    if mode == "refuses":
        return send(id=msg["id"], error={"code": -32603, "message": "no"})
    if mode == "other-protocol":
        return send(id=msg["id"], result={"protocol": 2})
    if mode == "nonsense":
        return send(id=msg["id"], result=[1, 2])
    send(id=msg["id"], result={"protocol": 1, "subscribe": config.get("subscribe", [])})
    for m in config.get("send", []):
        send(**m)
    after(state)


def after(state):
    """What it does right after it is ready."""
    if mode == "exits":
        sys.exit(0)
    if mode == "crashes":
        os.abort()
    if mode == "crashes-once" and len((state / "starts").read_text()) == 1:
        sys.exit(1)
    if mode == "prints":
        print("hello\n[1]\n\n  \n" + "Ünïcode", flush=True)
        os.write(1, b"\xff broken text\n")
        print("to stderr", file=sys.stderr, flush=True)
    if mode == "invalid":
        for _ in range(config["count"]):
            write("{broken\n")
    if mode == "long-line":
        write('{"jsonrpc":"2.0","method":"' + "x" * (5 << 20))
        forever()
    if mode == "floods":
        while True:
            send(method="player.play")
    if mode == "deaf":
        forever()
    if mode == "closes-output":
        os.close(1)
        forever()
    if mode == "leaves-child":
        child = subprocess.Popen(["/bin/sh", "-c", "while :; do sleep 0.05; echo x >> " + str(state / "alive") + "; done"],
                                 start_new_session=True, stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        send(method="player.seek", params={"to": child.pid})


def run_as_program():
    print(json.dumps(sys.argv[1:]), flush=True)
    print("to stderr", file=sys.stderr, flush=True)
    for line in sys.stdin:
        write(line.upper())
    sys.exit(7)


def main():
    if len(sys.argv) > 1:
        run_as_program()
    for line in sys.stdin:
        msg = json.loads(line)
        if msg.get("method") == "initialize":
            begin(msg)
        if received:
            received.write(line)
        if msg.get("method") == "ping" and mode != "no-pong":
            send(id=msg["id"], result={})
        if msg.get("method") == "command.run" and mode != "keeps-asking":
            send(id=msg["id"], **config.get("command", {"result": None}))
        if mode == "keeps-asking" and (msg.get("method") == "command.run" or ("result" in msg and msg["id"] > 100)):
            ask_again()
        if msg.get("method") == "shutdown":
            if mode == "ignores-shutdown":
                forever()
            if mode == "stays":
                send(id=msg["id"], result=None)
                forever()
            send(id=msg["id"], result=None)
            if mode != "waits-for-end":
                return
    if received:
        received.write('{"method":"end of input"}\n')


main()
