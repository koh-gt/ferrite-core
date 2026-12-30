// Copyright (c) 2026 The Ferrite Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_QT_FEXT_FEXTMESSAGEDELEGATE_H
#define BITCOIN_QT_FEXT_FEXTMESSAGEDELEGATE_H

#include <qt/fext/fextexpandedrows.h>
#include <qt/fext/fextlinepainter.h>

#include <QPersistentModelIndex>
#include <QRect>
#include <QStyledItemDelegate>

/**
 * Paints the message column of the FEXT list, and the gap rows. A message is anyone's text, so its cell is drawn
 * by this class and not by the style: one QTextLayout per cell, with the direction of the message's own first
 * strong character and aligned to that side, clipped to the cell, so that no mark, tall glyph or direction control
 * of one message can draw into another cell. Program text (a gap in the history, a message not read yet or not
 * readable, a message with nothing visible) is drawn in italics and grey, in a layout of its own, and the
 * ellipsis that marks a cut message is drawn in a layout of its own too: program text and a message never share a
 * layout. A cut message is drawn up to the last boundary of a grapheme cluster that fits before the ellipsis. The
 * other columns hold program text and numbers, which the style draws. The keyboard focus is not drawn on a cell:
 * the view draws it around the whole row. The lines are drawn by fextlinepainter.h, which the chat cards
 * (fextcarddelegate.h) use too.
 *
 * Expanding. A message that its cell cannot show whole on one line (it was cut, it is wider than the column, or it has
 * line breaks) has an arrow at the cell's trailing end. A click on the arrow asks the table to expand the row
 * (expandClicked), which then shows the message on several lines from the same place on (fextexpandedrows.h), and a
 * line of program text when there is more of it; another click folds it. The row's other cells keep their place beside
 * the first line. Without setExpandedRows() no cell has an arrow.
 *
 * GUI thread only. paint() and sizeHint() run inside a guard (safeconnect.h): an exception draws nothing.
 */
class FextMessageDelegate : public QStyledItemDelegate
{
    Q_OBJECT

public:
    explicit FextMessageDelegate(QObject* parent = nullptr);

    void paint(QPainter* painter, const QStyleOptionViewItem& option, const QModelIndex& index) const override;
    QSize sizeHint(const QStyleOptionViewItem& option, const QModelIndex& index) const override;
    //! A press and a release of the left button on a cell's arrow (expandClicked); every other event is the view's.
    bool editorEvent(QEvent* event, QAbstractItemModel* model, const QStyleOptionViewItem& option, const QModelIndex& index) override;

    //! The rows that the table expanded, which must outlive this delegate's last paint.
    void setExpandedRows(FextExpandedRows* rows) { m_expanded = rows; }
    //! The arrow of the message cell `index` drawn with `option` (whose rect is the cell's): empty when the cell shows
    //! its message whole, holds no message, or belongs to another column.
    QRect arrowRect(const QStyleOptionViewItem& option, const QModelIndex& index) const;
    //! The height of the row of the message cell `index`, which is expanded, in a cell of the width of option.rect.
    int expandedHeight(const QStyleOptionViewItem& option, const QModelIndex& index) const;

Q_SIGNALS:
    //! The arrow of a cell was clicked: the row is to expand, or to fold again.
    void expandClicked(const QModelIndex& index);

private:
    void paintText(QPainter* painter, const QStyleOptionViewItem& option, const QModelIndex& index) const;
    //! A cell beside an expanded message: its content stays where a row of one line has it.
    void paintBesideExpanded(QPainter* painter, const QStyleOptionViewItem& option, const QModelIndex& index) const;
    //! The expanded row of the cell, or null.
    FextExpandedRows::Row* expandedRow(const QModelIndex& index) const;

    //! The lines of cells laid out, kept so that a screen painted again lays out nothing.
    mutable fext::LineLayouts m_layouts;
    FextExpandedRows* m_expanded{nullptr};
    //! The cell whose arrow the left button was pressed on.
    QPersistentModelIndex m_pressed;
};

#endif // BITCOIN_QT_FEXT_FEXTMESSAGEDELEGATE_H
