// Copyright (c) 2026 The Ferrite Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_QT_FEXT_FEXTSEARCHBAR_H
#define BITCOIN_QT_FEXT_FEXTSEARCHBAR_H

#include <qt/fext/fextmessagemodel.h>
#include <script/script.h>
#include <uint256.h>

#include <cstdint>

#include <QString>
#include <QTimer>
#include <QWidget>

QT_BEGIN_NAMESPACE
class QComboBox;
class QLabel;
class QLineEdit;
class QToolButton;
QT_END_NAMESPACE

/**
 * The search of the FEXT tab: the box above the list and the line under it that tells how the search goes.
 *
 * The box has four modes. Text finds the messages whose text holds the typed text, whatever letter case, white
 * space and invisible characters either uses (fext::TextNeedle); Paid by finds the messages a coin of an address
 * (or of a script typed in hexadecimal) paid for. Both are searches: the list shows only the messages found, and
 * grows towards older ones as the screen needs (the line tells how far back it has searched, with Stop). Transaction
 * ID and Block or date are jumps: the list shows every message, from the transaction's message, the block, or the
 * first block of a date on.
 *
 * Typing runs the search 200 ms after the last key (as the wallet's transaction list filters), Enter at once, Esc
 * empties the box; a change of the mode runs it at once. In Text mode a typed or pasted transaction ID offers "Go to
 * transaction" beside the box, which changes the mode; the mode never changes by itself. The bar only reads what
 * the user typed: the page (fextpage.h) runs the search and tells the line what to say.
 *
 * Everything the bar and the line show is program text: the typed text stays in the box, and no message text
 * reaches either.
 *
 * GUI thread only.
 */
class FextSearchBar : public QWidget
{
    Q_OBJECT

public:
    //! The modes, in the order of the mode box.
    enum class Mode {
        TEXT,
        TRANSACTION,
        PAID_BY,
        BLOCK_OR_DATE,
    };
    //! How long typing waits before it runs the search.
    static constexpr int TYPING_DELAY_MS{200};

    explicit FextSearchBar(QWidget* parent = nullptr);

    Mode mode() const;
    void setMode(Mode mode);
    //! The text in the box.
    QString text() const;
    //! Puts text into the box in place of what it held, as if typed; the search runs after the delay.
    void typeText(const QString& text);
    //! Gives the box the keyboard focus, with its text selected (Ctrl+F).
    void focusSearch();

    //! For tests: the box, the mode box and the "Go to transaction" button.
    QLineEdit* edit() const { return m_edit; }
    QComboBox* modeBox() const { return m_mode; }
    QToolButton* goToTransactionButton() const { return m_go_to; }
    //! For tests: whether the typing delay runs.
    bool searchPending() const { return m_delay.isActive(); }

Q_SIGNALS:
    //! The search to run changed: typed (after the delay), Enter, Esc or a new mode. `asked`: the user asked for it
    //! (Enter, Esc, the mode, "Go to transaction"): it runs even when the text did not change.
    void searchChanged(bool asked);

protected:
    //! Esc in the box empties it.
    bool eventFilter(QObject* watched, QEvent* event) override;

private:
    void updatePlaceholder();
    void updateGoTo();

    QComboBox* const m_mode;
    QLineEdit* const m_edit;
    QToolButton* const m_go_to;
    QTimer m_delay;
};

/**
 * The line under the search box: how the search goes ("Searched back to 3 March 2025 (block 640,112): 68 found"),
 * with Stop while it reads; or why a search or a jump could not run, in red. Hidden while it has nothing to say.
 */
class FextStatusLine : public QWidget
{
    Q_OBJECT

public:
    explicit FextStatusLine(QWidget* parent = nullptr);

