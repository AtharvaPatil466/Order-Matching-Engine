#!/usr/bin/env python3
"""docs/Runbook.md §10's quorum procedures, done on real nodes on this machine.

  quorum_rehearsal.py ENGINE [WORK_DIR]

In this order, with one order book that has to survive all of it:
  1. a phase 1 pair becomes a quorum of three (node-c a witness)
  2. a planned promotion: the primary is stopped, the other engine promoted
  3. the quorum is lost: orders wait, /readyz says no_quorum; one node back, and
     the waiting order is acknowledged
  4. the witness's disk is lost: a node put back empty is refused, one put back
     from the primary's files is taken
  5. a hung primary is deposed: exit code 75
  6. the primary's disk is lost while only the witness has the last order: the
     other engine cannot win; the witness leads, hands it on, and it can
  7. the last primary goes back to running alone
Ports 30470-30479. Exit 0, or 1 with what did not go as the Runbook says.
"""
import json
import os
import shutil
import signal
import socket
import struct
import subprocess
import sys
import tempfile
import time
import urllib.error
import urllib.request

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "fuzz"))
import gen_gateway_seeds as wire  # noqa: E402

PORT, TOKEN = 30470, "quorum-rehearsal-token"
ACK, ERROR = 1, 4      # GatewayResponse::Type
PATIENCE = 30.0


def fail(why: str) -> None:
    raise SystemExit(f"FAIL: {why}")


def until(what: str, check, limit: float = PATIENCE):
    end = time.monotonic() + limit
    while time.monotonic() < end:
        if (got := check()):
            return got
        time.sleep(0.1)
    fail(f"not within {limit:.0f} s: {what}")


class Node:
    def __init__(self, engine: str, work: str, index: int):
        self.engine, self.name = engine, "node-" + "abc"[index]
        self.dir = os.path.join(work, self.name)
        self.gateway, self.admin, self.link = (PORT + 3 * index + k for k in range(3))
        self.process = None
        os.makedirs(self.dir)

    def file(self, name: str) -> str:
        return os.path.join(self.dir, name)

    def start(self, *flags: str) -> None:
        env = {k: v for k, v in os.environ.items() if not k.startswith("OB_")}
        env.update(OB_ADMIN_TOKEN=TOKEN, OB_NO_PARTICIPANT_AUTH="1", OB_NO_PRICE_BAND="1", OB_NO_RISK_LIMITS="1")
        self.log = open(self.file("log"), "ab")
        self.process = subprocess.Popen(
            [self.engine, "--symbols", "1", "--threads", "1", "--port", str(self.admin), "--gateway-port",
             str(self.gateway), "--journal", self.file("journal.wal"), "--cluster-id", "venue-1", "--node-id",
             self.name, "--replicate-listen", f"127.0.0.1:{self.link}", *flags],
            env=env, stdout=self.log, stderr=subprocess.STDOUT)
        # Or it has ended: a copy of the primary's files can be that quick.
        until(f"{self.name}'s admin port", lambda: self.view() is not None or self.process.poll() is not None)

    def stop(self, sig: int = signal.SIGTERM) -> int:
        self.process.send_signal(sig)
        code = self.process.wait(PATIENCE)
        self.process = None
        return code

    def ask(self, path: str, body=None):
        request = urllib.request.Request(f"http://127.0.0.1:{self.admin}{path}", data=body,
                                         headers={"Authorization": "Bearer " + TOKEN})
        try:
            with urllib.request.urlopen(request, timeout=PATIENCE) as r:
                return r.status, r.read().decode()
        except urllib.error.HTTPError as e:
            return e.code, e.read().decode()
        except OSError:
            return 0, ""

    def view(self):
        code, body = self.ask("/replication")
        return json.loads(body) if code == 200 else None

    def promote(self) -> None:
        # "ask again" is one of its answers.
        until(f"{self.name} promoted", lambda: self.ask("/promote", b"")[0] == 200)

    def bids(self) -> int:
        """Quantity resting on the buy side of symbol 0."""
        return sum(int(level["qty"])
                   for level in json.loads(self.ask("/book?symbolId=0")[1])["bids"])

    def order(self, order_id: int) -> socket.socket:
        s = socket.create_connection(("127.0.0.1", self.gateway), timeout=PATIENCE)
        s.sendall(wire.v2(wire.req(oid=order_id, pid=7, side=wire.BUY, px=9000, qty=1), order_id))
        return s


