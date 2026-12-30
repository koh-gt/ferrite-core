// Copyright (c) 2026 The Ferrite Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_QT_FEXT_FEXTMESSAGEMODEL_H
#define BITCOIN_QT_FEXT_FEXTMESSAGEMODEL_H

#include <amount.h>
#include <fext/query.h>
#include <interfaces/opreturn.h>
#include <opreturn/coverage.h>
#include <opreturn/format.h>
#include <primitives/transaction.h>
#include <qt/fext/fextloader.h>
#include <qt/fext/fextstyle.h>
#include <qt/fext/fexttexts.h>
#include <qt/fext/fextunread.h>
#include <uint256.h>

#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <limits>
#include <list>
#include <map>
#include <set>
#include <vector>

#include <QAbstractTableModel>
#include <QColor>
#include <QFont>
#include <QIcon>
#include <QStringList>
#include <QTimer>

struct FextItemKey;

/**
 * The rows a view of the list shows, as the actions on the rows the user chose need them, whichever order the list is
 * in: the list in chain order (FextMessageModel) or a sorted one (fextsortedlist.h). Nothing here reads the index.
 * GUI thread only.
 */
class FextRowSource
{
public:
    virtual ~FextRowSource() = default;
    virtual int rowsShown() const = 0;
    //! See FextMessageModel, for each of these.
    virtual const FextRowData* rowDataAt(int row) const = 0;
    virtual FextItemKey itemKeyAt(int row) const = 0;
    virtual std::vector<FextItemKey> messageItems(int first, int last, size_t limit, size_t& total, bool newest = false) const = 0;
    virtual bool hidingRows() const = 0;
    virtual int rowAfterHidden(int row) const = 0;
};

