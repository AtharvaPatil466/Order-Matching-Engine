#!/usr/bin/env python3
"""OrderEngine --standby-of on the real binary: while it follows it runs nothing
of its own, and a promotion starts all of it (docs/HighAvailability.md 11,
invariant 6).

StandbyPromoteTest checks the Standby class; this checks what main.cpp opens
around it: the order port, the workers, the expiry timer, the session scheduler
and the ITCH feed. Two nodes on loopback.

Usage: engine_standby.py <path-to-OrderEngine>
"""
import glob, json, os, signal, socket, subprocess, sys, tempfile, threading, time
import urllib.error, urllib.request

ENGINE = sys.argv[1]
TOKEN = "test-token-of-this-run"
WAIT = 60                     # seconds, for anything that must happen


# Below the range the kernel gives to outgoing connections,
# and never one twice: a port the kernel picks can be handed out again, or taken
# by a connection, before the engine opens it.
_next_port = 25000 + os.getpid() * 50 % 2000


def free_port():
    global _next_port
    while True:
        port = _next_port
        _next_port = 25000 + (_next_port + 1 - 25000) % 2000
        with socket.socket() as s:
            try:
                s.bind(("127.0.0.1", port))
                return port
            except OSError:
                pass


class Node:
    def __init__(self, home, name):
        self.dir = os.path.join(home, name)
        os.makedirs(self.dir, exist_ok=True)
        self.name = name
        self.journal = os.path.join(self.dir, "journal.wal")
        self.seq = os.path.join(self.dir, "itch.seq")
        self.orders, self.admin = free_port(), free_port()
        self.p = None

    def start(self, *flags):
        self.logPath = os.path.join(self.dir, "log")
        env = {k: v for k, v in os.environ.items() if not k.startswith("OB_")}
        env.update(OB_ADMIN_TOKEN=TOKEN, OB_NO_PARTICIPANT_AUTH="1", OB_NO_PRICE_BAND="1",
                   OB_NO_RISK_LIMITS="1", OB_CHAOS_INJECT="1", OB_CHAOS_TOKEN=TOKEN)
        self.p = subprocess.Popen(
            [ENGINE, "--symbols", "1", "--port", str(self.admin), "--gateway-port", str(self.orders),
             "--journal", self.journal, "--report-store", self.journal + ".reports",
             "--session-schedule", "00:00,00:01,23:58,23:59",
             "--itch-dest", "127.0.0.1:%d" % free_port(), "--itch-seq-file", self.seq,
             "--cluster-id", "c1", "--node-id", self.name, *flags],
            stdout=open(self.logPath, "w"), stderr=subprocess.STDOUT, env=env)
        return self

    def log(self):
        return open(self.logPath, errors="replace").read()

    def http(self, path, body=None):
        r = urllib.request.Request("http://127.0.0.1:%d%s" % (self.admin, path), data=body,
                                   headers={"Authorization": "Bearer " + TOKEN,
                                            "X-Chaos-Token": TOKEN})
        try:
            with urllib.request.urlopen(r, timeout=20) as a:
                return a.status, a.read().decode()
        except urllib.error.HTTPError as e:
            return e.code, e.read().decode()
        except OSError as e:
            return 0, str(e)

    def replication(self):
        code, text = self.http("/replication")
        return json.loads(text) if code == 200 else {}

    def order(self, oid, side, price, qty, **more):
        q = dict(orderId=oid, participantId=1, symbolId=0, side=side, price=price, qty=qty, **more)
        return json.loads(self.http("/chaos/order?" + "&".join("%s=%s" % i for i in q.items()))[1])

    def takes_orders(self):
        with socket.socket() as s:
            return s.connect_ex(("127.0.0.1", self.orders)) == 0

    def stop(self, sig):
        self.p.send_signal(sig)
        return self.p.wait(WAIT)


def until(what, test, node):
    end = time.monotonic() + WAIT
    while time.monotonic() < end:
        if node.p.poll() is None and test():
            return
        time.sleep(0.05)
    check(False, what + "\n" + node.log()[-3000:])


def check(ok, what):
    if not ok:
        print("FAIL:", what)
        sys.exit(1)


def bytes_of(path):
    with open(path, "rb") as f:
        return f.read()


