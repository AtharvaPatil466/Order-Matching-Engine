#!/usr/bin/env python3
"""Recover the engine's ITCH feed from its three recovery ports, and check them
against each other and against what a listener heard.

compose_smoke.sh runs it in a container on the compose network once the feed is
quiet. HEARD is compose_itch_listener.py's output. Everything up to the last
number in it is asked for over SoupBinTCP and over UDP; the book those messages
make must be the one the snapshot port sends (docs/MatchingRules.md, Rules 13.7,
13.8, 13.11).

Usage: compose_itch_recovery.py HOST RETRANSMIT_PORT REQUEST_PORT SNAPSHOT_PORT HEARD
"""
import socket
import struct
import sys

MOLD_HEADER = struct.Struct("!10sQH")   # session, first sequence, count
SESSION = b"OBENGINE".ljust(10)
MOLD_MAX_MESSAGES = 256                 # an answer's most
TIMEOUT = 10


def fail(why):
    sys.exit(f"FAIL: {why}")


class Soup:
    """A logged-in SoupBinTCP connection."""

    def __init__(self, host, port):
        self.sock = socket.create_connection((host, port), timeout=TIMEOUT)
        self.file = self.sock.makefile("rb")
        self.send(b"L" + b" " * 6 + b" " * 10 + SESSION + b"0".rjust(20))
        kind, _ = self.packet()
        if kind != b"A":
            fail(f"port {port} refused the login: {kind}")

    def send(self, packet):
        self.sock.sendall(struct.pack("!H", len(packet)) + packet)

    def packet(self):
        """The next packet that is not a heartbeat: its type and payload."""
        while True:
            head = self.file.read(2)
            if len(head) < 2:
                fail("a SoupBinTCP service hung up")
            body = self.file.read(struct.unpack("!H", head)[0])
            if body[:1] != b"H":
                return body[:1], body[1:]


def over_tcp(host, port, last):
    soup = Soup(host, port)
    soup.send(b"U" + b"R" + struct.pack("!QH", 1, last))
    got = []
    while len(got) < last:
        kind, payload = soup.packet()
        if kind != b"S":
            fail(f"retransmission of 1..{last} ended with {kind} after {len(got)} messages")
        got.append(payload)
    return got


def over_udp(host, port, last):
    sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    sock.settimeout(TIMEOUT)
    sock.sendto(MOLD_HEADER.pack(SESSION, 1, last), (host, port))
    got = []
    while len(got) < last:
        data = sock.recv(65536)
        session, first, count = MOLD_HEADER.unpack_from(data)
        if session != SESSION or first != len(got) + 1:
            fail(f"a UDP answer of session {session} starts at {first}, not {len(got) + 1}")
        at = MOLD_HEADER.size
        for _ in range(count):
            (length,) = struct.unpack_from("!H", data, at)
            got.append(data[at + 2:at + 2 + length])
            at += 2 + length
    return got


def snapshot(host, port):
    """The snapshot's messages, and the number of the first one it lacks."""
    soup, got = Soup(host, port), []
    while True:
        kind, payload = soup.packet()
        if kind != b"S":
            fail(f"the snapshot ended with {kind} and no End of Snapshot")
        if payload[:1] == b"G":
            return got, int(payload[1:])
        got.append(payload)


def book_of(messages):
    """Resting shares by order reference, after these messages."""
    book = {}
    for m in messages:
        kind = m[:1]
        if kind == b"S" and m[11:12] == b"O":
            book = {}
        elif kind == b"A":
            ref, _, shares = struct.unpack_from("!QcI", m, 11)
            book[ref] = shares
        elif kind in (b"E", b"C", b"X"):
            ref, shares = struct.unpack_from("!QI", m, 11)
            book[ref] -= shares
            if book[ref] == 0:
                del book[ref]
        elif kind == b"D":
            book.pop(struct.unpack_from("!Q", m, 11)[0], None)
    return book


def main():
    host, (retransmit, request, snap) = sys.argv[1], map(int, sys.argv[2:5])
    with open(sys.argv[5]) as f:
        lines = [line.split() for line in f]
    heard = {int(line[0]): line[1] for line in lines if line and line[0].isdigit()}
    last = max(heard)
    if last > MOLD_MAX_MESSAGES:
        fail(f"{last} messages do not fit one UDP answer; ask in parts")

    tcp, udp = over_tcp(host, retransmit, last), over_udp(host, request, last)
    if tcp != udp:
        fail("the two re-request ports answered differently")
    wrong = [seq for seq, kind in heard.items() if chr(tcp[seq - 1][0]) != kind]
    if wrong:
        fail(f"re-requested messages {wrong} are not what the feed sent")
    print(f"  ok  1..{last} re-requested over TCP and UDP: the same messages, as sent")

    messages, resume = snapshot(host, snap)
    if resume != last + 1:
        fail(f"the snapshot goes on from {resume}, the feed from {last + 1}")
    book = book_of(tcp)
    if not book or book_of(messages) != book:
        fail(f"the snapshot's book {book_of(messages)} is not the feed's {book}")
    print(f"  ok  the snapshot has the feed's {len(book)} resting orders, and goes on from {resume}")


if __name__ == "__main__":
    main()
