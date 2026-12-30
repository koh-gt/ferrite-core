// Copyright (c) 2026 The Ferrite Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_QT_FEXT_FEXTPAGE_H
#define BITCOIN_QT_FEXT_FEXTPAGE_H

#include <amount.h>
#include <interfaces/handler.h>
#include <interfaces/opreturn.h>
#include <primitives/transaction.h>
#include <qt/fext/fextbannerarea.h>
#include <qt/fext/fexthistorydialog.h>
#include <qt/fext/fextloader.h>
#include <qt/fext/fextmoderation.h>
#include <qt/fext/fextmoderationdialog.h>
#include <qt/fext/fextpendingswitch.h>
#include <qt/fext/fextpublisher.h>
#include <qt/fext/fextsearchbar.h>
#include <qt/fext/fextsettings.h>
#include <qt/fext/fextsettingsdialog.h>
#include <qt/fext/fextsortedlist.h>
#include <qt/fext/fexttableview.h>

#include <functional>
#include <memory>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include <QByteArray>
#include <QPointer>
#include <QTimer>
#include <QWidget>

class FextBannerArea;
class FextCardDelegate;
class FextComposer;
class FextMessageActions;
class FextMessageDelegate;
class FextSortBar;

namespace Ui {
class FextPage;
}

QT_BEGIN_NAMESPACE
class QButtonGroup;
class QMenu;
class QPushButton;
QT_END_NAMESPACE

