// Copyright (c) 2026 The Ferrite Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_QT_FEXT_FEXTFEEDIALOG_H
#define BITCOIN_QT_FEXT_FEXTFEEDIALOG_H

#include <amount.h>
#include <qt/fext/fextpublisher.h>

#include <cstdint>
#include <functional>

#include <QDialog>
#include <QString>

QT_BEGIN_NAMESPACE
class QDoubleSpinBox;
class QLabel;
class QPushButton;
class QRadioButton;
QT_END_NAMESPACE

/**
 * Asks what fee rate the next message pays: the wallet's own, or one the user types in atoms for a virtual byte, with
 * what it comes to for the message in the box. OK takes no rate that this node would refuse, nor one that would take
 * the message above the most the wallet pays for a transaction (-maxtxfee), and the dialog says which. What it shows is
 * an estimate; the confirmation (FextSendDialog) shows the fee itself, and asks once more for a high one.
 *
 * GUI thread only.
 */
class FextFeeDialog : public QDialog
{
    Q_OBJECT

public:
    /**
     * `rate` is the choice so far (PaymentChoices::fee_rate), `message_bytes` the length of the message in the box, 0
     * for none, and `amount` writes an amount.
     */
    FextFeeDialog(const fext::FeeFacts& facts, CAmount rate, int64_t message_bytes, const std::function<QString(CAmount)>& amount, QWidget* parent);

    //! The choice: atoms per 1,000 virtual bytes, or 0 for the wallet's own rate.
    CAmount rate() const;

    //! For tests.
    QRadioButton* walletRate() const { return m_wallet_rate; }
    QRadioButton* ownRate() const { return m_own_rate; }
    QDoubleSpinBox* rateBox() const { return m_rate; }
    QPushButton* okButton() const { return m_ok; }

private:
    void updateEstimate();

    const fext::FeeFacts m_facts;
    const int64_t m_message_bytes;
    const std::function<QString(CAmount)> m_amount;
    QRadioButton* const m_wallet_rate;
    QRadioButton* const m_own_rate;
    QDoubleSpinBox* const m_rate;
    QLabel* const m_per_kvb;
    QLabel* const m_estimate;
    QPushButton* const m_ok;
};

#endif // BITCOIN_QT_FEXT_FEXTFEEDIALOG_H
