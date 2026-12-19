#!/usr/bin/env python3
# Copyright (c) 2026 The Ferrite Core developers
# Distributed under the MIT software license, see the accompanying
# file COPYING or http://www.opensource.org/licenses/mit-license.php.
"""Test the payments of a wallet started with -changetype=mweb or with -addresstype=mweb.

The change type of a payment is the type of its transparent change output, and an MWEB address has no output
script. The change of a transaction with an MWEB part goes to the wallet's MWEB change address inside the MWEB part
in any case. The wallet took "mweb" as the change type all the same, from -changetype=mweb, or from
-addresstype=mweb for a payment that paid no native segwit address, and every such payment ended in an internal
error, whatever it paid. Now a change type "mweb" counts as not given, and where the change type would be the
default address type "mweb", it is bech32. A wallet still loads with -changetype=mweb and says so in the debug log.

The same payments are made on a node with each option and on a reference node with neither: transparent payments
to each type of address, from sendtoaddress, sendmany, bumpfee and the funding calls, and payments with an MWEB part
(MWEB to MWEB, peg-out, peg-in and one that spends both kinds of coins). Each succeeds, spends the kind of coins that
it has to, and leaves its change where the reference node leaves it, with the transparent change type of the rule.
A node with -addresstype=p2sh-segwit -changetype=mweb shows that the default rule decides: its change is p2sh-segwit
where no recipient has a native segwit address. No coin is lost, refused payments take no keys, and every wallet
shows the same after a rescan and after a restart.
"""

from decimal import Decimal

from test_framework.address import ADDRESS_BCRT1_UNSPENDABLE
from test_framework.fec_util import setup_mweb_chain
from test_framework.test_framework import BitcoinTestFramework
from test_framework.util import assert_equal, assert_raises_rpc_error

# Output types as decodescript names them, and the MWEB.
BECH32 = 'witness_v0_keyhash'
P2SH_SEGWIT = 'scripthash'
TRANSPARENT = 'transparent'
MWEB = 'mweb'

# Where a payment leaves its change: in the MWEB, or in a transparent output whose type can depend on whether a
# recipient has a native segwit address.
CHANGE_IN_MWEB = 'MWEB'
CHANGE_TRANSPARENT = 'transparent, no native segwit recipient'
CHANGE_TRANSPARENT_SEGWIT = 'transparent, a native segwit recipient'

# Name, options, and the transparent change type of a payment without and with a native segwit recipient.
NODES = [
    ('reference', [], BECH32, BECH32),
    ('-changetype=mweb', ['-changetype=mweb'], BECH32, BECH32),
    ('-addresstype=mweb', ['-addresstype=mweb'], BECH32, BECH32),
    # Bech32 change only for a payment to a native segwit address: "mweb" counts as not given, it is not bech32.
    ('-addresstype=p2sh-segwit -changetype=mweb', ['-addresstype=p2sh-segwit', '-changetype=mweb'], P2SH_SEGWIT, BECH32),
]
# -mempoolreplacement=1 lets the mempool take the replacement that bumpfee makes, and the whitelist has the nodes
# relay each payment at once, so that every mempool is empty once the payments are mined.
COMMON_ARGS = ['-mempoolreplacement=1', '-whitelist=noban@127.0.0.1']

LOG_LINE = "-changetype=mweb is not a type of transparent change"
AMOUNT = Decimal('0.1')
COIN = Decimal('3')
TRANSPARENT_COINS = 4
MWEB_COINS = 2
# A transparent coin larger than all other coins together, which the peg-in spends alone.
LARGE_COIN = Decimal('25')
# What the peg-in and the payment from both kinds of coins pay beyond the coins that cannot pay them.
MARGIN = Decimal('0.5')
REFUSED_ATTEMPTS = 3


