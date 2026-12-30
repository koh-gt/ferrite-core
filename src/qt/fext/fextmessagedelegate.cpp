// Copyright (c) 2026 The Ferrite Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <qt/fext/fextmessagedelegate.h>

#include <fext/text.h>
#include <qt/fext/fextlinepainter.h>
#include <qt/fext/fextmessagemodel.h>
#include <qt/fext/fextstyle.h>
#include <qt/fext/safeconnect.h>

#include <algorithm>

#include <QApplication>
#include <QEvent>
#include <QFontMetrics>
#include <QMouseEvent>
#include <QPainter>
#include <QStyle>
#include <QStyleOption>

namespace {

//! The palette's group as the view's own text has it: an inactive or disabled window draws in its colours.
QPalette::ColorGroup ColorGroupOf(const QStyleOptionViewItem& option)
{
    return !(option.state & QStyle::State_Enabled) ? QPalette::Disabled : (option.state & QStyle::State_Active) ? QPalette::Active : QPalette::Inactive;
}

//! The width that a cell's arrow takes from its text: a square of the font's height, which a pointer hits well.
int ArrowWidth(const QFont& font)
{
    return QFontMetrics(font).height();
}

//! The place of the text in the cell of `option`, as the style has it.
QRect TextArea(const QStyleOptionViewItem& option)
{
    const QStyle* const style{option.widget ? option.widget->style() : QApplication::style()};
    return style->subElementRect(QStyle::SE_ItemViewItemText, &option, option.widget);
}

//! `area` without the place of the arrow at its trailing end.
QRect BesideArrow(const QRect& area, const QStyleOptionViewItem& option)
{
    const int width{ArrowWidth(option.font)};
    return option.direction == Qt::RightToLeft ? area.adjusted(width, 0, 0, 0) : area.adjusted(0, 0, -width, 0);
}

//! Whether the message `text`, on one line, holds a line break that stands before some text.
bool HasInnerLineBreak(const QString& text)
{
    const QChar symbol{ushort(fext::LINE_SYMBOL)};
    int end{text.size()};
    while (end > 0 && text[end - 1] == symbol) --end;
    const int found{text.indexOf(symbol)};
    return found >= 0 && found < end;
}

} // namespace

FextMessageDelegate::FextMessageDelegate(QObject* parent) : QStyledItemDelegate(parent) {}

FextExpandedRows::Row* FextMessageDelegate::expandedRow(const QModelIndex& index) const
{
    return m_expanded && !m_expanded->empty() ? m_expanded->find(index.row()) : nullptr;
}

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
            if (expandedRow(index)) {
                paintBesideExpanded(painter, cell, index);
            } else {
                QStyledItemDelegate::paint(painter, cell, index);
            }
        }
    });
}

QSize FextMessageDelegate::sizeHint(const QStyleOptionViewItem& option, const QModelIndex& index) const
{
    return fext::Guard(fext::GuardPlace::LIST_PAINT, QSize{}, [&] { return QStyledItemDelegate::sizeHint(option, index); });
}

void FextMessageDelegate::paintBesideExpanded(QPainter* painter, const QStyleOptionViewItem& option, const QModelIndex& index) const
{
    // The cell's background and selection over its whole height, without its content.
    QStyleOptionViewItem back{option};
    initStyleOption(&back, index);
    back.text.clear();
    back.icon = QIcon();
    back.features &= ~(QStyleOptionViewItem::HasDisplay | QStyleOptionViewItem::HasDecoration);
    const QStyle* const style{option.widget ? option.widget->style() : QApplication::style()};
    style->drawControl(QStyle::CE_ItemViewItem, &back, painter, option.widget);
    // Then its content as a row of one line has it, in the colours of the selection but without drawing that again.
    QStyleOptionViewItem content{option};
    content.rect.setHeight(std::min(option.rect.height(), fext::RowHeight(option.font)));
    if (option.state & QStyle::State_Selected) {
        for (const QPalette::ColorGroup group : {QPalette::Active, QPalette::Inactive, QPalette::Disabled}) {
            content.palette.setBrush(group, QPalette::Text, option.palette.brush(group, QPalette::HighlightedText));
        }
    }
    content.state &= ~(QStyle::State_Selected | QStyle::State_MouseOver);
    QStyledItemDelegate::paint(painter, content, index);
}

QRect FextMessageDelegate::arrowRect(const QStyleOptionViewItem& option, const QModelIndex& index) const
{
    if (!m_expanded || index.column() != FextMessageModel::MESSAGE_COLUMN || index.data(FextMessageModel::ProgramTextRole).toBool()) return {};
    const QRect area{TextArea(option)};
    const int width{ArrowWidth(option.font)};
    // A column as narrow as that shows no text to speak of.
    if (area.width() < 2 * width) return {};
    if (!expandedRow(index) && !index.data(FextMessageModel::CutRole).toBool()) {
        const QString text{index.data(Qt::DisplayRole).toString()};
        if (text.isEmpty()) return {};
        // The line that paintText measures and draws too.
        const Qt::LayoutDirection direction{text.isRightToLeft() ? Qt::RightToLeft : Qt::LeftToRight};
        if (m_layouts.get(text, option.font, direction, area.width()).naturalWidth() <= area.width() && !HasInnerLineBreak(text)) return {};
    }
    const int left{option.direction == Qt::RightToLeft ? area.left() : area.right() - width + 1};
    return QRect(left, option.rect.top(), width, std::min(option.rect.height(), fext::RowHeight(option.font)));
}

