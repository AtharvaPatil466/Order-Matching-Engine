#!/usr/bin/env python3
"""The floating address of deploy/ha/keepalived.conf on three containers, each a
host of its own: two engines with keepalived and a witness (docs/Runbook.md §10).

  floating_address_test.py [ENGINE_IMAGE]      (default ob-engine:ci)

A client that knows one address and nothing else sends orders to it:
  1. nobody has the address before a promotion, then the primary has it
  2. the primary's host dies: nobody has it until the other engine is promoted
  3. the dead host comes back, and does not take it
  4. the primary's host freezes, the other is promoted, and it wakes up: the
     address ends on the new primary, and the old one follows it
Prints how long the client was without a venue after each promotion. Needs
docker; removes what it made (names ob-float-*). Exit 0, or 1 and why.
"""
import json
import os
import re
import socket
import struct
import subprocess
import sys
import time

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(ROOT, "fuzz"))
import gen_gateway_seeds as wire  # noqa: E402

NAME, TOKEN, PATIENCE = "ob-float", "floating-address-token", 60
NET = "172.31.250"
VIP = NET + ".10"
IP = {"node-a": NET + ".11", "node-b": NET + ".12", "node-c": NET + ".13"}
ENGINES = ("node-a", "node-b")
ACK = 1   # GatewayResponse::Type

# A supervisor: an old primary that stepped down (exit 75) comes back a replica.
RUN = """
# A container that is started again keeps /run, which a host that boots does not:
# the dead keepalived's pid may be another process's by now.
rm -f /run/*.pid
[ -z "$KEEPALIVED" ] || {{ sleep 1; keepalived --dont-fork --log-console >/tmp/keepalived.log 2>&1 & }}
while :; do
    /app/OrderEngine {flags} && exit 0 || rc=$?
    [ "$rc" -eq 75 ] || exit "$rc"
done
"""


def fail(why):
    raise SystemExit("FAIL: " + why)


def docker(*args, check=True):
    r = subprocess.run(["docker", *args], capture_output=True, text=True)
    if check and r.returncode:
        fail(f"docker {' '.join(args[:3])}: {r.stderr.strip()[-600:]}")
    return r.stdout.strip()


def until(what, check, limit=PATIENCE):
    end = time.monotonic() + limit
    while time.monotonic() < end:
        if (got := check()):
            return got
        time.sleep(0.1)
    fail(f"not within {limit} s: {what}")


# ── The client, inside a container ──

def order(order_id):
    """One order to the floating address: was it acknowledged?"""
    try:
        with socket.create_connection((VIP, 9001), timeout=1) as s:
            s.sendall(wire.v2(wire.req(oid=order_id, pid=7, side=wire.BUY, px=9000, qty=1), order_id))
            f = s.makefile("rb")
            while len(head := f.read(4)) == 4:
                body = f.read(struct.unpack(">I", head)[0])
                if body[wire.HDR.size] == ACK:
                    return True
                if body[wire.HDR.size] == 4:
                    return False
    except OSError:
        pass
    return False


def client(first):
    """A new id each time, until one is acknowledged. Prints ID SECONDS."""
    start, order_id = time.monotonic(), first
    while not order(order_id):
        if time.monotonic() - start > PATIENCE:
            fail("no order was acknowledged at " + VIP)
        order_id += 1
        time.sleep(0.05)
    print(order_id, round(time.monotonic() - start, 2))


# ── The hosts ──

def start(node, image):
    peers = ",".join(f"{n}={ip}:9100" for n, ip in IP.items() if n != node)
    flags = (f"--symbols 1 --threads 1 --journal /app/journal/journal.wal --cluster-id float --node-id {node} "
             f"--replicate-listen {IP[node]}:9100 --peers {peers} ")
    flags += "--report-store /app/journal/reports.store" if node in ENGINES else "--journal-only"
    extra = []
    if node in ENGINES:
        conf = open(os.path.join(ROOT, "deploy/ha/keepalived.conf")).read()
        mine, other = (IP[node], IP[ENGINES[1 - ENGINES.index(node)]])
        for old, new in (("router_id node-a", "router_id " + node), ("10.0.0.11", mine), ("10.0.0.12", other),
                         ("10.0.0.10", VIP)):
            if conf.count(old) != 1:
                fail(f"keepalived.conf has {old!r} {conf.count(old)} times")
            conf = conf.replace(old, new)
        extra = ["--cap-add", "NET_ADMIN", "-e", "KEEPALIVED=1", "-e", "CONF=" + conf]
    docker("run", "-d", "--name", f"{NAME}-{node}", "--network", NAME, "--ip", IP[node], *extra,
           "-e", "OB_ADMIN_TOKEN=" + TOKEN, "-e", "OB_NO_PARTICIPANT_AUTH=1", "-e", "OB_NO_PRICE_BAND=1",
           "-e", "OB_NO_RISK_LIMITS=1", "-e", "OB_REPLICATE_ALLOW_PLAINTEXT=1", "-e", "OB_GATEWAY_BIND=0.0.0.0",
           "-e", "OB_GATEWAY_ALLOW_PLAINTEXT=1", "--entrypoint", "/bin/sh", image, "-c",
           'printf "%s" "$CONF" > /etc/keepalived/keepalived.conf; unset CONF OB_CONFIG_PATH;' + RUN.format(flags=flags))
    until(node + " up", lambda: view(node))


