#!/usr/bin/env python3
"""The shipped OrderEngine's own session clock: each boundary of
--session-schedule comes when the wall clock (UTC) gets there, not before, and
none comes on a Saturday or a Sunday.

OrderEngineItchFeedTest checks the transitions on a test-only build whose clock
stands still. This runs the real binary through the real time: four engines at
once, each with another of the four boundaries at the next full minute, so it
takes about a minute and a half, nearly all of it asleep.

Usage: engine_session_clock.py <path-to-OrderEngine>
Exit 77 (skipped) within a few minutes of midnight UTC, where a schedule around
now would cross into another day.
"""
import json, os, signal, socket, subprocess, sys, tempfile, time
import urllib.error, urllib.request

ENGINE = sys.argv[1]
TOKEN = "test-token-of-this-run"
LATE = 30       # seconds a transition may take on a busy host; its timer ticks once a second
SLACK = 0.5     # the engine reads the wall clock once, at start: a clock step since then
BOOT = 20       # seconds for all four to start and take their orders
_next_port = 27000 + os.getpid() * 50 % 1000


def free_port():   # as engine_standby.py: never a port the kernel hands out
    global _next_port
    while True:
        port, _next_port = _next_port, 27000 + (_next_port + 1 - 27000) % 1000
        with socket.socket() as s:
            try:
                s.bind(("127.0.0.1", port))
                return port
            except OSError:
                pass


class Case:
    """An engine whose boundary number `due` is at minute T of the day."""

    def __init__(self, home, due, name, before, after):
        self.due, self.name, self.before, self.after = due, name, before, after
        self.admin, self.logPath = free_port(), os.path.join(home, name + ".log")
        self.p = None

    def start(self, T):
        times = [T + i - self.due for i in range(4)]
        env = {k: v for k, v in os.environ.items() if not k.startswith("OB_")}
        env.update(OB_ADMIN_TOKEN=TOKEN, OB_CHAOS_INJECT="1", OB_CHAOS_TOKEN=TOKEN)
        self.p = subprocess.Popen(
            [ENGINE, "--symbols", "1", "--port", str(self.admin), "--gateway-port", str(free_port()),
             "--no-journal", "--no-participant-auth", "--no-price-band", "--no-risk-limits",
             "--session-schedule", ",".join("%02d:%02d" % divmod(t, 60) for t in times)],
            stdout=open(self.logPath, "w"), stderr=subprocess.STDOUT, env=env)

    def get(self, path):
        r = urllib.request.Request("http://127.0.0.1:%d%s" % (self.admin, path),
                                   headers={"Authorization": "Bearer " + TOKEN, "X-Chaos-Token": TOKEN})
        try:
            with urllib.request.urlopen(r, timeout=10) as a:
                return json.loads(a.read().decode())
        except (OSError, ValueError):
            return {}

    def state(self):
        return self.get("/auction?symbolId=0").get("tradingState")

    def traded(self):
        return self.get("/book?symbolId=0").get("lastTradeQty")

    def order(self, oid, participant, side):
        return self.get("/chaos/order?orderId=%d&participantId=%d&symbolId=0&side=%d&price=100&qty=5"
                        % (oid, participant, side))


cases = []


def check(ok, what, case=None):
    if ok:
        return
    print("FAIL: " + what)
    if case:
        print(open(case.logPath, errors="replace").read()[-3000:])
    sys.exit(1)


def wait(pred, until, what, case):
    while not pred():
        check(case.p.poll() is None, case.name + ": the engine exited", case)
        check(time.time() < until, case.name + ": " + what, case)
        time.sleep(0.1)


def run(home):
    boundary = (int(time.time() + BOOT) // 60 + 1) * 60
    T = boundary // 60 % 1440
    if not 3 <= T <= 1436:
        print("SKIP: too near midnight UTC")
        return 77
    weekend = time.gmtime(boundary).tm_wday >= 5
    cases.extend([Case(home, 0, "pre-open", "Continuous", "PreOpen"),
                  Case(home, 1, "open", "PreOpen", "Continuous"),
                  Case(home, 2, "closing-auction", "Continuous", "AuctionClose"),
                  Case(home, 3, "close", "AuctionClose", "PostClose")])
    for c in cases:
        if weekend:
            c.before = c.after = "Continuous"   # as a book is made: nobody moves it
        c.start(T)
    for c in cases:
        wait(lambda: c.state() == c.before, boundary - 1, "not %s before its time" % c.before, c)
    # An auction's two orders meet at the boundary that ends it, and no earlier.
    auctions = [] if weekend else [c for c in cases if c.name in ("open", "close")]
    for c in auctions:
        for oid, participant, side in ((1, 1, 0), (2, 2, 1)):
            r = c.order(oid, participant, side)
            check(r.get("accepted") is True, "%s: order %d: %s" % (c.name, oid, r), c)
    check(time.time() < boundary - SLACK, "this host took too long to start four engines")

    while time.time() < boundary - SLACK - 1:
        for c in cases:
            # Asked and answered before the boundary, or it says nothing.
            state, traded = c.state(), c.traded()
            if time.time() < boundary - SLACK:
                check(state == c.before, "%s: %s before its time" % (c.name, state), c)
                check(traded == 0, "%s: a trade before its time" % c.name, c)
        time.sleep(0.5)

    if weekend:
        time.sleep(max(0, boundary + 5 - time.time()))   # five ticks of the scheduler
    for c in cases:
        wait(lambda: c.state() == c.after, boundary + LATE, "not %s by its time" % c.after, c)
    for c in auctions:
        wait(lambda: c.traded() == 5, boundary + LATE, "the auction did not cross", c)
    for c in cases:
        c.p.send_signal(signal.SIGTERM)
    for c in cases:
        check(c.p.wait(timeout=60) == 0, c.name + ": a clean stop", c)
    print("PASS: " + ("a weekend, and no boundary fired" if weekend else "each boundary at its time"))
    return 0


try:
    with tempfile.TemporaryDirectory(prefix="ob_session_clock_") as home:
        code = run(home)
finally:
    for c in cases:
        if c.p and c.p.poll() is None:
            c.p.kill()
            c.p.wait()
sys.exit(code)
