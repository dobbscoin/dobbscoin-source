#!/usr/bin/env python3
# Copyright (c) 2026 The Dobbscoin Developers
# Distributed under the MIT software license, see the accompanying
# file COPYING or http://www.opensource.org/licenses/mit-license.php.
"""(BOB) network alerts on regtest.

Alerts are signed offline with contrib/alert/signalert.py (imported here, so
the signer is tested too) and injected with submitalert or over P2P.

- a valid alert is accepted, shown (getnetworkinfo warnings, getalerts,
  -alertnotify) and relayed hop by hop; a new peer gets it on connect, in the
  exact bytes the signer produced
- forged alerts (wrong key, tampered payload, malformed final alert,
  oversized) are refused over RPC and P2P, and not relayed
- cancel (nCancel and setCancel) removes earlier alerts, and a cancelled
  alert arriving late is refused
- expiry removes an alert; an expired alert is refused
- -alertpubkey (regtest only) swaps the key, e.g. for 0.14 regtest interop
"""
import importlib.util
import os
import time

from test_framework.messages import msg_alert
from test_framework.p2p import P2PInterface
from test_framework.test_framework import BitcoinTestFramework
from test_framework.util import assert_equal, assert_raises_rpc_error

# Regtest alert key (test-only; also in src/test/alert_tests.cpp).
REGTEST_ALERT_PRIVKEY = "1556b715236dfe20c99983f1b988f7c5b76dc7e14cb8b4436e082fb2e99b433c"
WRONG_PRIVKEY = "0000000000000000000000000000000000000000000000000000000000000077"
# 0.14 line testnet/regtest alert key; its private key is published in the 0.14 source.
OLD_TESTNET_PRIVKEY = "a8570b10717882f8158db3733323da0b427ea15d62149c03ed5ec4ae6d8f6cbd"
INT_MAX = 2**31 - 1
NOW = 1765000000


class AlertCollector(P2PInterface):
    def __init__(self):
        super().__init__()
        self.alerts = []

    def on_alert(self, message):
        self.alerts.append(message.serialize().hex())


