#!/usr/bin/env python3
"""Measure the two costs a synchronous replication ack adds (docs/HighAvailability.md §9).

  ha_cost_probe.py sync <dir> [n]           append one 256-byte record and sync it, n times
                                            (F_FULLFSYNC on macOS, as Journal::syncFd; fdatasync
                                            elsewhere); prints the latency percentiles
  ha_cost_probe.py rtt-server <port>        echo 256-byte messages over TCP until killed
  ha_cost_probe.py rtt-client <host> <port> [n]
                                            send one, wait for its echo, n times (TCP_NODELAY)

Python adds its own few microseconds to each operation, so these are upper bounds on what
the engine's C++ would see; a sync is tens of microseconds or more, so it is not hidden.
"""
import os
import socket
import sys
import time

RECORD = b"\x5a" * 256


def report(label, samples_ns):
    s = sorted(samples_ns)
    pct = lambda p: s[min(len(s) - 1, int(p * len(s)))] / 1000
    print(f"{label}: n={len(s)} p50={pct(0.50):.1f}us p90={pct(0.90):.1f}us "
          f"p99={pct(0.99):.1f}us max={s[-1] / 1000:.1f}us")


def sync_fd(fd):
    if sys.platform == "darwin":
        import fcntl
        fcntl.fcntl(fd, fcntl.F_FULLFSYNC)
    else:
        os.fdatasync(fd)


def probe_sync(directory, n):
    path = os.path.join(directory, f"ha_cost_probe.{os.getpid()}")
    fd = os.open(path, os.O_WRONLY | os.O_CREAT | os.O_APPEND, 0o600)
    try:
        samples = []
        for _ in range(n):
            t0 = time.perf_counter_ns()
            os.write(fd, RECORD)
            sync_fd(fd)
            samples.append(time.perf_counter_ns() - t0)
        report(f"write+sync {directory}", samples)
    finally:
        os.close(fd)
        os.unlink(path)


def recv_exact(conn, size):
    buf = b""
    while len(buf) < size:
        chunk = conn.recv(size - len(buf))
        if not chunk:
            raise ConnectionError("peer closed")
        buf += chunk
    return buf


def rtt_server(port):
    srv = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    srv.bind(("0.0.0.0", port))
    srv.listen(1)
    while True:
        conn, _ = srv.accept()
        conn.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
        try:
            while True:
                conn.sendall(recv_exact(conn, len(RECORD)))
        except ConnectionError:
            conn.close()


def rtt_client(host, port, n):
    for attempt in range(50):  # the server may still be starting
        try:
            conn = socket.create_connection((host, port))
            break
        except OSError:
            time.sleep(0.1)
    else:
        sys.exit(f"cannot connect to {host}:{port}")
    conn.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
    for _ in range(1000):  # warm up
        conn.sendall(RECORD)
        recv_exact(conn, len(RECORD))
    samples = []
    for _ in range(n):
        t0 = time.perf_counter_ns()
        conn.sendall(RECORD)
        recv_exact(conn, len(RECORD))
        samples.append(time.perf_counter_ns() - t0)
    conn.close()
    report(f"tcp round trip {host}:{port}", samples)


def main(argv):
    if len(argv) >= 3 and argv[1] == "sync":
        probe_sync(argv[2], int(argv[3]) if len(argv) > 3 else 1000)
    elif len(argv) == 3 and argv[1] == "rtt-server":
        rtt_server(int(argv[2]))
    elif len(argv) >= 4 and argv[1] == "rtt-client":
        rtt_client(argv[2], int(argv[3]), int(argv[4]) if len(argv) > 4 else 10000)
    else:
        sys.exit(__doc__)


if __name__ == "__main__":
    main(sys.argv)
