#!/usr/bin/env python3
"""What scripts/compose_smoke.sh asks of the running deployment, from outside it.

  trade HOST PORT CA USER SECRET SELLER BUYER
      Over verified TLS: log in, heartbeat, rest a sell, cross it with a buy;
      every answer an Ack and the buy's fill reported.
  open HOST PORT / closed HOST PORT
      Whether HOST:PORT takes a TCP connection.

Standard library only; the wire structs are fuzz/gen_gateway_seeds.py's.
"""
import os
import socket
import ssl
import struct
import sys

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "fuzz"))
import gen_gateway_seeds as wire  # noqa: E402

LOGIN, HEARTBEAT = 1, 4                       # GatewayRequestHeader.flags
ACK, TRADE, ERROR = 1, 2, 4                   # GatewayResponse::Type
TIMEOUT_SECONDS = 15


def connects(host: str, port: int) -> bool:
    try:
        with socket.create_connection((host, port), timeout=5):
            return True
    except OSError:
        return False


def read_exact(sock: ssl.SSLSocket, n: int) -> bytes:
    data = b""
    while len(data) < n:
        chunk = sock.recv(n - len(data))
        if not chunk:
            raise SystemExit("FAIL: the session was closed")
        data += chunk
    return data


def read_frame(sock: ssl.SSLSocket) -> tuple[int, int]:
    """The next frame's clientRequestId and type."""
    body = read_exact(sock, struct.unpack(">I", read_exact(sock, 4))[0])
    kind = body[wire.HDR.size]
    if kind == ERROR:
        text = body[-128:].split(b"\0")[0].decode(errors="replace")
        raise SystemExit(f"FAIL: refused: {text}")
    return wire.HDR.unpack_from(body)[5], kind


def trade(host: str, port: str, ca: str, user: str, secret: str, seller: str, buyer: str) -> None:
    context = ssl.create_default_context(cafile=ca)
    with socket.create_connection((host, int(port)), timeout=TIMEOUT_SECONDS) as raw, \
            context.wrap_socket(raw, server_hostname=host) as sock:
        login = user.encode().ljust(32, b"\0") + secret.encode().ljust(64, b"\0")
        sock.sendall(wire.frame(login, LOGIN, 1) + wire.frame(b"", HEARTBEAT, 2)
                     + wire.v2(wire.req(oid=1, pid=int(seller), side=wire.SELL, qty=10), 3)
                     + wire.v2(wire.req(oid=2, pid=int(buyer), side=wire.BUY, qty=4), 4))
        acked, filled = [], False
        while len(acked) < 4 or not filled:
            request_id, kind = read_frame(sock)
            if kind == ACK:
                acked.append(request_id)
            filled |= kind == TRADE
        if acked != [1, 2, 3, 4]:
            raise SystemExit(f"FAIL: answers out of order: {acked}")
        print(f"  ok  {sock.version()}: login, heartbeat and two orders acked, the fill reported")


def main() -> None:
    command, args = sys.argv[1], sys.argv[2:]
    if command == "trade":
        trade(*args)
    elif command in ("open", "closed"):
        if connects(args[0], int(args[1])) != (command == "open"):
            raise SystemExit(f"FAIL: {args[0]}:{args[1]} is not {command}")
        print(f"  ok  {args[0]}:{args[1]} is {command}")
    else:
        raise SystemExit(__doc__)


if __name__ == "__main__":
    main()