/**
 * The FEXT tab: banners about the OP_RETURN index (fextbannerarea.h) above the list of messages
 * (fextmessagemodel.h), and an introduction to FEXT above them until the user has read it.
 *
 * Two views show the list: a table, one line per message (the default), and chat cards, one card of a header line
 * and the message per message (fextcarddelegate.h). Both are FextTableViews on the same model, in a stack; only
 * the one shown holds the model (the other has none, so that Qt keeps no data per row for it and it handles no
 * change of the rows), and the model knows which kind of view it serves (FextMessageModel::setCardsShown). The
 * buttons Table and Chat, and Ctrl+Shift+V, switch: the view that is shown keeps its place (its first row on the
 * screen, or the newest end it followed), its selection and its current row, and the choice is stored (fext/view).
 *
 * The table can also show the list in another order: a click on a column's header, or More > Sort table by. A second
 * model then takes the first one's place in the table (fextsortedlist.h), with a line above the list that says what it
 * holds (fextsortbar.h). The list in chain order goes on behind it, with the same filter and without a view; the page
 * notes where it was and gives it back to the table when the user goes back to chain order, jumps to a transaction or
 * a block, sends a message or switches to the chat cards.
 *
 * Who owns what. The main window owns the page (through the container the GUI extension puts in its middle). The
 * page owns its model, the loader's handle (fextloader.h), the relay that the loader and the index post through,
 * the two handles of the index's notifications and a reference to the index. The loader thread shares the relay
 * and, while a job runs, the index. The node's chain client owns the index and stops it.
 *
 * Lifetime, in the order of GuiMain:
 *  1. The page is made with the main window, before the node is set up: it shows "Opening the FEXT record…", its
 *     list is empty and it starts no thread.
 *  2. After the node's base initialization the extension gives it the index (attachRecord): the page listens to
 *     the index's notifications, starts the loader and reads the newest end of the list.
 *  3. When the program quits (QCoreApplication::aboutToQuit, while the node still runs), or when the page goes
 *     first, shutdown() lets go of everything in this order: the relay is cleared, so no notification or result
 *     reaches the page any more; the handles are released; the loader is stopped, and its thread ends by itself
 *     after the read it may be in, holding the index until then (the GUI thread does not wait for it); the index
 *     is let go of. The page never stops the index.
 *
 * The page is also the one place that calls the index's switches (keep the record, show unconfirmed messages, the
 * size limit, Rebuild) and stores the user's choices: the history dialog (fexthistorydialog.h), which the page's More
 * menu and some banners open, shows the facts the page gives it and signals what the user chooses. A switch is
 * offered only while the index acts on it (RecordStatus::node_known, and the index has not stopped); the page does
 * not assume its effect, but shows what the index then reports (fextpendingswitch.h).
 *
 * The search (fextsearchbar.h) above the list: a text or a payer to search for becomes part of the model's filter,
 * and the list shows only what it finds, read anew from the newest end; the line under the box says how far back
 * the search has read, and Stop stops it. A transaction, a block or a date is a jump: the loader finds where it goes
 * (FextMessageModel::find), the list is read anew around it and its row is selected. Ending a search (an empty box,
 * Esc) shows every message again, read around the row that was selected, if any, so that a message found keeps its
 * place among the others. Ctrl+F goes to the box.
 *
 * Local moderation (fextmoderation.h): the user hides the selected messages (Delete, or More), the messages with
 * the current one's text, or mutes its payer (after FextMuteDialog), and More > Hidden and muted… lists them all to
 * show any again. The row menu (fextmessageactions.h) offers the same three for the rows it is opened on, copied
 * when it opens. A change of the lists, or of the switches of moderation in the settings (repeated texts, ASCII
 * only, a minimum fee rate), becomes part of the model's filter, and the list is read anew around the first row on
 * the screen (or from the newest end when the screen follows it). The line under the search says what a hiding
 * did, with Undo for ten seconds. The lists are read when the page is handed the index, from the directory the
 * extension gives (setListDirectory); a list that could not be read is named in a banner.
 *
 * The tab's settings (fextsettings.h) are read once, when the page is made, and apply at once when the settings
 * dialog (fextsettingsdialog.h, More > FEXT settings…) changes them. While the page is not seen (another tab is
 * shown, or the window is minimised), the model counts the new messages (fextunread.h) and the page tells the FEXT
 * button (unreadChanged); when it is seen again the count is 0. A page made hidden, as the program makes it, counts
 * from its first read. While the node is still catching up (RecordStatus::initial_download) nothing is counted, and
 * the count that starts once it has caught up starts above the node's tip; any other start, above the newest block
 * the list shows.
 *
 * Sending (fextcomposer.h). In the program the extension gives the page a publisher (setPublisher), and the page puts
 * the composer under the list. The page tells it what it knows of the node, names the transaction of a message to the
 * index before the node gets it (markOwn, so that a full list of unconfirmed messages keeps it), and shows the newest
 * end of the list once the message is sent. A page without a publisher only shows messages. Nothing else of the page
 * reaches the publisher, and it reads nothing of the messages shown.
 *
 * Threads. Everything here runs on the GUI thread. The page calls only the members of the index that never wait:
 * getStatus, getVisibility, getMempoolSnapshot, markOwn, the switches (setRecordEnabled, setMempoolEnabled, setMaxSize,
 * requestRebuild), the two handle... members, and its model getRemovals; every read is the loader's. The index's
 * notifications and the loader's results come as queued calls of onRecordChanged, onMempoolChanged and
 * onLoaderResult. While the index is off or has failed, it sends no notification when the node's state changes, so
 * the page asks getStatus() once a second then.
 */
class FextPage : public QWidget
{
    Q_OBJECT

public:
    explicit FextPage(QWidget* parent = nullptr);
    ~FextPage();

    /**
     * Shows the index: listens to it, starts the loader thread and reads the newest end of the list. Once per
     * page; a null index, a second call and a call after shutdown() do nothing.
     */
    void attachRecord(std::shared_ptr<interfaces::OpReturnRecord> record);
    //! How the Burned column writes an amount (in libfext_qt.a, which may use the wallet's display unit).
    void setAmountFormatter(std::function<QString(CAmount)> formatter);
    //! Puts the composer under the list, which sends messages through `publisher`. Once per page.
    void setPublisher(std::unique_ptr<FextPublisher> publisher);
    //! Another wallet may pay for messages now: one was chosen, opened or closed.
    void walletChanged();
    //! The composer, or null for a page that only shows messages.
    FextComposer* composer() const { return m_composer; }
    //! The options the program was started with, which the page shows (the notes under the switches). The
    //! extension gives them with the index.
    void setStartOptions(const fext::StartOptions& options);
    //! Opens the history dialog ("History on this computer"), or raises it when it is open.
    void openHistory();
    //! Opens the settings dialog ("FEXT settings"), or raises it when it is open.
    void openSettings();
    //! The tab's settings as the page applies them now.
    const fext::TabSettings& settings() const { return m_settings; }
    //! Where the hidden and muted lists are kept (the data directory's "fext"); before attachRecord. Without one they
    //! are kept in memory only.
    void setListDirectory(const QString& directory) { m_list_directory = directory; }
    //! Opens "Hidden and muted", or raises it when it is open.
    void openModeration();
    //! For tests: the lists.
    FextModeration* moderation() const { return m_moderation; }

