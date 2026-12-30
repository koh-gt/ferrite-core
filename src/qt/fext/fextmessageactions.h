// Copyright (c) 2026 The Ferrite Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_QT_FEXT_FEXTMESSAGEACTIONS_H
#define BITCOIN_QT_FEXT_FEXTMESSAGEACTIONS_H

#include <amount.h>
#include <interfaces/opreturn.h>
#include <qt/fext/fextloader.h>
#include <qt/fext/fextmessagedetails.h>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <vector>

#include <QList>
#include <QObject>
#include <QPersistentModelIndex>
#include <QPointer>
#include <QTimer>

class FextExportDialog;
class FextMessageDialog;
class FextMessageModel;
class FextReply;
class FextRowSource;
class FextTableView;
class FextTransactionDialog;
class FextWorker;

QT_BEGIN_NAMESPACE
class QAction;
class QMenu;
class QPoint;
class QWidget;
QT_END_NAMESPACE

/**
 * What the user can do with the messages of the FEXT tab's list, beside reading the list: the row menu (a right
 * click, or the menu key), the details window of a message (Enter, a double click or the menu), the transaction
 * behind a message, and the copy actions.
 *
 * The row menu is made once and its entries are enabled for the row it opens on: Show details, Show transaction;
 * Copy text, Copy as hex (the message's bytes or the whole script), Copy transaction ID, Copy message ID
 * (txid:vout), Copy paid-by address (when the payer has one) and Copy block height (a confirmed message); the page's
 * entries of hiding and muting (addRowEntries); Export…, always. No entry's text holds anything of a message. The
 * menu acts on the row it was opened on, by that row's identity: the list can grow or change under an open menu.
 *
 * Export (fextmessageexport.h): from the row menu or the page's More menu, of the selected messages or of all that
 * the list holds; one export at a time, in a dialog of its own, on a worker of its own.
 *
 * Copying happens only on these actions and on the copy buttons of the windows, and puts plain text only on the
 * clipboard (fext::CopyToClipboard). The ids, the address and the height come from what the list read; the text and
 * the bytes are read whole by a worker (fextworker.h) and copied when the read returns, as the answer to the action
 * only: the copy is withdrawn when another copy is asked for, when the clipboard changes meanwhile (the user copied
 * something elsewhere) and at COPY_DEADLINE, when a box says that nothing was copied. So a slow read never lands on
 * the clipboard over what the user copied since. (On macOS Qt sees another program's copy only when this program is
 * active again; the deadline holds there too.) A withdrawn copy's read still ends its work, which posts nothing: at
 * most one wait for the mempool (MEMPOOL_ANSWER_WAIT) and the reads of one message. Nothing in the tab opens a link
 * or a file.
 *
 * Windows. A message has at most one details window and a transaction at most one view: opening one again raises
 * it. At most MAX_WINDOWS of each are open; one more closes the oldest. They are children of the page, so they go
 * with it, and each follows its message through the index's notifications, which the page passes on here.
 *
 * Threads. The GUI thread only. Every read is a worker's: the page's actions hold one worker, made when it is first
 * needed, which holds the index; detach() stops it and lets go of the index, and the open windows then keep what
 * they show.
 */
class FextMessageActions : public QObject
{
    Q_OBJECT

public:
    //! The most details windows open at once, and the most transaction views.
    static constexpr size_t MAX_WINDOWS{8};
    //! How long a copy action waits for its read; past it nothing is copied, and a box says so. Reading the largest
    //! message took about 40 ms with the test double of the index; a copy queued behind a window's wait for the
    //! mempool (MEMPOOL_ANSWER_WAIT) may miss it.
    static constexpr std::chrono::milliseconds COPY_DEADLINE{2000};

    FextMessageActions(QWidget* page, FextMessageModel* model);
    ~FextMessageActions();

    //! The rows the views show from now on, which the row numbers below are of: the list in chain order (at first) or
    //! in the order the user chose. It must outlive the actions, or another one be given first.
    void setRows(const FextRowSource* rows) { m_rows = rows; }
    //! Gives a view of the list the row menu and the opening of the details window.
    void addView(FextTableView* view);
    //! Lets the rows of `view`, the table, expand to show their messages on several lines (FextTableView::setExpanded):
    //! reads their texts, and adds the entry that expands and folds a row to the row menu. Once, after addView().
    void setTextView(FextTableView* view);
    //! Adds Export… to the page's More menu; `shown_view` tells the view whose selection it exports.
    void addToPageMenu(QMenu* menu, std::function<FextTableView*()> shown_view);
    /**
     * Adds the page's entries for the rows the menu is opened on (hiding and muting, fextpage.h) to the row menu, as a
     * group of their own before Export…. Each time the menu is made ready for a row (showRowMenu, prepareRowMenu),
     * `prepare` is called with that row (-1: none) before the menu shows, and sets them for it.
     */
    void addRowEntries(const QList<QAction*>& entries, std::function<void(int row)> prepare);
    //! The index to read; until then, and after detach(), nothing is read and no window opens.
    void attachRecord(std::shared_ptr<interfaces::OpReturnRecord> record);
    //! Stops reading and lets go of the index. Idempotent.
    void detach();
    //! How amounts are written in the windows (the wallet's unit).
    void setAmountFormatter(std::function<QString(CAmount)> formatter);
    //! A notification of the index, or of its unconfirmed list: the open windows look again at their messages.
    void recordChanged();
    void mempoolChanged();

