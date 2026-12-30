// Copyright (c) 2026 The Ferrite Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_QT_FEXT_FEXTTABLEVIEW_H
#define BITCOIN_QT_FEXT_FEXTTABLEVIEW_H

#include <qt/fext/fextexpandedrows.h>
#include <qt/fext/fextmessagemodel.h>

#include <cstddef>
#include <functional>
#include <memory>
#include <utility>
#include <vector>

#include <QPersistentModelIndex>
#include <QTableView>

class FextSortedModel;

/**
 * The table of the FEXT tab's message list. It is a QTableView with these additions the list needs:
 *
 *  - The rows on the screen stay where they are while the model inserts or removes rows above them (older
 *    messages read at the top, a gap filled, the far end of the window dropped). Before the model changes, the
 *    view notes the first row on the screen by its identity (FextMessageModel::Anchor) and its offset; when Qt has
 *    laid the rows out again (updateGeometries), it scrolls that row back to the same place. A view that showed
 *    the bottom of a list that reaches the newest message keeps showing the bottom, so new messages scroll in; it
 *    does so too when the view only changes its size (a banner came or went above it). A place waits until the model
 *    holds its row (a list read anew is emptied first and grows back in slices), and an empty list is never taken
 *    for one that shows its newest end.
 *  - When rows go because the user's rules hide them now (FextMessageModel::hidingRows), a current row among them
 *    hands over to the row after them, selected, so that Delete, Delete hides a run of messages. Rows that go or come
 *    in many places at once come as one layout change (FextMessageModel::RowsChange), which the view takes in with one
 *    layout, as it takes one removal.
 *  - When rows show again (an Undo, Show again, a looser rule), what was current stays current and what was selected
 *    stays selected, by the rows' identities (Choice), also where the list is read anew and its rows come back in
 *    slices: the view chooses them again as they come (restoreChoice), and a row shown again between the first and the
 *    last row of a selected range is selected too. It stops once the user chooses rows.
 *  - A row's text spans the rest of the row where the model says so (FextMessageModel::spanColumn): a gap row and a
 *    failed row every column, a message whose read failed from Paid by on. Only in the table: the chat cards show
 *    one column and span nothing.
 *  - Typing does not search the list: QAbstractItemView's search asks the model for the text of row after row,
 *    which for a history of millions of messages would read them all.
 *  - Copy (Ctrl+C) copies the current cell's text as plain text, as Qt does, but the whole address from Paid by,
 *    never its shortened form. Esc lets go of the selected rows (the current row stays).
 *  - The keyboard focus is drawn around the whole current row, as the rows are selected whole.
 *
 *  - A row can expand to show its message on several lines (setTextReader; the arrow at the end of a message that its
 *    cell cannot show whole, + and -, and the row menu). The expanded row grows downwards: its first line stays where it
 *    is, unless the row would end below the screen, and the rows on the screen stay in their places when a row above
 *    them grows, narrows or folds. An expanded row stays expanded while the list changes around it, and folds when the
 *    list is read anew, is sorted or gives way to the chat cards.
 *
 * The tab has two of them, the table and the chat cards, of which only the shown one holds the model. When the
 * page switches, it takes the place of the one (place()) and gives it to the other (restorePlace()).
 *
 * The table shows the list in another order from another model (setSortedModel), whose rows come and go only when they
 * are read anew or when the user's rules hide them or show them again. The place, the choice that waits and the spans
 * belong to the list in chain order and do nothing then: the page keeps them for the way back.
 *
 * GUI thread only. Its overrides run inside a guard (safeconnect.h).
 */
class FextTableView : public QTableView
{
public:
    explicit FextTableView(QWidget* parent = nullptr);