def acknowledged(s: socket.socket, wait: float) -> bool:
    s.settimeout(wait)

    def exactly(n: int) -> bytes:
        data = b""
        while len(data) < n:
            chunk = s.recv(n - len(data))
            if not chunk:
                fail("the session was closed before an answer")
            data += chunk
        return data
    try:
        while True:   # reports may come before the Ack
            kind = exactly(struct.unpack(">I", exactly(4))[0])[wire.HDR.size]
            if kind == ACK:
                return True
            if kind == ERROR:
                fail("an order was refused")
    except TimeoutError:
        return False


def place(node: Node, order_id: int) -> None:
    with node.order(order_id) as s:
        if not acknowledged(s, PATIENCE):
            fail(f"order {order_id} was not acknowledged by {node.name}")


def copy(source: Node, target: Node, *files: str) -> None:
    for name in files:   # the journal first, as the Runbook says
        shutil.copy(source.file(name), target.file(name))


def level(*nodes: Node):
    views = [n.view() for n in nodes]
    marks = {v[k] for v in views if v for k in ("durableIndex", "committedIndex")}
    return all(views) and len(marks) == 1 and marks != {0}


def rehearse(nodes: list) -> None:
    a, b, c = nodes
    store = {n: ("--report-store", n.file("reports.store")) for n in (a, b)}

    def quorum(n: Node) -> tuple:
        others = ",".join(f"{o.name}=127.0.0.1:{o.link}" for o in nodes if o is not n)
        return ("--peers", others) + store.get(n, ("--journal-only",))

    a.start(*store[a])
    b.start(*store[b], "--standby-of", f"127.0.0.1:{a.link}")
    until("the standby attached", lambda: b.view()["connected"])
    for n in (1, 2, 3):
        place(a, n)
    until("no lag", lambda: a.view()["lagRecords"] == 0)

    # 1. Both stop, the primary first, and its files go to the others.
    if a.stop() != 0 or b.stop() != 0:
        fail("the pair did not stop cleanly")
    os.rename(b.dir, b.dir + ".phase1")
    os.makedirs(b.dir)
    copy(a, b, "journal.wal", "journal.wal.term", "reports.store")
    copy(a, c, "journal.wal", "journal.wal.term")
    for n in nodes:
        n.start(*quorum(n))
    if a.ask("/readyz")[0] != 503:
        fail("a node is ready before anybody promoted it")
    a.promote()
    if a.ask("/readyz")[0] != 200 or a.bids() != 3:
        fail(f"after the move the book holds {a.bids()} of 3")
    place(a, 4)
    until("all three level", lambda: level(a, b, c))
    if c.view()["role"] != "witness":
        fail("node-c is not a witness")
    print("  ok  1. the pair is a quorum of three, with its book", flush=True)

    # 2. A planned promotion.
    if a.stop() != 0:
        fail("the primary did not stop cleanly")
    b.promote()
    place(b, 5)
    a.start(*quorum(a))
    until("the old primary follows", lambda: level(a, b, c))
    if a.bids() != 5 or a.view()["role"] != "replica":
        fail("the old primary did not come back as a replica with the book")
    print("  ok  2. the primary stopped, the other engine promoted, and the first follows it", flush=True)

    # 3. A lost quorum.
    a.stop(signal.SIGKILL)
    c.stop(signal.SIGKILL)
    with b.order(6) as waiting:
        if acknowledged(waiting, 3):
            fail("an order was acknowledged with one node of three")
        code, body = b.ask("/readyz")
        if code != 503 or "no_quorum" not in body:
            fail(f"/readyz without a quorum: {code} {body}")
        c.start(*quorum(c))
        if not acknowledged(waiting, PATIENCE):
            fail("the waiting order was not acknowledged once a node was back")
    a.start(*quorum(a))
    until("ready again", lambda: b.ask("/readyz")[0] == 200)
    print("  ok  3. without a quorum orders wait, and are acknowledged once one node is back", flush=True)

    # 4. The witness's disk. Its peers have checkpointed, so it takes the primary's
    # files, and its supervisor starts it again.
    c.stop(signal.SIGKILL)
    os.rename(c.dir, c.dir + ".lost")
    os.makedirs(c.dir)
    c.start(*quorum(c))
    until("the empty node to take the primary's files", lambda: c.process.poll() is not None)
    if c.process.returncode != 75:
        fail(f"it ended with exit code {c.process.returncode}")
    c.start(*quorum(c))
    until("the new disk to count again", lambda: not c.view().get("diskWasEmpty"))
    place(b, 7)
    until("the new disk level", lambda: level(a, b, c))
    print("  ok  4. a witness with an empty disk gets the primary's files, and votes only then", flush=True)

    # 5. A primary that hung.
    b.process.send_signal(signal.SIGSTOP)
    a.promote()
    place(a, 8)
    b.process.send_signal(signal.SIGCONT)
    if (code := b.process.wait(PATIENCE)) != 75:
        fail(f"a deposed primary exits {code}, not 75")
    b.start(*quorum(b))
    until("the deposed primary follows", lambda: level(a, b, c))
    if a.bids() != 8 or b.bids() != 8:
        fail(f"the books hold {a.bids()} and {b.bids()} of 8 orders")
    print("  ok  5. a hung primary was deposed, exited 75 and follows; all 8 orders are on both books", flush=True)

    # 6. Order 9 is on node-a and the witness, and node-a is gone.
    b.stop(signal.SIGKILL)
    place(a, 9)
    a.stop(signal.SIGKILL)
    os.rename(a.dir, a.dir + ".lost")
    b.start(*quorum(b))
    code, said = b.ask("/promote", b"")
    if code != 500 or "what it lacks may be committed" not in said:
        fail(f"an engine without an acknowledged order asked for votes: {code} {said}")
    until("the witness leads", lambda: c.ask("/promote", b"")[0] == 200)
    code, ready = c.ask("/readyz")
    if c.view()["role"] != "leading-witness" or code != 503 or "nobody_trades" not in ready:
        fail(f"a leading witness looks like a primary: {c.view()['role']}, {code} {ready}")
    with socket.socket() as s:
        if s.connect_ex(("127.0.0.1", c.gateway)) == 0:
            fail("a leading witness has an order port")
    # A kill at each step costs that step again, and no record.
    c.stop(signal.SIGKILL)
    c.start(*quorum(c))
    if c.view()["role"] != "witness":
        fail(f"a witness killed while it led came back as {c.view()['role']}")
    until("the witness leads again", lambda: c.ask("/promote", b"")[0] == 200)
    b.stop(signal.SIGKILL)
    b.start(*quorum(b))
    until("the engine has the witness's records", lambda: level(b, c))
    b.promote()
    if c.view()["role"] != "witness" or c.process.poll() is not None:
        fail(f"the witness did not give way: {c.view()['role']}")
    c.stop(signal.SIGKILL)
    c.start(*quorum(c))
    place(b, 10)
    if b.bids() != 10:
        fail(f"after the witness's records the book holds {b.bids()} of 10")
    os.makedirs(a.dir)
    copy(b, a, "journal.wal", "journal.wal.term", "reports.store")
    a.start(*quorum(a))
    until("the new node level", lambda: level(a, b, c))
    print("  ok  6. the engine was refused; the witness led, traded nothing and handed on, killed at every step; all 10 orders", flush=True)

    # 7. Back to one node.
    a.stop()
    if b.stop() != 0:
        fail("the last primary did not stop cleanly")
    c.stop()
    os.remove(b.file("journal.wal.standby"))
    b.start(*store[b])
    until("ready alone", lambda: b.ask("/readyz")[0] == 200)
    place(b, 11)
    if b.bids() != 11:
        fail(f"alone, the book holds {b.bids()} of 11")
    print("  ok  7. the last primary runs alone again", flush=True)


def main() -> None:
    if len(sys.argv) < 2:
        raise SystemExit(__doc__)
    work = sys.argv[2] if len(sys.argv) > 2 else tempfile.mkdtemp(prefix="ob_quorum_")
    nodes = [Node(os.path.abspath(sys.argv[1]), work, i) for i in range(3)]
    done = False
    try:
        rehearse(nodes)
        done = True
    finally:
        for n in nodes:
            if n.process and n.process.poll() is None:
                n.process.kill()
                n.process.wait()
        if not done:
            print(f"logs: {work}/node-*/log", file=sys.stderr)
        elif len(sys.argv) < 3:
            shutil.rmtree(work, ignore_errors=True)
    print("PASS: the Runbook's quorum procedures")


if __name__ == "__main__":
    main()