    //! The actions on the row `row` of the list's model; nothing for a row that is not a message read.
    void showDetails(int row);
    void showTransaction(int row);
    //! Opens the row menu of `view` at `position`, in the coordinates of its viewport.
    void showRowMenu(FextTableView* view, const QPoint& position);
    //! Opens the export's dialog with the selection of `view` (none when null) and all that the list holds; raises
    //! the one open.
    void exportMessages(FextTableView* view);

    //! For tests: the row menu, and the open windows, oldest first.
    QMenu* rowMenu() const { return m_menu; }
    //! For tests: makes the row menu ready for a row as showRowMenu does, without showing it.
    void prepareRowMenu(int row);
    std::vector<FextMessageDialog*> detailsWindows() const;
    std::vector<FextTransactionDialog*> transactionWindows() const;
    //! For tests: a deadline of copies other than COPY_DEADLINE.
    void setCopyDeadlineForTest(std::chrono::milliseconds deadline) { m_copy_deadline = deadline; }
    //! For tests: the copy asked for last has been made, or no copy is out.
    bool copySettled() const { return m_copy_out == 0; }
    //! For tests: the export's dialog while it is open, and the file an export writes instead of asking the user.
    FextExportDialog* exportDialog() const;
    void setExportFileForTest(const QString& path) { m_export_file_for_test = path; }

public Q_SLOTS:
    // Queued calls from the worker (FextReply), by these names.
    void onCopy(FextCopyResultPtr result);
    void onMessageText(FextMessageTextPtr text);

private:
    //! The message a row menu acts on, as the list knew it when the menu opened.
    struct Target {
        bool message{false};
        FextMessageId id;
        //! What the list read of it, when `loaded`.
        bool loaded{false};
        FextRowData row;
    };
    Target targetOf(int row) const;
    void setUpMenu();
    //! The worker, made when first needed; null without the index.
    std::shared_ptr<FextWorker> worker();
    void openDetails(const Target& target);
    void openTransaction(const FextMessageId& id);
    //! Asks the worker for the text of a row that expands (FextTableView::TextReader).
    std::shared_ptr<FextReply> readText(int row, uint64_t ticket);
    //! Copies what a worker reads of the target's message.
    void copyRead(const Target& target, FextCopyKind kind);
    void copyNow(const QString& text);
    //! Withdraws the copy that is out, if any: nothing its read makes reaches the clipboard.
    void withdrawCopy();
    //! Drops the windows that closed, and closes the oldest while there are `room` too few places.
    template <typename Window>
    void makeRoom(std::deque<QPointer<Window>>& windows);

    QWidget* const m_page;
    const FextRowSource* m_rows;
    std::shared_ptr<interfaces::OpReturnRecord> m_record;
    std::shared_ptr<FextWorker> m_worker;
    std::function<QString(CAmount)> m_amount_formatter;

    std::deque<QPointer<FextMessageDialog>> m_details;
    std::deque<QPointer<FextTransactionDialog>> m_transactions;

    //! The copy that is out: its reply (replaced, and the earlier one cleared, by each new copy) and its ticket.
    std::shared_ptr<FextReply> m_copy_reply;
    //! Withdraws the copy that is out at its deadline.
    QTimer* const m_copy_timer;
    std::chrono::milliseconds m_copy_deadline{COPY_DEADLINE};
    uint64_t m_copy_ticket{0};
    size_t m_copy_out{0};

    QPointer<FextExportDialog> m_export;
    QString m_export_file_for_test;

    QMenu* m_menu;
    Target m_menu_target;
    //! The view the menu was last opened on, and its row (-1: none).
    QPointer<FextTableView> m_menu_view;
    QPersistentModelIndex m_menu_index;
    //! The view whose rows expand (setTextView).
    QPointer<FextTableView> m_text_view;
    QAction* m_expand;
    QAction* m_show_details;
    QAction* m_show_transaction;
    QAction* m_copy_text;
    QMenu* m_copy_hex_menu;
    QAction* m_copy_message_hex;
    QAction* m_copy_script_hex;
    QAction* m_copy_txid;
    QAction* m_copy_message_id;
    QAction* m_copy_payer;
    QAction* m_copy_height;
    QAction* m_export_action;
    //! Sets the page's entries (addRowEntries) for the row the menu is made ready for; empty without them.
    std::function<void(int row)> m_prepare_entries;
};

#endif // BITCOIN_QT_FEXT_FEXTMESSAGEACTIONS_H