/**
 * The message list of the FEXT tab: the messages written into the chain as OP_RETURN outputs, oldest at the top
 * and newest at the bottom, then the unconfirmed messages of this node's mempool. A history can hold millions of
 * messages, so the model holds only keys, reads the cells of the rows on the screen, and lets the loader thread
 * (fextloader.h) do every read.
 *
 * Rows, top to bottom:
 *
 *   window  - a contiguous part of the index's rows in chain order, as keys (opreturn::RowKey, 8 bytes each), with
 *             two kinds of entries beside the messages, each held as a key whose row number is no row's:
 *             a gap row {lo, GAP_N} wherever the index has no data for a range of heights (a gap of the index, or
 *             the heights removed below its floor), and a failed row {h, FAILED_N} for a height whose rows could
 *             not be read (the loader read on past it; Enter, or the model's timer, reads it again). So the window
 *             stays one sorted std::deque<RowKey>.
 *   unconfirmed - the unconfirmed rows, after the newest confirmed row; shown only while the window reaches the
 *             newest end of the index, and replaced by each REFRESH result.
 *
 * The window's ends. The window has read every position from `m_older_pos` (inclusive) to `m_newer_pos`
 * (inclusive) and holds the keys of the rows there that the list shows. `m_older_end` says that nothing older is
 * visible (the oldest end of the history is reached), `m_newer_end` that nothing newer is visible up to the height
 * `m_newer_tip`, the tip of the snapshot the window was last brought up to. Gap rows are shown for the gaps that
 * lie wholly inside those ends. The window grows at the top (OLDER jobs) while the screen nears its top; at most
 * `m_cap` entries are kept, and when it grows past that, WINDOW_DROP entries go at the end far from the screen.
 * When that end was the newest, the window grows at the bottom again (NEWER jobs) while the screen nears it, until
 * it reaches the newest end.
 *
 * Keeping up with the index. After every notification of the index
 * or of its unconfirmed list, the model asks for one REFRESH job (fextloader.h), which reads with one snapshot what
 * changed: the heights the index said it removed rows of (cut to the window's heights), the heights of the
 * window's gap rows that the snapshot shows now, the rows after the window's newest one, and the unconfirmed rows.
 * When the snapshot's removal counter is new (a switch off, a stop, a rebuild, or a removal whose notification is
 * still on its way), the job also checks the block hashes of the newest heights with rows of the window's range (the
 * model keeps them, at most BLOCK_HASHES, whatever the filter shows: so under a search too a block near the tip is
 * found standing) and reads again every height above the highest block that still stands, and the whole window when
 * none stands. Applying a result is one update of the model: the removed heights' keys go, and
 * with a new counter every key at a height the snapshot does not show and every key it read again; the keys read
 * come in, with the gap rows made again from the snapshot, in one insert per run of neighbouring rows; the
 * unconfirmed rows are replaced. Results are applied in the order their jobs took their snapshots: one older than
 * the result applied last is dropped. A ROWS, OLDER or NEWER result read with another removal counter than the one
 * the window was brought up to is not applied: a key may name another row by then (a block replaced under the same
 * keys), so the refresh comes first, and the cells or the growth are asked again once it has caught up.
 * ROWS_UPDATED marks the cached cells of its heights outdated: they show until they are read again, at once for the
 * rows of the screen and when they are painted for the others. While a rule needs to know who paid, or the fee
 * (fext::NeedsCoins), the next REFRESH also reads those heights again, as it does heights with removed rows: the
 * rule held the rows back until the index had looked that up.
 *
 * A failed read. A ROWS job's failed row says so in its row (Enter reads it again). A window job steps past a
 * height whose rows cannot be read and the list shows a failed row there. A window job that failed or gave up as a
 * whole, and the failed rows, are asked again by a timer once a second, at most RETRIES times in a row (and again
 * after each notification).
 *
 * The requests, and the members that keep them (their invariants):
 *  - `m_window_job_out`: exactly while a REFRESH, OLDER or NEWER is out; at most one is. Only these change the
 *    window's keys, so a result meets the window as it was when its job was asked.
 *  - `m_refresh_wanted`: a REFRESH was asked while a window job was out; it is made when that job returns.
 *  - `m_removed`: heights to drop and read again that no REFRESH has taken yet (joined, sorted); `m_removed_out`:
 *    those of the REFRESH that is out, which go back into `m_removed` if its result does not count.
 *  - `m_growth_waits`: an OLDER or NEWER failed or gave up; the window grows again after the retry timer or the
 *    next notification, not at once.
 *  - `m_keys_after_refresh`, `m_growth_after_refresh`: the keys of a ROWS result, and the growth of an OLDER or NEWER,
 *    read with another removal counter than the window's; asked again once a refresh has brought the window up to
 *    the index's counter (afterRefresh). The keys stay in `m_asked_keys` meanwhile.
 *  - `m_wanted`: cells a paint missed, asked for together when the event ends; `m_asked_keys`: exactly the keys of
 *    the ROWS jobs that are out; `m_retry_keys`: keys of ROWS jobs that gave up, asked again by the timer or the
 *    next notification; `m_in_flight`: the jobs out, of every kind.
 *  - `m_checking`: rows of the window are still to be decided again under a filter that hides more; `m_check_ticket`:
 *    the one CHECK out (0: none). At most one is out; the next is asked when it returns, and only while the window has
 *    caught up with the index's removal counter (a key may name another row until then).
 *
 * Cells. data() looks a row's key up in a cache of the rows used last: at most CACHE_ROWS rows, the least recently
 * used out first. A paint touches every row of the screen, so the cache always keeps the rows of the screen (and the
 * reads they cause never push each other out) as long as a screen shows fewer than CACHE_ROWS rows. On a miss data()
 * returns a placeholder and asks the loader for the page of rows around it, and when they arrive one dataChanged
 * covers them.
 *
 * Costs, with n entries in the window, all on the GUI thread. Memory: 8 bytes per entry, the cache (at most 8,192
 * rows of about 1 KiB) and the unconfirmed rows (as many as the list's outputs, which the interface bounds); Qt's
 * views keep about 18 bytes per row of their own. data(): a map look-up. Applying a result:
 *  - k entries that go (heights removed, the cap, the window emptied): a binary search of the window to
 *    find them, then O(k): a test of each, and their cells, a look-up of each while fewer go than the cache holds,
 *    else one pass over the cache. Qt's views then do work that grows with the rows that stay too. Measured with
 *    the test double and a million entries: the older half removed, one pass of the event loop of about 9 ms
 *    (measured 8.7 ms); the window emptied (the index switched off, 500,000 entries), about 7 ms.
 *  - heights read again (after a removal of the index): a binary search of the result's m keys for each of their
 *    entries, and of the window for each key, O((k + m) log n). When no remembered block hash stands (a
 *    reorganisation deeper than BLOCK_HASHES heights with rows, or the first removal after the window dropped its
 *    newest end at its cap, which forgets them), that is the whole window: about 0.2 s in one pass of the event
 *    loop per million entries (measured 0.18 s, all of it the model's). So it is when a removed range spans the
 *    window, which the index's joined notifications make of a trim at its floor and a replaced tip block: then the
 *    entries go first too, about 0.25 s per million entries (measured 0.24 to 0.25 s).
 *  - k new entries: a binary search of the window for each, and one insert per run of them that lies between the
 *    same two entries of the window (the rows a result reads at one end are one run), each O(k + distance to the
 *    nearer end of the deque).
 *  - the gap rows of a snapshot: compared in one pass over its gaps within the window (at most MAX_GAP_RANGES),
 *    about two milliseconds at the most.
 *  - k rows a filter that hides more takes out (a CHECK result, at most fext::CHECK_KEYS of them; a hide by ids,
 *    at most the thousand messages one hide takes): a binary search of the window for each, then, for neighbours,
 *    one removal as above, and for rows in many places one pass (RowsChange): the window rebuilt from the first of
 *    them, the persistent indexes moved (Qt's selection model keeps one per selected row), the view's spans made
 *    anew (a pass over the window) and one layout, in which Qt's header renumbers its rows: O(n) for each result.
 *    Measured (FextModerationTests::largeWindowHides, offscreen, a 2.1 GHz Xeon running other builds at a load of 0.1
 *    to 3), the longest pass of the event loop while a mute hides every third row and then a rule every second row
 *    of the rest, the screen in the middle: 4 to 11 ms with 100,000 entries (thirteen runs), 19 to 35 ms with
 *    2,000,000 (WINDOW_CAP; three runs).
 *    The whole window is decided in about n / CHECK_KEYS results, each a pass of the event loop of its own between
 *    which the view paints: the mute at 2,000,000 entries took 490 passes and settled after 13 s. Rows put back in
 *    place (showAgain) go in the same way: one insert for neighbours, else one pass.
 *  - rows the cache lets go: a binary search of the window for each, at most the rows the result brought, and one
 *    dataChanged per run of neighbouring rows.
 * The retry timer takes the heights of the failed rows from a set kept with the window (a look-up for each failed
 * entry that comes or goes).
 *
 * Adding a column: a value in `Column` (before COLUMN_COUNT); its header in headerData(); its cell in rowData()
 * and, if it is right-aligned or in the fixed-pitch font, in RightAligned() and FixedPitchColumn(); its widest
 * usual text in widestTexts(); its default width in the page's COLUMN_WIDTHS (fextpage.cpp, which a static_assert
 * ties to COLUMN_COUNT) and whether it is hidden at first; and, if it needs a fact the list does not have, a field
 * of FextRowData filled by the loader's RowData() and UnconfirmedRows().
 *
 * The count of new messages (fextunread.h). While the page is not seen it counts the messages the window receives
 * at its newest end and the unconfirmed rows that come, from what each result brings: it reads nothing of its own,
 * so its cost per result is one look-up per new row (at most the rows of the result).
 *
 * Which rows, and where. The rows are those the filter (fext::RowFilter: the rules of the view and the search)
 * passes; setFilter() changes it and reads the window anew, in a new epoch: the jobs of the old one are dropped, and
 * the one that runs stops at its next read. A filter that only hides more (narrowFilter: a hide, a mute, a stricter
 * rule) begins a new epoch too, but keeps the window: the rows it hides go where they are, those of messages hidden
 * by their ids at once (the model finds them among its cells and the unconfirmed rows), the others as CHECK jobs
 * decide the window's rows again (the rows of the screen first, then from the newest end down, a slice at a time;
 * each result takes the rows it hides out in one pass over the window: see the costs below). So the screen keeps its
 * place and the rows that stay keep their cells. The counterpart, a filter that only shows again messages hidden by
 * their ids that the model took out itself (showAgain: an Undo of a Delete, Show again), puts their rows back where
 * they were; any other filter that may show rows reads the window anew. A window is read from the newest end, or
 * around an anchor (jumpTo: a transaction, a block, a date of the search, or the row the user was at): it then starts
 * empty at the anchor and grows towards the newest end first and towards the oldest end as the screen needs, as a
 * window grows whose newest end was dropped. Each growth reads one slice (fextloader.h), so a search for a rare text
 * grows the window slice by slice, as long as the screen is near its top and the growth is not stopped
 * (stopGrowing); progress() tells how far back it has read and what it found. find() asks the loader where a jump
 * goes (the answer: findFinished).
 *
 * Threads: the GUI thread only. Results come from the loader through the page as queued calls.
 */
