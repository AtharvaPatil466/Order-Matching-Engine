#!/usr/bin/env python3
"""Seeds for fuzz_replication_frames: one payload of each frame type, and lies.

usage: gen_replication_seeds.py <output dir>
Odd first byte: the harness frames the payload itself, so no CRC is needed here.
"""
import struct
import sys
from pathlib import Path

RECORD_BYTES = 150          # sizeof(JournalEntry); term at 130, logIndex at 138
HELLO, WELCOME, REFUSE, BATCH, ACK = 1, 2, 3, 4, 5


def hello(cluster=b"venue", node=b"a"):
    return struct.pack(">QIIQQQIBB", 0xC0FFEE, 4, RECORD_BYTES, 1, 3, 1, 7,
                       len(cluster), len(node)) + cluster + node


def record(index, term=1):
    r = bytearray(RECORD_BYTES)
    r[0] = 1
    struct.pack_into("<QQ", r, 130, term, index)
    return bytes(r)


def batch(count, records, previous=0):
    return struct.pack(">QQQQI", 1, previous, 1 if previous else 0, 9, count) + b"".join(records)


SEEDS = {
    "hello": (HELLO, hello()),
    "welcome": (WELCOME, hello(node=b"b" * 64)),
    "hello_long_id": (HELLO, hello(cluster=b"c" * 65)),
    "refuse": (REFUSE, struct.pack(">Q", 2) + b"term differs"),
    "refuse_unprintable": (REFUSE, struct.pack(">Q", 2) + b"\x1b[2J"),
    "heartbeat": (BATCH, batch(0, [], previous=3)),
    "batch": (BATCH, batch(2, [record(4), record(5)], previous=3)),
    "batch_wrong_count": (BATCH, batch(9, [record(1)])),
    "ack": (ACK, struct.pack(">QQ", 1, 3)),
    "unknown_type": (6, b"x"),
}


def main():
    out = Path(sys.argv[1])
    out.mkdir(parents=True, exist_ok=True)
    for name, (kind, payload) in SEEDS.items():
        (out / name).write_bytes(bytes([1, kind]) + payload)
    (out / "stream").write_bytes(bytes([8]) + b"OBRL" + struct.pack(">HHII", 1, ACK, 16, 0) + bytes(16))
    print(f"wrote {len(SEEDS) + 1} seeds to {out}")


if __name__ == "__main__":
    main()
