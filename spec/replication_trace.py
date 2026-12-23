#!/usr/bin/env python3
"""Three nodes' replication traces, checked by TLC against the spec.

  replication_trace.py [--keep DIR] [--witness NODE] TRACE...
                                       one JSON-lines file per node, or more
  replication_trace.py --self-test     a hand-written run passes, and each of
                                       its falsified copies is refused
Needs java and spec/tla2tools.jar (spec/check.sh fetches it). Exit 0: every line
is a step of ReplicatedJournalVote.tla. 1: some line is not. 2: no verdict.

A line is {"ts":ns,"a":action,"n":node,"t":term,...}. The clock is the host's
CLOCK_MONOTONIC and only breaks ties: what must come before what is in order()
below, and the spec checks the rest. The spec delivers a message as it is sent,
so a record that arrives after its sender stepped down is moved to before that,
which nobody could have told apart.
"""
import bisect
import heapq
import json
import os
import shutil
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
WINDOW_STEPS = 40          # lines of the trace in a window
WINDOWS_A_RUN = 500


class Refused(Exception):
    """The trace is not a behaviour, seen before TLC."""


# ── Reading ─────────────────────────────────────────────────────────────────

def read(path):
    out = []
    with open(path, encoding="utf-8", errors="replace") as f:
        for number, line in enumerate(f, 1):
            try:
                e = json.loads(line)
            except ValueError:
                # A kill in the middle of a line: the restart follows it on the same one.
                at = line.rfind('{"', 1)
                try:
                    e = json.loads(line[at:]) if at > 0 else None
                except ValueError:
                    e = None
                if e is None:
                    if line.endswith("\n"):
                        raise Refused(f"{path}:{number}: not a trace line: {line[:120]!r}")
                    continue
                if e.get("a") not in ("Restart", "Copy", "Lose"):
                    raise Refused(f"{path}:{number}: a torn line with no restart after it")
            e["where"] = f"{os.path.basename(os.path.dirname(path)) or path}:{number}"
            out.append(e)
    return out


def complete(events):
    """One node's lines, with the steps a kill kept it from writing down.

    A line is written after its step, so the last step before a kill may be
    missing. The restart says how long the journal was: that is the step.
    A Copy: the node's journal was replaced with the primary's, and it restarts.
    To the spec that is a restart, and the primary sending it all.
    A Lose is the harness's line: the dead node has an empty disk.
    """
    out, role, length, step_down, term, copied = [], "Replica", 0, None, 1, None
    unsynced = False      # it wrote, and was killed before it said that it synced
    for e in events:
        a = e["a"]
        if a == "Copy":
            copied = e
            continue
        if a == "Lose":
            role, length, copied, term = "Replica", 0, None, 1
            out.append(e)
            continue
        if a == "Restart" and copied:
            out += [dict(copied, a="Restart", len=length, t=term), dict(copied, i=e["len"])]
            role, length, copied = "Replica", e["len"], None
        if a == "Restart":
            extra = dict(ts=e["ts"], n=e["n"], where=e["where"] + " (before the kill)")
            if e["t"] > term:   # durable before it was told of; somebody must have asked for it
                out.append(dict(extra, ts=out[-1]["ts"] if out else e["ts"], a="Hear", t=e["t"]))
            if e["len"] > length and role == "Primary":
                out += [dict(extra, a="Write", t=out[-1]["t"], i=e["len"]), dict(extra, a="Sync", t=out[-1]["t"])]
            elif e["len"] > length and role == "Deposed":
                # Written under the old term until the process was gone; synced
                # after the vote that deposed it, which had not seen them.
                out.insert(step_down, dict(extra, ts=out[step_down]["ts"], a="Write", t=out[step_down]["t"], i=e["len"]))
                out.append(dict(extra, a="Sync", t=e["t"]))
            elif unsynced and role == "Primary" and e["len"] == length:
                out.append(dict(extra, a="Sync", t=out[-1]["t"], i=length))
            elif e["len"] != length:
                out.append(dict(extra, a="Lost", t=e["t"], i=e["len"], cut=e["len"] < length))
            role, length = "Replica", e["len"]
        elif a == "Elect":
            role, length = "Primary", e["len"]
        elif a == "StepDown":
            role, step_down = "Deposed", len(out)
        elif a in ("Receive", "Campaign"):   # a witness that led and gave way goes on without a restart
            role = "Replica"
        elif a == "Write":
            length = e["i"]
        if a == "Receive":
            length = e["dur"]
        unsynced = a == "Write" or unsynced and a not in ("Sync", "Restart", "Receive")
        term = max(term, e["t"])
        out.append(e)
    return out