class FextMessageModel : public QAbstractTableModel, public FextRowSource
{
    Q_OBJECT

public:
    enum Column {
        STATE_COLUMN = 0,
        TIME_COLUMN,
        BLOCK_COLUMN,
        PAID_BY_COLUMN,
        MESSAGE_COLUMN,
        SIZE_COLUMN,
        FEE_RATE_COLUMN,
        TRANSACTION_COLUMN,
        OUTPUT_COLUMN,
        BURNED_COLUMN,
        COLUMN_COUNT,
    };

    //! What a row is.
    enum class RowKind {
        MESSAGE,     //!< a confirmed message
        GAP,         //!< a range of heights the record has no data for
        UNCONFIRMED, //!< an unconfirmed message
        FAILED,      //!< a height whose rows could not be read
    };

    //! Why a gap row's heights have no data: the reasons of opreturn::GapReason, and the heights below the floor.
    using GapKind = fext::GapKind;

    enum Role {
        //! RowKind, as an int.
        KindRole = Qt::UserRole + 1,
        //! The row's identity (FextItemKey).
        KeyRole,
        //! The transaction id in hexadecimal, or nothing for a gap row.
        TxidRole,
        //! "Paid by" in full: the address, or the kind of payer as program text.
        PaidByRole,
        //! The row flags of the script (opreturn::RowFlag), as an unsigned int.
        FlagsRole,
        //! The cell shows program text, not a message: a gap, a placeholder, a failed read, a blank message.
        ProgramTextRole,
        //! The message cell holds only the first part of the message.
        CutRole,
        //! The header line of a chat card, as program text: time, Paid by (shortened), size and fee rate.
        CardHeaderRole,
        //! The fext::MessageState of a message, as an int; nothing for a gap row or a row not read yet.
        StateRole,
    };

    /**
     * The column a chat card is drawn in. The card view (fextcarddelegate.h) shows the model with this one column
     * and draws the whole card in it from the roles of its index. While cards are shown (setCardsShown) this column
     * also answers what a card needs that a table cell does not: a gap row's text, and the accessible description of
     * a card.
     */
    static constexpr int CARD_COLUMN{MESSAGE_COLUMN};

    //! The key of a gap row in the window: {first height, GAP_N}; and of a failed row: {height, FAILED_N}.
    static constexpr uint32_t GAP_N{std::numeric_limits<uint32_t>::max()};
    static constexpr uint32_t FAILED_N{std::numeric_limits<uint32_t>::max() - 1};
    //! The most entries the window holds by default, and how many go at its far end when it would hold more.
    static constexpr size_t WINDOW_CAP{2000000};
    static constexpr size_t WINDOW_DROP{200000};
    //! The rows the cell cache keeps: 32 pages of the list.
    static constexpr size_t CACHE_ROWS{32 * fext::ROWS_PER_JOB};
    //! The window is grown while the screen is within this many screens of an end of it.
    static constexpr int SCREENS_AHEAD{5};
    //! How often a failed or given-up window read, and the failed rows, are asked again by themselves, a second
    //! apart, before they wait for the next notification or for Enter.
    static constexpr int RETRIES{3};
    static constexpr int RETRY_MS{1000};
    //! "Paid by" shows an address as its first and last characters with an ellipsis between: these many of each,
    //! or fewer on a narrow page (setShortPayers). An address that is no longer than both and the ellipsis shows whole.
    static constexpr int PAYER_HEAD{12};
    static constexpr int PAYER_TAIL{8};
    static constexpr int SHORT_PAYER_HEAD{8};
    static constexpr int SHORT_PAYER_TAIL{6};

    explicit FextMessageModel(QObject* parent = nullptr);
    ~FextMessageModel();

    int rowCount(const QModelIndex& parent = QModelIndex()) const override;
    int columnCount(const QModelIndex& parent = QModelIndex()) const override;
    int rowsShown() const override { return rowCount(); }
    QVariant data(const QModelIndex& index, int role = Qt::DisplayRole) const override;
    QVariant headerData(int section, Qt::Orientation orientation, int role = Qt::DisplayRole) const override;
    Qt::ItemFlags flags(const QModelIndex& index) const override;

