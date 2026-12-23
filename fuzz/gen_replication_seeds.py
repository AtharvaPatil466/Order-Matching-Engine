#!/usr/bin/env python3
"""Seeds for fuzz_replication_frames: one payload of each frame type, and lies.

usage: gen_replication_seeds.py <output dir>
Odd first byte: the harness frames the payload itself, so no CRC is needed here.
"""
import struct
import sys
from pathlib import Path

RECORD_BYTES = 150          # sizeof(JournalEntry); term at 130, logIndex at 138
HELLO, WELCOME, REFUSE, BATCH, ACK, JOIN, VOTE_REQUEST, VOTE_GRANT, APPEND, APPEND_REPLY = range(1, 11)
COPY_BEGIN, COPY_DATA, COPY_ACK, ASK, TELL, TELL_BLANK = range(11, 17)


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


def append(count, records, previous=0):
    return struct.pack(">QQQQQII", 1, previous, 1 if previous else 0, 2, 9, 7, count) + b"".join(records)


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
    "join": (JOIN, hello()),
    "vote_request": (VOTE_REQUEST, hello(node=b"b")),
    "vote_grant": (VOTE_GRANT, hello(node=b"c")),
    "append_question": (APPEND, append(0, [], previous=3)),
    "append": (APPEND, append(2, [record(4), record(5)], previous=3)),
    "append_gap": (APPEND, append(2, [record(4), record(6)], previous=3)),
    "append_wrong_count": (APPEND, append(9, [record(1)])),
    "append_reply": (APPEND_REPLY, struct.pack(">QQQI", 1, 3, 0, 1)),
    "append_reply_not_a_bool": (APPEND_REPLY, struct.pack(">QQQI", 1, 3, 0, 2)),
    "copy_begin": (COPY_BEGIN, struct.pack(">7Q", 2, 3, 1, 9, 2, 4096, 512)),
    "copy_begin_no_store": (COPY_BEGIN, struct.pack(">7Q", 2, 3, 1, 9, 2, 4096, 2**64 - 1)),
    "copy_begin_ends_early": (COPY_BEGIN, struct.pack(">7Q", 2, 9, 2, 3, 1, 4096, 512)),
    "copy_data": (COPY_DATA, bytes(200)),
    "copy_ack": (COPY_ACK, struct.pack(">Q", 200)),
    "ask": (ASK, hello(node=b"c")),
    "tell": (TELL, hello(node=b"a")),
    "tell_blank": (TELL_BLANK, hello(node=b"b")),
    "unknown_type": (17, b"x"),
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