    //! For tests: the list's model and table, and whether a loader thread runs.
    FextMessageModel* messageModel() const { return m_model; }
    FextTableView* tableView() const;
    bool loaderRunning() const { return bool(m_loader); }
    //! The page has yet to tell the model which rows are on the screen. For tests.
    bool viewportPending() const { return m_viewport_timer.isActive(); }
    //! For tests: the chat cards' view, and the view shown now.
    FextTableView* cardView() const;
    FextTableView* shownView() const { return listView(m_view); }
    //! For tests: the search box and the line under it.
    FextSearchBar* searchBar() const { return m_search_bar; }
    FextStatusLine* statusLine() const { return m_status_line; }
    //! Whether a search (of a text or a payer) decides which messages the list shows.
    bool searching() const { return m_searching; }
    //! The row menu, the windows of one message and the copy actions (fextmessageactions.h).
    FextMessageActions* messageActions() const { return m_actions; }

    /**
     * Shows the table in this order: the first rows in it once they are read, until then the rows it shows now. CHAIN:
     * as the list was before, or around the message chosen in the sorted one. The cards are always in chain order. The
     * choice is not stored: the list begins in chain order.
     */
    void sortBy(const fext::SortOrder& order);
    //! For tests: the list in the order chosen, the line above it, and whether the table shows it.
    FextSortedModel* sortedModel() const { return m_sorted; }
    FextSortBar* sortBar() const { return m_sort_bar; }
    bool sortedShown() const { return m_sorted_shown; }

    //! Shows the list as a table or as chat cards; see the class comment. The choice is stored.
    void showView(fext::ListView view);
    fext::ListView view() const { return m_view; }

Q_SIGNALS:
    /**
     * The number of new messages for the FEXT button changed: `count` (at most FextUnreadCount::MAX_COUNT) and
     * whether it may be short (`cut`). 0 and false while the page is seen, and while the count is switched off.
     */
    void unreadChanged(int count, bool cut);

public Q_SLOTS:
    //! Lets go of the index and stops the loader; see the class comment. Idempotent.
    void shutdown();

    // Queued calls from the relay (fextloader.h), by these names.
    void onRecordChanged(opreturn::RecordChange change);
    void onMempoolChanged();
    void onLoaderResult(FextJobResultPtr result);

protected:
    void resizeEvent(QResizeEvent* event) override;
    void showEvent(QShowEvent* event) override;
    void hideEvent(QHideEvent* event) override;
    void changeEvent(QEvent* event) override;
    //! The table's viewport resized: the columns follow its width. The intro's area resized: its text wraps anew. The
    //! window the page is in minimised or shown again: the count of new messages follows (updateUnreadCounting).
    bool eventFilter(QObject* watched, QEvent* event) override;

private:
    void setUpTable();
    void setUpCards();
    void setUpViewSwitch();
    //! The view of the list of the kind given.
    FextTableView* listView(fext::ListView view) const;
    //! Gives a view the model again: the table its columns as they were, the cards their one column.
    void attachModel(fext::ListView view);
    //! The table's columns as m_table_columns holds them, for a view that was given its model again.
    void restoreColumns();