    //! Whether the column shows its text in the fixed-pitch font (addresses and ids).
    static bool FixedPitchColumn(int column) { return column == PAID_BY_COLUMN || column == TRANSACTION_COLUMN; }
    //! Whether a click on the column's header sorts the table by it (FextPage::sortByColumn).
    static bool SortableColumn(int column)
    {
        return column != STATE_COLUMN && column != MESSAGE_COLUMN && column != TRANSACTION_COLUMN && column != OUTPUT_COLUMN;
    }
    //! Whether the column's text (and header) is right-aligned: the numbers.
    static bool RightAligned(int column);
    //! Texts that cells of the column often show and that are among its widest: the page makes the column at least
    //! wide enough for them, in the column's font. None for the state (an icon) and the message (it stretches).
    QStringList widestTexts(int column) const;
    //! The column from which a row's text spans the rest of the row, or -1: a gap row and a failed row span every
    //! column, a message whose read failed spans from Paid by on (its other cells are empty).
    int spanColumn(int row) const;

    /**
     * Starts reading through `loader`, which must outlive stop(); `record` is the index, of which the model calls
     * only getRemovals() (one atomic), to check a result as it arrives.
     */
    void start(FextLoader* loader, interfaces::OpReturnRecord* record);
    //! Asks nothing more of the loader and calls nothing more of the index; the rows stay. Before the loader stops.
    void stop();

    //! A notification of the index.
    void applyRecordChange(const opreturn::RecordChange& change);
    //! A notification of the unconfirmed list.
    void applyMempoolChange();
    //! A loader result.
    void applyResult(const FextJobResultPtr& result);

    /**
     * The rows on the screen (first and last, -1 when none) and how many rows one screen shows. The model reads
     * the cells of the screen and one screen on either side, and grows the window while the screen is within
     * SCREENS_AHEAD screens of one of its ends.
     */
    void setViewport(int first_row, int last_row, int rows_per_screen);
    //! Reads again a row whose read failed: a message's row, or the rows of a failed row's height.
    void retryRow(int row);
    //! How the Burned column writes an amount (the display unit); no formatter: the column is empty.
    void setAmountFormatter(std::function<QString(CAmount)> formatter);
    //! The colour of the state icons (the text colour of the view's palette).
    void setIconColor(const QColor& color);
    //! Whether "Paid by" shortens addresses to SHORT_PAYER_HEAD and SHORT_PAYER_TAIL characters (a narrow page).
    void setShortPayers(bool short_payers);
    bool shortPayers() const { return m_short_payers; }
    /**
     * Whether the view the model is set on shows chat cards. Only the view that is shown holds the model (the other
     * has none), so the model serves one view at a time and answers the card column as that view needs it.
     */
    void setCardsShown(bool shown) { m_cards_shown = shown; }
    bool cardsShown() const { return m_cards_shown; }
    /**
     * The row numbers of the rows that span (spanColumn() is not -1): the gap and failed rows, and the messages
     * whose read failed. Costs one pass over the window's keys (at most WINDOW_CAP) and a binary search of the
     * window per cached row whose read failed.
     */
    std::vector<int> spanRowNumbers() const;

    /**
     * What a cell of a message shows, for a list that keeps the rows itself (fextsortedlist.h): the same text, icon,
     * font and roles as in this list, with its amounts, colours and shortened addresses. The key of a confirmed
     * message (KeyRole) is the caller's to answer.
     */
    QVariant cellOf(const FextRowData& row, bool unconfirmed, int column, int role) const { return rowData(&row, unconfirmed, column, role); }

    RowKind kindAt(int row) const;
    /**
     * The facts the list has read of a message's row (a confirmed message whose cell is cached and was read, or an
     * unconfirmed message), or null for any other row, and while it has not read them (or they could not be read).
     * For the actions on the rows the user chose (the page's hiding, the row menu and the windows): rows on the screen
     * have been read. Asks for nothing and leaves the cache's order alone. The pointer holds until the model next
     * changes.
     */
    const FextRowData* rowDataAt(int row) const override;
    /**
     * The messages among rows [first, last], in the list's order: confirmed ones by their keys, with the transaction
     * and output the list read at the key (null when it has not read the row), unconfirmed ones by their transaction
     * and output (FextItemKey); at most `limit` of them, the first or, with `newest`, the last (the newest), and
     * `total` grows by how many there are in all. Reads nothing and leaves the cache's order alone. Costs a pass over
     * the rows and a look-up in the cache per message.
     */
    std::vector<FextItemKey> messageItems(int first, int last, size_t limit, size_t& total, bool newest = false) const override;
    //! Whether the window reaches the newest row of the index, so that new rows are appended at the bottom.
    bool reachesNewestEnd() const { return m_newer_end; }
    //! The identity of a row, and the row with that identity, or the first row after where it was.
    struct Anchor {
        bool unconfirmed{false};
        opreturn::RowKey key;          //!< a confirmed row, gap row or failed row
        size_t unconfirmed_index{0};   //!< an unconfirmed row: its place among them
    };
    Anchor anchorAt(int row) const;
    int rowOf(const Anchor& anchor) const;
    /**
     * The row of an anchor's place once the window has read it: the anchor's row, or the first row after it, or the
     * last row when no row follows it in a window that reaches the newest end; -1 while the window has not read up to
     * the anchor (a window read anew around it, or from the newest end), and while the list is empty.
     */
    int placeRow(const Anchor& anchor) const;
    //! The identity of a row, as KeyRole gives it, without reading anything: a confirmed row (a message, gap row or
    //! failed row) by its key, an unconfirmed row by its transaction and output. A default one for no row.
    FextItemKey itemKeyAt(int row) const override;
    //! The row with this identity, or -1 while the list does not hold it. A binary search of the window, or a pass
    //! over the unconfirmed rows (which the interface bounds).
    int rowOfItem(const FextItemKey& item) const;
    /**
     * The rows the list holds now from `first` to `last` (identities, `first` not after `last` in the list's order), as
     * [top, bottom] (top > bottom: none): from the row of `first`, or the first row after where it would be, to the row
     * of `last`, or the last row before where it would be. An unconfirmed `first` the list no longer holds gives none,
     * an unconfirmed `last` it no longer holds ends the rows at the window's last: where such a row stood among the
     * unconfirmed rows is not known. Costs as much as two rowOfItem.
     */
    std::pair<int, int> rowsBetween(const FextItemKey& first, const FextItemKey& last) const;

