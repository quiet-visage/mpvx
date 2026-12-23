# Runs inside the sandbox. Prints what is wrong; exit code 0 if nothing is.
import os, socket, sys

network, home = sys.argv[1] == "network", sys.argv[2]
wrong = []

def check(ok, what):
    if not ok:
        wrong.append(what)

check(not os.path.exists(home), f"{home} is visible")
check(not os.path.exists("/etc/passwd"), "/etc/passwd is visible")
# Below /run: the plugin's own folder, and the one that holds the file /etc/resolv.conf points to.
resolver = os.path.dirname(os.path.realpath("/etc/resolv.conf"))
for folder, inside, _ in os.walk("/run"):
    if folder.startswith("/run/mpvx-plugin") or folder.startswith(resolver):
        continue
    other = [d for d in inside if f"{folder}/{d}" != "/run/mpvx-plugin" and not f"{resolver}/".startswith(f"{folder}/{d}/")]
    check(not other, f"{folder} holds {other}")
check(set(os.listdir("/proc/self/fd")) <= {"0", "1", "2", "3"}, "open files were inherited")
check(len([p for p in os.listdir("/proc") if p.isdigit()]) <= 3, "other processes are visible")
for folder, writable in {"/plugin": False, "/usr": False, "/state": True, "/cache": True, os.environ["XDG_RUNTIME_DIR"]: True}.items():
    try:
        open(f"{folder}/mpvx-check", "w").close()
        check(writable, f"{folder} can be written")
    except OSError as e:
        check(not writable, f"{folder} can't be written: {e}")
try:
    address = socket.getaddrinfo("example.com", 443, type=socket.SOCK_STREAM)[0]
    with socket.socket(address[0], socket.SOCK_STREAM) as s:
        s.settimeout(10)
        s.connect(address[4])
    check(network, "the internet can be reached")
except OSError as e:
    check(not network, f"the internet can't be reached: {e}")
print("; ".join(wrong) or "home, processes and files are hidden; the network is " + ("on" if network else "off"))
sys.exit(1 if wrong else 0)