    // ---- the order of the table (fextsortedlist.h) ----
    void setUpSort();
    //! A click on the header of a column: the next order of that column, and after its last the chain's.
    void sortByColumn(int column);
    //! The rows the shown view holds: those in chain order or the sorted ones.
    const FextRowSource& shownRows() const;
    //! Puts the sorted list into the table, and the list in chain order back.
    void showSortedRows();
    void showChainRows();
    //! Back to chain order: around the message chosen in the sorted list, if `keep_message` and there is one.
    void leaveSorted(bool keep_message);
    //! The sorted list's state changed; its rows are about to go for those of a read that ended; the read ended.
    void onSortState();
    void noteSortedPlace();
    void onSortRead();
    //! Reads the sorted list again with `filter`, from its top: the list's messages are others (a search).
    void sortAgain(const fext::RowFilter& filter);
    //! Shows in the header which order the table has. Not the user's change of the columns.
    void showSortArrow();
    //! The column whose values the table is sorted by, -1 when the order is one by age.
    int sortedColumn() const;
    //! Whether an order other than the chain's was chosen, also while its rows are still read.
    bool sorted() const { return m_sorted->order().key != fext::SortKey::CHAIN; }
    //! Shows the banners that the index's state calls for (fextbannerarea.h decides which).
    void updateBanners();
    //! Why? of the pruned-history banner: why a pruned node misses older history.
    void explainMissingHistory();
    //! The intro card: shown until the user closes it once; its text names the size limit of a pruned node.
    void setUpIntroCard(bool shown_before);
    void updateIntroText();
    //! Gives the intro card the height of its text, but at most half the page: beyond that its text scrolls.
    void fitIntroCard();
    //! Tells the model which rows are on the screen.
    void updateViewport();
    void showColumnMenu(const QPoint& position);
    //! Gives every column but the message its default width (the message stretches).
    void setDefaultWidths();
    /**
     * Keeps MESSAGE_SHARE of the table's width for the message: hides Size and Fee while the other columns would
     * leave it less, then shortens Paid by, and then, unless the user set the widths, narrows the other columns in
     * proportion; below SHORT_PAYER_WIDTH Paid by is short whatever. The user's choice of columns stays as it is
     * (saveTableState saves it without these).
     */
    void applyColumns();
    //! Undoes attachRecord: no listener with the index, no loader, no record. Idempotent.
    void detach();
    void setUpPageMenu();
    //! Asks the index's state (a cheap call) and shows it: the banners and the open dialogs.
    void refreshStatus();
    //! The facts the history dialog shows, and gives them to it when it is open.
    FextHistoryDialog::Facts historyFacts();
    void showHistoryFacts();
    //! The user's choices in the dialogs: each calls the index's switch, when it acts on it, and stores the choice.
    bool switchesAct() const;
    void switchRecord(bool keep);
    void switchMempool(bool show);
    void chooseSizeLimit(qint64 mib);
    //! A question to confirm before a switch acts, with the text of the button that accepts it; no text: none.
    struct Question {
        QString text;
        QString accept;
    };
    //! The question before the size limit `mib` (MiB, one the index may take) is set: none while the limit cannot
    //! remove anything, and a text that names the record's size only while it is known.
    Question sizeLimitQuestion(qint64 mib) const;
    //! The settings dialog's facts, and its choices.
    void showSettingsFacts();
    void chooseShowUnread(bool show);
    void chooseFollowNewest(bool follow);
    void chooseSearchWhole(bool whole);
    void chooseHideRepeated(bool hide);
    void chooseAsciiOnly(bool only);
    void chooseMinFeeRate(qint64 rate);

