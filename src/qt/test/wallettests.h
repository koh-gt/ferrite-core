// Copyright (c) 2017-2019 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_QT_TEST_WALLETTESTS_H
#define BITCOIN_QT_TEST_WALLETTESTS_H

#include <QObject>
#include <QTest>

namespace interfaces {
class Node;
} // namespace interfaces

class WalletTests : public QObject
{
 public:
    WalletTests(interfaces::Node& node) : m_node(node) {}
    interfaces::Node& m_node;

    Q_OBJECT

private Q_SLOTS:
    void walletTests();
    void receiveAddressTypes();
    void receiveP2MR();
    void walletBeforeFirstBlock();
    void unsignedPaymentToMWEB();
    void opReturnOutputs();
    void walletLoadedAtShutdown();
    void walletOpenedAtShutdown();
    void watchOnlyHiddenByDefault();
    void watchOnlyHiddenAfterUpgrade();
    void watchOnlyShownWhenEnabled();
    void immatureRowFollows();
    void hintWhenHidden();
    void watchOnlyWalletUnchanged();
    void noWatchOnlyNoColumn();
    void confirmedAmountsArePaid();
    void psbtWithUnknownCoin();
    void sendPageRunsNoEventLoop();
    void resetWithoutAnswer();
    void unsignedPaymentWithoutAnswer();
    void optionsDialogMaps();
    void columnFollowsWatchOnlyAddresses();
    void transactionsTabUnchanged();
    void entryRemovedWhileListed();
    void statusWhileWalletIsBusy();
};

#endif // BITCOIN_QT_TEST_WALLETTESTS_H
