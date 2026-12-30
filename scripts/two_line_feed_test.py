#!/usr/bin/env python3
"""The market-data feed's two lines on two networks of their own: an engine and a
subscriber, each a container with a card on both (docs/Runbook.md §8, "Two lines").

  two_line_feed_test.py [ENGINE_IMAGE]      (default ob-engine:ci)

  1. each line leaves by its own network, and both carry every message
  2. line A's card sends next to nothing: orders are answered as before, and line B
     has every message
  3. line A's card goes down, and comes back: line B has every message, then both do
  4. line B's card goes down: line A has every message
Needs docker; removes what it made (names ob-lines-*). Exit 0, or 1 and why.
"""
import json
import os
import re
import select
import socket
import struct
import subprocess
import sys
import time

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(ROOT, "fuzz"))
import gen_gateway_seeds as wire  # noqa: E402

NAME, TOKEN, PATIENCE = "ob-lines", "two-line-feed-token", 30
NET = {"a": "172.31.251", "b": "172.31.252"}
GROUP = {"a": "239.1.1.1", "b": "239.1.1.2"}
PORT = 26400
ME = "/src/scripts/two_line_feed_test.py"
ACK, ERROR = 1, 4          # GatewayResponse::Type
SLOWEST_ACK = 1.0          # s; a send that waits for a stuck card takes many
FILLS_THE_BUFFER = 10      # times 3000 orders, at most
MOLD = struct.Struct("!10sQH")   # session, first sequence, count
END_OF_SESSION = 0xFFFF


def fail(why):
    raise SystemExit("FAIL: " + why)


def docker(*args, check=True):
    r = subprocess.run(["docker", *args], capture_output=True, text=True)
    if check and r.returncode:
        fail(f"docker {' '.join(args[:4])}: {r.stderr.strip()[-600:]}")
    return r.stdout.strip()


def until(what, check, limit=PATIENCE):
    end = time.monotonic() + limit
    while time.monotonic() < end:
        if (got := check()):
            return got
        time.sleep(0.2)
    fail(f"not within {limit} s: {what}")


# ── Inside the containers ──

def listen():
    """Prints LINE FIRST COUNT for each datagram; `crossed` for one that came by the
    other line's network."""
    sockets = {}
    for group in GROUP:
        for card in NET:
            s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
            s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
            s.setsockopt(socket.SOL_SOCKET, socket.SO_BINDTODEVICE, device(card).encode())
            s.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 1 << 22)
            s.bind((GROUP[group], PORT))
            s.setsockopt(socket.IPPROTO_IP, socket.IP_ADD_MEMBERSHIP,
                         socket.inet_aton(GROUP[group]) + socket.inet_aton(NET[card] + ".12"))
            sockets[s] = group if group == card else "crossed"
    print("listening", flush=True)
    while True:
        for s in select.select(list(sockets), [], [])[0]:
            _, first, count = MOLD.unpack_from(s.recv(65536))
            print(sockets[s], first, 0 if count == END_OF_SESSION else count, flush=True)


def orders(first, count):
    """Orders one at a time over loopback; prints the longest wait for an answer."""
    slowest = 0.0
    with socket.create_connection(("127.0.0.1", 9001), timeout=PATIENCE) as s:
        f = s.makefile("rb")
        for i in range(first, first + count):
            sent = time.monotonic()
            s.sendall(wire.v2(wire.req(oid=i, pid=7, side=wire.BUY, px=9000, qty=1), i))
            while True:
                body = f.read(struct.unpack(">I", f.read(4))[0])
                if body[wire.HDR.size] == ERROR:
                    fail("an order was refused")
                if body[wire.HDR.size] == ACK:
                    break
            slowest = max(slowest, time.monotonic() - sent)
            if slowest > SLOWEST_ACK:
                fail(f"an order waited {slowest:.1f} s for its answer")
    print(round(slowest, 3))


def device(card):
    """The name of this host's card on a line's network."""
    out = subprocess.run(["ip", "-4", "-o", "addr"], capture_output=True, text=True, check=True).stdout
    return re.search(r"^\d+: (\S+)\s+inet " + re.escape(NET[card]) + r"\.", out, re.M).group(1)


# ── Outside ──

class Feed:
    def __init__(self):
        self.next_order = 1

    def heard(self):
        """{line: the numbers it brought}, and the next number each last announced."""
        got, upcoming = {"a": set(), "b": set(), "crossed": set()}, {"a": 0, "b": 0, "crossed": 0}
        for line in docker("logs", NAME + "-subscriber").splitlines()[1:]:
            name, first, count = line.split()
            got[name].update(range(int(first), int(first) + int(count)))
            upcoming[name] = int(first) + int(count)
        return got, upcoming

    def trade(self, count):
        out = docker("exec", NAME + "-engine", "python3", ME, "orders", str(self.next_order), str(count))
        self.next_order += count
        return out

    def has_all(self, lines, since):
        """Every one of `lines` brings each number from `since` to the feed's newest."""
        newest = int(metrics()["itchMessagesSent"])

        def check():
            got, _ = self.heard()
            return all(got[n] >= set(range(since, newest + 1)) for n in lines)
        until(f"line {' and '.join(lines)} with every message from {since} to {newest}", check)
        return newest + 1


def metrics():
    return json.loads(docker("exec", NAME + "-engine", "curl", "-s", "-m", "10", "-H", "Authorization: Bearer " + TOKEN,
                             "http://127.0.0.1:8080/metrics"))