# ── One order for all of them ───────────────────────────────────────────────

def order(nodes):
    """Every line once, each after what caused it; the clock where nothing did."""
    events = [e for n in sorted(nodes) for e in nodes[n]]
    after = [[] for _ in events]
    waits = [0] * len(events)

    def edge(a, b):
        after[a].append(b)
        waits[b] += 1

    at = {}
    primaries, campaigns, grants, acks, losses = {}, {}, {}, {}, {}
    k = 0
    for n in sorted(nodes):
        known = 0          # what this node knows to be committed
        for j, e in enumerate(nodes[n]):
            at[id(e)] = k
            e["news"] = e.get("ci", 0) if e.get("ci", 0) > known else 0
            known = 0 if e["a"] in ("Restart", "Lose") else max(known, e.get("ci", 0))
            if j:
                edge(k - 1, k)
            if e["a"] == "Campaign":
                campaigns.setdefault(e["t"], []).append(k)
            elif e["a"] == "Vote" and e["granted"]:
                grants.setdefault((n, e["for"], e["rq"]), k)
            elif e["a"] == "Ack" and e["i"] > 0:
                mine = acks.setdefault(e["t"], {}).setdefault(n, [])
                if not mine or e["i"] >= mine[-1][0]:   # less again after a lost disk
                    mine.append((e["i"], k))
            elif e["a"] == "Lose":
                losses.setdefault(n, []).append(k)
            elif e["a"] == "Elect":
                # What it has and knows already needs no other cause.
                primaries[e["t"]] = {"node": n, "first": k, "end": None, "from": j,
                                     "writes": [(e["len"], k)], "commits": [(known, k)]}
            k += 1
    for p in primaries.values():
        for e in nodes[p["node"]][p["from"] + 1:]:
            if e["a"] in ("StepDown", "Restart"):
                p["end"] = at[id(e)]
                break
            if e["a"] == "Sync":
                p["writes"].append((written, at[id(e)]))
            elif e["a"] == "Write":
                written = e["i"]
            elif e["a"] == "Commit":
                p["commits"].append((e["i"], at[id(e)]))

    def first(pairs, index):   # both rise together
        at_least = bisect.bisect_left(pairs, (index, -1))
        return pairs[at_least][1] if at_least < len(pairs) else None

    for e in events:
        k, a = at[id(e)], e["a"]
        if a in ("Receive", "Lost", "Copy"):
            p = primaries.get(e["t"])
            if p is None or a != "Lost" and p["node"] != e["from"]:
                raise Refused(f"{e['where']}: took records in term {e['t']}, whose primary "
                              f"{'is ' + p['node'] if p else 'nobody was'}")
            edge(p["first"], k)
            if p["end"] is not None:
                edge(k, p["end"])
            for pairs, index in ((p["writes"], e["i"]), (p["commits"], e["news"])):
                if (cause := first(pairs, index)) is not None and index > 0:
                    edge(cause, k)
        elif a in ("Vote", "Hear"):
            term = e.get("rq", e["t"]) if a == "Vote" else e["t"]
            if a == "Hear" or e["granted"]:
                causes = campaigns.get(term)
                if not causes:
                    raise Refused(f"{e['where']}: term {term}, for which nobody asked")
                edge(min(causes, key=lambda c: events[c]["ts"]), k)
        elif a == "Elect":
            for v in e["voters"]:
                if v != e["n"]:
                    if (v, e["n"], e["t"]) not in grants:
                        raise Refused(f"{e['where']}: elected by {v}, which gave no vote")
                    edge(grants[(v, e["n"], e["t"])], k)
        elif a == "Commit":
            theirs = sorted((events[c]["ts"], c) for r, pairs in acks.get(e["t"], {}).items()
                            if r != e["n"] and (c := first(pairs, e["i"])) is not None)
            # The spec counts what is durable and matched; the code needs to be told.
            if len(theirs) < len(nodes) // 2:
                raise Refused(f"{e['where']}: commits record {e['i']} on {len(theirs)} acknowledgements")
            for _, c in theirs[:len(nodes) // 2]:
                edge(c, k)
                # The spec counts disks as they are, not answers: before this one goes.
                if gone := next((g for g in losses.get(events[c]["n"], ()) if g > c), None):
                    edge(k, gone)

    ready = [(events[k]["ts"], k) for k in range(len(events)) if waits[k] == 0]
    heapq.heapify(ready)
    out = []
    while ready:
        _, k = heapq.heappop(ready)
        out.append(events[k])
        for b in after[k]:
            waits[b] -= 1
            if waits[b] == 0:
                heapq.heappush(ready, (events[b]["ts"], b))
    if len(out) != len(events):
        stuck = min((events[k] for k in range(len(events)) if waits[k]), key=lambda e: e["ts"])
        raise Refused(f"{stuck['where']}: {stuck['a']} happened before what caused it")
    return out


# ── The spec's state, by record index ───────────────────────────────────────

class Log:
    """The terms of a journal: (term, last index) for each run of one term."""

    def __init__(self, runs=()):
        self.runs = list(runs)

    def __len__(self):
        return self.runs[-1][1] if self.runs else 0

    def term(self, index):
        return next((t for t, end in self.runs if end >= index), 0)

    def upto(self, index):
        out = []
        for t, end in self.runs:
            out.append((t, min(end, index)))
            if end >= index:
                break
        return Log(r for r in out if r[1] > 0)

    def plus(self, term, end):
        if end <= len(self):
            return self
        runs = self.runs[:-1] if self.runs and self.runs[-1][0] == term else self.runs
        return Log(runs + [(term, end)])

    def differs(self, other, low, high):
        """The first index in low+1..high where this has nothing or another term."""
        for index in sorted({low + 1} | {end + 1 for l in (self, other) for _, end in l.runs}):
            if low < index <= high and (index > len(self) or self.term(index) != other.term(index)):
                return index
        return None


class State:
    def __init__(self, nodes, witnesses=()):
        self.nodes, self.witnesses = nodes, witnesses
        self.term = {n: 1 for n in nodes}
        self.role = {n: "Replica" for n in nodes}
        self.log = {n: Log() for n in nodes}
        for name in ("durable", "synced", "commit", "applied"):
            setattr(self, name, {n: 0 for n in nodes})
        self.acks = {}         # (node, term): what it acknowledged in that term
        self.voted = {n: "unknown" for n in nodes}   # "nobody": known to this process only
        self.cand = {n: False for n in nodes}
        self.requests, self.grants, self.elected = [], [], 1
        self.writer = {}
        self.lost = False      # some node lost its disk
        self.oldest = 1        # every node has left the terms below; one that lost its disk does not bring them back

    def copy(self):
        s = State(self.nodes, self.witnesses)
        for name, value in vars(self).items():
            setattr(s, name, value.copy() if hasattr(value, "copy") else value)
        return s

    def moves(self, n, term, vote="nobody"):
        if self.role[n] == "Primary":
            self.commit[n] = self.applied[n] = 0
        self.term[n], self.role[n], self.voted[n] = term, "Replica", vote
        self.synced[n] = 0
        self.cand[n] = False

    def acknowledge(self, n):
        key = (n, self.term[n])
        self.acks[key] = max(self.acks.get(key, 0), min(self.durable[n], self.synced[n]))

    def sync(self, n):
        self.durable[n] = len(self.log[n])
        if self.role[n] == "Replica":
            self.acknowledge(n)

    def ship(self, p, r, low, high):
        if self.term[p] > self.term[r]:
            self.moves(r, self.term[p])
        cut = self.log[r].differs(self.log[p], low, high)
        if cut is not None:
            new = self.log[r].upto(cut - 1)
            for t, end in self.log[p].runs:
                new = new.plus(t, min(end, high))
            self.log[r] = new
            self.durable[r] = min(self.durable[r], cut - 1)
        self.synced[r] = max(self.synced[r], high)
        self.commit[r] = max(self.commit[r], min(self.commit[p], high))
        self.acknowledge(r)


# ── Lines into steps ────────────────────────────────────────────────────────

def steps(e, s):
    """The spec's steps for one line, by record index; moves `s` along."""
    a, n = e["a"], e["n"]
    out = []

    def sync():
        if s.durable[n] < len(s.log[n]):
            out.append(("sync", n))
            s.sync(n)

    if a == "Write":
        if s.role[n] != "Primary" or e["i"] <= len(s.log[n]):
            raise Refused(f"{e['where']}: writes record {e['i']} as {s.role[n]} with {len(s.log[n])}")
        # One entry may stand for many records below, so their number is held here.
        if n in s.witnesses and (e["i"] > len(s.log[n]) + 1 or s.log[n].term(len(s.log[n])) == s.term[n]):
            raise Refused(f"{e['where']}: a witness writes more than the start of its term")
        out.append(("write", n, len(s.log[n]), e["i"]))
        s.log[n] = s.log[n].plus(s.term[n], e["i"])
        s.applied[n] = e["i"]
    elif a == "Sync":
        sync()
        if "i" in e:
            out.append(("length", n, e["i"]))
    elif a in ("Receive", "Lost", "Copy"):
        p = primary_of(s, e["t"])
        if a == "Copy":
            out.append(("ship", p, n, 0, e["i"]))
            s.ship(p, n, 0, e["i"])
            sync()
            return out + [("length", n, e["i"])]
        if a == "Lost":       # what it took, or cut, before the kill
            low = high = e["i"]
            if e["cut"]:
                high = low + 1        # the next record had replaced what it cut, unsynced
            else:
                low = len(s.log[n])
            out.append(("ship", p, n, low, high))
            s.ship(p, n, low, high)
            if not e["cut"]:
                sync()
            return out
        low, high = e["pi"], e["i"]
        if high == 0 and low > 0:
            out.append(("lacks", p, n, low, e["pt"]))
            return out
        # What it says it kept is what the primary has.
        kept = min(high, len(s.log[n]), e["cut"] - 1 if e["cut"] else high)
        if kept > 0:
            out.append(("same", p, n, kept))
        if high > 0:
            out.append(("ship", p, n, min(low, high - 1), high))
            s.ship(p, n, low, high)
        sync()
        out.append(("length", n, e["dur"]))
        if e.get("ci", 0) > 0:
            out.append(("known", n, e["ci"]))
    elif a == "Ack":
        if e["i"] > 0:
            out.append(("acked", n, e["i"]))
    elif a == "Commit":
        if s.commit[n] >= e["i"]:     # the node had not heard that it was
            out.append(("known", n, e["i"]))
        else:
            out.append(("commit", n, e["i"]))
            s.commit[n] = e["i"]
    elif a == "Apply":
        out.append(("known", n, e["i"]))
        if e["i"] > s.applied[n]:
            out.append(("apply", n, s.applied[n], e["i"]))
            s.applied[n] = e["i"]
    elif a == "Campaign":
        s.moves(n, s.term[n] + 1, vote=n)
        s.cand[n] = True
        request = (n, e["t"], e["lt"], e["li"])
        s.requests = s.requests + [request]
        out.append(("campaign",) + request)
    elif a == "Vote":
        if e["granted"]:
            out.append(("grant", n, e["for"], e["rq"]))
            if s.term[n] < e["rq"]:
                s.moves(n, e["rq"])
            s.voted[n] = e["for"]
            s.grants = s.grants + [(n, e["for"], e["rq"])]
    elif a == "Hear":
        out.append(("hear", n, e["t"]))
        s.moves(n, e["t"])
    elif a == "Elect":
        out.append(("win", n, e["t"], tuple(e["voters"])))
        out.append(("length", n, e["len"]))
        s.role[n], s.applied[n] = "Primary", len(s.log[n])
        s.elected, s.cand[n] = max(s.elected, s.term[n]), False
        s.writer[s.term[n]] = n
    elif a == "Restart":
        out += [("restart", n), ("length", n, e["len"]), ("term", n, e["t"])]
        s.log[n] = s.log[n].upto(s.durable[n])
        s.role[n], s.cand[n] = "Replica", False
        s.voted[n] = "unknown" if s.voted[n] == "nobody" else s.voted[n]
        s.synced[n] = s.commit[n] = s.applied[n] = 0
    elif a == "Lose":
        out += [("lose", n), ("length", n, 0)]
        s.log[n], s.term[n], s.voted[n], s.lost = Log(), 1, "unknown", True
        s.role[n], s.cand[n] = "Replica", False
        s.durable[n] = s.synced[n] = s.commit[n] = s.applied[n] = 0
    elif a != "StepDown":             # its vote or what it heard follows
        raise Refused(f"{e['where']}: no such action: {a}")
    return out


def primary_of(s, term):
    p = next((n for n in s.nodes if s.role[n] == "Primary" and s.term[n] == term), None)
    if p is None:
        raise Refused(f"records of term {term} arrive, and nobody is its primary")
    return p


# ── Windows as TLA+ ─────────────────────────────────────────────────────────

INDEXED = {"write": (2, 3), "ship": (3, 4), "commit": (2,), "apply": (2, 3), "length": (2,),
           "same": (3,), "lacks": (3,), "acked": (2,), "known": (2,), "campaign": (4,)}


def text(v):
    if isinstance(v, bool):
        return "TRUE" if v else "FALSE"
    if isinstance(v, tuple):
        return "{" + ", ".join(text(x) for x in v) + "}"
    return f'"{v}"' if isinstance(v, str) else str(v)


def window(first, last, ops):
    """One window: its indexes numbered from 1, its steps one entry at a time."""
    marks = {0}
    # What was acknowledged in a term counts for as long as someone is in it.
    def acks(s, n):
        return {t: i for (m, t), i in s.acks.items() if m == n and i > 0 and t >= s.oldest}

    for s in (first, last):
        for n in s.nodes:
            marks |= {end for _, end in s.log[n].runs} | {s.durable[n], s.synced[n], s.commit[n],
                                                         s.applied[n]} | set(acks(s, n).values())
        marks |= {length for _, _, _, length in s.requests}
    for op in ops:
        marks |= {op[k] for k in INDEXED.get(op[0], ())}
    # An entry stands for records of one term in whoever's journal.
    rank = {index: k for k, index in enumerate(sorted(marks))}
    index_of = sorted(marks)

    def per_node(of):
        return "(" + " @@ ".join(f'"{n}" :> {of(n)}' for n in first.nodes) + ")"

    def state(s):
        log = lambda n: "<<" + ", ".join(
            f'E({t}, "{s.writer.get(t, "nobody")}")' for t in
            (s.log[n].term(i) for i in index_of[1:] if i <= len(s.log[n]))) + ">>"
        fields = [("term", per_node(lambda n: s.term[n])), ("role", per_node(lambda n: text(s.role[n]))),
                  ("log", per_node(log))]
        fields += [(f, per_node(lambda n: rank[getattr(s, f)[n]]))
                   for f in ("durable", "synced", "commit", "applied")]
        fields += [("ack", per_node(lambda n: "(" + " @@ ".join(
            [f"{t} :> {rank[i]}" for t, i in sorted(acks(s, n).items())] + ["0 :> 0"]) + ")"))]
        fields += [("voted", per_node(lambda n: text(s.voted[n]))), ("cand", per_node(lambda n: text(s.cand[n]))),
                   ("requests", "{" + ", ".join(sorted({
                       f'[c |-> "{c}", t |-> {t}, lt |-> {lt}, len |-> {rank[length]}]'
                       for c, t, lt, length in s.requests if t >= s.oldest})) + "}"),
                   ("grants", "{" + ", ".join(sorted({
                       f'[v |-> "{v}", c |-> "{c}", t |-> {t}]' for v, c, t in s.grants if t >= s.oldest})) + "}"),
                   ("elected", s.elected)]
        return "[" + ", ".join(f"{k} |-> {v}" for k, v in fields) + "]"

    out = []
    for op in ops:
        kind = op[0]
        op = tuple(rank[v] if k in INDEXED.get(kind, ()) else v for k, v in enumerate(op))
        if kind in ("write", "apply"):
            out += [(kind, op[1])] * (op[3] - op[2])
        elif kind == "ship":
            out += [(kind, op[1], op[2], k) for k in range(op[3] + 1, op[4] + 1)]
        else:
            out.append(op)
    body = ", ".join("<<" + ", ".join(text(v) for v in op) + ">>" for op in out)
    return f"[first |-> {state(first)},\n  last |-> {state(last)},\n  steps |-> <<{body}>>]", len(marks)


def build(traces, witnesses):
    nodes = {}
    for path in traces:
        for e in read(path):
            nodes.setdefault(e["n"], []).append(e)
    if len(nodes) < 3 or len(nodes) % 2 == 0:
        raise Refused(f"traces of {len(nodes)} nodes: {sorted(nodes)}")
    lines = order({n: complete(es) for n, es in nodes.items()})
    if not set(witnesses) <= set(nodes):
        raise Refused(f"no such witness: {sorted(witnesses)}")
    state = State(sorted(nodes), witnesses)
    windows, ops, first, widest, where = [], [], state.copy(), 0, []
    for k, e in enumerate(lines):
        if not ops:
            where.append(e["where"])
        ops += steps(e, state)
        state.oldest = max(state.oldest, min(state.term.values()))
        if (k + 1) % WINDOW_STEPS == 0 or k + 1 == len(lines):
            w, width = window(first, state, ops)
            windows.append(w)
            widest = max(widest, width)
            ops, first = [], state.copy()
    return state, widest, windows, len(lines), where


def write_module(out_dir, state, widest, windows):
    with open(os.path.join(out_dir, "ReplicationTraceData.tla"), "w", encoding="utf-8") as f:
        f.write("---- MODULE ReplicationTraceData ----\nEXTENDS Naturals, Sequences, TLC\n"
                "LOCAL E(t, w) == [t |-> t, w |-> w]\nWindows == <<\n" + ",\n".join(windows) + "\n>>\n====\n")
    with open(os.path.join(out_dir, "TraceReplicatedJournal.cfg"), "w", encoding="utf-8") as f:
        f.write("SPECIFICATION TSpec\nCONSTANTS\n    Nodes = {" + ", ".join(f'"{n}"' for n in state.nodes) +
                f"}}\n    MaxTerm = {max(state.term.values()) + 1}\n    MaxLen = {widest + 1}\n"
                '    BUG = "none"\n    VBUG = "none"\n    Witnesses = {'
                + ", ".join(f'"{w}"' for w in sorted(state.witnesses)) + '}\nINVARIANTS\n    OnePrimaryPerTerm\n    OneAckerPerTerm\n'
                # While a disk is gone an acked record is on fewer (ReplicatedJournalReplace.tla).
                + ("" if state.lost else "    AckedOnQuorum\n") + "    AckedSurvives\n    DeposedCannotAck\n    ResyncedPrefix\n"
                "    BookMatchesLog\n    BooksAgree\n    CommittedAgrees\n    WitnessNeverTrades\n")


def run_tlc(jar, out_dir, where):
    run = subprocess.run(["java", "-XX:+UseParallelGC", "-Xss16m", "-cp", jar, "tlc2.TLC", "-workers", "auto",
                          "-metadir", os.path.join(out_dir, "states"), "-config", "TraceReplicatedJournal.cfg",
                          "TraceReplicatedJournal.tla"], cwd=out_dir, capture_output=True, text=True)
    with open(os.path.join(out_dir, "tlc.log"), "w", encoding="utf-8") as f:
        f.write(run.stdout + run.stderr)
    if run.returncode == 0 and "No error has been found" in run.stdout:
        return ""
    if "ran out of memory" in run.stdout + run.stderr:
        print("NO VERDICT: TLC ran out of memory", file=sys.stderr)
        sys.exit(2)
    said = run.stdout.splitlines()
    reason = next((l for l in said if l.startswith("Error:") and "behavior" not in l), "TLC failed")
    last = lambda name: next((int(l.split("=")[1]) for l in reversed(said) if l.startswith(f"/\\ {name} =")), None)
    w, i = last("w"), last("i")
    if w is None:
        return reason + "\n" + "\n".join(said[-15:])
    return f"{reason} At step {i} of the window that starts at {where[w - 1]}"


def check(traces, keep=None, witnesses=()):
    """'' when TLC takes every line; else why not."""
    jar = os.path.join(HERE, "tla2tools.jar")
    if not os.path.exists(jar) or not shutil.which("java"):
        print("NO VERDICT: needs java and spec/tla2tools.jar (spec/check.sh fetches it)", file=sys.stderr)
        sys.exit(2)
    out_dir = keep or tempfile.mkdtemp(prefix="ob_trace_")
    try:
        try:
            state, widest, windows, lines, where = build(traces, witnesses)
        except Refused as e:
            return str(e)
        for name in ("ReplicatedJournal", "ReplicatedJournalVote", "TraceReplicatedJournal"):
            shutil.copy(os.path.join(HERE, name + ".tla"), out_dir)
        # Each window starts from a state given to it, so they need not share a
        # run: TLC holds what it is given in memory, and a run can be long.
        for at in range(0, len(windows), WINDOWS_A_RUN):
            write_module(out_dir, state, widest, windows[at:at + WINDOWS_A_RUN])
            why = run_tlc(jar, out_dir, where[at:])
            if why:
                return why
        print(f"{lines} lines in {len(where)} windows")
        return ""
    finally:
        if not keep:
            shutil.rmtree(out_dir, ignore_errors=True)


# ── Self-test ───────────────────────────────────────────────────────────────

def story():
    """a leads term 2; it is cut off and writes on; b leads term 3 and cuts it."""
    out, clock = [], [0]

    def say(n, a, t, **more):
        clock[0] += 1
        out.append(dict(ts=clock[0], a=a, n=n, t=t, **more))

    def take(n, p, t, pi, pt, i, dur, ci, cut=0, rt=None):
        say(n, "Receive", t, **{"from": p}, i=i, rt=rt or t, pi=pi, pt=pt, cut=cut, dur=dur, ci=ci)
        say(n, "Ack", t, to=p, i=i)

    for n in "abc":
        say(n, "Restart", 1, len=0)
    say("a", "Campaign", 2, li=0, lt=0)
    say("b", "Vote", 2, **{"for": "a"}, rq=2, granted=True, li=0, lt=0)
    say("a", "Elect", 2, voters=["a", "b"], len=0)
    say("a", "Write", 2, i=1, rt=2)
    say("a", "Sync", 2, i=1)
    say("c", "Hear", 2)
    take("b", "a", 2, 0, 0, 1, 1, 0)
    say("a", "Commit", 2, i=1)
    take("c", "a", 2, 0, 0, 1, 1, 1)
    say("c", "Apply", 2, i=1)
    say("a", "Write", 2, i=900, rt=2)
    say("a", "Sync", 2, i=900)
    take("b", "a", 2, 1, 2, 900, 900, 1)
    say("a", "Commit", 2, i=900)
    say("a", "Write", 2, i=950, rt=2)         # nobody hears of these
    say("a", "Sync", 2, i=950)
    say("b", "Campaign", 3, li=900, lt=2)
    say("c", "Vote", 3, **{"for": "b"}, rq=3, granted=True, li=900, lt=2)
    say("b", "Elect", 3, voters=["b", "c"], len=900)
    say("b", "Write", 3, i=901, rt=3)
    say("b", "Sync", 3, i=901)
    say("c", "Receive", 3, **{"from": "b"}, i=0, rt=0, pi=900, pt=2, cut=0, dur=1)
    take("c", "b", 3, 1, 2, 901, 901, 0)
    say("b", "Commit", 3, i=901)
    say("a", "StepDown", 2, saw=3)
    say("a", "Hear", 3)
    say("a", "Restart", 3, len=960)           # ten more before it was gone
    say("a", "Receive", 3, **{"from": "b"}, i=0, rt=0, pi=901, pt=3, cut=0, dur=960)
    take("a", "b", 3, 900, 2, 901, 901, 901, cut=901)
    say("a", "Apply", 3, i=901)
    say("b", "Restart", 3, len=905)           # and four it had not written down
    say("a", "Campaign", 4, li=901, lt=3)
    say("c", "Hear", 4)                       # the term came before the request
    say("c", "Vote", 4, **{"for": "a"}, rq=4, granted=True, li=901, lt=3)
    say("c", "Campaign", 5, li=901, lt=3)     # the witness, to hand on what it has
    say("a", "Vote", 5, **{"for": "c"}, rq=5, granted=True, li=901, lt=3)
    say("c", "Elect", 5, voters=["a", "c"], len=901)
    say("c", "Write", 5, i=902, rt=5)
    say("c", "Sync", 5, i=902)
    take("a", "c", 5, 901, 3, 902, 902, 0)
    say("c", "Commit", 5, i=902)
    say("a", "Campaign", 6, li=902, lt=5)
    say("c", "Vote", 6, **{"for": "a"}, rq=6, granted=True, li=902, lt=5)
    say("a", "Elect", 6, voters=["a", "c"], len=902)
    say("a", "Write", 6, i=903, rt=6)
    say("a", "Sync", 6, i=903)
    say("b", "Hear", 6)
    say("b", "Copy", 6, **{"from": "a"})      # three of its own are gone with its journal
    say("b", "Restart", 6, len=903)
    take("c", "a", 6, 902, 5, 903, 903, 901)
    say("a", "Commit", 6, i=903)
    say("c", "Lose", 1)                       # its disk, and with it all it said
    say("c", "Restart", 1, len=0)
    say("c", "Hear", 6)
    take("c", "a", 6, 0, 0, 903, 903, 903)
    return out


def self_test():
    def change(pick, **new):
        def apply(lines):
            hit = [k for k, e in enumerate(lines) if all(e.get(f) == v for f, v in pick.items())]
            assert hit, pick
            return [dict(e, **new) if k == hit[0] else e for k, e in enumerate(lines)]
        return apply

    def drop(**pick):
        def apply(lines):
            out = [e for e in lines if not all(e.get(f) == v for f, v in pick.items())]
            assert len(out) < len(lines), pick
            return out
        return apply

    def insert(before, line):     # with the clock of the line it is put before
        def apply(lines):
            k = next(k for k, e in enumerate(lines) if all(e.get(f) == v for f, v in before.items()))
            return lines[:k] + [dict(line, ts=lines[k]["ts"] - 0.5)] + lines[k:]
        return apply

    def empty_voter(lines):       # b's copy ends before the last record, which a and c had
        lines = change(dict(a="Restart", n="b", len=903), len=902)(lines)
        k = next(k for k, e in enumerate(lines) if e["a"] == "Lose")
        said = [dict(a="Campaign", n="b", t=7, li=902, lt=5),
                {"a": "Vote", "n": "c", "t": 7, "for": "b", "rq": 7, "granted": True, "li": 902, "lt": 5},
                dict(a="Elect", n="b", t=7, voters=["b", "c"], len=902)]
        return lines[:k + 2] + [dict(e, ts=900 + i) for i, e in enumerate(said)]

    falsified = {
        "a node with an empty disk elects one that lacks a record": empty_voter,
        "a node with an empty disk that still has records":
            insert(dict(a="Hear", n="c", t=6), dict(a="Restart", n="c", t=1, len=903)),
        "a commit nobody acknowledged": drop(a="Ack", n="b", i=900),
        "a commit past what a quorum has": change(dict(a="Commit", n="a", i=900), i=950),
        "a commit by the deposed primary": insert(dict(a="Restart", n="a", t=3), dict(a="Commit", n="a", t=2, i=950)),
        "an acknowledgement of what is not on the disk": change(dict(a="Receive", n="b", i=900), i=890, dur=890),
        "a vote for a journal that lacks records": change(dict(a="Campaign", n="b"), li=1),
        "a voter that was not asked": change(dict(a="Elect", n="b"), voters=["a", "b"]),
        "a second primary in the term": lambda l: l + [dict(ts=999, a="Elect", n="c", t=3, voters=["b", "c"], len=901)],
        "a suffix that was not cut": change(dict(a="Receive", n="a", i=901), cut=0),
        "a cut nobody reports": change(dict(a="Receive", n="a", i=901), dur=960),
        "a restart in a term nobody asked for": change(dict(a="Restart", n="a", t=3), t=9),
        "a restart in an older term": change(dict(a="Restart", n="b", len=905), t=2),
        "a record applied before it was committed": change(dict(a="Apply", n="c"), i=900),
        "records in a term nobody asked for": change(dict(a="Hear", n="c", t=2), t=7),
        "a vote in a term heard before a restart": insert(dict(a="Vote", n="c", rq=4), dict(a="Restart", n="c", t=4, len=901)),
        "a witness that writes an order": change(dict(a="Write", n="c"), i=903),
        "a witness that writes a second record": insert(dict(a="Commit", n="c"), dict(a="Write", n="c", t=5, i=903, rt=5)),
        "a copy of a node that does not lead": change(dict(a="Copy"), **{"from": "c"}),
        "a copy that holds more than the primary": change(dict(a="Restart", n="b", len=903), len=904),
        "a copy nobody made": drop(a="Copy"),
        "a restart that lost synced records": change(dict(a="Restart", n="b", len=905), len=899),
    }
    failed = 0
    with tempfile.TemporaryDirectory(prefix="ob_trace_self_") as tmp:
        def verdict(lines):
            path = os.path.join(tmp, "trace.jsonl")
            with open(path, "w", encoding="utf-8") as f:
                f.writelines(json.dumps(e) + "\n" for e in lines)
            return check([path], witnesses=("c",))
        for windows in (1, 7, WINDOW_STEPS):
            globals()["WINDOW_STEPS"] = windows
            why = verdict(story())
            print(f"  {'ok ' if not why else 'BAD'} the run as it was, {windows} lines a window {why}")
            failed += bool(why)
        why = verdict(drop(a="Hear", n="a", t=3)(story()))
        print(f"  {'ok ' if not why else 'BAD'} the run without the line a deposed primary had no time for {why}")
        failed += bool(why)
        why = verdict(insert(dict(a="Restart", n="b", len=905), dict(a="Write", n="b", t=3, i=905, rt=3))(story()))
        print(f"  {'ok ' if not why else 'BAD'} the run with a kill between a write and the line about its sync {why}")
        failed += bool(why)
        globals()["WINDOWS_A_RUN"] = 1            # and below, TLC runs again for each window
        for name, falsify in falsified.items():
            why = verdict(falsify(story()))
            caught = bool(why) and "exception" not in why     # that is a broken spec, not a verdict
            print(f"  {'ok ' if caught else 'BAD'} {name}: {why.splitlines()[0] if why else 'TAKEN'}")
            failed += not caught
    print("PASS" if not failed else f"FAIL: {failed}")
    return 1 if failed else 0


def main(argv):
    if argv == ["--self-test"]:
        return self_test()
    keep = None
    if argv[:1] == ["--keep"] and len(argv) > 1:
        keep, argv = argv[1], argv[2:]
        os.makedirs(keep, exist_ok=True)
    witnesses = ()
    if argv[:1] == ["--witness"] and len(argv) > 1:
        witnesses, argv = (argv[1],), argv[2:]
    if not argv or argv[0].startswith("-"):
        print(__doc__, file=sys.stderr)
        return 2
    why = check(argv, keep, witnesses)
    print(f"FAIL: not a behaviour of ReplicatedJournalVote.tla: {why}" if why else
          "PASS: every line is a step of ReplicatedJournalVote.tla")
    return 1 if why else 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
