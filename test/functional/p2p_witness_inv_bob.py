#!/usr/bin/env python3
# Copyright (c) 2026 The Dobbscoin developers
# Distributed under the MIT software license, see the accompanying
# file COPYING or http://www.opensource.org/licenses/mit-license.php.
"""(BOB) A transaction that carries witness data is never announced to a peer
without NODE_WITNESS.

EndTimes already refuses to serve such a transaction to a 0.14 peer (it would go out
stripped, and a 0.14 miner would mine the stripped copy into a block every upgraded
node rejects). Announcing it anyway only made the old peer ask and get NOTFOUND.
Now: a witness peer is told about both a witness spend and a legacy spend; a
non-witness peer is told about the legacy spend only, and still gets NOTFOUND if it
asks for the witness one.
"""

import time

from test_framework.messages import CInv, MSG_TX, NODE_BLOOM, NODE_NETWORK, msg_getdata, msg_mempool, msg_sendaddrv2, msg_verack
from test_framework.p2p import P2PInterface
from test_framework.test_framework import BitcoinTestFramework
from test_framework.util import assert_equal

ACTIVATION = 300  # regtest: AuxPoW at 10, CLTV at 150


class InvCollector(P2PInterface):
    def __init__(self, old_node=False):
        super().__init__()
        self.old_node = old_node  # act like a 0.14 peer: no wtxidrelay
        self.seen = set()
        self.notfound = set()

    def on_version(self, message):
        if not self.old_node:
            return super().on_version(message)
        if self.support_addrv2:
            self.send_message(msg_sendaddrv2())
        self.send_message(msg_verack())
        self.nServices = message.nServices

    def on_inv(self, message):
        for inv in message.inv:
            self.seen.add(inv.hash)

    def on_notfound(self, message):
        for inv in message.vec:
            self.notfound.add(inv.hash)


class WitnessInvBobTest(BitcoinTestFramework):
    def set_test_params(self):
        self.num_nodes = 1
        self.setup_clean_chain = True
        self.extra_args = [["-segwitheight=%d" % ACTIVATION, "-csvheight=%d" % ACTIVATION,
                            "-whitelist=noban@127.0.0.1", "-peerbloomfilters=1"]]

    def skip_test_if_missing_module(self):
        self.skip_if_no_wallet()

    def run_test(self):
        node = self.nodes[0]
        node.generatetoaddress(ACTIVATION + 10, node.getnewaddress("", "legacy"))
        assert node.getblockchaininfo()["softforks"]["segwit"]["active"]

        # a confirmed bech32 coin to spend with a witness, and a legacy one
        b32 = node.getnewaddress("", "bech32")
        leg = node.getnewaddress("", "legacy")
        node.sendtoaddress(b32, 10)
        node.sendtoaddress(leg, 10)
        node.generatetoaddress(1, node.getnewaddress("", "legacy"))
        utxos = {u["address"]: u for u in node.listunspent(1, 9999999, [b32, leg])}

        def spend(u):
            raw = node.createrawtransaction([{"txid": u["txid"], "vout": u["vout"]}],
                                            {node.getnewaddress("", "legacy"): 9.99})
            return node.signrawtransactionwithwallet(raw)["hex"]

        wit_peer = node.add_p2p_connection(InvCollector())                       # NODE_NETWORK|NODE_WITNESS
        old_peer = node.add_p2p_connection(InvCollector(old_node=True), services=NODE_NETWORK)

        wit_txid = node.sendrawtransaction(spend(utxos[b32]))
        wit_tx = node.getrawtransaction(wit_txid, True)
        assert wit_tx["hash"] != wit_txid, "the bech32 spend must carry witness data"
        leg_txid = node.sendrawtransaction(spend(utxos[leg]))
        assert_equal(node.getrawtransaction(leg_txid, True)["hash"], leg_txid)

        # the witness peer hears about both (by wtxid: it negotiated wtxidrelay)
        wit_peer.wait_until(lambda: {int(wit_tx["hash"], 16), int(leg_txid, 16)} <= wit_peer.seen, timeout=60)
        # the old peer hears about the legacy spend ...
        old_peer.wait_until(lambda: int(leg_txid, 16) in old_peer.seen, timeout=60)
        # ... and, over a few more trickle rounds, never about the witness spend
        time.sleep(15)
        assert int(wit_txid, 16) not in old_peer.seen, "witness tx was announced to a non-witness peer"
        self.log.info("non-witness peer was told about the legacy spend only")

        # asking anyway still gets NOTFOUND, as before
        old_peer.send_and_ping(msg_getdata([CInv(MSG_TX, int(wit_txid, 16))]))
        old_peer.wait_until(lambda: int(wit_txid, 16) in old_peer.notfound, timeout=30)
        self.log.info("a direct getdata for the witness tx from the old peer is answered NOTFOUND")

        # BIP35: fresh peers that ask for the whole mempool. Both txs are already in it,
        # so the trickle path tells new peers nothing; only the mempool reply does.
        wit_peer2 = node.add_p2p_connection(InvCollector())
        old_peer2 = node.add_p2p_connection(InvCollector(old_node=True), services=NODE_NETWORK | NODE_BLOOM)
        wit_peer2.send_and_ping(msg_mempool())
        old_peer2.send_and_ping(msg_mempool())
        wit_peer2.wait_until(lambda: {int(wit_tx["hash"], 16), int(leg_txid, 16)} <= wit_peer2.seen, timeout=60)
        old_peer2.wait_until(lambda: int(leg_txid, 16) in old_peer2.seen, timeout=60)
        time.sleep(5)
        assert int(wit_txid, 16) not in old_peer2.seen and int(wit_tx["hash"], 16) not in old_peer2.seen, \
            "witness tx was listed to a non-witness peer in a BIP35 mempool reply"
        self.log.info("BIP35 mempool reply to the non-witness peer lists the legacy spend only")


if __name__ == '__main__':
    WitnessInvBobTest().main()
