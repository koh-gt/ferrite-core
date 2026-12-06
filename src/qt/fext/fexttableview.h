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
 *    the bottom of a list that reaches the newest message keeps showing the bottom, so new messages scroll in.
 *  - A row's text spans the rest of the row where the model says so (FextMessageModel::spanColumn): a gap row and a
 *    failed row every column, a message whose read failed from Paid by on.
 *  - Typing does not search the list: QAbstractItemView's search asks the model for the text of row after row,
 *    which for a history of millions of messages would read them all.
 *  - Copy (Ctrl+C) copies the current cell's text as plain text, as Qt does, but the whole address from Paid by,
 *    never its shortened form.
 *  - The keyboard focus is drawn around the whole current row, as the rows are selected whole.
 *
 * GUI thread only. Its overrides run inside a guard (safeconnect.h).
 */
class FextTableView : public QTableView
{
public:
    explicit FextTableView(QWidget* parent = nullptr);

    //! The model to show, which the view keeps its place in. Null: none.
    void setMessageModel(FextMessageModel* model);
    //! Lays the rows out now if a change of the model left that for later, so that rowAt() tells the rows on the
    //! screen as they will be painted (the view keeps its place while it lays them out).
    void layOutNow();

protected:
    void updateGeometries() override;
    void keyboardSearch(const QString& search) override;
    void keyPressEvent(QKeyEvent* event) override;
    void paintEvent(QPaintEvent* event) override;

private:
    //! Notes the first row on the screen, or that the screen shows the bottom of the list. Once per change.
    void noteAnchor();
    //! Makes the rows [first, last] span as the model says.
    void updateSpans(int first, int last);

    FextMessageModel* m_message_model{nullptr};
    bool m_anchor_pending{true};
    //! The screen showed the bottom of a list that reaches the newest message. At first the view shows the bottom.
    bool m_follow_newest{true};
    FextMessageModel::Anchor m_anchor;
    int m_anchor_offset{0};
    QList<QMetaObject::Connection> m_connections;
};

#endif // BITCOIN_QT_FEXT_FEXTTABLEVIEW_H