    //! What a search shows: the model's progress, and the oldest visible block of the index (for "No more messages
    //! on this computer before block %1" when older history is missing; -1: none is missing).
    void showProgress(const FextMessageModel::Progress& progress, int32_t missing_before);
    //! Says that a jump or a search could not run, and why (program text).
    enum class Problem {
        TXID_FORMAT,     //!< not 64 hexadecimal digits
        TXID_NOT_FOUND,  //!< no message of the transaction is on this computer
        TXID_HIDDEN,     //!< its messages are there, but the list's rules hide them
        PAYER_FORMAT,    //!< neither an address of this network nor a script in hexadecimal
        PAYER_MWEB,      //!< an MWEB address, which pays for no message
        BLOCK_FORMAT,    //!< neither a height nor a date
        BLOCK_BEYOND,    //!< above the newest block of the index
        DATE_NOT_FOUND,  //!< no message is from that date or later
        READ_FAILED,     //!< a read of the index failed
        NO_RECORD,       //!< the page has no index (yet)
        MESSAGES_FULL,   //!< the list of hidden messages holds its bound
        PAYERS_FULL,     //!< the list of muted payers holds its bound
        TEXTS_FULL,      //!< the list of hidden texts holds its bound
        NOT_SAVED,       //!< a list could not be written
    };
    void showProblem(Problem problem, int32_t height = -1);
    /**
     * Says what a hiding or muting did, with Undo, for NOTICE_MS; then the line has nothing to say (noticeEnded),
     * and the page shows the search's progress again. `count`: the messages hidden, for HIDDEN.
     */
    enum class Notice {
        HIDDEN,      //!< messages hidden
        TEXT_HIDDEN, //!< the messages with a text hidden
        MUTED,       //!< a payer muted
    };
    static constexpr int NOTICE_MS{10000};
    void showNotice(Notice notice, int count = 1);
    bool showsNotice() const { return m_notice.isActive(); }
    /**
     * Whether the user's lists or settings hide messages (any hidden message, muted payer or hidden text, a minimum fee
     * rate, ASCII only, repeated texts hidden): then a line that has nothing else to say says so, and a search that
     * read everything says it read every message shown.
     */
    void setRulesHide(bool hide);
    //! Whether "Hide repeated texts" cannot remember more texts (FextMessageModel::repeatsUntracked): then a line that
    //! has nothing else to say says that copies of texts read from now on show.
    void setRepeatsUntracked(bool untracked);
    //! Says nothing more: the line is hidden, or says that messages are hidden (setRulesHide).
    void clear();

    //! For tests: the text shown (empty while hidden), and whether it says a problem, and the Stop button.
    QString text() const;
    bool showsProblem() const { return m_problem; }
    QToolButton* stopButton() const { return m_stop; }
    QToolButton* undoButton() const { return m_undo; }

Q_SIGNALS:
    void stopClicked();
    void undoClicked();
    //! A notice's time ran out.
    void noticeEnded();

private:
    void setProblemColour(bool problem);

    QLabel* const m_label;
    QToolButton* const m_stop;
    QToolButton* const m_undo;
    bool m_problem{false};
    QTimer m_notice;
    bool m_rules_hide{false};
    bool m_repeats_untracked{false};
    //! The line shows nothing but what clear() shows.
    bool m_cleared{true};
};

namespace fext {

/**
 * What the user typed, read as each mode reads it. Each takes the text of the box with white space around it
 * removed, and never throws.
 */
//! 64 hexadecimal digits in either case.
bool ParseTxid(const QString& typed, uint256& txid);
//! What Paid by reads in the box.
enum class PayerText : uint8_t {
    NONE,    //!< neither an address of this network nor a script in hexadecimal
    ADDRESS, //!< an address of the network the program runs on
    SCRIPT,  //!< the bytes of a script as hexadecimal digits (an even number, at most MAX_SCRIPT_SIZE bytes)
    //! An MWEB address: no transparent input spends its coins, so it pays for no message, and it has no script (an
    //! empty one would match every message paid for by a coin with an empty script).
    MWEB,
};
//! Reads Paid by; `script` is set for ADDRESS and SCRIPT only.
PayerText ParsePayer(const QString& typed, CScript& script);
/**
 * A height, written with or without separators between groups of three digits ("1094000", "1,094,000", or the
 * locale's own separator); or a date as year, month and day ("2026-11-14", nothing more), which is the start of that
 * day in local time, the time the list shows (where the clocks jump over midnight, the first quarter of an hour that
 * exists; a day the zone skips starts where the next one does). One of `height` and `time` is set, the other is -1.
 */
bool ParseHeightOrDate(const QString& typed, int32_t& height, int64_t& time);

} // namespace fext

#endif // BITCOIN_QT_FEXT_FEXTSEARCHBAR_H
