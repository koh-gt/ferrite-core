// Copyright (c) 2026 The Ferrite Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_QT_FEXT_FEXTWALLETPUBLISHER_H
#define BITCOIN_QT_FEXT_FEXTWALLETPUBLISHER_H

#include <qt/fext/fextpublisher.h>

#include <future>
#include <memory>
#include <vector>

#include <QCoreApplication>
#include <QObject>
#include <QPointer>

class WalletFrame;
class WalletModel;

/**
 * Sends the messages of the FEXT tab with the wallet that the main window shows (its wallet selector). The only file
 * of the FEXT GUI that makes and sends a transaction; the safety lint refuses both everywhere else.
 *
 * What it makes can only be a message. The one recipient it gives the wallet is the OP_RETURN script with an amount
 * of 0, and it checks the transaction that the wallet returns before anyone sees it: one output is that script
 * without value, every other output pays this wallet, and there is no MWEB part (PaysOnlyFor). Otherwise it is
 * dropped.
 *
 * Which coins pay. Never MWEB coins: a message paid for with one would become a peg-out. The smallest confirmed coin
 * that covers the fee pays alone, so that a message links no two addresses of the wallet, and one that never confirms
 * holds up as little as possible; where no single confirmed coin does, the wallet chooses among its other coins. Coins
 * that the user chose pay all together and alone: where one of them is gone, or they do not cover the fee, no message is
 * made, rather than one that spends other coins or links other addresses than the user saw.
 *
 * The change goes to a new address of the wallet, or, if the user chose so for one coin, back to the coin's own. Not in a
 * wallet with avoid_reuse, which would leave out the coin of such an address from then on.
 *
 * The fee rate is the wallet's own, or the one the user chose. A rate below what the node takes now is refused before
 * anyone is asked, since the node would only refuse the transaction later, and no fee goes above the wallet's -maxtxfee.
 *
 * GUI thread only, as the Send page. It holds the wallet frame weakly, so the window may go at any time.
 */
class FextWalletPublisher : public FextPublisher
{
    Q_DECLARE_TR_FUNCTIONS(FextWalletPublisher)

public:
    explicit FextWalletPublisher(WalletFrame& frame);
    ~FextWalletPublisher();

    fext::PublishFacts facts() const override;
    fext::FeeFacts feeFacts() const override;
    fext::CoinFacts coinFacts() const override;
    fext::PublishResult prepare(const std::vector<unsigned char>& message, const fext::PaymentChoices& choices, fext::PreparedMessage& prepared, fext::DisplayText& reason) override;
    fext::PublishResult publish(const fext::PreparedMessage& prepared, fext::DisplayText& reason) override;

private:
    WalletModel* currentWallet() const;

    const QPointer<WalletFrame> m_frame;
    //! The wallet that signed the message prepared last: it may be closed before the user confirms.
    QPointer<WalletModel> m_signer;
    std::unique_ptr<QObject> m_unload_watch;
    //! Ready once the wallet knows the message that was sent last.
    std::future<void> m_wallet_told;
};

#endif // BITCOIN_QT_FEXT_FEXTWALLETPUBLISHER_H