    //! The filter the rows pass now.
    const fext::RowFilter& filter() const { return m_filter; }
    /**
     * Shows the rows `filter` passes: the window is read anew, from the newest end, or around `anchor` (the row at
     * or after it) when one is given (jumpTo). The unconfirmed rows are read again too.
     */
    void setFilter(const fext::RowFilter& filter);
    void setFilter(const fext::RowFilter& filter, const opreturn::RowKey& anchor);
    /**
     * Shows the rows `filter` passes without reading the window anew, when it passes no row the list's filter hides
     * (fext::CompareFilters: a hide, a mute, a stricter rule): the rows it hides go where they are (see the class
     * comment), and the list keeps its place. False, changing nothing, when it may pass such a row: the caller reads
     * the list anew (setFilter). Before start(), it only takes the filter.
     */
    bool narrowFilter(const fext::RowFilter& filter);
    /**
     * Shows the rows `filter` passes without reading the window anew, when it differs from the list's filter only in
     * messages it no longer hides by their transaction and output (fext::CompareFilters: an Undo of a Delete, Show
     * again in Hidden and muted), each of them a message narrowFilter took out where it was: their rows go back in
     * where they were (those that lie within the window's ends; the window reads the others when it grows there), and
     * the unconfirmed ones come back with the refresh it asks for. False, changing nothing, when it cannot be sure
     * where all of them go, and the caller reads the list anew (setFilter): a message the loader found (it was not
     * among the rows read), one taken out before the filter last changed otherwise or under another removal counter of
     * the index (a key may name another row now), an unconfirmed one after a block came (it may be in the block, read
     * while hidden), and every one while repeated texts are hidden (a copy read meanwhile may have taken its text over,
     * which the loader decides). Costs a look-up of each message shown again and the insertion of their rows.
     */
    bool showAgain(const fext::RowFilter& filter);
    //! Whether the rows being removed now are rows a filter that hides more has hidden (the view then makes the row
    //! after them current).
    bool hidingRows() const override { return m_hiding_rows; }
    /**
     * Rows that go or come in several places at once (rows a hide takes out, rows shown again in place) change in one
     * pass: one layoutAboutToBeChanged, the window rebuilt, the persistent indexes moved (changePersistentIndexList:
     * those of rows that go become invalid), one layoutChanged, both with QAbstractItemModel::VerticalSortHint. While
     * the views are told, this says what the change does: the rows that go, as numbered before it, and the rows that
     * come, as numbered after it (each sorted; both empty at other times). Rows that go or come in one place change
     * with one removal or insertion as usual.
     */
    struct RowsChange {
        std::vector<int> removed;
        std::vector<int> inserted;
    };
    const RowsChange& rowsChange() const { return m_rows_change; }
    /**
     * While a layout change removes hidden rows (hidingRows), where a current row at `row` goes: the row itself if it
     * stays, else the row after its run of rows that go, or the row before it at the end of the list (as numbered
     * before the change); -1 when no row stays. A binary search of the rows that go and a walk over the run.
     */
    int rowAfterHidden(int row) const override;
    //! Reads the window anew around `anchor`: the row at that key or the first one after it, and the rows on
    //! either side as the screen needs them. Before start(), nothing.
    void jumpTo(const opreturn::RowKey& anchor);
    /**
     * Asks the loader where a jump goes (FextJob::Find); a find asked before is forgotten. When the answer comes the
     * model jumps there (a row or a block that the list shows), or reads the window anew from the newest end (a
     * transaction that is unconfirmed), and then signals findFinished with the answer (lastFind).
     */
    void find(const FextJob::Find& find);
    //! What the last find found, and where the list went.
    struct FindOutcome {
        FextJobResult::Found found{FextJobResult::Found::NONE};
        bool failed{false};            //!< a read of the index failed
        opreturn::RowKey anchor;       //!< ROW, POSITION: where the list went
        int32_t height{-1};            //!< a find of a block: the block asked for; of a date: the block found
        uint256 txid;                  //!< a find of a transaction: its id
    };
    const FindOutcome& lastFind() const { return m_last_find; }
    /**
     * Whether the anchor of a jump, or a row of the found transaction, is in the list now; the row, or -1. A row of a
     * transaction counts once its cell is read and names that transaction (the cell is asked for until then).
     */
    int rowOfFind() const;
    //! Makes `key` the row rowOfFind() looks for, as if a find had found it (the row a search ended on).
    void setJumpTarget(const opreturn::RowKey& key);
    //! Forgets the find that is out and what the last one found: the answer that comes moves the list no more (the
    //! user typed a new search meanwhile). A change of the rules keeps it.
    void forgetFind();

    //! How far the window has read towards the oldest end, and what the list holds: the search's progress.
    struct Progress {
        uint64_t found{0};          //!< the messages the list holds (confirmed and unconfirmed)
        bool oldest_end{false};     //!< the window reaches the oldest end: nothing older is visible
        int32_t oldest_height{-1};  //!< the oldest height the window has read, -1 before it read any
        int64_t oldest_time{0};     //!< the block time of the oldest row it decided; 0: not known
        //! the search goes on: the window has not reached its oldest end, is not stopped, and the screen is near its
        //! top (else the search waits for the user to scroll up)
        bool growing{false};
        bool stopped{false};        //!< stopGrowing() was called for this window
        uint64_t searched_in_part{0}; //!< checks limited to the beginning of a long message
        bool unconfirmed_partial{false}; //!< the current unconfirmed list had a message checked only in part
        uint64_t unreadable{0};     //!< failed attempts to read a script for the search
    };
    Progress progress() const;
    //! Whether "Hide repeated texts" left texts untracked, its table being full (FextJobResult::repeats_untracked, as
    //! the result applied last says); progressChanged signals a change.
    bool repeatsUntracked() const { return m_repeats_untracked; }
    //! Stops growing the window at its oldest end (the search's Stop): the job out still returns, no other is asked.
    //! Undone by the next setFilter, jumpTo or reading anew.
    void stopGrowing();