def on_card(card, *command):
    """Runs a command in the engine's container, DEV replaced by its card on a line."""
    name = docker("exec", NAME + "-engine", "python3", ME, "device", card)
    docker("exec", NAME + "-engine", *[name if c == "DEV" else c for c in command])


def host(role, image, *command):
    docker("create", "--name", f"{NAME}-{role}", "--network", NAME + "-a", "--ip", NET["a"] + (".11" if role == "engine" else ".12"),
           "--cap-add", "NET_ADMIN", "--cap-add", "NET_RAW", "-v", ROOT + ":/src:ro", "-e", "OB_ADMIN_TOKEN=" + TOKEN,
           "-e", "OB_NO_PARTICIPANT_AUTH=1", "-e", "OB_NO_PRICE_BAND=1", "-e", "OB_NO_RISK_LIMITS=1",
           "--entrypoint", command[0], image, *command[1:])
    docker("network", "connect", "--ip", NET["b"] + (".11" if role == "engine" else ".12"), NAME + "-b", f"{NAME}-{role}")
    docker("start", f"{NAME}-{role}")


def remove():
    ids = docker("ps", "-aq", "--filter", "name=^" + NAME + "-", check=False).split()
    if ids:
        docker("rm", "-f", "-v", *ids, check=False)
    for line in NET:
        docker("network", "rm", f"{NAME}-{line}", check=False)


def main(engine_image):
    if docker("ps", "-aq", "--filter", "name=^" + NAME + "-") or docker("network", "ls", "-q", "--filter", f"name=^{NAME}-"):
        fail(f"something named {NAME}-* exists already; this test will not touch it")
    image = NAME + ":test"
    built = subprocess.run(["docker", "build", "-q", "-t", image, "-"], text=True, capture_output=True,
                           input=f"FROM {engine_image}\nUSER root\nRUN apt-get update && apt-get install -y iproute2 python3\n")
    if built.returncode:
        fail("the test image: " + built.stderr[-600:])
    try:
        for line, net in NET.items():
            docker("network", "create", "--subnet", net + ".0/24", f"{NAME}-{line}")
        host("subscriber", image, "python3", ME, "listen")
        until("the subscriber listens", lambda: docker("logs", NAME + "-subscriber").startswith("listening"))
        host("engine", image, "/app/OrderEngine", "--symbols", "1", "--threads", "1", "--no-journal",
             "--itch-dest", f"{GROUP['a']}:{PORT}", "--itch-interface", NET["a"] + ".11",
             "--itch-dest-b", f"{GROUP['b']}:{PORT}", "--itch-interface-b", NET["b"] + ".11")
        until("the engine is ready", lambda: "Ready for traffic" in docker("logs", NAME + "-engine", check=False))
        feed = Feed()

        feed.trade(200)
        at = feed.has_all("ab", 1)
        if feed.heard()[0]["crossed"]:
            fail("a line's datagrams came by the other line's network")
        print("  ok  1. each line has every message, by its own network", flush=True)

        # A card that is up and hardly sends: what is handed to it stays queued, and
        # charged to the socket, until the socket's buffer is full.
        on_card("a", "tc", "qdisc", "add", "dev", "DEV", "root", "tbf", "rate", "8kbit", "burst", "2000", "limit", "30000000")
        slowest = 0.0
        for _ in range(FILLS_THE_BUFFER):
            slowest = max(slowest, float(feed.trade(3000)))
            refused = metrics()
            if refused["itchSendFailures"]:
                break
        if not refused["itchSendFailures"] or refused["itchSendFailuresB"]:
            fail(f"refused sends: A {refused['itchSendFailures']}, want some; B {refused['itchSendFailuresB']}, want 0")
        at = feed.has_all("b", at)
        print(f"  ok  2. line A's card stuck: line B has every message, no order waited over {slowest} s, "
              f"{refused['itchSendFailures']} sends on A refused and counted", flush=True)
        on_card("a", "tc", "qdisc", "del", "dev", "DEV", "root")

        on_card("a", "ip", "link", "set", "DEV", "down")
        feed.trade(200)
        at = feed.has_all("b", at)
        on_card("a", "ip", "link", "set", "DEV", "up")
        # The first datagrams after it are the link's to lose; then line A is whole.
        until("line A is back", lambda: (u := feed.heard()[1])["a"] >= at and u["b"] >= at)
        at = int(metrics()["itchMessagesSent"]) + 1
        feed.trade(200)
        at = feed.has_all("ab", at)
        print("  ok  3. line A's card down: line B has every message; up again: both do", flush=True)

        on_card("b", "ip", "link", "set", "DEV", "down")
        feed.trade(200)
        feed.has_all("a", at)
        print("  ok  4. line B's card down: line A has every message", flush=True)
    except BaseException:
        for role in ("engine", "subscriber"):
            print(f"── {role}\n" + docker("logs", "--tail", "15", f"{NAME}-{role}", check=False), file=sys.stderr)
        raise
    finally:
        remove()
    print("PASS: either line carries the feed alone")


if __name__ == "__main__":
    command, args = sys.argv[1:2], sys.argv[2:]
    if command == ["listen"]:
        listen()
    elif command == ["orders"]:
        orders(int(args[0]), int(args[1]))
    elif command == ["device"]:
        print(device(args[0]))
    else:
        main(command[0] if command else "ob-engine:ci")
