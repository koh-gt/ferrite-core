// Copyright (c) 2026 The Ferrite Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_QT_FEXT_FEXTCOINDIALOG_H
#define BITCOIN_QT_FEXT_FEXTCOINDIALOG_H

#include <amount.h>
#include <qt/fext/fextpublisher.h>

#include <cstddef>
#include <cstdint>
#include <functional>
#include <vector>

#include <QAbstractTableModel>
#include <QDialog>
#include <QModelIndex>
#include <QString>
#include <QVariant>

class QCheckBox;
class QEvent;
class QLabel;
class QPushButton;
class QRadioButton;
class QShowEvent;
class QTableView;
class QWidget;

//! The coins of the wallet that could pay for a message, one a row, each with its tick. A coin that the user locked shows
//! too, without a box to tick.
class FextCoinModel : public QAbstractTableModel
{
    Q_OBJECT

public:
    enum Column {
        TICK_COLUMN,
        AMOUNT_COLUMN,
        ADDRESS_COLUMN,
        LABEL_COLUMN,
        CONFIRMATIONS_COLUMN,
        DATE_COLUMN,
        COLUMN_COUNT,
    };

    //! Those of `ticked` that are among the coins and not locked begin ticked. `amount` writes an amount with its unit.
    FextCoinModel(std::vector<fext::PayingCoin> coins, const std::vector<COutPoint>& ticked, std::function<QString(CAmount)> amount, QObject* parent);

    int rowCount(const QModelIndex& parent = {}) const override;
    int columnCount(const QModelIndex& parent = {}) const override;
    QVariant headerData(int section, Qt::Orientation orientation, int role) const override;
    QVariant data(const QModelIndex& index, int role) const override;
    bool setData(const QModelIndex& index, const QVariant& value, int role) override;
    Qt::ItemFlags flags(const QModelIndex& index) const override;
    //! Coins that are equal in the column stay in the order they had.
    void sort(int column, Qt::SortOrder order) override;

    //! The coin of a row.
    const fext::PayingCoin& coin(int row) const { return m_coins[m_order[row]].coin; }
    bool isTicked(int row) const { return m_coins[m_order[row]].ticked; }
    //! Changes the tick of a row's coin, unless it is locked.
    void toggle(int row);
    //! The coins that are ticked.
    std::vector<fext::PayingCoin> ticked() const;

Q_SIGNALS:
    void tickedChanged();

private:
    struct Entry {
        fext::PayingCoin coin;
        bool ticked;
    };

    std::vector<Entry> m_coins;
    std::vector<size_t> m_order; //!< the place in m_coins of each row's coin
    const std::function<QString(CAmount)> m_amount;
};

/**
 * Lets the user choose the coins that pay for the next message: any of the wallet's, as it decides, or exactly those
 * ticked. The line under the list says what the ticked coins hold beside what the message in the box is likely to cost,
 * and what the choice gives away: coins of several addresses are linked by it, and an unconfirmed coin can keep the
 * message from confirming. With one coin ticked, the change can go back to the coin's own address.
 */
class FextCoinDialog : public QDialog
{
    Q_OBJECT

public:
    //! `choices` is what holds now, and `rate` the fee rate that the message will pay, in atoms per 1,000 virtual bytes (0
    //! when it is not known). `message_bytes` is the size of the message in the box, 0 without one.
    FextCoinDialog(const fext::CoinFacts& facts, const fext::PaymentChoices& choices, CAmount rate, int64_t message_bytes, const std::function<QString(CAmount)>& amount, QWidget* parent);

    //! The choices given to the dialog, with the coins and the way of the change as chosen here.
    fext::PaymentChoices choices() const;

    // For the tests.
    QRadioButton* automatic() const { return m_automatic; }
    QRadioButton* onlyTicked() const { return m_only_ticked; }
    QCheckBox* changeBack() const { return m_change_back; }
    QTableView* table() const { return m_table; }
    FextCoinModel* model() const { return m_model; }
    QPushButton* okButton() const { return m_ok; }

protected:
    bool eventFilter(QObject* object, QEvent* event) override;
    void showEvent(QShowEvent* event) override;

private:
    //! Says what the ticked coins come to, and allows what the choice allows.
    void updateChoice();

    const fext::PaymentChoices m_before;
    const CAmount m_rate;
    const int64_t m_message_bytes;
    const bool m_reuse_avoided;
    const std::function<QString(CAmount)> m_amount;

    QRadioButton* const m_automatic;
    QRadioButton* const m_only_ticked;
    QTableView* const m_table;
    FextCoinModel* const m_model;
    QLabel* const m_selected;
    QLabel* const m_consequence;
    QCheckBox* const m_change_back;
    QLabel* const m_change_note;
    QPushButton* const m_ok;
    bool m_width_fitted{false};
};

#endif // BITCOIN_QT_FEXT_FEXTCOINDIALOG_H
