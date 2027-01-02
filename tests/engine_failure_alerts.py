#!/usr/bin/env python3
"""The real OrderEngine tells the webhook when it can no longer work: a journal
that halts (every request is refused from then on), and a standby that has no
primary. Each once. And that a file it writes to was removed or replaced, while it is idle:
nothing it does itself would notice before the next order.

The journal halts on a real write error: the engine runs under a file-size limit.

Usage: engine_failure_alerts.py <path-to-OrderEngine>
"""
import http.server, json, os, resource, shutil, signal, socket, subprocess, sys, tempfile, threading, time
import urllib.request

ENGINE = sys.argv[1]
TOKEN = "test-token-of-this-run"
WAIT = 60
alerts, procs = [], []
ports = iter(range(23000 + os.getpid() * 50 % 1900, 25000))


class Hook(http.server.BaseHTTPRequestHandler):
    def do_POST(self):
        alerts.append(json.loads(self.rfile.read(int(self.headers["Content-Length"]))))
        self.send_response(200)
        self.end_headers()

    def log_message(self, *_):
        pass


def free_port():
    """Below the range the kernel gives to outgoing connections; never one twice."""
    for port in ports:
        with socket.socket() as s:
            if s.connect_ex(("127.0.0.1", port)) != 0:
                return port


def start(home, name, *flags, limit=None, gateway=0):
    def limited():
        signal.signal(signal.SIGXFSZ, signal.SIG_IGN)   # the write fails, EFBIG, instead
        resource.setrlimit(resource.RLIMIT_FSIZE, (limit, limit))

    log, port = os.path.join(home, name + ".log"), free_port()
    env = {k: v for k, v in os.environ.items() if not k.startswith("OB_")}
    env.update(OB_ADMIN_TOKEN=TOKEN, OB_NO_PARTICIPANT_AUTH="1", OB_NO_PRICE_BAND="1",
               OB_NO_RISK_LIMITS="1", OB_CHAOS_INJECT="1", OB_CHAOS_TOKEN=TOKEN)
    p = subprocess.Popen([ENGINE, "--config", os.path.join(home, "conf"), "--symbols", "1", "--port", str(port),
                          "--gateway-port", str(gateway), "--journal", os.path.join(home, name + ".wal"), *flags],
                         stdout=open(log, "w"), stderr=subprocess.STDOUT, env=env,
                         restore_signals=False, preexec_fn=limited if limit else None)
    procs.append(p)
    return "http://127.0.0.1:%d" % port, log


def healthy(url):
    try:
        return urllib.request.urlopen(url + "/health", timeout=5).status == 200
    except OSError:
        return False


def until(what, log, test):
    end = time.monotonic() + WAIT
    while time.monotonic() < end:
        if got := test():
            return got
        time.sleep(0.05)
    sys.exit("FAIL: %s\nalerts: %s\n%s" % (what, alerts, open(log, errors="replace").read()[-3000:]))


def of(source):
    return [a for a in alerts if a["source"] == source]


