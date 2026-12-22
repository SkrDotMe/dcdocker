#!/usr/bin/env python3
"""End-to-end tests: dcdocker runs in tmux against mock_docker.py."""
import os, re, subprocess, sys, tempfile, time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import mock_docker

binary = os.path.abspath(sys.argv[1] if len(sys.argv) > 1 else "./dcdocker")
tmp = tempfile.mkdtemp(prefix="dcdocker-test-")
sock = f"{tmp}/docker.sock"
log = f"{tmp}/stderr"
server = mock_docker.serve(sock)
world = server.world
failed = 0


def tmux(*args):
    return subprocess.run(["tmux", "-L", "dcdocker-test", "-f", "/dev/null", *args],
                          capture_output=True, text=True).stdout


def screen():
    return tmux("capture-pane", "-p", "-t", "t")


def keys(*k):
    tmux("send-keys", "-t", "t", *k)


def text(s):
    tmux("send-keys", "-t", "t", "-l", s)


def check(name, cond, timeout=6.0):
    """Wait until cond(screen) holds."""
    global failed
    end = time.time() + timeout
    while True:
        s = screen()
        if cond(s):
            print("ok  ", name)
            return True
        if time.time() > end:
            failed += 1
            print("FAIL", name)
            print(s)
            return False
        time.sleep(0.05)


def has(*words):
    return lambda s: all(w in s for w in words)


def called(method, path):
    return lambda s: any(m == method and p == path for m, p in world.calls)


def cid(name):
    return next(c["id"] for c in world.containers if c["name"] == name)


def select(name):
    """Filter to one container, so that the selection is unambiguous."""
    keys("2", "/")
    text(name)
    keys("Enter")
    check(f"select {name}", lambda s: f"Containers 1/" in s and f"{name}: " in s)


def usage_rows(s):
    """The container names in the usage panel, from top to bottom."""
    lines = s.splitlines()
    top = next((i for i, l in enumerate(lines) if "─Usage by" in l), None)
    if top is None:
        return []
    col = lines[top].index("─Usage by")
    return [l[col:].split()[0] for l in lines[top + 1:-2] if l[col:].split()]


tmux("kill-server")
tmux("new-session", "-d", "-s", "t", "-x", "130", "-y", "40",
     f"env -u XDG_CONFIG_HOME -u NO_COLOR HOME={tmp} TERM=tmux-256color COLORTERM=truecolor {binary} -H {sock} 2>{log}; echo exit=$?; sleep 60")

check("lists", has("shop-web-1", "shop-db-1", "old-job", "nginx:latest", "ghcr.io/acme/app:v1",
                   "<none> 222222222222", "shop_data", "shop_default", "2/2 running", "8080>80/tcp", "99.1-mock"))
check("port shown once", lambda s: s.count("8080>80/tcp") == 1)

# usage panel
check("usage panel, by CPU", lambda s: usage_rows(s) == ["shop-db-1", "noshell", "shop-web-1", "ttybox"]
      or usage_rows(s) == ["shop-db-1", "shop-web-1", "noshell", "ttybox"], 2)
world.load["ttybox"] = (8, 700)
lists = world.lists
check("order follows the load without listing", lambda s: usage_rows(s)[:1] == ["ttybox"] and world.lists - lists <= 1, 4.5)
world.load["ttybox"] = (0.1, 700)
check("usage numbers", lambda s: re.search(r"shop-db-1 +100\.0% █+ +\d+MiB █", s) and re.search(r"ttybox +2\.5% \S+ +7\d\dMiB █+", s))
check("usage total", lambda s: re.search(r"total 15[23]% of 400%, [\d.]+(MiB|GiB) of 8\.0GiB", s))
keys("m")
check("usage panel, by memory", lambda s: "Usage by memory" in s and usage_rows(s)[:2] == ["ttybox", "shop-db-1"])
row, line = next((i, l) for i, l in enumerate(screen().splitlines()) if re.search(r"ttybox +2\.5%", l))
text(f"\x1b[<0;{line.index('ttybox', 45) + 1};{row + 1}M")
check("click selects the container", has("ttybox: Up", "login:"))
keys("m")
check("usage panel hidden", lambda s: "Usage by" not in s and world.stats_streams == 0)
keys("m")
check("usage panel back", lambda s: "Usage by CPU" in s and len(usage_rows(s)) == 4 and world.stats_streams == 4)

