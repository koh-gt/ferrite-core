// Copyright (c) 2026 The Ferrite Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <qt/fext/fextmessagedelegate.h>

#include <qt/fext/fextlinepainter.h>
#include <qt/fext/fextmessagemodel.h>
#include <qt/fext/fextstyle.h>
#include <qt/fext/safeconnect.h>

#include <QApplication>
#include <QPainter>
#include <QStyle>

FextMessageDelegate::FextMessageDelegate(QObject* parent) : QStyledItemDelegate(parent) {}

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
        // Program text runs in the window's direction, in italics, in grey.
        QPalette palette{option.palette};
        palette.setCurrentColorGroup(group);
        fext::DrawProgramLine(*painter, m_layouts, text, fext::ProgramTextFont(cell.font), fext::ProgramTextColor(palette, selected),
                              option.direction, area, option.rect);
    } else {
        const QColor color{option.palette.color(group, selected ? QPalette::HighlightedText : QPalette::Text)};
        fext::DrawMessageLine(*painter, m_layouts, text, cell.font, color, area, option.rect,
                              index.data(FextMessageModel::CutRole).toBool());
    }
    painter->restore();
}
