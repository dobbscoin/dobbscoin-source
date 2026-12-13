#!/usr/bin/env python3
"""Network alerts between EndTimes and the real (BOB) 0.14.1 daemon, on regtest.

The 0.14.1 regtest alert key is the 0.14 testnet key, whose private key is
published in the 0.14 source (chainparams.cpp). EndTimes regtest has its own
test key; -alertpubkey (regtest only) points it at the 0.14 key, so both sides
verify the same signatures. Nothing here uses a mainnet key or port.

Topology:  A (EndTimes) -> O (0.14.1) <- B (EndTimes)      A and B never connect,
so whatever B sees from A, and A sees from B, went through the 0.14.1 node.

  1. A signed-offline alert (signalert.py) submitted on A reaches O (shown in its
     getinfo "errors") and B: EndTimes -> 0.14 -> EndTimes relay.
  2. An alert made by 0.14.1's own sendalert RPC on O reaches A and B and verifies:
     0.14 signing + serialization accepted by EndTimes.
  3. Cancel made on O (cancelupto) removes alerts on A and B.
  4. Cancel made on A (setCancel) removes an alert on O.
  5. On connect: a fresh EndTimes node C gets O's alerts, a fresh 0.14.1 node O2
     gets A's alerts.
  6. A forged alert (wrong key) sent by A's operator is refused before relay, and a
     forged one injected straight into O over P2P is refused by O and never reaches
     A or B.

usage: alert_interop_014.py <workdir> [--ref ~/bob-rebase/ref-0.14.1] [--port0 29700]
"""
import argparse, importlib.util, os, shutil, socket, struct, sys, time, hashlib

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
from sw2m import Checks, Node, say  # noqa: E402

SRC = os.path.abspath(os.path.join(HERE, "..", ".."))
spec = importlib.util.spec_from_file_location("signalert", os.path.join(SRC, "contrib", "alert", "signalert.py"))
sig = importlib.util.module_from_spec(spec)
spec.loader.exec_module(sig)

OLD_KEY_PRIV = "a8570b10717882f8158db3733323da0b427ea15d62149c03ed5ec4ae6d8f6cbd"
OLD_KEY_PUB = sig.ALERT_PUBKEYS["test"]
WRONG_PRIV = "0000000000000000000000000000000000000000000000000000000000000077"
INT_MAX = 2**31 - 1
REGTEST_MAGIC = bytes.fromhex("fabfb5da")


def wait(f, t=30):
    end = time.time() + t
    while time.time() < end:
        try:
            if f():
                return True
        except Exception:
            pass
        time.sleep(0.25)
    return False


def make(priv, **kw):
    now = int(time.time())
    fields = {"version": 1, "relayuntil": now + 3600, "expiration": now + 86400, "id": 1, "cancel": 0,
              "setcancel": [], "minver": 0, "maxver": INT_MAX, "subver": [], "priority": 1000,
              "comment": "", "statusbar": "", "reserved": ""}
    fields.update(kw)
    return sig.make_alert(fields, int(priv, 16)).hex()


def ids(n):
    return sorted(a["id"] for a in n.getalerts())


