// Copyright (c) 2026 The Ferrite Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_QT_FEXT_FEXTCARDDELEGATE_H
#define BITCOIN_QT_FEXT_FEXTCARDDELEGATE_H

#include <qt/fext/fextlinepainter.h>

#include <QRect>
#include <QStyledItemDelegate>

QT_BEGIN_NAMESPACE
class QFont;
QT_END_NAMESPACE

/**
 * Paints a chat card: the second way the FEXT tab shows its list (the first is the table). The card view is a
 * FextTableView on the same model as the table, with one visible column (FextMessageModel::CARD_COLUMN) and rows
 * three text lines high; this delegate draws a whole card in that one cell, from the roles of its index:
 *
 *   +--------------------------------------------------------------+
 *   | 14 Nov 2026 09:12 · mfhXeSLceNue…MmyEM2c5 · 44 B · 5.0 atom/vB [unconfirmed]   <- header: program text
 *   | the message, on one line, cut with an ellipsis where it is too long             <- message
 *   +--------------------------------------------------------------+
 *
 * The two lines have rectangles of their own (cardLayout()). The header is drawn only by this delegate, in a
 * smaller grey font, inside the header rectangle; the message is drawn only inside the message rectangle and
 * clipped to it (fextlinepainter.h), in the direction of its own first strong character. So no message can draw
 * something that looks like the header of a card, however many line breaks or header-like words it holds: its text
 * never reaches the header rectangle. A gap row, a failed row, a placeholder and a message that cannot be read show
 * their program text in the card, in italics.
 *
 * What a card costs: nothing is kept per card. A paint asks the model for a few roles of one index (the model's
 * cache answers them) and lays out at most three lines of at most 200 code points, none that the delegate keeps
 * laid out (at most fext::LineLayouts::KEPT lines); the card view, a QTableView with rows of one fixed height, keeps
 * about 18 bytes per row of its own, as the table does.
 *
 * GUI thread only. paint() and sizeHint() run inside a guard (safeconnect.h): an exception draws nothing.
 */
class FextCardDelegate : public QStyledItemDelegate
{
    Q_OBJECT

public:
    explicit FextCardDelegate(QObject* parent = nullptr);

    void paint(QPainter* painter, const QStyleOptionViewItem& option, const QModelIndex& index) const override;
    QSize sizeHint(const QStyleOptionViewItem& option, const QModelIndex& index) const override;

    //! The height of a card in a font: three of its lines.
    static int CardHeight(const QFont& font);

    //! Where a card's two lines are drawn, within the card's rectangle.
    struct CardLayout {
        QRect header;
        QRect message;
    };
    static CardLayout Layout(const QRect& card, const QFont& font);

private:
    void paintCard(QPainter* painter, const QStyleOptionViewItem& option, const QModelIndex& index) const;

    //! The lines of cards laid out, kept so that a screen painted again lays out nothing.
    mutable fext::LineLayouts m_layouts;
};

#endif // BITCOIN_QT_FEXT_FEXTCARDDELEGATE_H