    //! The model to show, which the view keeps its place in. Null: none. The rows it already holds span as it says at
    //! once, whatever spans the view had: the rows may have changed while the view held no model.
    void setMessageModel(FextMessageModel* model);
    //! Shows the list in the order the user chose (not null), in place of the model given before. Rows that go or come
    //! in place (FextSortedModel::setFilter) leave the first row on the screen where it is, and a current row that goes
    //! hands over to the row after it.
    void setSortedModel(FextSortedModel* model);
    //! Lays the rows out now if a change of the model left that for later, so that rowAt() tells the rows on the
    //! screen as they will be painted (the view keeps its place while it lays them out).
    void layOutNow();
    //! Whether rows span as the model says: true (the default) for the table, false for the chat cards.
    void setSpanRows(bool span) { m_span_rows = span; }
    //! The height of every row for a font (the chat cards'), or null for Qt's own row height (the default).
    using RowHeight = int (*)(const QFont& font);
    //! Gives every row the height `height` returns for the view's font, now and whenever the font changes.
    void setRowHeight(RowHeight height);
    //! Whether a screen at the bottom of the newest end follows new messages (the setting fext/followNewest; true
    //! by default). Off, the first row on the screen stays where it is and new messages come in below the screen.
    void setFollowNewest(bool follow) { m_follow_setting = follow; }

    //! Where the list is on the screen.
    struct Place {
        //! The first row on the screen.
        FextMessageModel::Anchor anchor;
        //! The screen shows the bottom of a list that reaches the newest message, and follows it.
        bool at_newest_end{true};
    };
    //! Where the list is, or, while a place given or noted waits for its row, that place.
    Place place() const;
    //! Shows `place` once the list holds its row (FextMessageModel::placeRow): its row at the top of the screen, or the
    //! newest end once the list has a row. Until then the place waits, through any change of the rows.
    void restorePlace(const Place& place);

    /**
     * The rows the user chose, by their identity (FextItemKey, as KeyRole gives it): the current row and its column,
     * and the selected rows as ranges of neighbouring rows, each from its first row to its last in the list's order. A
     * choice keeps at most MAX_CHOICE_RANGES ranges, the first ones: of a selection of more ranges, the rows of the
     * others are not chosen again once the list is read anew.
     */
    struct Choice {
        bool has_current{false};
        FextItemKey current;
        int current_column{FextMessageModel::MESSAGE_COLUMN};
        std::vector<std::pair<FextItemKey, FextItemKey>> ranges;
    };
    //! The most ranges a choice keeps. Choosing again costs, for each insertion of rows, two look-ups of the model
    //! (FextMessageModel::rowsBetween) per range.
    static constexpr size_t MAX_CHOICE_RANGES{256};
    //! What the user chose, or, while a choice given waits for rows, that choice.
    Choice choice() const;
    /**
     * Chooses `choice` again, without scrolling: among the rows the list holds now at once, and then each row the
     * list brings (a list read anew, rows shown again in place) that is the current one or lies within a range. It
     * waits until the user chooses rows (a click, a key), or until it is given again or forgotten.
     */
    void restoreChoice(Choice choice);
    //! Lets go of a choice that waits for rows: the list goes elsewhere (a search, a jump, a hide).
    void forgetChoice() { m_choice_waits = false; }
    bool choiceWaits() const { return m_choice_waits; }