# logs
select("shop-web-1")
check("framed logs", has("shop-web-1 generation 0", "red plain orange ä€😀 end", "progress done", "tick 3"))
check("escapes are neutralised", has("evil still one line"))
check("title is untouched", lambda s: "HACKED" not in tmux("display-message", "-p", "-t", "t", "#{pane_title}"))
check("carriage return", lambda s: "progress 99%" not in s)
check("tabs", lambda s: re.search(r"a       b       c", s))
check("long lines wrap", lambda s: "W<" in s or re.search(r"│<\s", s))
keys("Enter", "g")
check("scrolling stops following", lambda s: "following" not in s)
keys("G")
check("G follows again", lambda s: re.search(r"tick \d\d", s))
keys("Escape")

# tabs
keys("]")
check("stats", has("25.00%  (4 CPUs)", "1.5kB in / 2.5MB out", "Processes  7", "█"))
check("memory without cache", lambda s: re.search(r"\d\d\.\dMiB / 1\.0GiB", s))
keys("]")
check("env", has("PATH=/usr/bin", "GREETING=hello ä=ö", "EMPTY="))
keys("]")
check("config", has("Status: running", "OOMKilled: false", "Mounts: []", "line1\\nline2 ☃ 😀"))
keys("]")
check("top", has("UID       PID  CMD", "www-data  29   nginx: worker"))
keys("]")
check("tabs wrap around", has("generation 0"))

# actions
keys("s")
check("stop", lambda s: called("POST", f"/containers/{cid('shop-web-1')}/stop")(s) and "Exited (137)" in s)
check("project count", has("1/2 running"))
check("stopped container leaves the usage panel", lambda s: "shop-web-1" not in usage_rows(s) and len(usage_rows(s)) == 3)
keys("u")
check("logs reconnect after start", has("generation 2", "tick 2"), 10)
keys("p")
check("pause", has("(Paused)"))
keys("p")
check("unpause", lambda s: "(Paused)" not in s)

# remove: a key other than y cancels, and the question names the target
keys("d")
check("confirm remove", has("Remove container shop-web-1?", "RUNNING"))
keys("n")
check("cancelled", lambda s: "Confirm" not in s and not any(m == "DELETE" for m, _ in world.calls))
select("old-job")
gone = cid("old-job")
keys("d")
check("confirm stopped", lambda s: "Remove container old-job?" in s and "RUNNING" not in s)
keys("y")
check("remove", lambda s: called("DELETE", f"/containers/{gone}")(s) and "old-job: done" in s)
keys("Escape")
check("filter cleared", has("shop-web-1", "ttybox"))

# pasted text must not act as commands
before = len(world.calls)
tmux("set-buffer", "sdyby")
tmux("paste-buffer", "-p", "-t", "t")
time.sleep(0.5)
check("paste is ignored", lambda s: len(world.calls) == before and "Confirm" not in s)

# TTY container: no framing, unfinished prompt visible
select("ttybox")
check("tty logs", has("ttybox generation 0", "login:"))

# shell
keys("E")
check("shell prompt", has("shell in ttybox", "mock$"))
text("echo $((6*7)) $TERM; stty size")
keys("Enter")
check("shell output", has("42 tmux-256color", "40 130"))
tmux("resize-window", "-t", "t", "-x", "110", "-y", "35")
time.sleep(0.5)
text("stty size")
keys("Enter")
check("shell resize", has("35 110"))
text("nosuchcommand; exit")
keys("Enter")
check("back from the shell", has("Containers 1/", "login:"))
time.sleep(0.3)
check("no false error", lambda s: "no working" not in s)
select("noshell")
keys("E")
check("missing shell", has("noshell has no working /bin/sh"))

# big log: 20 000 lines
select("shop-db-1")
check("big log", has("row 0019999"), 20)
keys("Enter", "g")
check("old lines are dropped", lambda s: "row 00" in s and "row 0000001" not in s)
keys("Escape")

# other panels
keys("3")
check("image config", has("Arch: amd64", "Name: ghcr.io/acme/app:v1"))
keys("]")
check("image history", has("78.0MB", "#(nop) ADD  file"))
keys("d", "y")
check("daemon errors are shown", has("conflict: ghcr.io/acme/app:v1 is being used"))
keys("4", "d")
check("volume warning", has("Remove volume cache? Its data will be lost."))
keys("y")
check("volume removed", lambda s: world.volumes == ["shop_data"] and "Volumes 1 " in s)
keys("b")
check("prune question", has("unused anonymous volumes"))
keys("y")
check("prune", has("12.3MB freed"))
keys("5")
check("network", has("Internal: false", "Options: {}"))

# whole project
keys("1")
check("project view", has("running     shop-db-1", "running     shop-web-1"))
keys("r")
check("project restart", lambda s: all(called("POST", f"/containers/{cid(n)}/restart")(s)
                                       for n in ("shop-web-1", "shop-db-1")))