class AlertBobTest(BitcoinTestFramework):
    def set_test_params(self):
        self.num_nodes = 3
        self.setup_clean_chain = True

    def setup_network(self):
        self.notify_file = os.path.join(self.options.tmpdir, "alertnotify.txt")
        self.extra_args = [[], [], ["-alertnotify=echo %%s >> %s" % self.notify_file]]
        self.setup_nodes()
        # A line: 0 - 1 - 2, so anything reaching node2 from node0 was relayed by node1.
        self.connect_nodes(0, 1)
        self.connect_nodes(1, 2)

    def load_signer(self):
        path = os.path.join(self.config["environment"]["SRCDIR"], "contrib", "alert", "signalert.py")
        spec = importlib.util.spec_from_file_location("signalert", path)
        mod = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(mod)
        return mod

    def alert(self, privhex=REGTEST_ALERT_PRIVKEY, **kw):
        fields = {"version": 1, "relayuntil": NOW + 3600, "expiration": NOW + 86400, "id": 1,
                  "cancel": 0, "setcancel": [], "minver": 0, "maxver": INT_MAX, "subver": [],
                  "priority": 1000, "comment": "", "statusbar": "", "reserved": ""}
        fields.update(kw)
        return self.sig.make_alert(fields, int(privhex, 16)).hex()

    def ids(self, node):
        return sorted(a["id"] for a in node.getalerts())

    def wait_ids(self, ids, nodes=None):
        for n in nodes or self.nodes:
            self.wait_until(lambda: self.ids(n) == ids, timeout=20)

    def run_test(self):
        self.sig = self.load_signer()
        for n in self.nodes:
            n.setmocktime(NOW)
        n0, n1, n2 = self.nodes

        self.log.info("The offline signer agrees with the node on keys")
        assert_equal(self.sig.pubkey_of(int(REGTEST_ALERT_PRIVKEY, 16)).hex(), self.sig.ALERT_PUBKEYS["regtest"])

        self.log.info("Valid alert: accepted, shown, relayed through node1 to node2")
        a1 = self.alert(id=1, statusbar="Alert one: upgrade to EndTimes")
        res = n0.submitalert(a1)
        assert_equal(res["result"], "accepted")
        assert_equal(res["id"], 1)
        assert_equal(res["relayed"], 1)
        self.wait_ids([1])
        for n in self.nodes:
            assert_equal(n.getnetworkinfo()["warnings"], "Alert one: upgrade to EndTimes")
            a = n.getalerts()[0]
            assert_equal((a["appliestome"], a["ineffect"], a["priority"]), (True, True, 1000))
        self.wait_until(lambda: os.path.exists(self.notify_file))
        with open(self.notify_file, encoding="utf8") as f:
            assert_equal(f.read().strip(), "Alert one: upgrade to EndTimes")
        assert_equal(n0.submitalert(a1)["result"], "duplicate")

        self.log.info("A new peer gets held alerts on connect, byte for byte as signed")
        p = n2.add_p2p_connection(AlertCollector())
        self.wait_until(lambda: len(p.alerts) == 1)
        assert_equal(p.alerts[0], a1)
        n2.disconnect_p2ps()

        self.log.info("Forged alerts are refused over RPC")
        forged = self.alert(WRONG_PRIVKEY, id=9, priority=5000, statusbar="forged")
        assert_raises_rpc_error(-26, "bad signature", n0.submitalert, forged)
        raw = bytearray(bytes.fromhex(self.alert(id=9, statusbar="tampered")))
        raw[40] ^= 1
        assert_raises_rpc_error(-26, "bad signature", n0.submitalert, raw.hex())
        bad_final = self.alert(id=INT_MAX, expiration=INT_MAX, cancel=INT_MAX - 1, priority=INT_MAX,
                               statusbar="All is well, ignore earlier alerts")
        assert_raises_rpc_error(-26, "malformed final alert", n0.submitalert, bad_final)
        assert_raises_rpc_error(-26, "expired", n0.submitalert, self.alert(id=9, expiration=NOW - 1, statusbar="old"))
        assert_raises_rpc_error(-22, "Alert decode failed", n0.submitalert, a1 + "00")
        assert_raises_rpc_error(-26, "too large", n0.submitalert, "00" * 8193)

        self.log.info("Forged alerts are refused over P2P and not relayed")
        p = n1.add_p2p_connection(P2PInterface())
        msg = msg_alert()
        msg.deserialize(__import__("io").BytesIO(bytes.fromhex(forged)))
        with n1.assert_debug_log(["invalid alert", "bad signature"]):
            p.send_and_ping(msg)
        big = msg_alert(b"\x01" * 9000, b"\x02" * 70)
        with n1.assert_debug_log(["oversized alert"]):
            p.send_and_ping(big)
        n1.disconnect_p2ps()
        time.sleep(1)
        assert_equal(self.ids(n0), [1])
        assert_equal(self.ids(n2), [1])

        self.log.info("A valid alert sent over P2P is accepted and relayed both ways")
        a2 = self.alert(id=2, priority=500, statusbar="Alert two, low priority")
        p = n1.add_p2p_connection(P2PInterface())
        msg = msg_alert()
        msg.deserialize(__import__("io").BytesIO(bytes.fromhex(a2)))
        p.send_and_ping(msg)
        self.wait_ids([1, 2])
        # Lower priority than alert one: the status bar keeps alert one.
        assert_equal(n2.getnetworkinfo()["warnings"], "Alert one: upgrade to EndTimes")
        n1.disconnect_p2ps()

        self.log.info("Cancel: nCancel drops earlier ids, a late copy is refused")
        a3 = self.alert(id=3, cancel=2, priority=2000, statusbar="Alert three cancels one and two")
        assert_equal(n2.submitalert(a3)["result"], "accepted")
        self.wait_ids([3])
        for n in self.nodes:
            assert_equal(n.getnetworkinfo()["warnings"], "Alert three cancels one and two")
        assert_raises_rpc_error(-26, "cancelled", n0.submitalert, a1)

        self.log.info("Cancel: setCancel drops one id")
        a4 = self.alert(id=4, statusbar="Alert four")
        n0.submitalert(a4)
        self.wait_ids([3, 4])
        n0.submitalert(self.alert(id=5, setcancel=[4], priority=1, statusbar="Alert five cancels four"))
        self.wait_ids([3, 5])

        self.log.info("Alerts for other user agents are held and relayed but not shown")
        n0.submitalert(self.alert(id=6, priority=9000, subver=["/Dobbscoin:0.14.1/"], statusbar="For 0.14 only"))
        self.wait_ids([3, 5, 6])
        for n in self.nodes:
            assert_equal(n.getnetworkinfo()["warnings"], "Alert three cancels one and two")
            assert not [a for a in n.getalerts() if a["id"] == 6 and a["appliestome"]]

        self.log.info("Expiry")
        n0.submitalert(self.alert(id=7, expiration=NOW + 600, priority=3000, statusbar="Short alert"))
        self.wait_ids([3, 5, 6, 7])
        assert_equal(n2.getnetworkinfo()["warnings"], "Short alert")
        for n in self.nodes:
            n.setmocktime(NOW + 601)
        self.wait_ids([3, 5, 6])
        assert_equal(n2.getnetworkinfo()["warnings"], "Alert three cancels one and two")
        for n in self.nodes:
            n.setmocktime(NOW + 86400)
        self.wait_ids([])
        for n in self.nodes:
            assert "Alert" not in n.getnetworkinfo()["warnings"]
        with open(self.notify_file, encoding="utf8") as f:
            notified = f.read().splitlines()
        assert "For 0.14 only" not in notified
        assert "Short alert" in notified

        self.log.info("-alertpubkey swaps the regtest key; bad values are refused")
        self.stop_node(2)
        self.nodes[2].assert_start_raises_init_error(["-alertpubkey=00"], "Error: Invalid -alertpubkey '00'")
        self.start_node(2, ["-alertpubkey=" + self.sig.ALERT_PUBKEYS["test"]])
        n2 = self.nodes[2]
        n2.setmocktime(NOW)
        assert_raises_rpc_error(-26, "bad signature", n2.submitalert, self.alert(id=10, statusbar="regtest key"))
        res = n2.submitalert(self.alert(OLD_TESTNET_PRIVKEY, id=10, statusbar="0.14 regtest key"))
        assert_equal(res["result"], "accepted")


if __name__ == '__main__':
    AlertBobTest().main()