    /**
     * Reads the text of the row `row` of the list for the table to expand it, and hands it to showText() with
     * `ticket`. It returns the reply that brings it, which the table clears when the row folds first, or null when
     * nothing can be read.
     */
    using TextReader = std::function<std::shared_ptr<FextReply>(int row, uint64_t ticket)>;
    //! Lets rows expand. The view's delegate must be a FextMessageDelegate, given expandedRows().
    void setTextReader(TextReader reader) { m_text_reader = std::move(reader); }
    FextExpandedRows& expandedRows() { return m_expanded; }
    //! Whether the row is a message that its cell does not show whole, so that it can expand, or is expanded.
    bool canExpand(int row) const { return !arrowRect(row).isEmpty(); }
    //! The place of the row's arrow in the viewport; empty for a row that cannot expand.
    QRect arrowRect(int row) const;
    bool isExpanded(int row) { return m_expanded.find(row) != nullptr; }
    //! Expands the row, once its text is read, or folds it; nothing for a row that cannot expand.
    void setExpanded(int row, bool expand);
    //! The text that the reader was asked for.
    void showText(const FextMessageText& text);
    //! Forgets the rows whose texts are still being read: nothing reads any more.
    void foldUnread();
    //! Gives the expanded rows their heights again: the height of a row, or the font, changed.
    void layOutExpanded();

protected:
    void updateGeometries() override;
    void keyboardSearch(const QString& search) override;
    void keyPressEvent(QKeyEvent* event) override;
    void paintEvent(QPaintEvent* event) override;
    void changeEvent(QEvent* event) override;

private:
    //! Lays the table out as Qt does, and keeps the place on the screen.
    void updatePlace();
    //! Notes the first row on the screen, or that the screen shows the bottom of the list. Once per change.
    void noteAnchor();
    //! Before the rows [first, last] go as hidden rows: a current row among them hands over to the row after them.
    void moveCurrentPast(int first, int last);
    //! The same before hidden rows go in one layout change (FextRowSource::rowAfterHidden).
    void moveCurrentPastHidden(const FextRowSource& rows);
    //! Whether the selection is every row of the list, as one range.
    bool allRowsSelected() const;
    //! After rows went or came in one layout change (FextMessageModel::RowsChange): the spans, the selection of every
    //! row, the choice for rows shown again, and the place, with one layout.
    void takeRowsChange();
    //! Before and after rows of the sorted model go or come: the first row on the screen that stays, and its place.
    void noteSortedRow();
    void showSortedRow();
    //! Makes the rows [first, last] span as the model says.
    void updateSpans(int first, int last);
    //! Chooses again, among the rows [first, last], those of the choice that waits.
    void applyChoice(int first, int last);
    //! The rows shown, whichever model has them; null without one.
    const FextRowSource* rowSource() const;
    //! How the view draws the message cell of a row.
    QStyleOptionViewItem messageOption(int row) const;
    //! Folds every row; the heights go back to one line's.
    void foldAll();
    //! Gives every row the height of one line, before the rows move: Qt's header keeps the heights by row number.
    void levelExpanded();
    //! Gives the expanded rows the heights of their texts.
    void raiseExpanded();
    //! Gives an expanded row, or one that has just folded, its height, while its first line stays where it was, or
    //! that of the row `kept_row`.
    void resizeInPlace(int row, int height, int kept_row = -1);
    //! Folds the expanded rows among [first, last] that hold another message now.
    void foldReplaced(int first, int last);

    //! The model shown: the list in chain order, or the sorted one (one of them at most).
    FextMessageModel* m_message_model{nullptr};
    FextSortedModel* m_sorted_model{nullptr};
    //! While rows of the sorted model go or come: the row noted, and how far above the screen's top it began.
    QPersistentModelIndex m_sorted_row;
    int m_sorted_offset{0};
    bool m_span_rows{true};
    RowHeight m_row_height{nullptr};
    bool m_follow_setting{true};
    bool m_anchor_pending{true};
    //! The screen showed the bottom of a list that reaches the newest message. At first the view shows the bottom.
    bool m_follow_newest{true};
    FextMessageModel::Anchor m_anchor;
    int m_anchor_offset{0};
    //! The choice that waits for rows (restoreChoice).
    bool m_choice_waits{false};
    Choice m_choice;
    //! While the model removes rows, and while the view chooses rows itself: what the selection model says then is
    //! no choice of the user's, and the choice that waits stays.
    bool m_model_changing{false};
    bool m_applying_choice{false};
    //! The expanded rows, and who reads their texts (null: no row expands).
    FextExpandedRows m_expanded;
    TextReader m_text_reader;
    uint64_t m_text_ticket{0};
    //! While the heights of rows change: the view does not follow its newest end by itself (updatePlace), and the
    //! texts are not laid out anew for the width of the message column that comes of it before that has ended.
    bool m_resizing_rows{false};
    //! The message column changed its width since the expanded rows were laid out.
    bool m_column_resized{false};
    //! Every row was selected when a layout change began (allRowsSelected).
    bool m_all_selected{false};
    QList<QMetaObject::Connection> m_connections;
};

#endif // BITCOIN_QT_FEXT_FEXTTABLEVIEW_H