class MWEBWalletChangeTypeTest(BitcoinTestFramework):
    def set_test_params(self):
        self.setup_clean_chain = True
        self.num_nodes = len(NODES)
        self.extra_args = [COMMON_ARGS + options for _, options, _, _ in NODES]

    def skip_test_if_missing_module(self):
        self.skip_if_no_wallet()

    def mine(self, node):
        """Mine the node's mempool into a block that pays no wallet, so that only payments change the balances."""
        node.generatetoaddress(1, ADDRESS_BCRT1_UNSPENDABLE)
        self.sync_blocks()

    def coin_totals(self, payer):
        """The value of the wallet's transparent coins and of its MWEB coins."""
        coins = payer.listunspent()
        return (sum(coin['amount'] for coin in coins if 'vout' in coin),
                sum(coin['amount'] for coin in coins if 'vout' not in coin))

    def input_kinds(self, payer, txid):
        vin = payer.gettransaction(txid=txid, verbose=True)['decoded']['vin']
        return {MWEB if txin['ismweb'] else TRANSPARENT for txin in vin}

    def change_of(self, payer, txid):
        """The types of the coins that a mined payment left in the paying wallet, which are its change."""
        change = []
        for coin in payer.listunspent():
            if coin['txid'] == txid:
                assert payer.getaddressinfo(coin['address'])['ischange']
                change.append(self.nodes[0].decodescript(coin['scriptPubKey'])['type'] if 'vout' in coin else MWEB)
        return change

    def next_change_key(self, payer):
        """Takes the next key of the wallet's change chain and returns its index (hdkeypath m/0'/1'/<index>')."""
        return int(payer.getaddressinfo(payer.getrawchangeaddress('bech32'))['hdkeypath'].split('/')[-1].rstrip("'"))

    def next_mweb_key(self, payer):
        """Takes the next MWEB key of the wallet and returns its index (hdkeypath x/<index>)."""
        return int(payer.getaddressinfo(payer.getnewaddress(address_type=MWEB))['hdkeypath'].split('/')[-1])

    def total_balance(self):
        """The coins of all wallets of all nodes."""
        total = Decimal(0)
        for node in self.nodes:
            for name in node.listwallets():
                balances = node.get_wallet_rpc(name).getbalances()['mine']
                total += balances['trusted'] + balances['untrusted_pending'] + balances['immature']
        return total

    def wallet_states(self, node):
        states = {}
        for name in sorted(node.listwallets()):
            wallet = node.get_wallet_rpc(name)
            states[name] = {
                'balances': wallet.getbalances(),
                'unspent': wallet.listunspent(minconf=0),
                'transactions': wallet.listtransactions('*', 10000, 0, True),
                'wallet transactions': wallet.listwallettransactions(),
            }
        return states

    def check_log_line(self, i):
        """A wallet that loads on a node with -changetype=mweb writes the log line, and on another node it does not."""
        if '-changetype=mweb' in self.extra_args[i]:
            return self.nodes[i].assert_debug_log(expected_msgs=[LOG_LINE])
        return self.nodes[i].assert_debug_log(expected_msgs=[], unexpected_msgs=[LOG_LINE])

    # The payments. Each returns the txid of the transaction that is mined.

    def pay_bumped(self, payer, node):
        txid = payer.sendtoaddress(address=self.address['legacy'], amount=AMOUNT, replaceable=True, fee_rate=10)
        return payer.bumpfee(txid, {'fee_rate': 20})['txid']

    def pay_fundrawtransaction(self, payer, node):
        funded = payer.fundrawtransaction(node.createrawtransaction([], {self.address['legacy']: AMOUNT}))
        return node.sendrawtransaction(payer.signrawtransactionwithwallet(funded['hex'])['hex'])

    def pay_walletcreatefundedpsbt(self, payer, node):
        psbt = payer.walletcreatefundedpsbt([], {self.address['p2sh-segwit']: AMOUNT})['psbt']
        return node.sendrawtransaction(node.finalizepsbt(payer.walletprocesspsbt(psbt)['psbt'])['hex'])

    def pay_from_mweb_coins(self, payer, node):
        """A payment to a transparent address that has to use MWEB coins: the transparent coins are locked."""
        transparent_coins = [{'txid': coin['txid'], 'vout': coin['vout']} for coin in payer.listunspent() if 'vout' in coin]
        payer.lockunspent(False, transparent_coins)
        txid = payer.sendtoaddress(self.address['legacy'], AMOUNT)
        payer.lockunspent(True, transparent_coins)
        return txid

    def pay_pegin(self, payer, node):
        """A payment to an MWEB address of more than all coins but the large one. Coin selection takes the smallest
        coin that pays an amount alone where the smaller coins together do not, so the large coin pays it alone."""
        transparent, mweb = self.coin_totals(payer)
        others = transparent + mweb - LARGE_COIN
        assert LARGE_COIN > others + 2 * MARGIN
        return payer.sendtoaddress(self.address[MWEB], others + MARGIN)

    def pay_from_both(self, payer, node):
        """A payment to a transparent address of more than either kind of coins pays."""
        return payer.sendtoaddress(self.address['p2sh-segwit'], max(self.coin_totals(payer)) + MARGIN)

    def pay_to(self, address_type):
        return lambda payer, node: payer.sendtoaddress(self.address[address_type], AMOUNT)

    def payments(self):
        """What each payment is, how it is made, the kinds of coins it spends and where it leaves its change."""
        address = self.address
        return [
            ("sendtoaddress to a legacy address", self.pay_to('legacy'), {TRANSPARENT}, CHANGE_TRANSPARENT),
            ("sendtoaddress to a p2sh-segwit address", self.pay_to('p2sh-segwit'), {TRANSPARENT}, CHANGE_TRANSPARENT),
            ("sendtoaddress to a bech32 address", self.pay_to('bech32'), {TRANSPARENT}, CHANGE_TRANSPARENT_SEGWIT),
            ("sendmany to a legacy and a p2sh-segwit address",
             lambda payer, node: payer.sendmany('', {address['legacy']: AMOUNT, address['p2sh-segwit']: AMOUNT}),
             {TRANSPARENT}, CHANGE_TRANSPARENT),
            ("bumpfee of a payment to a legacy address", self.pay_bumped, {TRANSPARENT}, CHANGE_TRANSPARENT),
            ("fundrawtransaction to a legacy address", self.pay_fundrawtransaction, {TRANSPARENT}, CHANGE_TRANSPARENT),
            ("walletcreatefundedpsbt to a p2sh-segwit address", self.pay_walletcreatefundedpsbt,
             {TRANSPARENT}, CHANGE_TRANSPARENT),
            ("send to a bech32 address", lambda payer, node: payer.send({address['bech32']: AMOUNT})['txid'],
             {TRANSPARENT}, CHANGE_TRANSPARENT_SEGWIT),
            ("sendtoaddress to an MWEB address (MWEB to MWEB)", self.pay_to(MWEB), {MWEB}, CHANGE_IN_MWEB),
            ("a payment from MWEB coins to a legacy address (peg-out)", self.pay_from_mweb_coins,
             {MWEB}, CHANGE_IN_MWEB),
            ("a payment from a transparent coin to an MWEB address (peg-in)", self.pay_pegin,
             {TRANSPARENT}, CHANGE_IN_MWEB),
            ("a payment from both kinds of coins to a p2sh-segwit address", self.pay_from_both,
             {TRANSPARENT, MWEB}, CHANGE_IN_MWEB),
        ]

    def run_test(self):
        node = self.nodes[0]
        setup_mweb_chain(node)
        self.sync_all()
        funder = node.get_wallet_rpc(self.default_wallet_name)
        node.createwallet(wallet_name='receiver')
        receiver = node.get_wallet_rpc('receiver')
        self.address = {address_type: receiver.getnewaddress(address_type=address_type)
                        for address_type in ('legacy', 'p2sh-segwit', 'bech32', MWEB)}

        self.log.info("Fund a wallet on each node with transparent and MWEB coins")
        payers = []
        for n in self.nodes:
            n.createwallet(wallet_name='payer')
            payers.append(n.get_wallet_rpc('payer'))
        for payer in payers:
            for _ in range(TRANSPARENT_COINS):
                funder.sendtoaddress(payer.getnewaddress(address_type='bech32'), COIN)
            funder.sendtoaddress(payer.getnewaddress(address_type='bech32'), LARGE_COIN)
            for _ in range(MWEB_COINS):
                funder.sendtoaddress(payer.getnewaddress(address_type=MWEB), COIN)
        node.generate(1)
        self.sync_all()
        total_before = self.total_balance()
        first_mweb_key = [self.next_mweb_key(payer) for payer in payers]
        first_change_key = [self.next_change_key(payer) for payer in payers]

        fees = Decimal(0)
        for description, pay, spends, change in self.payments():
            self.log.info("Each node makes %s" % description)
            for i, (name, _, transparent_change, segwit_change) in enumerate(NODES):
                payer = payers[i]
                txid = pay(payer, self.nodes[i])
                self.mine(self.nodes[i])
                assert_equal(payer.gettransaction(txid)['confirmations'], 1)
                fees -= payer.gettransaction(txid)['fee']
                assert_equal(self.input_kinds(payer, txid), spends)
                expected = {
                    CHANGE_IN_MWEB: MWEB,
                    CHANGE_TRANSPARENT: transparent_change,
                    CHANGE_TRANSPARENT_SEGWIT: segwit_change,
                }[change]
                assert_equal((name, self.change_of(payer, txid)), (name, [expected]))

        self.log.info("The payments took as many change keys on each node as on the reference, and no MWEB key")
        payment_change_keys = []
        for i, payer in enumerate(payers):
            payment_change_keys.append(self.next_change_key(payer) - first_change_key[i])
            assert_equal(self.next_mweb_key(payer), first_mweb_key[i] + 1)
        assert_equal(payment_change_keys, [payment_change_keys[0]] * self.num_nodes)

        self.log.info("Refused payments take no keys, also when they are repeated")
        for payer in payers:
            change_key = self.next_change_key(payer)
            mweb_key = self.next_mweb_key(payer)
            for _ in range(REFUSED_ATTEMPTS):
                # Refused on every node, the reference too: a transaction that pays an MWEB address pays no other.
                assert_raises_rpc_error(-6, "Only one MWEB recipient supported at this time", payer.sendmany, '',
                                        {self.address['legacy']: AMOUNT, self.address[MWEB]: AMOUNT})
                for address in (self.address['legacy'], self.address[MWEB]):
                    assert_raises_rpc_error(-6, "Insufficient funds", payer.sendtoaddress, address, payer.getbalance() + 1)
            assert_equal(self.next_change_key(payer), change_key + 1)
            assert_equal(self.next_mweb_key(payer), mweb_key + 1)

        self.log.info("No coin is lost: the balances of all wallets fell by the fees paid")
        for n in self.nodes:
            assert_equal(n.getrawmempool(), [])
        assert_equal(self.total_balance(), total_before - fees)

        self.log.info("Every wallet shows the same after a rescan and after a restart")
        self.log.info("A wallet loads with -changetype=mweb and says in the debug log that it is not a change type")
        for i, n in enumerate(self.nodes):
            states = self.wallet_states(n)
            for name in n.listwallets():
                n.get_wallet_rpc(name).rescanblockchain()
            assert_equal(self.wallet_states(n), states)
            self.restart_node(i, self.extra_args[i])
            with self.check_log_line(i):
                n.loadwallet('payer')
            if i == 0:
                n.loadwallet('receiver')
            assert_equal(self.wallet_states(n), states)


if __name__ == '__main__':
    MWEBWalletChangeTypeTest().main()
