#!/usr/bin/env python3
"""A stand-in for the Docker daemon: enough of the Engine API to test dcdocker.

Run directly to try the interface by hand:
    python3 tests/mock_docker.py /tmp/mock.sock &
    ./dcdocker -H /tmp/mock.sock
"""
import fcntl, json, os, pty, select, signal, socketserver, struct, sys, termios
import threading, time
from urllib.parse import parse_qs, unquote, urlsplit


def container(cid, name, image, state, status, project="", ports=(), tty=False):
    return dict(id=cid * 8, name=name, image=image, state=state, status=status,
                project=project, ports=list(ports), tty=tty, gen=0)


class World:
    def __init__(self):
        self.lock = threading.RLock()
        self.calls = []
        self.execs = {}
        self.stats_streams = 0
        self.events = []
        self.events_enabled = True
        self.lists = 0  # how many times containers have been listed
        self.load = {"shop-db-1": (4, 100), "ttybox": (0.1, 700)}  # CPU factor, extra MiB
        p80 = [dict(IP=ip, PrivatePort=80, PublicPort=8080, Type="tcp") for ip in ("0.0.0.0", "::")]
        self.containers = [
            container("aaaa1111", "shop-web-1", "nginx:1.27", "running", "Up 3 minutes (healthy)", "shop", p80),
            container("bbbb2222", "shop-db-1", "postgres:17", "running", "Up 3 minutes (unhealthy)", "shop"),
            container("cccc3333", "old-job", "busybox", "exited", "Exited (1) 2 days ago"),
            container("dddd4444", "ttybox", "alpine", "running", "Up 1 second", tty=True),
            container("eeee5555", "noshell", "scratch", "running", "Up 1 second"),
        ]
        self.images = [
            dict(Id="sha256:" + "1" * 64, RepoTags=["nginx:1.27", "nginx:latest"], Size=192_000_000),
            dict(Id="sha256:" + "2" * 64, RepoTags=None, Size=5_000),
            dict(Id="sha256:" + "3" * 64, RepoTags=["ghcr.io/acme/app:v1"], Size=1_230_000_000),
        ]
        self.volumes = ["shop_data", "cache"]
        self.networks = ["bridge", "shop_default"]

    def emit(self, kind, *actions):
        self.events += [json.dumps(dict(Type=kind, Action=a)).encode() + b"\n" for a in actions]

    def find(self, cid):
        return next((c for c in self.containers if c["id"] == cid), None)


