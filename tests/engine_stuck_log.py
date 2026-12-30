#!/usr/bin/env python3
"""A log nobody reads must not stop the real OrderEngine from trading.

With `log_sink = stderr` every accepted order is a line on stderr. Here stderr is a
pipe that nobody reads until ORDERS are answered, far more lines than a pipe holds.
Then it is read: every order has its line, and every line is whole.

Usage: engine_stuck_log.py <path-to-OrderEngine>
"""
import json, os, shutil, signal, socket, struct, subprocess, sys, tempfile, time

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "fuzz"))
import gen_gateway_seeds as wire  # noqa: E402

ORDERS, WAIT, ACK = 3000, 20, 1


def trade(port):
    end = time.monotonic() + WAIT
    while True:
        try:
            s = socket.create_connection(("127.0.0.1", port), timeout=WAIT)
            break
        except OSError:
            if time.monotonic() > end:
                sys.exit("FAIL: the order port never opened")
            time.sleep(0.05)
    with s, s.makefile("rb") as answers:
        for i in range(1, ORDERS + 1):
            s.sendall(wire.v2(wire.req(oid=i, pid=7, side=wire.BUY, px=9000, qty=1), i))
            try:
                while answers.read(struct.unpack(">I", answers.read(4))[0])[wire.HDR.size] != ACK:
                    pass
            except OSError:
                sys.exit("FAIL: order %d has had no answer for %d s: the log holds the engine" % (i, WAIT))


def main(home):
    conf, port = os.path.join(home, "conf"), 25000 + os.getpid() * 2 % 2000
    with open(conf, "w") as f:
        f.write("log_sink = stderr\n")
    env = {k: v for k, v in os.environ.items() if not k.startswith("OB_")}
    env.update(OB_ADMIN_TOKEN="stuck-log", OB_NO_PARTICIPANT_AUTH="1", OB_NO_PRICE_BAND="1", OB_NO_RISK_LIMITS="1")
    p = subprocess.Popen([sys.argv[1], "--config", conf, "--symbols", "1", "--threads", "1", "--no-journal",
                          "--port", str(port), "--gateway-port", str(port + 1)],
                         stdout=subprocess.DEVNULL, stderr=subprocess.PIPE, env=env)
    try:
        trade(port + 1)
        p.send_signal(signal.SIGTERM)
        lines = p.communicate(timeout=WAIT)[1].decode().splitlines()
    finally:
        p.kill()
    events = [json.loads(line) for line in lines if line.startswith("{")]
    # The engine's own id for an order: the participant's above the client's.
    accepted = [int(e["order_id"]) % 2**54 for e in events if e["event"] == "order.accepted"]
    if accepted != list(range(1, ORDERS + 1)):
        sys.exit("FAIL: %d orders, %d lines for them, the first %s" % (ORDERS, len(accepted), accepted[:3]))
    print("PASS: %d orders answered while nobody read the log, and it has them all" % ORDERS)


if __name__ == "__main__":
    folder = tempfile.mkdtemp()
    try:
        main(folder)
    finally:
        shutil.rmtree(folder, ignore_errors=True)
