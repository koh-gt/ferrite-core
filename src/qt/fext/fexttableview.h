// Copyright (c) 2026 The Ferrite Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_QT_FEXT_FEXTTABLEVIEW_H
#define BITCOIN_QT_FEXT_FEXTTABLEVIEW_H

#include <qt/fext/fextmessagemodel.h>

#include <QTableView>

/**
 * The table of the FEXT tab's message list. It is a QTableView with three additions the list needs:
 *
 *  - The rows on the screen stay where they are while the model inserts or removes rows above them (older
 *    messages read at the top, a gap filled, the far end of the window dropped). Before the model changes, the
 *    view notes the first row on the screen by its identity (FextMessageModel::Anchor) and its offset; when Qt has
 *    laid the rows out again (updateGeometries), it scrolls that row back to the same place. A view that showed
 *    the bottom of a list that reaches the newest message keeps showing the bottom, so new messages scroll in; it
 *    does so too when the view only changes its size (a banner came or went above it).
 *  - A row's text spans the rest of the row where the model says so (FextMessageModel::spanColumn): a gap row and a
 *    failed row every column, a message whose read failed from Paid by on. Only in the table: the chat cards show
 *    one column and span nothing.
 *  - Typing does not search the list: QAbstractItemView's search asks the model for the text of row after row,
 *    which for a history of millions of messages would read them all.
 *  - Copy (Ctrl+C) copies the current cell's text as plain text, as Qt does, but the whole address from Paid by,
 *    never its shortened form.
 *  - The keyboard focus is drawn around the whole current row, as the rows are selected whole.
 *
 * The tab has two of them, the table and the chat cards, of which only the shown one holds the model. When the
 * page switches, it takes the place of the one (place()) and gives it to the other (restorePlace()).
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
    Place place() const;
    //! Shows `place` once the rows are next laid out: its row at the top of the screen, or the newest end.
    void restorePlace(const Place& place);

protected:
    void updateGeometries() override;
    void keyboardSearch(const QString& search) override;
    void keyPressEvent(QKeyEvent* event) override;
    void paintEvent(QPaintEvent* event) override;
    void changeEvent(QEvent* event) override;

private:
    //! Notes the first row on the screen, or that the screen shows the bottom of the list. Once per change.
    void noteAnchor();
    //! Makes the rows [first, last] span as the model says.
    void updateSpans(int first, int last);

    FextMessageModel* m_message_model{nullptr};
    bool m_span_rows{true};
    RowHeight m_row_height{nullptr};
    bool m_follow_setting{true};
    bool m_anchor_pending{true};
    //! The screen showed the bottom of a list that reaches the newest message. At first the view shows the bottom.
    bool m_follow_newest{true};
    FextMessageModel::Anchor m_anchor;
    int m_anchor_offset{0};
    QList<QMetaObject::Connection> m_connections;
};

#endif // BITCOIN_QT_FEXT_FEXTTABLEVIEW_H