class Handler(socketserver.StreamRequestHandler):
    def start(self, status, headers=()):
        self.wfile.write((f"HTTP/1.1 {status} X\r\nApi-Version: 1.51\r\n" +
                          "".join(f"{h}\r\n" for h in headers) + "\r\n").encode())

    def reply(self, obj, status=200):
        body = b"" if obj is None else json.dumps(obj).encode()
        if status == 204:
            return self.start(204)
        if len(body) < 1500:
            self.start(status, [f"Content-Length: {len(body)}"])
            self.wfile.write(body)
        else:
            self.start(status, ["Transfer-Encoding: chunked"])
            for i in range(0, len(body), 700):
                self.chunk(body[i:i + 700])
            self.chunk(b"")

    def chunk(self, data):
        self.wfile.write(b"%x\r\n" % len(data) + data + b"\r\n")
        self.wfile.flush()

    def handle(self):
        try:
            self.handle_request()
        except (BrokenPipeError, ConnectionResetError):
            pass

    def handle_request(self):
        line = self.rfile.readline().decode().split()
        if not line:
            return
        size = 0
        while (h := self.rfile.readline().strip()):
            k, v = h.decode().split(":", 1)
            if k.lower() == "content-length":
                size = int(v)
        body = json.loads(self.rfile.read(size)) if size else None
        url = urlsplit(line[1])
        q = {k: v[0] for k, v in parse_qs(url.query).items()}
        w = self.server.world
        if line[0] != "GET":
            w.calls.append((line[0], line[1]))
        self.route(w, line[0], unquote(url.path).strip("/").split("/"), q, body)

    def route(self, w, method, p, q, body):
        if p == ["version"]:
            return self.reply(dict(Version="99.1-mock", ApiVersion="1.51"))
        if p == ["info"]:
            return self.reply(dict(NCPU=4, MemTotal=8 << 30))
        if p == ["events"]:
            return self.events(w)
        if p == ["containers", "json"]:
            w.lists += 1
            return self.reply([dict(Id=c["id"], Names=["/" + c["name"]], Image=c["image"], State=c["state"],
                                    Status=c["status"], Ports=c["ports"],
                                    Labels={"com.docker.compose.project": c["project"]} if c["project"] else {})
                               for c in w.containers])
        if p == ["images", "json"]:
            return self.reply(w.images)
        if p == ["volumes"] and method == "GET":
            return self.reply(dict(Volumes=[dict(Name=v, Driver="local") for v in w.volumes] or None))
        if p == ["networks"] and method == "GET":
            return self.reply([dict(Name=n, Id=n * 3, Driver="bridge") for n in w.networks])
        if p[-1] == "prune":
            return self.reply(dict(SpaceReclaimed=12_300_000))
        if p[0] == "containers":
            c = w.find(p[1])
            if not c:
                return self.reply(dict(message=f"No such container: {p[1]}"), 404)
            return self.container(w, c, method, p[2] if len(p) > 2 else "", q, body)
        if p[0] == "exec":
            return self.exec_(w, p[1], p[2], q)
        if p[0] == "images":
            name = "/".join(p[1:])
            if method == "DELETE":
                return self.reply(dict(message=f"conflict: {name} is being used"), 409)
            if p[-1] == "history":
                return self.reply([dict(Size=78_000_000, CreatedBy="/bin/sh -c #(nop) ADD\n\tfile")])
            return self.reply(dict(Id=w.images[0]["Id"], Arch="amd64", Name=name[:-5]))
        if p[0] == "volumes":
            if method == "DELETE":
                w.volumes.remove(p[1])
                w.emit("volume", "destroy")
                return self.reply(None, 204)
            return self.reply(dict(Name=p[1], Mountpoint="/var/lib/x"))
        if p[0] == "networks":
            return self.reply(dict(Name=p[1], Internal=False, Options={}))
        self.reply(dict(message="page not found"), 404)

    def container(self, w, c, method, what, q, body):
        if method == "DELETE":
            if c["state"] == "running" and "force" not in q:
                return self.reply(dict(message="container is running"), 409)
            w.containers.remove(c)
            w.emit("container", "destroy")
            return self.reply(None, 204)
        if what == "json":
            return self.reply(dict(Id=c["id"], Config=dict(
                Tty=c["tty"], Env=["PATH=/usr/bin", "GREETING=hello ä=ö", "EMPTY="]),
                State=dict(Status=c["state"], Pid=42, OOMKilled=False), Mounts=[],
                Args=["-c", "line1\nline2 ☃ \U0001F600"]))
        if what == "logs":
            return self.logs(c)
        if what == "stats":
            with w.lock:
                w.stats_streams += 1
            try:
                return self.stats(c, w)
            finally:
                with w.lock:
                    w.stats_streams -= 1
        if what == "top":
            return self.reply(dict(Titles=["UID", "PID", "CMD"],
                                   Processes=[["root", "1", "nginx: master"], ["www-data", "29", "nginx: worker"]]))
        if what == "exec":
            assert body["Tty"] and body["Cmd"][0] == "/bin/sh"
            eid = f"exec{len(w.execs)}"
            w.execs[eid] = dict(c=c, env=body["Env"], fd=None, code=None)
            return self.reply(dict(Id=eid), 201)
        new = dict(start="running", stop="exited", restart="running", kill="exited",
                   pause="paused", unpause="running").get(what)
        if not new:
            return self.reply(dict(message="page not found"), 404)
        if what == "stop":
            time.sleep(0.3)
        c["state"] = new
        c["gen"] += 1
        c["status"] = {"running": "Up 1 second", "paused": "Up 1 minute (Paused)"}.get(new, "Exited (137) 1 second ago")
        w.emit("container", *{"restart": ["die", "stop", "start", "restart"], "stop": ["die", "stop"]}.get(what, [what]))
        self.reply(None, 204)

    def events(self, w):
        if not w.events_enabled:
            return self.reply(dict(message="events are not available"), 500)
        self.start(200, ["Transfer-Encoding: chunked"])
        n = len(w.events)
        while not self.server.closing:
            while n < len(w.events):
                self.chunk(w.events[n])
                n += 1
            time.sleep(0.02)

    def logs(self, c):
        self.start(200, ["Transfer-Encoding: chunked"])
        gen = c["gen"]

        def out(data, stream=1):
            if isinstance(data, str):
                data = data.encode()
            if not c["tty"]:
                data = struct.pack(">BxxxI", stream, len(data)) + data
            # Split in awkward places: inside frame headers and characters.
            for i in range(0, len(data), 5):
                self.chunk(data[i:i + 5])

        out(f"{c['name']} generation {gen}\n")
        out("\x1b[31mred\x1b[0m plain \x1b[38;5;208morange\x1b[0m ä€😀 end\r\n")
        out("evil \x1b]0;HACKED\x07\x1b[2J\x1b[5;5Hstill one line\n", 2)
        out("progress 10%\rprogress 99%\rprogress done\n")
        out("a\tb\tc\n")
        out("W" * 300 + "<\n")
        if c["tty"]:
            out("login: ")
        if c["name"] == "shop-db-1":
            for i in range(2000):
                self.chunk(b"".join(struct.pack(">BxxxI", 1, 12) + b"row %07d\n" % (i * 10 + k) for k in range(10)))
        n = 0
        while c["state"] in ("running", "paused") and c["gen"] == gen:
            time.sleep(0.2)
            n += 1
            if not c["tty"] and c["name"] != "shop-db-1":
                out(f"tick {n}\n")
        self.chunk(b"")

    def stats(self, c, w):
        self.start(200, ["Transfer-Encoding: chunked"])
        total = system = 10 ** 15
        n = 0
        while c["state"] in ("running", "paused"):
            n += 1
            cpu, mem = w.load.get(c["name"], (1, 0))
            total += int(cpu * 25 * 10 ** 7) if c["state"] == "running" else 0
            system += 4 * 10 ** 9
            self.chunk(json.dumps(dict(
                cpu_stats=dict(cpu_usage=dict(total_usage=total), system_cpu_usage=system, online_cpus=4),
                memory_stats=dict(usage=(100 + mem + n % 50) << 20, limit=1 << 30, stats=dict(inactive_file=50 << 20)),
                networks=dict(eth0=dict(rx_bytes=1500, tx_bytes=2_500_000)),
                blkio_stats=dict(io_service_bytes_recursive=None), pids_stats=dict(current=7))).encode() + b"\n")
            time.sleep(0.2)
        self.chunk(b"")

    def exec_(self, w, eid, what, q):
        e = w.execs[eid]
        if what == "json":
            return self.reply(dict(ExitCode=e["code"]))
        if what == "resize":
            if e["fd"] is not None:
                fcntl.ioctl(e["fd"], termios.TIOCSWINSZ, struct.pack("HHHH", int(q["h"]), int(q["w"]), 0, 0))
            return self.reply(None, 201)
        sock = self.connection
        self.start(101, ["Content-Type: application/vnd.docker.raw-stream", "Connection: Upgrade", "Upgrade: tcp"])
        if e["c"]["name"] == "noshell":
            self.wfile.write(b"OCI runtime exec failed: no such file\r\n")
            e["code"] = 127
            return
        pid, fd = pty.fork()
        if pid == 0:
            env = dict(v.split("=", 1) for v in e["env"])
            os.execve("/bin/sh", ["sh"], dict(env, PS1="mock$ ", PATH="/usr/bin:/bin"))
        e["fd"] = fd
        try:
            while True:
                r, _, _ = select.select([sock, fd], [], [])
                if fd in r:
                    sock.sendall(os.read(fd, 4096))
                if sock in r:
                    data = sock.recv(4096)
                    if not data:
                        break
                    os.write(fd, data)
        except OSError:
            pass
        e["fd"] = None
        os.close(fd)
        e["code"] = os.waitstatus_to_exitcode(os.waitpid(pid, 0)[1])


class Server(socketserver.ThreadingUnixStreamServer):
    daemon_threads = True
    closing = False
    request_queue_size = 64


def serve(path, events=True):
    if os.path.exists(path):
        os.unlink(path)
    s = Server(path, Handler)
    s.world = World()
    s.world.events_enabled = events
    threading.Thread(target=s.serve_forever, daemon=True).start()
    return s


if __name__ == "__main__":
    serve(sys.argv[1] if len(sys.argv) > 1 else "/tmp/mock-docker.sock")
    signal.pause()