    // ---- local moderation (see the class comment) ----
    void setUpModeration();
    //! The lists or the rules changed: the model's filter follows, read around the first row on the screen.
    void applyRules();
    //! The rows the user chose (the selection, else the current row) that are messages the list has read.
    std::vector<const FextRowData*> chosenRows() const;
    //! The current row, when it is a message the list has read.
    const FextRowData* currentRowData() const;
    /**
     * What the entries of hiding and muting act on, copied from the rows when it is decided, so that the list may
     * change after: the messages of the rows chosen, by their transaction and output, and the text and the payer of
     * the one row they name, while that text can be hidden (it has a text hash) and that payer muted (it has an
     * address).
     */
    struct HidingTarget {
        std::vector<fext::HiddenMessage> messages;
        bool text{false};
        uint64_t text_hash{0};
        std::string text_sample;
        CScript payer; //!< empty: no payer to mute
        QString payer_address;
    };
    static HidingTarget TargetOf(const std::vector<const FextRowData*>& rows, const FextRowData* row);
    //! What the row menu made ready for `row` (-1: none) acts on: the selected rows when `row` is one of them, else
    //! `row` alone; and the text and payer of `row`.
    HidingTarget rowMenuTarget(int row) const;
    //! A menu's entries of hiding and muting: the More menu's, and the row menu's (fextmessageactions.h).
    struct HidingEntries {
        QAction* hide{nullptr};
        QAction* hide_text{nullptr};
        QAction* mute{nullptr};
    };
    HidingEntries makeHidingEntries();
    //! Enables a menu's entries for what `target` allows, and names its hiding of one message or of several.
    static void ShowHidingTarget(const HidingEntries& entries, const HidingTarget& target);
    static void SetHideText(QAction& hide, size_t messages);
    // The More menu's entries and Delete: on the rows chosen and the current row, as they are when triggered.
    void hideChosen();
    void hideCurrentText();
    void muteCurrentPayer();
    // What the entries do, in both menus. Each takes its own copy of the target: a question runs an event loop, in
    // which a menu may be made ready again.
    void hideMessages(HidingTarget target);
    void hideText(HidingTarget target);
    void mutePayer(HidingTarget target);
    void searchCurrentPayer();
    void undoModeration();
    //! What the More menu's entries of moderation may do for the current row.
    void updateModerationActions();
    //! Says what a change of the lists did: a full list, or a list that could not be saved.
    bool reportChange(FextModeration::Change change, FextStatusLine::Problem full);

    // ---- the search (see the class comment) ----
    void setUpSearch();
    //! Runs what the search box asks for; `asked`: the user asked for it (it runs even when nothing changed, and a
    //! text that cannot be read is said to be so).
    void runSearch(bool asked);
    //! The filter of the tab's rules, without a search.
    fext::RowFilter rulesFilter() const;
    //! Whether the user's lists or settings hide messages (FextStatusLine::setRulesHide).
    bool rulesHide() const;
    //! Shows the messages `filter` passes (it holds a search), from the newest end.
    void startSearch(const fext::RowFilter& filter);
    //! Shows every message again, around the row selected, if any.
    void endSearch();
    //! Asks where a jump goes; the answer comes as the model's findFinished.
    void findAndJump(const FextJob::Find& find);
    void onFindFinished();
    //! Selects the row of the last jump once the list holds it.
    void selectFoundRow();
    //! The line under the box: the search's progress while a search runs.
    void showSearchProgress();
    //! Counts new messages exactly while the page is not seen and the setting asks for it.
    void updateUnreadCounting();
    void emitUnread();
    //! Tells the composer whether the node is catching up, and where a message shows.
    void updateComposer();
    //! After a message was sent: the list shows its newest end, where the message comes in, without a search.
    void showNewest();
    void restoreTableState();
    void saveTableState();
    void rebuild();

    Ui::FextPage* const ui;
    FextMessageModel* const m_model;
    FextSortedModel* const m_sorted;
    FextMessageDelegate* const m_delegate;
    FextCardDelegate* const m_card_delegate;
    QButtonGroup* const m_view_buttons;
    //! The view shown, and the table's columns while the cards are shown (QHeaderView::saveState).
    fext::ListView m_view{fext::ListView::TABLE};
    QByteArray m_table_columns;

    std::shared_ptr<interfaces::OpReturnRecord> m_record;
    std::shared_ptr<FextRelay> m_relay;
    std::unique_ptr<interfaces::Handler> m_changed_handler;
    std::unique_ptr<interfaces::Handler> m_mempool_handler;
    std::unique_ptr<FextLoader> m_loader;
    QMetaObject::Connection m_quit_connection;
    bool m_shut_down{false};
    //! The index's state as last asked.
    opreturn::RecordStatus m_status;
    //! Asks getStatus() once a second while the index is off or has failed.
    QTimer m_status_timer;
    //! Tells the model the screen's rows once the event that moved them is handled.
    QTimer m_viewport_timer;