    /**
     * Starts counting new messages (fextunread.h), with what the list shows now as seen, and every height up to
     * `seen_tip` (-1: none) too; or stops and forgets the count. Before the window has been read, what the first
     * read brings counts as seen: the history the program starts with is not new.
     */
    void setUnreadCounting(bool counting, int32_t seen_tip = -1);
    const FextUnreadCount& unread() const { return m_unread; }

    //! Whether every read asked for has been answered and applied, and no retry is waiting. For tests.
    bool settled() const;
    //! A smaller window, so that a test can reach the cap. For tests.
    void setWindowCapForTest(size_t cap, size_t drop);
    //! While set, data() asks for nothing and leaves the cache's order alone, so that a test can read what the
    //! model holds without changing it. For tests.
    void setPassiveForTest(bool passive) { m_passive = passive; }
    /**
     * While set, the model keeps the window result applied last, for a test that reads it (the order in which results
     * are applied); unset, as in the program, it keeps none: a result goes once it is applied. For tests.
     */
    void keepWindowResultForTest(bool keep)
    {
        m_keep_window_result = keep;
        if (!keep) m_last_window_result.reset();
    }
    FextJobResultPtr lastWindowResultForTest() const { return m_last_window_result; }

Q_SIGNALS:
    //! An end of the window was reached or left, or it was emptied, without rows being inserted or removed.
    void windowChanged();
    //! The count of new messages, or its mark of being cut short, changed.
    void unreadChanged();
    //! What progress() returns may have changed: a window job went out or came back.
    void progressChanged();
    //! A find came back (lastFind), and the list went where it found.
    void findFinished();

private:
    // ---- the window ----
    static bool isGap(const opreturn::RowKey& entry) { return entry.n == GAP_N; }
    static bool isFailed(const opreturn::RowKey& entry) { return entry.n == FAILED_N; }
    static bool isMessage(const opreturn::RowKey& entry) { return entry.n < FAILED_N; }
    //! The first entry at or after `key`.
    size_t lowerIndex(const opreturn::RowKey& key) const;
    //! The entries of the window with heights in [lo, hi]: [first, last).
    std::pair<size_t, size_t> entriesAt(int32_t lo, int32_t hi) const;
    void removeEntries(size_t first, size_t last);
    //! Empties the window and forgets what was read and asked for it, in a new epoch: the jobs of the old one are
    //! dropped. The unconfirmed rows stay.
    void clearWindow();
    //! A new epoch: the loader drops the jobs of the old one and stops the one that runs.
    void beginEpoch();
    //! A new epoch for a new filter that keeps the window (narrowFilter, showAgain): the cells asked are asked again.
    void beginFilterEpoch();
    void applyFind(const FextJobResult& result);
    //! Asks for the next CHECK while rows are still to be decided again (see `m_checking`).
    void requestCheck();
    void applyCheck(const FextJobResult& result);
    //! Removes the window's rows of `keys` (sorted), as rows a filter that hides more has hidden: one removal when they
    //! are neighbours, else one pass (removeInOnePass).
    void removeHidden(const std::vector<opreturn::RowKey>& keys);
    //! Removes the window's entries at `rows` (sorted, more than one run of neighbours) in one pass (RowsChange).
    void removeInOnePass(const std::vector<int>& rows);
    //! Inserts sorted entries that are not in the window yet: one insertion when they all go between the same two
    //! entries of the window, else one pass (RowsChange), with as many layouts of the views as one insertion.
    void insertInPlace(const std::vector<opreturn::RowKey>& entries);
    //! Add the search's read counts. Only a read towards the oldest end updates how far back it got.
    void noteSearched(const FextJobResult& result);
    //! Removes the entries of [first, last) that are not gap rows (messages and failed rows), run by run.
    void removeRows(size_t first, size_t last);
    //! Removes the entries of [first, last) for which `drop` is true, run by run.
    void removeIf(size_t first, size_t last, const std::function<bool(const opreturn::RowKey&)>& drop);
    //! Inserts sorted entries that are not in the window yet, at their places: one insert per run of them that
    //! lies between the same two entries of the window.
    void insertEntries(const std::vector<opreturn::RowKey>& entries);
    //! Empties the window and asks for it to be read again from the newest end; the unconfirmed rows stay.
    void resetWindow();
    //! Drops every row at a height `visibility` does not show, and keeps the window's ends inside it.
    void dropNotShown(const opreturn::VisibilityRef& visibility);
    /**
     * Makes the gap rows with heights in [lo, hi] those of `visibility` that lie wholly inside the window's ends,
     * with the heights below the floor at the oldest end: removes those that go, changes the reason of those whose
     * heights stay, and returns the keys of the new ones, to be inserted with the result's other entries. It runs on
     * the GUI thread: one pass over the snapshot's gaps in that range and the window's gap rows, at most
     * MAX_GAP_RANGES of each, with a binary search of the window for each gap row that goes or changes, and the
     * removal of its entry for one that goes.
     */
    std::vector<opreturn::RowKey> gapChanges(const opreturn::VisibilityRef& visibility, int32_t lo, int32_t hi);
    //! The failed rows of a result's failed heights, those inside the window's ends (or after `from` when the
    //! result read the newest end).
    std::vector<opreturn::RowKey> failedEntries(const FextJobResult& result) const;
    void applyRefresh(const FextJobResult& result);
    void applyNewWindow(const FextJobResult& result);
    void applyOlder(const FextJobResult& result);
    void applyNewer(const FextJobResult& result);
    //! Whether a window result is older than the one applied last: then it is dropped.
    bool olderThanApplied(const FextJobResult& result) const;
    //! Whether a key lies inside the window's ends.
    bool inside(const opreturn::RowKey& key) const;
    //! When the window holds more than its cap, drops WINDOW_DROP entries at the end far from the screen.
    void enforceCap();
    void setUnconfirmed(std::vector<FextRowData> rows, bool partial);
    /**
     * Counts the confirmed rows a REFRESH brought above the count's tip (the rows of blocks that came, not older
     * history read later), with their ids where the result has their cells.
     */
    void countNewRows(const FextJobResult& result);
    void setNewerEnd(bool reached);
    //! Grows the window at an end the screen is near (see setViewport); nothing before the page told the screen.
    void growIfNeeded();
    //! Moves the rows of the screen that the model last heard of by `delta` rows inserted (or removed) at `at`.
    void shiftViewport(size_t at, int delta);
    //! Keeps the block hashes of the newest heights with rows of the window's range: drops those of heights [lo, hi],
    //! adds the result's, and keeps the newest BLOCK_HASHES.
    void forgetBlockHashes(int32_t lo, int32_t hi);
    void rememberBlockHashes(const std::vector<std::pair<int32_t, uint256>>& hashes);
    //! Heights to drop and read again by the next REFRESH, joined with those already waiting.
    void addRemoved(const std::vector<opreturn::HeightRange>& ranges);

