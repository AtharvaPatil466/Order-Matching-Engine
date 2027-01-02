#!/usr/bin/env python3
"""The real OrderEngine as a node that only takes another's records: with no
record coming, it notices that its journal's file was replaced or removed, takes
nothing more, says why and is not promoted. A pair's standby, a replica and a
witness, each with its primary connected and idle.

Usage: engine_idle_standby_journal.py <path-to-OrderEngine>
"""
import os, shutil, signal, sys, tempfile, time

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "scripts"))
from quorum_rehearsal import Node, fail, level, place, until  # noqa: E402

ENGINE = sys.argv[1]
SAYS = "its file was removed or replaced"


def log(n):
    with open(n.file("log"), errors="replace") as f:
        return f.read()


def halted(n):
    return "[Journal] HALTED" in log(n)


def aside(n, replaced):
    wal = n.file("journal.wal")
    if replaced:
        shutil.copy(wal, wal + ".copy")
    os.rename(wal, wal + ".aside")
    if replaced:
        os.rename(wal + ".copy", wal)


def notices(n, what):
    until(f"{n.name}, idle, notices that its journal was {what}", lambda: halted(n))
    until(f"{n.name} says why", lambda: SAYS in n.view()["lastRefusal"])
    until(f"{n.name} lets go of its primary", lambda: not n.view()["connected"])
    if n.process.poll() is not None:
        fail(f"{n.name} ended: {log(n)[-2000:]}")


def refuses(n, body):
    code, said = n.ask("/promote", body)
    if code != 500 or SAYS not in said:
        fail(f"{n.name} was asked to lead without its journal: {code} {said}")


def pair(work):
    for replaced in (True, False):
        home = os.path.join(work, f"pair{replaced}")
        a, b = (Node(ENGINE, home, i) for i in range(2))
        nodes.extend((a, b))
        follow = ("--report-store", b.file("reports.store"), "--standby-of", f"127.0.0.1:{a.link}")
        a.start("--report-store", a.file("reports.store"))
        b.start(*follow)
        until("the standby attached", lambda: b.view()["connected"])
        place(a, 1)
        until("no lag", lambda: a.view()["lagRecords"] == 0)
        time.sleep(1)
        if halted(b):
            fail("a healthy standby halted")
        aside(b, replaced)
        notices(b, "replaced" if replaced else "removed")
        a.stop(signal.SIGKILL)
        refuses(b, b"old primary is dead")
        # The file put back, a restart goes on from it.
        os.replace(b.file("journal.wal.aside"), b.file("journal.wal"))
        b.stop()
        b.start(*follow)
        until("promoted with its own file", lambda: b.ask("/promote", b"old primary is dead")[0] == 200)
        if b.bids() != 1:
            fail("it lost the order")
        b.stop()


def quorum(work):
    a, b, c = three = [Node(ENGINE, os.path.join(work, "quorum"), i) for i in range(3)]
    nodes.extend(three)

    def flags(n):
        others = ",".join(f"{o.name}=127.0.0.1:{o.link}" for o in three if o is not n)
        return ("--peers", others) + (("--journal-only",) if n is c else ("--report-store", n.file("reports.store")))

    for n in three:
        n.start(*flags(n))
    a.promote()
    place(a, 1)
    until("all three level", lambda: level(*three))
    time.sleep(1)
    if halted(b) or halted(c):
        fail("a healthy node halted")
    for n, replaced in ((b, True), (c, True), (b, False), (c, False)):
        aside(n, replaced)
        notices(n, "replaced" if replaced else "removed")
        refuses(n, b"")
        place(a, 2 + [b, c].index(n) + 2 * (not replaced))   # the other two are a quorum
        os.replace(n.file("journal.wal.aside"), n.file("journal.wal"))
        n.stop()
        os.rename(n.file("log"), n.file("log") + str(replaced))
        n.start(*flags(n))
        until("it follows again, from its own file", lambda: level(*three))
    if a.bids() != 5 or b.bids() != 5:
        fail("the books lack an order")


nodes = []
with tempfile.TemporaryDirectory(prefix="ob_idle_standby_") as tmp:
    try:
        for run in (pair, quorum) if len(sys.argv) < 3 else (globals()[sys.argv[2]],):
            run(tmp)
            for node in nodes:
                if node.process and node.process.poll() is None:
                    node.stop()
    finally:
        for node in nodes:
            if node.process and node.process.poll() is None:
                node.process.kill()
                node.process.wait()
print("PASS: an idle standby, replica and witness each notice a journal that was replaced or removed")
