// Copyright (c) 2026 The Ferrite Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_QT_FEXT_FEXTMESSAGEDIALOG_H
#define BITCOIN_QT_FEXT_FEXTMESSAGEDIALOG_H

#include <amount.h>
#include <qt/fext/fextloader.h>
#include <qt/fext/fextmessagedetails.h>

#include <functional>
#include <memory>

#include <QDialog>

class FextReply;
class FextTextView;
class FextWorker;

QT_BEGIN_NAMESPACE
class QLabel;
class QPushButton;
class QStackedWidget;
class QTabWidget;
QT_END_NAMESPACE

/**
 * The details window of one message of the FEXT tab: what the list knows of it at once, then the whole message as
 * text and as bytes, read by a worker (fextworker.h, fextmessagedetails.h).
 *
 * At the top a form of plain labels: where the message is (its status), its block and the block's time, its
 * transaction and output, who paid (with what that does and does not tell), the fee, the sizes, what the output
 * burns, the kind of data and the transaction's other messages. Data from the chain (ids, addresses) reach a label
 * only as DisplayText (SetPlain); every other text is the program's. Below a fixed notice, the message: a Text tab
 * (its text on several lines, at most DETAILS_TEXT_CODE_POINTS code points) and a Hex tab (its first
 * DETAILS_HEX_BYTES bytes), each a FextTextView, with a plain line under it when the message is longer than shown;
 * then the Notes line, which counts what the display rules replaced. The message's text is only ever in the views:
 * never in a label, a title, a tooltip or an accessible name.
 *
 * It follows its message by transaction and output: after each notification of the index (recheck()) it asks a
 * worker where the message is now, so its status says when the message is confirmed, leaves the main chain, is
 * removed from the index or leaves the mempool, and the fields stay as they were.
 *
 * It is not modal and deletes itself when closed. The page's actions (fextmessageactions.h) keep at most a few
 * open, one per message. Copying happens only on its copy buttons and on the user's own selections.
 *
 * GUI thread only.
 */
class FextMessageDialog : public QDialog
{
    Q_OBJECT

public:
    /**
     * Shows the message `id` with what the list read of it (`row`; null when the list has not read it, as for
     * another message of a transaction), and asks `worker` for the rest. A stopped worker (the page let go of the
     * index) reads nothing: the window keeps what the list knew.
     */
    FextMessageDialog(std::shared_ptr<FextWorker> worker, const FextMessageId& id, const FextRowData* row, QWidget* parent);
    ~FextMessageDialog();

    //! The message shown.
    const FextMessageId& messageId() const { return m_id; }
    //! How amounts are written (the burned value).
    void setAmountFormatter(std::function<QString(CAmount)> formatter);
    //! The index or its unconfirmed list changed: the window looks again where its message is.
    void recheck();
    //! Whether the message may come or go with the unconfirmed list: it is not known to be in a block the index wrote.
    bool followsMempool() const { return m_where != FextMessageStatus::Where::CONFIRMED; }

    //! What the worker gave, for tests: null until then.
    FextMessageDetailsPtr details() const { return m_details; }
    //! Whether the window waits for a worker. For tests.
    bool reading() const { return m_reading; }
    //! Whether the hex view shows all its lines. For tests.
    bool hexShown() const { return m_details && m_details->read && m_hex_next >= m_details->hex.size(); }
    FextTextView* textView() const { return m_text_view; }
    FextTextView* hexView() const { return m_hex_view; }

Q_SIGNALS:
    //! The user asked for the message's transaction.
    void transactionRequested(const FextMessageId& id);

public Q_SLOTS:
    // Queued calls from a worker (FextReply), by these names.
    void onDetails(FextMessageDetailsPtr details);
    void onStatus(FextMessageStatusPtr status);

private:
    void setUpForm();
    void setUpContent();
    void setUpButtons();
    //! Fills the form from what the list read of the message.
    void showRow(const FextRowData& row);
    //! Fills the form and the views from what the worker read.
    void showDetails(const FextMessageDetails& details);
    void showStatus(const FextMessageStatus& status);
    void showPayer(opreturn::PaidByKind kind, const fext::DisplayText& address, uint32_t inputs);
    void showFee(CAmount fee, uint32_t vsize, opreturn::PaidByKind kind, uint32_t tx_flags);
    void showSize(uint32_t data_size, uint32_t script_size, uint16_t flags, size_t pushes);
    void showKind(uint16_t flags);
    void showBurned(CAmount value);
    void showNotes(const fext::DisplayCounts& counts);
    /**
     * Gives the hex view its lines, once: when its tab is first shown, or just after the text when it is the tab
     * shown first. Up to 16,384 lines are too many for one frame, so they go in HEX_LINES_PER_EVENT at a time, each
     * part in an event of its own, the view showing the first part at once.
     */
    void fillHex();
    void appendHexLines();
    //! Asks the worker for the message's details, or for where it is now.
    void requestDetails();
    void requestStatus();
    void copyText();
    void copyHex();

    const std::shared_ptr<FextWorker> m_worker;
    const std::shared_ptr<FextReply> m_reply;
    FextMessageId m_id;
    std::function<QString(CAmount)> m_amount_formatter;
    CAmount m_value{0};
    FextMessageDetailsPtr m_details;
    //! Where the message was last found (a read that failed changes nothing).
    FextMessageStatus::Where m_where{FextMessageStatus::Where::READ_FAILED};
    //! A read is out; another was asked for while it was (it is made when the first returns).
    bool m_reading{false};
    bool m_recheck_wanted{false};
    bool m_hex_filled{false};
    //! The next line of the hex view to show, while it is filled.
    size_t m_hex_next{0};

    QLabel* m_status_value;
    QLabel* m_time_title;
    QLabel* m_time_value;
    QLabel* m_block_value;
    QLabel* m_block_hash;
    QLabel* m_txid_value;
    QLabel* m_output_value;
    QLabel* m_payer_value;
    QLabel* m_payer_inputs;
    //! What Paid by does not prove; shown only where a coin is spent (not for a coinbase or a peg-out).
    QLabel* m_payer_note;
    QLabel* m_fee_value;
    QLabel* m_size_value;
    QLabel* m_burned_title;
    QLabel* m_burned_value;
    QLabel* m_kind_value;
    QLabel* m_others_title;
    QLabel* m_others_value;
    QStackedWidget* m_content;
    QLabel* m_content_state;
    QTabWidget* m_tabs;
    FextTextView* m_text_view;
    QLabel* m_text_cut;
    FextTextView* m_hex_view;
    QLabel* m_hex_cut;
    QLabel* m_notes;
    QPushButton* m_transaction_button;
    QPushButton* m_copy_text_button;
    QPushButton* m_copy_hex_button;
    QPushButton* m_copy_txid_button;
};


#endif // BITCOIN_QT_FEXT_FEXTMESSAGEDIALOG_H