    //! The page was handed the index once: m_status is the index's, also after shutdown().
    bool m_had_record{false};
    fext::StartOptions m_start_options;
    //! What the two switches of the index show while the index has not carried out a choice.
    FextPendingSwitch m_record_switch;
    FextPendingSwitch m_mempool_switch;
    //! Shows the facts again once a choice's hold has ended (FextPendingSwitch::HOLD_MS): an index that does not
    //! carry a choice out may send no notification.
    QTimer m_hold_timer;
    QMenu* m_page_menu;
    QPointer<FextHistoryDialog> m_history;
    QPointer<FextSettingsDialog> m_settings_dialog;
    fext::TabSettings m_settings;
    //! The window watched for being minimised (the page's window; it can change when the page is put elsewhere).
    QPointer<QWidget> m_watched_window;
    //! The node was catching up when the count was last looked at (updateUnreadCounting); and the node's tip when it
    //! had caught up, for the start of the count that follows only (-1 once that start has taken it, or none).
    bool m_unread_catching_up{false};
    int32_t m_unread_catch_up_tip{-1};
    //! The count and its mark the page last signalled (unreadChanged); the FEXT button starts with neither.
    int m_unread_signalled_count{0};
    bool m_unread_signalled_cut{false};

    //! What the banners were last decided from.
    fext::BannerFacts m_banner_facts;
    //! The exceptions the guards had caught when the page was made (fext::GuardCatches()), the count the page last
    //! saw, and the timer that looks at the count: a guard may catch in a paint or in data(), where nothing tells the
    //! page.
    const uint64_t m_guard_catches_at_start;
    uint64_t m_guard_catches_seen;
    QTimer m_guard_timer;

    FextSearchBar* m_search_bar{nullptr};
    FextStatusLine* m_status_line{nullptr};

    FextSortBar* m_sort_bar{nullptr};
    QMenu* m_sort_menu{nullptr};
    std::vector<std::pair<QAction*, fext::SortOrder>> m_sort_actions;
    //! The table shows the sorted list; and where the list in chain order was, and what was chosen in it.
    bool m_sorted_shown{false};
    FextTableView::Place m_chain_place;
    FextTableView::Choice m_chain_choice;
    //! The read that is out keeps the place in the sorted list (a refresh, a change of the rules), and what it was.
    struct SortedPlace {
        bool keep{false};
        COutPoint first;
        int offset{0};
        bool at_top{true};
        bool has_current{false};
        COutPoint current;
        bool current_selected{false};
    };
    SortedPlace m_sorted_place;
    //! Which of Time and Block shows the arrow of the two orders by age: the one clicked last.
    int m_age_column{FextMessageModel::BLOCK_COLUMN};

    FextComposer* m_composer{nullptr};
    std::function<QString(CAmount)> m_amount_formatter;

    FextModeration* m_moderation{nullptr};
    QPointer<FextModerationDialog> m_moderation_dialog;
    QString m_list_directory;
    //! The More menu's entries of hiding and muting (its hiding also takes Delete in the lists).
    HidingEntries m_page_hiding;
    QAction* m_paid_by_action{nullptr};
    //! The row menu's, and what it acts on, as decided when it was last made ready.
    HidingEntries m_row_hiding;
    HidingTarget m_row_target;
    //! What Undo takes back: the last hiding or muting, while its notice shows.
    struct Undo {
        enum class Kind { NONE, MESSAGES, TEXT, PAYER };
        Kind kind{Kind::NONE};
        std::vector<std::pair<uint256, uint32_t>> messages;
        uint64_t text{0};
        CScript payer;
    };
    Undo m_undo;
    //! A search of a text or a payer is the view; the mode and the text it was last run with.
    bool m_searching{false};
    FextSearchBar::Mode m_run_mode{FextSearchBar::Mode::TEXT};
    QString m_run_text;
    //! The row of the last jump is to be selected once the list holds it.
    bool m_select_found{false};

    //! The columns the user hid, and whether the table's widths are the user's (changed since the page was made, or
    //! restored from what an earlier page stored).
    std::set<int> m_hidden_columns;
    //! Size and Fee are hidden for the message's room (not by the user).
    bool m_size_fee_hidden{false};
    bool m_table_changed{false};
    bool m_applying_columns{false}; //!< the page hides or shows columns itself: not the user's change

    //! What the user can do with a message: its menu, its details and transaction, copying. It reads with a worker
    //! of its own, which it starts when first needed and stops with the loader.
    FextMessageActions* const m_actions;
};

#endif // BITCOIN_QT_FEXT_FEXTPAGE_H