# mouse: click on the Networks panel title row
keys("2", "Escape")
row = next(i for i, l in enumerate(screen().splitlines()) if "5 Networks" in l)
text(f"\x1b[<0;5;{row + 3}M")
check("mouse click", has("Name: shop_default"))

# window sizes
for x, y in ((75, 23), (80, 24), (60, 15), (41, 10), (30, 5), (200, 60)):
    tmux("resize-window", "-t", "t", "-x", str(x), "-y", str(y))
    check(f"usage panel at {x}x{y}", lambda s: ("Usage by" in s) == (x >= 75 and y >= 23))
    check(f"size {x}x{y}", lambda s: ("too small" in s) if x < 40 else ("Networks" in s and "Confirm" not in s))
keys("?")
check("help", has("open a shell in the container"))
keys("x")

# changes come from the event stream, not from polling
time.sleep(1.5)
lists = world.lists
for _ in range(50):
    world.emit("container", "exec_start: /bin/check", "exec_die", "top")
time.sleep(3)
check("no needless polling", lambda s: world.lists - lists <= 1, 0)
gone = world.containers.pop(2)  # no request to the daemon, only an event
world.emit("container", "destroy")
check("an event updates the list at once", lambda s: f" {gone['name']} " not in s, 1)
world.containers.insert(2, gone)
world.emit("container", "create")
check("and again", lambda s: gone["name"] in s, 1)
time.sleep(1)
lists = world.lists
for _ in range(300):
    world.emit("container", "start")
    time.sleep(0.003)
time.sleep(1.5)
check("bursts of events are joined", lambda s: 1 <= world.lists - lists <= 5, 0)

# more containers than rows
world.containers += [mock_docker.container(f"{i:08x}", f"extra-{i:02}", "alpine", "running", "Up 1 second") for i in range(40)]
check("many containers", lambda s: re.search(r"\+ \d\d more +\d+\.\d%|\+ \d\d more +\d+%", s) and world.stats_streams >= 44, 12)
del world.containers[-40:]
check("and gone again", lambda s: "more" not in s and world.stats_streams <= 5, 12)

# themes
def colors(*codes):
    return lambda _: all(c in tmux("capture-pane", "-e", "-p", "-t", "t") for c in codes)


def config(program):
    try:
        return open(f"{tmp}/.config/{program}/config").read()
    except FileNotFoundError:
        return None


NORD = "48;2;46;52;64"
check("no theme at first", lambda s: not colors("48;2;")(s))
keys("t", "Down", "Down")
check("the theme shows at once", lambda s: "Theme: nord" in s and colors(NORD)(s))
keys("Escape")
check("Esc brings the old one back", lambda s: "Theme:" not in s and not colors("48;2;")(s))
keys("t", "Down", "Down", "Enter")
check("the theme is saved", lambda s: "Theme nord, saved" in s and config("dcdocker") == "theme = nord\n")
check("nothing is shared unasked", lambda s: config("dc") is None)
os.makedirs(f"{tmp}/.config/dc")
os.remove(f"{tmp}/.config/dcdocker/config")
open(f"{tmp}/.config/dc/config", "w").write("theme = nord\n")
keys("t", "Up", "Enter")
check("saved for all", lambda s: "saved for all" in s and config("dc") == "theme = midnight\n" and config("dcdocker") is None)
keys("F1")
check("F1 is help", has("choose a colour theme"))
keys("Escape")

# the daemon goes away and comes back
keys("2")
check("log before", has("row 0019999"))
server.closing = True
server.shutdown()
server.server_close()
os.unlink(sock)
check("daemon gone", has("No such file or directory"), 8)
server = mock_docker.serve(sock)
check("daemon back, logs resume", lambda s: "old-job" in s and "row 0019999" in s and "connection closed" not in s
      and "No such file" not in s, 15)

# a daemon without events: fall back to polling
server.closing = True
server.shutdown()
server.server_close()
os.unlink(sock)
check("daemon gone again", has("No such file or directory"), 8)
server = mock_docker.serve(sock, events=False)
world = server.world
check("polling works", lambda s: "old-job" in s and "No such file" not in s and world.lists >= 2, 15)
del world.containers[2]
check("polling notices changes", lambda s: "old-job" not in s, 4)

keys("q")
check("clean exit", has("exit=0"))
err = open(log).read()
if err:
    failed += 1
    print("FAIL sanitizer or stderr output:\n" + err[:4000])
tmux("kill-server")
print("\n%s" % ("all tests passed" if not failed else f"{failed} FAILED"))
sys.exit(bool(failed))
