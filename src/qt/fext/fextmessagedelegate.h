// Copyright (c) 2026 The Ferrite Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_QT_FEXT_FEXTMESSAGEDELEGATE_H
#define BITCOIN_QT_FEXT_FEXTMESSAGEDELEGATE_H

#include <QCache>
#include <QString>
#include <QStyledItemDelegate>
#include <QTextLayout>

/**
 * Paints the message column of the FEXT list, and the gap rows. A message is anyone's text, so its cell is drawn
 * by this class and not by the style: one QTextLayout per cell, with the direction of the message's own first
 * strong character and aligned to that side, clipped to the cell, so that no mark, tall glyph or direction control
 * of one message can draw into another cell. Program text (a gap in the history, a message not read yet or not
 * readable, a message with nothing visible) is drawn in italics and grey, in a layout of its own, and the
 * ellipsis that marks a cut message is drawn in a layout of its own too: program text and a message never share a
 * layout. A cut message is drawn up to the last boundary of a grapheme cluster that fits before the ellipsis. The
 * other columns hold program text and numbers, which the style draws. The keyboard focus is not drawn on a cell:
 * the view draws it around the whole row.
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

private:
    //! One line of text, laid out alone in the font, with the direction and alignment given.
    struct LineLayout {
        LineLayout(const QString& text, const QFont& font, Qt::LayoutDirection direction, qreal width);
        qreal naturalWidth() const { return line.isValid() ? line.naturalTextWidth() : 0; }
        QTextLayout layout;
        QTextLine line;
    };
    //! The lines the delegate keeps: a cell's text is laid out at most once per text, width, font and direction, so
    //! that a screen painted again lays out nothing. At most LAYOUTS_KEPT lines (a few screens), least recently used
    //! out first.
    static constexpr int LAYOUTS_KEPT{512};

    void paintText(QPainter* painter, const QStyleOptionViewItem& option, const QModelIndex& index) const;
    //! The kept line of `text`, laid out now if it is not kept. Valid until the next call.
    const LineLayout& layoutOf(const QString& text, const QFont& font, Qt::LayoutDirection direction, int width) const;

    mutable QCache<QString, LineLayout> m_layouts;
};

#endif // BITCOIN_QT_FEXT_FEXTMESSAGEDELEGATE_H
