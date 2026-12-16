#!/usr/bin/env python3
"""Test dcdocker against a real Docker daemon.

Everything it creates is called dcdocker-test-*, and it is removed at the end.
Pruning is tested too, so the script refuses to run if the daemon has any
containers or volumes, or networks other than the built-in ones.
Needs: docker command, tmux, gcc, and the alpine image (pulled if missing).
"""
import io, os, re, subprocess, sys, tarfile, tempfile, time

binary = os.path.abspath(sys.argv[1] if len(sys.argv) > 1 else "./dcdocker")
tmp = tempfile.mkdtemp(prefix="dcdocker-test-")
log = f"{tmp}/stderr"
failed = passed = 0


def sh(*args, ok=True, **kw):
    r = subprocess.run(args, capture_output=True, text=True, **kw)
    if ok and r.returncode:
        sys.exit(f"{' '.join(args)}: {r.stderr}")
    return r.stdout.strip()


def docker(*args, **kw):
    return sh("docker", *args, **kw)


def tmux(*args):
    return sh("tmux", "-L", "dcdocker-real", "-f", "/dev/null", *args, ok=False)


def screen():
    return tmux("capture-pane", "-p", "-t", "t")


def keys(*k):
    tmux("send-keys", "-t", "t", *k)


def text(s):
    tmux("send-keys", "-t", "t", "-l", s)


def check(name, cond, timeout=8.0):
    global failed, passed
    end = time.time() + timeout
    while True:
        s = screen()
        if cond(s):
            passed += 1
            print("ok  ", name)
            return True
        if time.time() > end:
            failed += 1
            print("FAIL", name)
            print(s)
            return False
        time.sleep(0.1)


def has(*words):
    return lambda s: all(w in s for w in words)


def state(name):
    return docker("inspect", "-f", "{{.State.Status}}", f"dcdocker-test-{name}", ok=False)


def select(panel, name):
    keys(panel, "/")
    text(name)
    keys("Enter")
    check(f"select {name}", lambda s: re.search(r"[2-5] \w+ 1(/\d+)? \[" + re.escape(name), s))


def cleanup():
    for kind, rm in (("ps -aq", "rm -f"), ("volume ls -q", "volume rm"), ("network ls -q", "network rm")):
        ids = docker(*kind.split(), "--filter", "name=dcdocker-test").split()
        if ids:
            docker(*rm.split(), *ids, ok=False)
    for tag in ("dcdocker-test-noshell:v1", "dcdocker-test-extra:v1"):
        docker("rmi", "-f", tag, ok=False)


others = docker("ps", "-aq") + docker("volume", "ls", "-q") + docker("network", "ls", "-q", "--filter", "type=custom")
if others:
    sys.exit("The daemon is in use. This test prunes, so it only runs on an empty one.")

