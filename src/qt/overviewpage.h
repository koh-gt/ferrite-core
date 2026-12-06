// Copyright (c) 2011-2018 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_QT_OVERVIEWPAGE_H
#define BITCOIN_QT_OVERVIEWPAGE_H

#include <interfaces/wallet.h>

#include <QWidget>
#include <memory>

class ClientModel;
class TransactionFilterProxy;
class TxViewDelegate;
class PlatformStyle;
class WalletModel;

namespace Ui {
    class OverviewPage;
}

QT_BEGIN_NAMESPACE
class QModelIndex;
QT_END_NAMESPACE

/** Overview ("home") page widget */
class OverviewPage : public QWidget
{
    Q_OBJECT

public:
    explicit OverviewPage(const PlatformStyle *platformStyle, QWidget *parent = nullptr);
    ~OverviewPage();

    void setClientModel(ClientModel *clientModel);
    void setWalletModel(WalletModel *walletModel);
    void showOutOfSyncWarning(bool fShow);

public Q_SLOTS:
    void setBalance(const interfaces::WalletBalances& balances);
    void setPrivacy(bool privacy);

Q_SIGNALS:
    void transactionClicked(const QModelIndex &index);
    void outOfSyncWarningClicked();

private:
    Ui::OverviewPage *ui;
    ClientModel *clientModel;
    WalletModel *walletModel;
    interfaces::WalletBalances m_balances;
    bool m_privacy{false};

    TxViewDelegate *txdelegate;
    std::unique_ptr<TransactionFilterProxy> filter;

    //! Whether the wallet keeps watch-only addresses beside its private keys, so that the page has a second column
    //! for their balances. A wallet without private keys shows its watch-only balances in its one column instead,
    //! and a descriptor wallet has no watch-only addresses. Needs the wallet model; briefly locks the wallet's key
    //! store (setBalance asks at most once per balance update).
    bool hasWatchOnlyColumn() const;
    //! Whether that second column is shown: the wallet has it and the option "Show watch-only balances separately"
    //! (OptionsModel::ShowWatchOnlyBalances) is on. As hasWatchOnlyColumn.
    bool watchOnlyColumnShown() const;

private Q_SLOTS:
    void updateDisplayUnit();
    void handleTransactionClicked(const QModelIndex &index);
    void updateAlerts(const QString &warnings);
    void updateWatchOnlyLabels(bool showWatchOnly);
    //! Shows or hides the watch-only column, the Immature row and the hint under Total, after the wallet's
    //! watch-only addresses or the option changed.
    void updateWatchOnlyColumn();
    void handleOutOfSyncWarningClicks();
    void setMonospacedFont(bool use_embedded_font);
};

#endif // BITCOIN_QT_OVERVIEWPAGE_H
