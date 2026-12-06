// Copyright (c) 2026 The Ferrite Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <qt/fext/fextmessagedelegate.h>

#include <qt/fext/fextmessagemodel.h>
#include <qt/fext/fextstyle.h>
#include <qt/fext/safeconnect.h>

#include <algorithm>

#include <QApplication>
#include <QFontMetrics>
#include <QPainter>
#include <QRectF>
#include <QStyle>
#include <QTextOption>

namespace {
//! The ellipsis that marks a cut message.
const QChar ELLIPSIS{0x2026};
} // namespace

FextMessageDelegate::LineLayout::LineLayout(const QString& text, const QFont& font, Qt::LayoutDirection direction, qreal width)
    : layout(text, font)
{
    QTextOption option;
    option.setWrapMode(QTextOption::NoWrap);
    option.setTextDirection(direction);
    option.setAlignment(direction == Qt::RightToLeft ? Qt::AlignRight : Qt::AlignLeft);
    layout.setTextOption(option);
    layout.beginLayout();
    line = layout.createLine();
    if (line.isValid()) line.setLineWidth(width);
    layout.endLayout();
}

FextMessageDelegate::FextMessageDelegate(QObject* parent) : QStyledItemDelegate(parent), m_layouts(LAYOUTS_KEPT) {}

void FextMessageDelegate::paint(QPainter* painter, const QStyleOptionViewItem& option, const QModelIndex& index) const
{
    fext::Guard(fext::GuardPlace::LIST_PAINT, [&] {
        // The view shows the keyboard focus on the whole row (FextTableView), not on one cell.
        QStyleOptionViewItem cell{option};
        cell.state &= ~QStyle::State_HasFocus;
        if (index.column() == FextMessageModel::MESSAGE_COLUMN || index.data(FextMessageModel::ProgramTextRole).toBool()) {
            paintText(painter, cell, index);
        } else {
            // A payer too wide for its column loses letters in its middle, where its shortened address has an
            // ellipsis already, never the count of further inputs at its end.
            if (index.column() == FextMessageModel::PAID_BY_COLUMN) cell.textElideMode = Qt::ElideMiddle;
            QStyledItemDelegate::paint(painter, cell, index);
        }
    });
}

QSize FextMessageDelegate::sizeHint(const QStyleOptionViewItem& option, const QModelIndex& index) const
{
    return fext::Guard(fext::GuardPlace::LIST_PAINT, QSize{}, [&] { return QStyledItemDelegate::sizeHint(option, index); });
}

const FextMessageDelegate::LineLayout& FextMessageDelegate::layoutOf(const QString& text, const QFont& font, Qt::LayoutDirection direction, int width) const
{
    QString key{text};
    key += QChar(0);
    key += QString::number(width);
    key += QLatin1Char(direction == Qt::RightToLeft ? 'r' : 'l');
    key += font.key();
    if (LineLayout* const kept{m_layouts.object(key)}) return *kept;
    LineLayout* const made{new LineLayout(text, font, direction, qreal(width))};
    m_layouts.insert(key, made);
    return *made;
}

void FextMessageDelegate::paintText(QPainter* painter, const QStyleOptionViewItem& option, const QModelIndex& index) const
{
    // The cell's background and selection as the style draws them, without text.
    QStyleOptionViewItem cell{option};
    initStyleOption(&cell, index);
    const QString text{cell.text};
    cell.text.clear();
    cell.icon = QIcon();
    cell.features &= ~QStyleOptionViewItem::HasDisplay;
    QStyle* const style{cell.widget ? cell.widget->style() : QApplication::style()};
    style->drawControl(QStyle::CE_ItemViewItem, &cell, painter, cell.widget);
    if (text.isEmpty()) return;

    const QRect area{style->subElementRect(QStyle::SE_ItemViewItemText, &cell, cell.widget)};
    const bool selected{(option.state & QStyle::State_Selected) != 0};
    const bool program_text{index.data(FextMessageModel::ProgramTextRole).toBool()};
    // The palette's group as the view's own text has it: an inactive or disabled window draws in its colours.
    const QPalette::ColorGroup group{!(option.state & QStyle::State_Enabled) ? QPalette::Disabled :
                                     (option.state & QStyle::State_Active) ? QPalette::Active : QPalette::Inactive};

    painter->save();
    // Nothing of the cell's text draws outside the cell, however high its glyphs or marks reach.
    painter->setClipRect(option.rect);
    if (program_text) {
        // Program text runs in the window's direction, in italics, in grey. It is the program's own, so Qt may elide
        // it where the cell is too narrow (Qt::ElideRight cuts the end of the text, on its left in a right-to-left
        // language).
        QPalette palette{option.palette};
        palette.setCurrentColorGroup(group);
        painter->setPen(fext::ProgramTextColor(palette, selected));
        const QFont font{fext::ProgramTextFont(cell.font)};
        const QString shown{QFontMetrics(font).elidedText(text, Qt::ElideRight, area.width())};
        const LineLayout& layout{layoutOf(shown, font, option.direction, area.width())};
        layout.layout.draw(painter, QPointF(area.left(), area.top() + (area.height() - layout.line.height()) / 2));
    } else {
        painter->setPen(option.palette.color(group, selected ? QPalette::HighlightedText : QPalette::Text));
        // A message takes its direction from its own first strong character, and keeps to its side of the cell.
        const Qt::LayoutDirection direction{text.isRightToLeft() ? Qt::RightToLeft : Qt::LeftToRight};
        const LineLayout& whole{layoutOf(text, cell.font, direction, area.width())};
        const qreal y{area.top() + (area.height() - whole.line.height()) / 2};
        const bool cut{index.data(FextMessageModel::CutRole).toBool() || whole.naturalWidth() > area.width()};
        if (!cut) {
            // Most messages fit: the one layout that measured the text draws it.
            painter->setClipRect(area.intersected(option.rect));
            whole.layout.draw(painter, QPointF(area.left(), y));
        } else {
            // The ellipsis gets the end of the cell, on the message's side, and the message the rest, drawn by the
            // layout that measured it up to the last boundary of a grapheme cluster that fits, so that no glyph is
            // cut in half.
            const LineLayout& mark{layoutOf(QString(ELLIPSIS), cell.font, Qt::LeftToRight, area.width())};
            const qreal mark_width{mark.naturalWidth() + 1};
            const bool rtl{direction == Qt::RightToLeft};
            const qreal edge{rtl ? mark_width : area.width() - mark_width};
            int position{whole.line.xToCursor(edge, QTextLine::CursorBetweenCharacters)};
            qreal boundary{whole.line.cursorToX(position)};
            if (rtl ? boundary < edge : boundary > edge) {
                position = whole.layout.previousCursorPosition(position);
                boundary = whole.line.cursorToX(position);
            }
            const QRectF shown{rtl ? QRectF(area.left() + boundary, area.top(), area.width() - boundary, area.height()) :
                                     QRectF(area.left(), area.top(), std::max<qreal>(0, boundary), area.height())};
            painter->save();
            painter->setClipRect(shown.intersected(QRectF(option.rect)));
            whole.layout.draw(painter, QPointF(area.left(), y));
            painter->restore();
            mark.layout.draw(painter, QPointF(rtl ? area.left() : area.right() - mark.naturalWidth(), y));
        }
    }
    painter->restore();
}