def p2p_send_raw(port, command, payload):
    """Minimal P2P client: version/verack handshake, then one message."""
    def msg(cmd, body):
        chk = hashlib.sha256(hashlib.sha256(body).digest()).digest()[:4]
        return REGTEST_MAGIC + cmd.encode().ljust(12, b"\0") + struct.pack("<I", len(body)) + chk + body
    addr = struct.pack("<Q", 1) + b"\0" * 10 + b"\xff\xff" + bytes([127, 0, 0, 1]) + struct.pack(">H", port)
    ver = struct.pack("<iQq", 70005, 1, int(time.time())) + addr + addr + struct.pack("<Q", 42) + \
        b"\x0b/forger:0.1/" + struct.pack("<i", 0) + b"\x00"
    s = socket.create_connection(("127.0.0.1", port), timeout=10)
    s.sendall(msg("version", ver))
    time.sleep(1)
    s.sendall(msg("verack", b""))
    time.sleep(0.5)
    s.sendall(msg(command, payload))
    time.sleep(1)
    s.close()


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("work")
    ap.add_argument("--ref", default=os.path.expanduser("~/bob-rebase/ref-0.14.1"))
    ap.add_argument("--newbin", default=os.path.join(SRC, "src", "dobbscoind"))
    ap.add_argument("--port0", type=int, default=29700)
    a = ap.parse_args()
    shutil.rmtree(a.work, ignore_errors=True)
    os.makedirs(a.work)
    oldenv = dict(os.environ, LD_LIBRARY_PATH=os.path.join(a.ref, "lib"))
    oldbin = os.path.join(a.ref, "dobbscoind")
    newx = ["-alertpubkey=" + OLD_KEY_PUB]
    p = a.port0
    c = Checks()
    nodes = []
    try:
        A = Node(a.work, "A", "new", a.newbin, p + 0, p + 1, newx); nodes.append(A)
        O = Node(a.work, "O", "old", oldbin, p + 2, p + 3, ["-debug=alert"], env=oldenv); nodes.append(O)
        B = Node(a.work, "B", "new", a.newbin, p + 4, p + 5, newx); nodes.append(B)
        say("0.14.1: %s   EndTimes: %s" % (O.getinfo()["version"], A.getnetworkinfo()["subversion"]))
        A.addnode(O.addr, "onetry")
        B.addnode(O.addr, "onetry")
        c.ok(wait(lambda: len(O.getpeerinfo()) == 2), "A and B connected to the 0.14.1 node")
        c.ok(wait(lambda: [p["version"] for p in A.getpeerinfo() + B.getpeerinfo()] == [70005, 70005]), "A and B each have one peer, the 0.14.1 node (protocol 70005)")

        say("1. EndTimes-signed alert: A -> 0.14.1 -> B")
        h1 = make(OLD_KEY_PRIV, id=101, priority=1500, statusbar="From EndTimes via signalert")
        r = A.submitalert(h1)
        c.ok(r["result"] == "accepted" and r["relayed"] == 1, "A accepted and sent it to its one peer", r["relayed"])
        c.ok(wait(lambda: O.getinfo()["errors"] == "From EndTimes via signalert"), "0.14.1 shows it (getinfo errors)",
             O.getinfo()["errors"])
        c.ok(O.grep("accepted alert 101"), "0.14.1 log: accepted alert 101")
        c.ok(wait(lambda: ids(B) == [101]), "B got it through 0.14.1")
        c.ok(B.getnetworkinfo()["warnings"] == "From EndTimes via signalert", "B shows it")

        say("2. Alert from 0.14.1's own sendalert RPC: O -> A, B")
        r = O.sendalert(OLD_KEY_PRIV, "From 0.14.1 sendalert", 0, INT_MAX, 2000, 102)
        c.ok(r["relayed_to"] == 2, "0.14.1 relayed it to 2 peers", r)
        c.ok(wait(lambda: ids(A) == [101, 102] and ids(B) == [101, 102]), "A and B accepted the 0.14-signed alert")
        c.ok(A.getnetworkinfo()["warnings"] == "From 0.14.1 sendalert", "A shows it (higher priority)")
        ha = [x for x in A.getalerts() if x["id"] == 102][0]
        c.ok(ha["hash"] == r["hash"], "same alert hash on both lines", ha["hash"])

        say("3. Cancel made on 0.14.1 (cancelupto 102)")
        r = O.sendalert(OLD_KEY_PRIV, "0.14.1 cancels 101-102", 0, INT_MAX, 500, 103, 102)
        c.ok(wait(lambda: ids(A) == [103] and ids(B) == [103]), "A and B dropped 101 and 102", str((ids(A), ids(B))))
        c.ok(A.err("submitalert", h1).endswith("cancelled"), "late copy of 101 refused on A")

        say("4. Cancel made on EndTimes (setCancel 103)")
        pos = O.logpos()
        h4 = make(OLD_KEY_PRIV, id=104, setcancel=[103], priority=1200, statusbar="EndTimes cancels 103")
        A.submitalert(h4)
        c.ok(wait(lambda: O.grep("cancelling alert 103", pos)), "0.14.1 log: cancelling alert 103")
        c.ok(wait(lambda: O.getinfo()["errors"] == "EndTimes cancels 103"), "0.14.1 now shows 104")
        c.ok(wait(lambda: ids(B) == [104]), "B: 103 gone, 104 held (via 0.14.1)")

        say("5. On connect")
        C = Node(a.work, "C", "new", a.newbin, p + 6, p + 7, newx); nodes.append(C)
        C.addnode(O.addr, "onetry")
        c.ok(wait(lambda: ids(C) == [104]), "new EndTimes node C got 104 from 0.14.1 on connect")
        O2 = Node(a.work, "O2", "old", oldbin, p + 8, p + 9, ["-debug=alert"], env=oldenv); nodes.append(O2)
        O2.addnode(A.addr, "onetry")
        c.ok(wait(lambda: O2.getinfo()["errors"] == "EndTimes cancels 103"), "new 0.14.1 node O2 got 104 from A on connect",
             O2.getinfo()["errors"])

        say("6. Forgeries")
        hf = make(WRONG_PRIV, id=105, priority=9000, statusbar="FORGED")
        c.ok("bad signature" in A.err("submitalert", hf), "A refuses a wrong-key alert over RPC")
        pos = O.logpos()
        p2p_send_raw(O.p2p, "alert", bytes.fromhex(hf))
        c.ok(wait(lambda: O.grep("verify signature failed", pos), 10), "0.14.1 refuses the forged alert over P2P")
        time.sleep(2)
        c.ok(ids(A) == [104] and ids(B) == [104], "forged alert never reached A or B", str((ids(A), ids(B))))
        c.ok(O.getinfo()["errors"] == "EndTimes cancels 103", "0.14.1 still shows the real alert")
        pos = A.logpos()
        p2p_send_raw(A.p2p, "alert", bytes.fromhex(hf))
        c.ok(wait(lambda: A.grep("bad signature", pos), 10), "A refuses the forged alert over P2P")
        c.ok(O.getinfo()["errors"] == "EndTimes cancels 103" and ids(B) == [104], "and does not relay it")
    finally:
        for n in nodes:
            try:
                n.stop()
            except Exception:
                pass
        for n in nodes:
            try:
                n.proc.wait(60)
            except Exception:
                n.proc.kill()
    return c.finish("alert interop EndTimes <-> 0.14.1")


if __name__ == "__main__":
    sys.exit(main())