try:
    if not docker("images", "-q", "alpine:latest"):
        docker("pull", "-q", "alpine:latest")
    # an image with one static program and no shell
    open(f"{tmp}/s.c", "w").write("#include <unistd.h>\nint main(void){for(;;)sleep(1000);}\n")
    sh("gcc", "-static", "-Os", "-s", "-o", f"{tmp}/s", f"{tmp}/s.c")
    buf = io.BytesIO()
    with tarfile.open(fileobj=buf, mode="w") as t:
        t.add(f"{tmp}/s", "s")
    subprocess.run(["docker", "import", "-", "dcdocker-test-noshell:v1"], input=buf.getvalue(), check=True,
                   capture_output=True)
    docker("tag", "alpine:latest", "dcdocker-test-extra:v1")
    docker("volume", "create", "dcdocker-test-data")
    docker("network", "create", "dcdocker-test-net")

    def run(name, *args, cmd=(), image="alpine"):
        docker("run", "-d", "--name", f"dcdocker-test-{name}", *args, image, *cmd)

    project = ("--label", "com.docker.compose.project=dcdockertest")
    run("web", *project, "-p", "18080:80", "-e", "GREETING=hello ä=ö", "-v", "dcdocker-test-data:/data",
        cmd=("sh", "-c", "trap 'exit 0' TERM; printf '\\033[32mgreen\\033[0m ä€😀\\n'; echo to-stderr >&2; "
             "i=0; while :; do i=$((i+1)); echo tick $i; sleep 0.5; done"))
    run("sick", *project, "--health-cmd", "false", "--health-interval", "1s", "--health-retries", "1",
        cmd=("sleep", "1000"))
    run("burn", "--cpus", "0.5", cmd=("sh", "-c", "while :; do :; done"))
    run("tty", "-t", "-i", cmd=("sh", "-c", "echo hello from tty; exec sh"))
    run("big", cmd=("sh", "-c", "seq -w 1 20000 | sed 's/^/row /'; sleep 1000"))
    run("noshell", image="dcdocker-test-noshell:v1", cmd=("/s",))
    run("failed", cmd=("sh", "-c", "echo last words; exit 3"))
    run("nolog", "--log-driver", "none", cmd=("sleep", "1000"))

    tmux("kill-server")
    tmux("new-session", "-d", "-s", "t", "-x", "140", "-y", "45",
         f"TERM=tmux-256color {binary} 2>{log}; echo exit=$?; sleep 60")

    server = docker("version", "-f", "{{.Server.Version}}")
    check("lists", has("dcdocker-test-web", "dcdocker-test-failed", "alpine:latest", "dcdocker-test-data", "dcdocker-test-net",
                       "2/2 running", "18080>80/tcp", f"Docker {server}"))

    check("usage panel", lambda s: re.search(r"─Usage by CPU─.*\n[^\n]*test-burn +[45]\d\.\d% █+", s), 15)
    mem = int(docker("info", "-f", "{{.MemTotal}}")) / 2 ** 30
    ncpu = docker("info", "-f", "{{.NCPU}}")
    check("usage total", has(f"% of {ncpu}00%", f"of {mem:.1f}GiB"))
    print("     " + "\n     ".join(l[46:] for l in screen().splitlines()[-13:-1]))

    select("2", "test-web")
    check("logs", has("tick 5"))
    keys("Enter", "g")  # the first lines may have scrolled away
    check("logs, both streams", has("green ä€😀", "to-stderr"))
    keys("G", "Escape")
    keys("]")
    check("stats", lambda s: re.search(r"CPU +[\d.]+%  \(\d+ CPUs\)", s) and re.search(r"Memory +\S+iB / \S+iB", s))
    keys("]")
    check("env", has("GREETING=hello ä=ö", "PATH=/usr/local/sbin"))
    keys("]")
    check("config", has("Id: " + docker("inspect", "-f", "{{.Id}}", "dcdocker-test-web")))
    keys("]")
    check("top", has("PID", "CMD", "sh -c trap"))
    keys("]")

    # numbers against "docker stats"
    select("2", "test-burn")
    keys("]")
    check("cpu of a 0.5 CPU container", lambda s: (m := re.search(r"CPU +([\d.]+)%", s)) and 40 < float(m[1]) < 60, 15)
    theirs = docker("stats", "--no-stream", "--format", "{{.MemUsage}}", "dcdocker-test-burn")
    m = re.search(r"Memory +([\d.]+)(\w+) / ([\d.]+\w+)", screen())
    print("     memory: docker says", theirs, "| dcdocker says", m and m[0].split(None, 1)[1])
    n, unit = re.match(r"([\d.]+)(\w+)", theirs).groups()
    to_k = {"KiB": 1, "MiB": 1024}
    check("memory matches", lambda s: m and abs(float(m[1]) * to_k[m[2]] - float(n) * to_k[unit]) < 300)
    keys("[")

    # actions, verified from the daemon
    select("2", "test-web")
    keys("s")
    check("stop", lambda s: state("web") == "exited" and "Exited (0)" in s, 15)
    keys("u")
    check("start", lambda s: state("web") == "running" and "Up " in s)
    check("logs resume", lambda s: (m := re.findall(r"tick (\d+)", s)) and int(m[-1]) < 25 and len(m) > 3, 10)
    keys("p")
    check("pause", lambda s: state("web") == "paused" and "(Paused)" in s)
    keys("p")
    check("unpause", lambda s: state("web") == "running")
    started = docker("inspect", "-f", "{{.State.StartedAt}}", "dcdocker-test-web")
    keys("r")
    check("restart", lambda s: docker("inspect", "-f", "{{.State.StartedAt}}", "dcdocker-test-web") != started, 15)

    # shell
    select("2", "test-tty")
    # The daemon stores whole lines only, so an unfinished prompt is not in the log.
    print("     docker logs:", repr(docker("logs", "dcdocker-test-tty")))
    check("tty logs", lambda s: "hello from tty" in s and ("/ #" in s) == ("/ #" in docker("logs", "dcdocker-test-tty")))
    keys("E")
    check("shell prompt", lambda s: "shell in dcdocker-test-tty" in s and s.rstrip().endswith("#"))
    text("echo $((6*7)) $TERM; stty size; hostname")
    keys("Enter")
    check("shell works", has("42 tmux-256color", "45 140", docker("inspect", "-f", "{{.Config.Hostname}}", "dcdocker-test-tty")))
    tmux("resize-window", "-t", "t", "-x", "120", "-y", "40")
    time.sleep(0.5)
    text("stty size")
    keys("Enter")
    check("shell resize", has("40 120"))
    keys("C-c")
    text("nosuchcommand")
    keys("Enter", "C-d")
    check("back from the shell", has("2 Containers 1/", "hello from tty"))
    check("container survives", lambda s: state("tty") == "running")
    time.sleep(0.5)
    check("no false error", lambda s: "no working" not in s)
    select("2", "test-noshell")
    keys("E")
    check("missing shell is reported", has("noshell"))
    time.sleep(1)
    print("     message:", screen().splitlines()[-1].strip()[:110])
    check("missing shell message", lambda s: re.search(r"no working /bin/sh|shell in dcdocker-test-noshell:", s))

    # special containers
    select("2", "test-big")
    check("big log", has("row 20000", "row 19990"), 15)
    select("2", "test-failed")
    check("exited container", has("last words", "Exited (3)"))
    select("2", "test-nolog")
    time.sleep(3)
    print("     log driver none:", [l for l in screen().splitlines()[1:4]][0][45:])
    select("2", "test-sick")
    check("unhealthy", has("! dcdocker-test-sick"), 15)

    # removal
    select("2", "test-noshell")
    keys("d")
    check("remove question", has("Remove container dcdocker-test-noshell?", "RUNNING"))
    keys("y")
    check("remove running", lambda s: not state("noshell"), 15)
    select("2", "test-tty")
    keys("K", "y")
    check("kill", lambda s: state("tty") == "exited")
    keys("Escape", "b")
    check("prune question", has("Remove all stopped containers?"))
    keys("y")
    check("prune containers", lambda s: not state("tty") and not state("failed") and state("web") == "running")

    select("3", "dcdocker-test-extra")
    check("image config", has("Architecture: amd64"))
    keys("]")
    check("image history", has("ADD alpine-minirootfs"))
    keys("[", "d", "y")
    check("remove one tag only", lambda s: not docker("images", "-q", "dcdocker-test-extra") and docker("images", "-q", "alpine"))
    select("3", "alpine")
    keys("d", "y")
    check("image in use is refused", lambda s: re.search(r"remove alpine:latest: .*(conflict|in use|using)", s))
    check("image still there", lambda s: docker("images", "-q", "alpine"))

    select("4", "dcdocker-test-data")
    check("volume config", has("Mountpoint: /var/lib/docker/volumes/dcdocker-test-data"))
    keys("d", "y")
    check("volume in use is refused", lambda s: "volume is in use" in s)
    keys("b")
    check("volume prune question", has("unused anonymous volumes"))
    keys("y")
    check("named volume survives", lambda s: "prune Volumes: done" in s and "dcdocker-test-data" in docker("volume", "ls", "-q"))
    select("5", "dcdocker-test-net")
    check("network config", has("Driver: bridge"))
    keys("d", "y")
    check("network removed", lambda s: "dcdocker-test-net" not in docker("network", "ls"))

    keys("1")
    check("project", has("dcdocker-test-sick", "dcdocker-test-web", "2/2 running"))
    keys("s")
    check("project stop", lambda s: state("web") == state("sick") == "exited" and "0/2 running" in s, 25)
    keys("u")
    check("project start", lambda s: state("web") == state("sick") == "running" and "2/2 running" in s, 15)

    keys("q")
    check("clean exit", has("exit=0"))
    err = open(log).read()
    if err:
        failed += 1
        print("FAIL stderr:\n" + err[:4000])
finally:
    tmux("kill-server")
    cleanup()

print(f"\n{passed} ok, {failed} FAILED" if failed else f"\nall {passed} checks passed")
sys.exit(bool(failed))