def main(home):
    hook = http.server.ThreadingHTTPServer(("127.0.0.1", 0), Hook)
    threading.Thread(target=hook.serve_forever, daemon=True).start()
    with open(os.path.join(home, "conf"), "w") as f:
        f.write("alert_webhook_url = http://127.0.0.1:%d/alerts\n" % hook.server_port)

    # The standby waits its ten seconds meanwhile. Port 1: nobody listens there.
    _, standbyLog = start(home, "standby", "--standby-of", "127.0.0.1:1", "--cluster-id", "c1",
                          "--node-id", "node-b", "--session-schedule", "00:00,00:01,23:58,23:59")

    url, log = start(home, "engine", limit=64 * 1024)
    until("the engine is up", log, lambda: healthy(url))
    orders = [0]

    # Hundreds of orders fill the file: several a round, or until()'s pause after
    # each is most of the wait and a slow machine runs out of it.
    def halted():
        for _ in range(20):
            orders[0] += 1
            q = "orderId=%d&participantId=1&symbolId=0&side=0&price=100&qty=1" % orders[0]
            r = urllib.request.Request("%s/chaos/order?%s" % (url, q),
                                       headers={"Authorization": "Bearer " + TOKEN, "X-Chaos-Token": TOKEN})
            urllib.request.urlopen(r, timeout=20).read()
        return of("Journal")

    until("an alert that the journal halted", log, halted)
    if "[Journal] HALTED" not in open(log).read() or orders[0] < 50:
        sys.exit("FAIL: alerted without a halt, after %d orders" % orders[0])
    until("an alert that the standby has no primary", standbyLog, lambda: of("Replication"))
    # stdout goes to a file here: its lines were held back while nothing was
    # printed on stderr, so a healthy standby's log stayed empty.
    if "[AdminServer] Listening on" not in open(standbyLog).read():
        sys.exit("FAIL: a running engine's log lines are held back")
    time.sleep(1)   # ten more rounds of the loop that sends them
    for source in ("Journal", "Replication"):
        if len(of(source)) != 1 or of(source)[0]["level"] != "FATAL":
            sys.exit("FAIL: not one fatal alert from %s: %s" % (source, alerts))

    del alerts[:]
    store, wal = os.path.join(home, "idle.reports"), os.path.join(home, "idle.wal")
    url, log = start(home, "idle", "--report-store", store, gateway=free_port())
    until("the idle engine is up", log, lambda: "Ready for traffic" in open(log).read() and healthy(url))
    time.sleep(1)
    if of("ReportStore") or of("Journal"):
        sys.exit("FAIL: alerted with both files in place: %s" % alerts)
    os.rename(wal, wal + ".aside")
    until("an alert that the journal's file is gone", log, lambda: of("Journal"))
    # A copy is another file: what the engine writes goes on into the one aside.
    shutil.copyfile(wal + ".aside", wal)
    time.sleep(1)
    if len(of("Journal")) != 1:
        sys.exit("FAIL: not one alert over the removal and the copy: %s" % alerts)
    os.replace(wal + ".aside", wal)   # the file itself: nothing is wrong any more
    time.sleep(1)
    shutil.copyfile(wal, wal + ".copy")
    os.rename(wal, wal + ".aside")
    os.rename(wal + ".copy", wal)
    until("a second alert, that another file has the journal's name", log, lambda: len(of("Journal")) == 2)
    os.replace(wal + ".aside", wal)
    os.rename(store, store + ".aside")
    until("an alert that the report store's file is gone", log, lambda: of("ReportStore"))
    time.sleep(1)
    for source, n in (("Journal", 2), ("ReportStore", 1)):
        if [a["level"] for a in of(source)] != ["FATAL"] * n:
            sys.exit("FAIL: not %d fatal alerts from %s: %s" % (n, source, alerts))
    metrics = urllib.request.urlopen(urllib.request.Request(
        url + "/metrics", headers={"Authorization": "Bearer " + TOKEN}), timeout=20).read()
    if json.loads(metrics)["gatewayReportStoreFailed"] != 1:
        sys.exit("FAIL: the store did not fail, so requests are still taken")

    # The standby from the start, which never had a primary: another file under
    # its journal's name halts it, as it would an engine that trades.
    del alerts[:]
    wal = os.path.join(home, "standby.wal")
    shutil.copyfile(wal, wal + ".copy")
    os.rename(wal, wal + ".aside")
    os.rename(wal + ".copy", wal)
    until("an alert that the standby's journal halted", standbyLog, lambda: of("Journal"))
    time.sleep(1)
    if len(of("Journal")) != 1 or "HALTED" not in of("Journal")[0]["message"]:
        sys.exit("FAIL: not one alert that the standby's journal halted: %s" % alerts)
    print("PASS: a halted journal, a standby without a primary and a removed or replaced file each send one alert")


if __name__ == "__main__":
    with tempfile.TemporaryDirectory(prefix="ob_alerts_") as d:
        try:
            main(d)
        finally:
            for p in procs:
                p.kill()
                p.wait()