def ask(node, path, *curl):
    return docker("exec", f"{NAME}-{node}", "curl", "-s", "-m", "10", "-H", "Authorization: Bearer " + TOKEN, *curl,
                  "http://127.0.0.1:8080" + path, check=False)


def view(node):
    try:
        return json.loads(ask(node, "/replication"))
    except ValueError:
        return None


def promote(node):
    def once():
        said = ask(node, "/promote", "-X", "POST")
        return '"promoted":true' in said
    until(node + " promoted", once)


def holders():
    return [n for n in ENGINES if re.search(r"\b" + re.escape(VIP) + "/",
                                            docker("exec", f"{NAME}-{n}", "ip", "-4", "addr", check=False))]


def trades_on(node, step, first):
    last, seconds = docker("exec", f"{NAME}-client", "python3", "/src/scripts/floating_address_test.py", "client",
                           str(first)).split()
    until(f"the address on {node} alone", lambda: holders() == [node], 10)
    print(f"  ok  {step}; the first acknowledgement {seconds} s after the promotion", flush=True)
    return int(last) + 1


def remove():
    ids = docker("ps", "-aq", "--filter", "name=^" + NAME + "-", check=False).split()
    if ids:
        docker("rm", "-f", "-v", *ids, check=False)
    docker("network", "rm", NAME, check=False)


def main(engine_image):
    if docker("ps", "-aq", "--filter", "name=^" + NAME + "-") or docker("network", "ls", "-q", "--filter", f"name=^{NAME}$"):
        fail(f"something named {NAME}* exists already; this test will not touch it")
    image = NAME + ":test"
    built = subprocess.run(["docker", "build", "-q", "-t", image, "-f", "-", os.path.join(ROOT, "deploy/ha")], text=True,
                           capture_output=True, input=f"FROM {engine_image}\nUSER root\nRUN apt-get update && apt-get "
                           "install -y keepalived iproute2 python3\nCOPY check_primary.sh /etc/keepalived/\n")
    if built.returncode:
        fail("the test image: " + built.stderr[-600:])
    try:
        docker("network", "create", "--subnet", NET + ".0/24", NAME)
        for node in IP:
            start(node, image)
        docker("run", "-d", "--name", NAME + "-client", "--network", NAME, "-v", ROOT + ":/src:ro", "--entrypoint",
               "sleep", image, "infinity")
        time.sleep(3)   # longer than keepalived takes to give the address to a node that is ready
        if holders():
            fail(f"{holders()} has the address, and nobody was promoted")
        promote("node-a")
        next_id = trades_on("node-a", "1. the address came with the promotion", 1)

        docker("kill", NAME + "-node-a")
        time.sleep(3)
        if holders():
            fail("node-b took the address without a promotion")
        promote("node-b")
        next_id = trades_on("node-b", "2. the primary's host died and the other engine was promoted", next_id)

        docker("start", NAME + "-node-a")
        until("node-a follows", lambda: (v := view("node-a")) and v["role"] == "replica" and v["connected"])
        time.sleep(3)
        if holders() != ["node-b"]:
            fail(f"after the dead host came back the address is on {holders()}")
        print("  ok  3. the host that came back left the address where it was", flush=True)

        docker("pause", NAME + "-node-b")
        promote("node-a")
        next_id = trades_on_frozen(next_id)
        docker("unpause", NAME + "-node-b")
        until("the frozen primary follows", lambda: (v := view("node-b")) and v["role"] == "replica" and v["connected"])
        trades_on("node-a", "4. a frozen primary's host woke up and gave way (counted from there)", next_id)
    except BaseException:
        print(f"── the address is on {holders()}, and the client finds it at:\n" +
              docker("exec", NAME + "-client", "ip", "neigh", check=False), file=sys.stderr)
        for node in ENGINES:
            print(node + ": " + docker("exec", f"{NAME}-{node}", "ip", "link", "show", "eth0", check=False), file=sys.stderr)
            print(f"── {node}\n" + docker("logs", "--tail", "15", f"{NAME}-{node}", check=False), file=sys.stderr)
            print(docker("exec", f"{NAME}-{node}", "tail", "-25", "/tmp/keepalived.log", check=False), file=sys.stderr)
        raise
    finally:
        remove()
    print("PASS: the address follows the primary")


def trades_on_frozen(first):
    last, seconds = docker("exec", f"{NAME}-client", "python3", "/src/scripts/floating_address_test.py", "client",
                           str(first)).split()
    print(f"      while it was frozen: acknowledged {seconds} s after the promotion", flush=True)
    return int(last) + 1


if __name__ == "__main__":
    if sys.argv[1:2] == ["client"]:
        client(int(sys.argv[2]))
    else:
        main(sys.argv[1] if len(sys.argv) > 1 else "ob-engine:ci")