    // ---- the cell cache ----
    //! The cached cell of a key, or null; `outdated` (if given) says whether an update made it outdated.
    const FextRowData* cached(const opreturn::RowKey& key, bool* outdated = nullptr) const;
    //! Whether the key's cell is cached and not outdated.
    bool fresh(const opreturn::RowKey& key) const;
    //! Marks the cached cells of the heights [lo, hi] outdated: they show until they are read again.
    void markOutdated(int32_t lo, int32_t hi);
    //! Asks for the cells of the screen, and of one screen on either side, that are not cached or are outdated.
    void wantScreenCells();
    void cacheRows(const std::vector<std::pair<opreturn::RowKey, FextRowData>>& rows, uint64_t update_count);
    void uncache(const opreturn::RowKey& key);
    //! Drops the cached cells of the heights [lo, hi], and of the keys [first, last].
    void dropCached(int32_t lo, int32_t hi);
    void dropCachedKeys(const opreturn::RowKey& first, const opreturn::RowKey& last);
    void emitChanged(const std::vector<opreturn::RowKey>& keys);
    //! One dataChanged for each run of neighbouring rows among those of `keys`, for keys spread over the window (the
    //! rows the cache lets go): one binary search of the window per key.
    void emitChangedRuns(const std::vector<opreturn::RowKey>& keys);

    // ---- asking the loader ----
    FextJob makeJob(FextJob::Kind kind);
    void submit(FextJob job);
    //! Asks for a REFRESH now, or when the window job that is out returns.
    void requestRefresh();
    void requestOlder();
    void requestNewer();
    void requestWanted();
    //! The rows of a missed cell, and the page around it, to be asked for once this event is handled.
    void want(const opreturn::RowKey& key) const;
    //! Whether the result was read with the removal counter the index has now; otherwise it is asked again.
    bool stillCurrent(const FextJobResult& result) const;
    //! Whether the result was read with another removal counter than the one the window was brought up to: rows were
    //! removed that the window has not dropped yet, so a ROWS, OLDER or NEWER result waits for the refresh.
    bool newerThanWindow(const FextJobResult& result) const;
    //! After a refresh: once the window has caught up with the index, the keys and the growth that waited are asked.
    void afterRefresh();
    //! Starts the retry timer, unless RETRIES retries in a row were made already.
    void scheduleRetry();
    //! The retry timer: failed rows, given-up cells and a waiting growth are asked again.
    void retry();

    // ---- the cells ----
    QVariant gapData(const opreturn::RowKey& entry, int column, int role) const;
    QVariant failedData(const opreturn::RowKey& entry, int column, int role) const;
    QVariant rowData(const FextRowData* row, bool unconfirmed, int column, int role) const;
    //! The payer as "Paid by" writes it: the whole address when `full`, else its first and last characters, fewer of
    //! them when `narrow` (the table's column on a narrow page, setShortPayers).
    QString paidByText(const FextRowData& row, bool full, bool narrow) const;
    QString messageText(const FextRowData& row) const;
    QString sizeText(uint32_t bytes) const;
    //! The fee rate in atoms per virtual byte with one decimal, or an empty text when it is not known.
    QString feeRateText(const FextRowData& row) const;
    //! The header line of a card (CardHeaderRole) and its accessible description, both program text.
    QString cardHeader(const FextRowData& row) const;
    QString cardDescription(const FextRowData& row, fext::MessageState state) const;

    FextLoader* m_loader{nullptr};
    interfaces::OpReturnRecord* m_record{nullptr};
    fext::RowFilter m_filter;
    std::function<QString(CAmount)> m_amount_formatter;
    bool m_cards_shown{false};
    //! The state icons in the text colour (fext::MessageState order) and the font of the fixed-pitch columns, made
    //! once: a paint asks for them in every row, and an icon made anew would decode its picture each time.
    QIcon m_state_icons[3];
    QFont m_fixed_pitch_font;
    bool m_short_payers{false};

