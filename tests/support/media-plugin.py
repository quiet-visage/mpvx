# Reads the playing video and adds subtitles to it, as a tool that looks for subtitles by checksum
# would (tests/test_plugin_media_access.cpp). Writes what happened to <state>/result.
import base64, hashlib, json, pathlib, sys

PIECE = 1 << 20
SUBTITLES = "1\n00:00:00,500 --> 00:00:02,000\nHello\n"
asked = {}  # request ID -> what to do with the reply
state = None


def ask(then, method, **params):
    number = len(asked) + 1
    asked[number] = then
    print(json.dumps({"jsonrpc": "2.0", "id": number, "method": method, "params": params}), flush=True)


def note(text):
    with open(state / "result", "a") as f:
        f.write(text + "\n")


class Checksum:
    def __init__(self, load):
        self.load, self.hash, self.offset = load, hashlib.sha256(), 0
        self.next()

    def next(self):
        ask(self.piece, "player.read", load=self.load, offset=self.offset, length=PIECE)

    def piece(self, reply):
        data = base64.b64decode(reply["result"]["data"])
        if data:
            self.hash.update(data)
            self.offset += len(data)
            return self.next()
        note(f"{self.hash.hexdigest()} {self.offset}")
        ask(self.added, "player.add_subtitles", load=self.load, title="English", language="eng", format="srt", text=SUBTITLES, select=True)

    def added(self, reply):
        note("added" if reply.get("result", 0) is None else json.dumps(reply))
        ask(lambda r: note(str(r["error"]["code"])), "player.read", load=self.load + 1, offset=0, length=1)


for line in sys.stdin:
    message = json.loads(line)
    method = message.get("method")
    if method is None:
        asked[message["id"]](message)
    elif method == "initialize":
        state = pathlib.Path(message["params"]["paths"]["state"])
        print(json.dumps({"jsonrpc": "2.0", "id": message["id"], "result": {"protocol": 1, "subscribe": ["player.file"]}}), flush=True)
    elif method == "player.file" and message["params"].get("load"):
        Checksum(message["params"]["load"])
    elif method == "shutdown":
        print(json.dumps({"jsonrpc": "2.0", "id": message["id"], "result": None}), flush=True)
        break