def main(home):
    # The session below is open all day but for two minutes each side of midnight.
    while not 120 < time.time() % 86400 < 86400 - 300:
        time.sleep(1)
    link = free_port()
    a = Node(home, "node-a").start("--replicate-listen", "127.0.0.1:%d" % link)
    nodes.append(a)
    follow = ("--standby-of", "127.0.0.1:%d" % link)
    until("the primary is ready", lambda: a.http("/readyz")[0] == 200, a)
    b = Node(home, "node-b").start(*follow)
    nodes.append(b)
    until("the standby follows", lambda: b.replication().get("connected"), b)

    expiry = time.time_ns() + 4_000_000_000
    check(a.order(1, 0, 100, 5)["accepted"], "an order on the primary")
    check(a.order(2, 0, 90, 5, tif=1, expiryTime=expiry)["accepted"], "one that expires")
    until("the standby has both", lambda: '90' in b.http("/book?symbolId=0")[1], b)

    # ── Following ──
    code, text = b.http("/readyz")
    check(code == 503 and "standby" in text, "/readyz of a standby: %s %s" % (code, text))
    a.p.send_signal(signal.SIGSTOP)      # silent from here: what changes on b is b's own
    check(time.time_ns() < expiry, "this machine is too slow for the expiry check")
    before = bytes_of(b.journal)
    check(not b.takes_orders(), "a standby's order port is open")
    refused = b.order(3, 0, 80, 5)
    check(refused.get("enabled") and not refused["accepted"], "a standby took an order: %s" % refused)
    while time.time_ns() < expiry + 1_500_000_000:
        time.sleep(0.05)
    check('90' in b.http("/book?symbolId=0")[1], "a standby expired an order by its own clock")
    check(bytes_of(b.journal) == before, "a standby wrote to its journal")
    check(not glob.glob(b.seq + "*"), "a standby opened its ITCH feed")
    for line in ("Starting async mode", "Scheduler on", "[ITCH]", "[MarketData]", "listening on"):
        check(line not in b.log(), "a standby's log says: " + line)

    # ── Stopped and started as what it is not ──
    check(b.stop(signal.SIGTERM) == 0, "a standby stops cleanly:\n" + b.log()[-2000:])
    check(bytes_of(b.journal) == before, "a standby wrote to its journal as it stopped")
    b.start("--replicate-listen", "127.0.0.1:0")
    check(b.p.wait(WAIT) == 1 and "is a standby's" in b.log(), "it started as a primary")
    check(bytes_of(b.journal) == before, "and wrote to its journal")

    # ── Promotion: its order port is taken at first ──
    # /readyz is answered beside the promotion, not after it, so it is asked
    # throughout: "standby" until the node is the primary and serves, then 200.
    a.stop(signal.SIGKILL)
    b.start(*follow)
    until("the standby is up", lambda: b.replication().get("role") == "standby", b)
    seen, promoted = [], threading.Event()

    def probe():
        while not promoted.is_set() or seen[-1][0] != 200 and len(seen) < 100000:
            seen.append(b.http("/readyz"))

    prober = threading.Thread(target=probe, daemon=True)
    prober.start()
    with socket.socket() as squatter:
        squatter.bind(("127.0.0.1", b.orders))
        squatter.listen()
        code, text = b.http("/promote", b"old primary is dead")
        check(code == 500 and "gateway" in text, "promoted without a port: %s %s" % (code, text))
        code, text = b.http("/readyz")
        check(code == 503, "ready without a port")
    code, text = b.http("/promote", b"old primary is dead")
    check(code == 200 and '"term":2' in text, "asked again: %s %s" % (code, text))
    check(b.http("/readyz")[0] == 200 and b.takes_orders(), "it serves")
    promoted.set()
    prober.join(WAIT)
    first = next((i for i, (status, _) in enumerate(seen) if status == 200), len(seen))
    check(all(status == 503 and "standby" in body for status, body in seen[:first]) and
          first < len(seen) and all(status == 200 for status, _ in seen[first:]),
          "/readyz during the promotion: %s" % sorted(set(seen)))
    check(b.replication()["role"] == "primary", "and says it is the primary")
    until("its own timer expires the order", lambda: '90' not in b.http("/book?symbolId=0")[1], b)
    for line in ("Starting async mode", "Scheduler on", "[ITCH] Publishing", "Ready for traffic"):
        check(b.log().count(line) == 1, "started once at the promotion: " + line + "\n" + b.log())
    check(b.order(4, 0, 80, 5)["accepted"], "it takes orders")
    check(b.stop(signal.SIGTERM) == 0, "it stops cleanly:\n" + b.log()[-2000:])
    b.start()
    check(b.p.wait(WAIT) == 1 and "replicate-listen" in b.log(), "ids without a role are refused")
    b.start("--replicate-listen", "127.0.0.1:0")
    until("it restarts as the primary of term 2", lambda: b.replication().get("term") == 2, b)
    check('80' in b.http("/book?symbolId=0")[1], "with its orders")
    check("session OB000002" in b.log() and glob.glob(b.seq + "*") == [b.seq + ".OB000002"],
          "its feed goes on in term 2's session: %s\n%s" % (glob.glob(b.seq + "*"), b.log()[-2000:]))
    print("PASS: a standby opens and writes nothing of its own, and all of it once at promotion")


nodes = []
with tempfile.TemporaryDirectory(prefix="ob_standby_") as tmp:
    try:
        main(tmp)
    finally:
        for n in nodes:
            if n.p.poll() is None:
                n.p.kill()
                n.p.wait()