    std::deque<opreturn::RowKey> m_window;
    //! The message rows of the window (the entries that are neither gap rows nor failed rows).
    size_t m_message_entries{0};
    //! The window was read around an anchor and grows towards the newest end before it grows towards the oldest.
    bool m_newer_first{false};
    //! The growth at the oldest end was stopped (stopGrowing).
    bool m_growth_stopped{false};
    //! The block time of the oldest row the window decided (0: not known), and the counts of its search.
    int64_t m_older_time{0};
    uint64_t m_searched_in_part{0};
    uint64_t m_unreadable{0};
    //! The rows still to be decided again under a filter that hides more (narrowFilter): first those of the screen
    //! (`m_check_screen`), then the window's keys from below `m_check_below` down to `m_check_floor` (the window's
    //! first key when the filter changed: older rows came with the filter), the newest first. The CHECK out
    //! (`m_check_ticket`, 0: none) and its keys.
    bool m_checking{false};
    bool m_check_screen{false};
    opreturn::RowKey m_check_below;
    opreturn::RowKey m_check_floor;
    uint64_t m_check_ticket{0};
    bool m_check_out_screen{false};
    std::vector<opreturn::RowKey> m_check_keys;
    //! Rows that a filter that hides more has hidden are being removed (hidingRows).
    bool m_hiding_rows{false};
    //! What the layout change being told does (rowsChange).
    RowsChange m_rows_change;
    /**
     * The messages narrowFilter took out by their transaction and output, where they were (a confirmed one by its key;
     * an unconfirmed one comes back with the refresh), for showAgain. Kept while the filter changes only by messages
     * hidden or shown again by their ids, all taken out under the index's removal counter `m_taken_out_removals` and,
     * for the unconfirmed ones, while the window's newest end stays at the tip `m_taken_out_tip`. At most as many as
     * the list of hidden messages holds (fext::MAX_HIDDEN_MESSAGES).
     */
    struct TakenOut {
        bool unconfirmed{false};
        opreturn::RowKey key;
    };
    std::map<COutPoint, TakenOut> m_taken_out;
    uint64_t m_taken_out_removals{0};
    int32_t m_taken_out_tip{-1};
    bool m_repeats_untracked{false};
    //! The find asked last (its ticket; 0: none out), and what the last one found.
    uint64_t m_find_ticket{0};
    FextJob::Find m_find;
    bool m_find_retried{false};
    FindOutcome m_last_find;
    struct GapRow {
        int32_t hi{0};
        GapKind kind{GapKind::PENDING};
    };
    std::map<int32_t, GapRow> m_gap_rows; //!< by first height, one per gap row of the window
    //! The heights of the window's failed rows, so that the retry timer does not walk the window to find them.
    std::set<int32_t> m_failed_heights;
    std::vector<FextRowData> m_unconfirmed;
    bool m_unconfirmed_partial{false};
    FextUnreadCount m_unread;
    //! Counting was asked before the window was read: the first REFRESH that shows a tip gives the count its start.
    bool m_unread_start_pending{false};
    //! The `seen_tip` of the start that waits for that read.
    int32_t m_unread_seen_tip{-1};

    bool m_initialized{false}; //!< the window has been read once since it was last emptied
    opreturn::RowKey m_older_pos;
    bool m_older_end{false};
    opreturn::RowKey m_newer_pos;
    bool m_newer_end{false};
    int32_t m_newer_tip{-1};
    size_t m_cap{WINDOW_CAP};
    size_t m_drop{WINDOW_DROP};

    //! The snapshot of the index the window was last brought up to, and the removal counter it dropped keys for.
    opreturn::VisibilityRef m_visibility;
    uint64_t m_handled_removals{0};
    //! The block hashes of the newest heights with rows of the window's range, at most BLOCK_HASHES.
    std::map<int32_t, uint256> m_block_hashes;
    //! The order of the window results applied: the generation of the newest snapshot applied, and the epoch
    //! and sequence of the newest snapshot of the unconfirmed list applied.
    uint64_t m_applied_generation{0};
    uint64_t m_applied_mempool_epoch{0};
    uint64_t m_applied_mempool_sequence{0};
    bool m_keep_window_result{false};
    FextJobResultPtr m_last_window_result;
    //! The window's epoch: it grows each time the window is emptied, and results of an earlier one are ignored.
    uint64_t m_epoch{1};

    // The requests (see the class comment for their invariants).
    uint64_t m_next_ticket{1};
    size_t m_in_flight{0};
    bool m_window_job_out{false};
    bool m_refresh_wanted{false};
    std::vector<opreturn::HeightRange> m_removed;
    std::vector<opreturn::HeightRange> m_removed_out;
    bool m_growth_waits{false};
    std::set<opreturn::RowKey> m_retry_keys;
    std::set<opreturn::RowKey> m_keys_after_refresh;
    bool m_growth_after_refresh{false};
    int m_retries{0};
    QTimer m_retry_timer;

    // The cache of cells: the rows used last, most recently used first in `m_cache_use`.
    struct CachedRow {
        FextRowData data;
        std::list<opreturn::RowKey>::iterator use;
        //! An update of its height came after it was read: it is read again (and shows meanwhile).
        bool outdated{false};
    };
    mutable std::map<opreturn::RowKey, CachedRow> m_cache;
    mutable std::list<opreturn::RowKey> m_cache_use;
    /**
     * The model's count of ROWS_UPDATED notifications, and the heights of the latest, newest last (at most
     * UPDATES_KEPT). A row read by a job asked before an update of its height was handled may lack what the update
     * brought, so it is not cached but read again. (Counting the notifications the model handled catches every row
     * that a comparison of the snapshots' generations catches, and those read with the same generation too.)
     */
    uint64_t m_update_count{0};
    std::deque<std::pair<uint64_t, opreturn::HeightRange>> m_updates;
    static constexpr size_t UPDATES_KEPT{64};

    // Cells missed by data(), asked for once the event that painted them is handled.
    mutable std::set<opreturn::RowKey> m_wanted;
    std::set<opreturn::RowKey> m_asked_keys;
    mutable QTimer m_want_timer;
    bool m_passive{false};

    bool m_viewport_known{false};
    int m_view_first{-1};
    int m_view_last{-1};
    int m_rows_per_screen{1};
};

//! The identity of a row of the message list, for KeyRole.
struct FextItemKey {
    FextMessageModel::RowKind kind{FextMessageModel::RowKind::MESSAGE};
    opreturn::RowKey key; //!< a message or gap row: its key ({first height, GAP_N} for a gap)
    uint256 txid;         //!< an unconfirmed row: its transaction (messageItems: also a confirmed message's, once read)
    uint32_t vout{0};     //!< ... and its output
};
Q_DECLARE_METATYPE(FextItemKey)

#endif // BITCOIN_QT_FEXT_FEXTMESSAGEMODEL_H
