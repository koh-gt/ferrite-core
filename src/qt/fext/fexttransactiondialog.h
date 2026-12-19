// Copyright (c) 2026 The Ferrite Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_QT_FEXT_FEXTTRANSACTIONDIALOG_H
#define BITCOIN_QT_FEXT_FEXTTRANSACTIONDIALOG_H

#include <amount.h>
#include <qt/fext/fextmessagedetails.h>

#include <functional>
#include <memory>

#include <QAbstractTableModel>
#include <QDialog>
#include <QFont>

class FextReply;
class FextTextView;
class FextWorker;

QT_BEGIN_NAMESPACE
class QLabel;
class QPoint;
class QTableView;
QT_END_NAMESPACE

/**
 * The inputs or the outputs of a transaction, as a table of the transaction view. The rows are made once by a
 * worker (FextTransactionDetails, at most TX_TABLE_ROWS); the model only reads them, so showing a transaction of
 * thousands of inputs costs the view nothing more than a short one. Every cell holds program text, an id, an
 * address, an amount, or for an OP_RETURN output the first characters of its message as display text; no role but
 * the display and accessible text holds anything from the chain, and no tooltip is given. GUI thread only.
 */
class FextTransactionTableModel : public QAbstractTableModel
{
    Q_OBJECT

public:
    enum class Side { INPUTS, OUTPUTS };
    enum InputColumn { IN_INDEX = 0, IN_SPENDS, IN_ADDRESS, IN_AMOUNT, IN_COIN, IN_NOTES, IN_COLUMNS };
    enum OutputColumn { OUT_INDEX = 0, OUT_KIND, OUT_ADDRESS, OUT_AMOUNT, OUT_NOTES, OUT_COLUMNS };

    FextTransactionTableModel(Side side, QObject* parent);

    //! Shows the inputs or outputs of `details`; null: none.
    void setDetails(FextTransactionDetailsPtr details);
    void setAmountFormatter(std::function<QString(CAmount)> formatter);

    int rowCount(const QModelIndex& parent = QModelIndex()) const override;
    int columnCount(const QModelIndex& parent = QModelIndex()) const override;
    QVariant data(const QModelIndex& index, int role = Qt::DisplayRole) const override;
    QVariant headerData(int section, Qt::Orientation orientation, int role = Qt::DisplayRole) const override;
    Qt::ItemFlags flags(const QModelIndex& index) const override;

    //! What the copy actions of a row copy; empty when the row has none.
    QString addressAt(int row) const;
    QString amountAt(int row) const;
    QString scriptHexAt(int row) const;
    QString previousOutputAt(int row) const;

private:
    QString text(int row, int column) const;
    QString amount(CAmount value) const;

    const Side m_side;
    FextTransactionDetailsPtr m_details;
    std::function<QString(CAmount)> m_amount_formatter;
    QFont m_fixed_pitch_font;
    QFont m_bold_font;
};

/**
 * The transaction behind a message: the transaction view of the FEXT tab.
 *
 * At the top a form of plain labels: the transaction ID, where it is (its status, and its position in its block),
 * its block and the block's time, its kind (an ordinary transaction, a coinbase, the MWEB integrating transaction),
 * its size, version and lock time, what goes in and out, the fee, its MWEB part and its OP_RETURN outputs. Then its
 * inputs, each with the coin it spends as far as the index or the mempool knows it (address, amount, where the coin
 * came from), and its outputs, the message's own marked. A note says what "Paid by" (the coin input 0 spends) does
 * and does not tell, and why some facts are not known: a node that prunes may no longer have a coin's data, and the
 * MWEB part of a transaction is hidden by design. A coinbase's input shows the bytes its miner put there, as hex and
 * printable ASCII, never decoded as text. In the MWEB integrating transaction (HogEx) no input paid: its input 0
 * spends, and its first output holds, the coins inside MWEB, which that output's kind says.
 *
 * A right click on a row of either table copies its address, its amount, its script in hexadecimal or (an input)
 * the output it spends; nothing pays to, labels or keeps an address shown here: a stranger's transaction is data, as
 * its message is. Enter or a double click on another message of the transaction asks for that message's details.
 * Ctrl+C on a cell copies the cell's text, as plain text (Qt's own copy of a table).
 *
 * Like the details window it is not modal, deletes itself when closed, and follows its transaction through the
 * index's notifications (recheck()): its status changes, and the rest stays as it was read. The page's actions
 * (fextmessageactions.h) keep at most one per transaction.
 *
 * GUI thread only.
 */
class FextTransactionDialog : public QDialog
{
    Q_OBJECT

public:
    //! Shows the transaction of the message `id`, read by `worker`; a stopped worker reads nothing.
    FextTransactionDialog(std::shared_ptr<FextWorker> worker, const FextMessageId& id, QWidget* parent);
    ~FextTransactionDialog();

    //! The message the view was opened for; its transaction is the one shown.
    const FextMessageId& messageId() const { return m_id; }
    void setAmountFormatter(std::function<QString(CAmount)> formatter);
    //! The index or its unconfirmed list changed: the view looks again where its transaction is.
    void recheck();
    //! Whether the transaction may come or go with the unconfirmed list (it is not confirmed).
    bool followsMempool() const;

    //! For tests.
    FextTransactionDetailsPtr details() const { return m_details; }
    bool reading() const { return m_reading; }
    QTableView* inputsView() const { return m_inputs_view; }
    QTableView* outputsView() const { return m_outputs_view; }
    FextTransactionTableModel* inputsModel() const { return m_inputs; }
    FextTransactionTableModel* outputsModel() const { return m_outputs; }

Q_SIGNALS:
    //! The user asked for the details of another message of the transaction.
    void detailsRequested(const FextMessageId& id);

public Q_SLOTS:
    // Queued calls from a worker (FextReply), by these names.
    void onTransaction(FextTransactionDetailsPtr details);
    void onStatus(FextMessageStatusPtr status);

private:
    void setUpForm();
    void setUpTables();
    void showDetails(const FextTransactionDetails& details);
    void showStatus(const FextMessageStatus& status);
    void showKindAndSizes(const FextTransactionDetails& details);
    void showAmounts(const FextTransactionDetails& details);
    void requestTransaction();
    void requestStatus();
    void showTableMenu(QTableView* view, FextTransactionTableModel* model, const QPoint& position);

    const std::shared_ptr<FextWorker> m_worker;
    const std::shared_ptr<FextReply> m_reply;
    FextMessageId m_id;
    std::function<QString(CAmount)> m_amount_formatter;
    FextTransactionDetailsPtr m_details;
    FextMessageStatus m_status;
    bool m_reading{false};
    bool m_recheck_wanted{false};

    QLabel* m_txid_value;
    QLabel* m_status_value;
    QLabel* m_block_value;
    QLabel* m_block_hash;
    QLabel* m_time_title;
    QLabel* m_time_value;
    QLabel* m_kind_value;
    QLabel* m_size_value;
    QLabel* m_version_value;
    QLabel* m_amounts_value;
    QLabel* m_fee_value;
    QLabel* m_mweb_title;
    QLabel* m_mweb_value;
    QLabel* m_messages_title;
    QLabel* m_messages_value;
    QLabel* m_state;
    QTableView* m_inputs_view;
    QTableView* m_outputs_view;
    FextTransactionTableModel* m_inputs;
    FextTransactionTableModel* m_outputs;
    QLabel* m_inputs_more;
    QLabel* m_outputs_more;
    QLabel* m_coinbase_title;
    FextTextView* m_coinbase_view;
};

#endif // BITCOIN_QT_FEXT_FEXTTRANSACTIONDIALOG_H