int FextMessageDelegate::expandedHeight(const QStyleOptionViewItem& option, const QModelIndex& index) const
{
    const int row_height{fext::RowHeight(option.font)};
    FextExpandedRows::Row* const expanded{expandedRow(index)};
    return expanded ? expanded->height(option.font, BesideArrow(TextArea(option), option).width(), row_height) : row_height;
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

    QRect area{TextArea(option)};
    const bool selected{(option.state & QStyle::State_Selected) != 0};
    const bool program_text{index.data(FextMessageModel::ProgramTextRole).toBool()};
    const QPalette::ColorGroup group{ColorGroupOf(option)};
    QPalette palette{option.palette};
    palette.setCurrentColorGroup(group);

    painter->save();
    // Nothing of the cell's text draws outside the cell, however high its glyphs or marks reach.
    painter->setClipRect(option.rect);
    if (program_text) {
        // Program text runs in the window's direction, in italics, in grey.
        fext::DrawProgramLine(*painter, m_layouts, text, fext::ProgramTextFont(cell.font), fext::ProgramTextColor(palette, selected),
                              option.direction, area, option.rect);
        painter->restore();
        return;
    }
    const QColor color{option.palette.color(group, selected ? QPalette::HighlightedText : QPalette::Text)};
    FextExpandedRows::Row* const expanded{expandedRow(index)};
    const QRect arrow{arrowRect(option, index)};
    if (!arrow.isEmpty()) {
        QStyleOption indicator;
        indicator.initFrom(cell.widget);
        indicator.rect = arrow;
        indicator.palette = palette;
        for (const QPalette::ColorRole role : {QPalette::ButtonText, QPalette::WindowText, QPalette::Text}) indicator.palette.setColor(role, color);
        indicator.state = QStyle::State_Enabled | (option.state & QStyle::State_Active);
        const QStyle::PrimitiveElement folded{option.direction == Qt::RightToLeft ? QStyle::PE_IndicatorArrowLeft : QStyle::PE_IndicatorArrowRight};
        style->drawPrimitive(expanded ? QStyle::PE_IndicatorArrowDown : folded, &indicator, painter, cell.widget);
        area = BesideArrow(area, option);
    }
    if (!expanded || expanded->state == FextExpandedRows::Row::State::READING) {
        fext::DrawMessageLine(*painter, m_layouts, text, cell.font, color, area, option.rect, index.data(FextMessageModel::CutRole).toBool());
        painter->restore();
        return;
    }
    const int row_height{fext::RowHeight(option.font)};
    // The last line of the row is the program's when it says something under the message: no mark of the message
    // reaches into it.
    QRect message{area};
    if (expanded->hasProgramLine()) message.setHeight(std::max(0, area.height() - row_height));
    if (expanded->state == FextExpandedRows::Row::State::FAILED) {
        fext::DrawMessageLine(*painter, m_layouts, text, cell.font, color, message, option.rect, index.data(FextMessageModel::CutRole).toBool());
    } else {
        expanded->layOut(cell.font, area.width());
        expanded->draw(*painter, color, message, option.rect, row_height);
    }
    if (expanded->hasProgramLine()) {
        const QString note{expanded->state == FextExpandedRows::Row::State::FAILED ? tr("The rest of this message could not be read.") :
                                                                                     tr("There is more: press Enter to read it.")};
        const QRect line{area.left(), message.bottom() + 1, area.width(), row_height};
        fext::DrawProgramLine(*painter, m_layouts, note, fext::ProgramTextFont(cell.font), fext::ProgramTextColor(palette, selected),
                              option.direction, line, option.rect);
    }
    painter->restore();
}

bool FextMessageDelegate::editorEvent(QEvent* event, QAbstractItemModel* model, const QStyleOptionViewItem& option, const QModelIndex& index)
{
    return fext::Guard(fext::GuardPlace::LIST_VIEW, false, [&] {
        const QEvent::Type type{event->type()};
        if (type != QEvent::MouseButtonPress && type != QEvent::MouseButtonRelease && type != QEvent::MouseButtonDblClick) return false;
        const QMouseEvent& mouse{*static_cast<QMouseEvent*>(event)};
        if (mouse.button() != Qt::LeftButton) return false;
        // The view hands the cell with its own font; the row's text has it too.
        const bool hit{arrowRect(option, index).contains(mouse.pos())};
        const bool pressed_here{m_pressed.isValid() && m_pressed == index};
        m_pressed = QPersistentModelIndex();
        if (!hit) return false;
        // A press on the arrow chooses no row, and a double click on it opens nothing and counts as one click.
        if (type == QEvent::MouseButtonPress) m_pressed = index;
        if (type == QEvent::MouseButtonRelease && pressed_here) Q_EMIT expandClicked(index);
        return true;
    });
}
