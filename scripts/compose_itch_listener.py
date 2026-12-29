#!/usr/bin/env python3
"""Join the engine's ITCH multicast group and print what arrives.

compose_smoke.sh runs it in a container on the compose network. One line per
message: its sequence number, its type and, for a system event, the event code.
A jump in the numbers prints GAP, a number seen again AGAIN.

Usage: compose_itch_listener.py GROUP PORT
"""
import socket
import struct
import sys

HEADER = struct.Struct("!10sQH")   # MoldUDP64: session, first sequence, count
END_OF_SESSION = 0xFFFF
EVENT_CODE_AT = 11                 # in an ITCH 'S'

group, port = sys.argv[1], int(sys.argv[2])
sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
sock.bind((group, port))
sock.setsockopt(socket.IPPROTO_IP, socket.IP_ADD_MEMBERSHIP,
                socket.inet_aton(group) + socket.inet_aton("0.0.0.0"))
print("listening", flush=True)

expected = None
while True:
    data = sock.recv(65536)
    _, first, count = HEADER.unpack_from(data)
    # A heartbeat (count 0) and End of Session carry the next number, so they
    # show a lost tail.
    if expected is not None and first != expected:
        print("GAP" if first > expected else "AGAIN", expected, first, flush=True)
    at = HEADER.size
    messages = 0 if count == END_OF_SESSION else count
    for seq in range(first, first + messages):
        (length,) = struct.unpack_from("!H", data, at)
        body = data[at + 2:at + 2 + length]
        at += 2 + length
        code = chr(body[EVENT_CODE_AT]) if body[:1] == b"S" else ""
        print(seq, chr(body[0]), code, flush=True)
    expected = first + messages
