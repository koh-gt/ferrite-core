// Copyright (c) 2026 The Ferrite Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <qt/fext/fextcarddelegate.h>

#include <qt/fext/fextlinepainter.h>
#include <qt/fext/fextmessagemodel.h>
#include <qt/fext/fextstyle.h>
#include <qt/fext/safeconnect.h>
#include <qt/guiutil.h>

#include <algorithm>

#include <QApplication>
#include <QFont>
#include <QFontMetrics>
#include <QPainter>
#include <QStyle>

namespace {

//! The space between a card's text and its left and right edges, in pixels.
constexpr int SIDE_MARGIN{8};
//! The space between a chip's text and its frame, and between the header's text and the chip, in pixels.
constexpr int CHIP_PADDING{4};
constexpr int CHIP_SPACING{6};
//! What a chip's text is given beyond its measured width, so that a rounding of the layout never elides it.
constexpr int CHIP_SLACK{2};

//! A gap row or a failed row: no message, only the program's text.
bool IsProgramRow(const QModelIndex& index)
{
    const int kind{index.data(FextMessageModel::KindRole).toInt()};
    return kind == int(FextMessageModel::RowKind::GAP) || kind == int(FextMessageModel::RowKind::FAILED);
}

/**
 * The word of the chip at the end of a card's header: "unconfirmed" or "confirming" (the model's own words for the
 * state, which its state column gives screen readers), or nothing for a confirmed message.
 */
QString ChipText(const QModelIndex& index)
{
    const QVariant state{index.data(FextMessageModel::StateRole)};
    if (!state.isValid() || state.toInt() == int(fext::MessageState::CONFIRMED)) return {};
    return index.sibling(index.row(), FextMessageModel::STATE_COLUMN).data(Qt::AccessibleTextRole).toString();
}

} // namespace

FextCardDelegate::FextCardDelegate(QObject* parent) : QStyledItemDelegate(parent) {}

int FextCardDelegate::CardHeight(const QFont& font)
{
    return 3 * QFontMetrics(font).height();
}

FextCardDelegate::CardLayout FextCardDelegate::Layout(const QRect& card, const QFont& font)
{
    const int line{QFontMetrics(font).height()};
    const int header_line{QFontMetrics(fext::CardHeaderFont(font)).height()};
    // The space left in a card of three lines, shared out above the header, between the two lines and below.
    const int space{std::max(1, (card.height() - header_line - line) / 3)};
    CardLayout layout;
    layout.header = QRect(card.left() + SIDE_MARGIN, card.top() + space, std::max(0, card.width() - 2 * SIDE_MARGIN), header_line);
    layout.message = QRect(layout.header.left(), layout.header.bottom() + 1 + space, layout.header.width(), line);
    return layout;
}

void FextCardDelegate::paint(QPainter* painter, const QStyleOptionViewItem& option, const QModelIndex& index) const
{
    fext::Guard(fext::GuardPlace::LIST_PAINT, [&] { paintCard(painter, option, index); });
}

QSize FextCardDelegate::sizeHint(const QStyleOptionViewItem& option, const QModelIndex& index) const
{
    return fext::Guard(fext::GuardPlace::LIST_PAINT, QSize{}, [&] { return QSize(option.rect.width(), CardHeight(option.font)); });
}

void FextCardDelegate::paintCard(QPainter* painter, const QStyleOptionViewItem& option, const QModelIndex& index) const
{
    // The card's background and selection as the style draws them, without text. The view shows the keyboard focus
    // around the whole row (FextTableView), so the card draws none.
    QStyleOptionViewItem cell{option};
    cell.state &= ~QStyle::State_HasFocus;
    initStyleOption(&cell, index);
    const QString text{cell.text};
    cell.text.clear();
    cell.icon = QIcon();
    cell.features &= ~QStyleOptionViewItem::HasDisplay;
    QStyle* const style{cell.widget ? cell.widget->style() : QApplication::style()};
    style->drawControl(QStyle::CE_ItemViewItem, &cell, painter, cell.widget);

    const bool selected{(option.state & QStyle::State_Selected) != 0};
    // The palette's group as the view's own text has it: an inactive or disabled window draws in its colours.
    const QPalette::ColorGroup group{!(option.state & QStyle::State_Enabled) ? QPalette::Disabled :
                                     (option.state & QStyle::State_Active) ? QPalette::Active : QPalette::Inactive};
    QPalette palette{option.palette};
    palette.setCurrentColorGroup(group);
    const QColor program_color{fext::ProgramTextColor(palette, selected)};
    const QFont program_font{fext::ProgramTextFont(cell.font)};
    painter->save();
    // Nothing of a card draws outside it.
    painter->setClipRect(option.rect);
    const CardLayout layout{Layout(option.rect, cell.font)};
    if (IsProgramRow(index)) {
        // A range of the history that is missing, or a height whose rows could not be read: its text across the card.
        const QRect line{layout.header.left(), option.rect.top(), layout.header.width(), option.rect.height()};
        fext::DrawProgramLine(*painter, m_layouts, text, program_font, program_color, option.direction, line, option.rect);
        painter->restore();
        return;
    }

    // The header: the program's facts of the message, and the chip of an unconfirmed one at its end.
    const QFont header_font{fext::CardHeaderFont(cell.font)};
    QRect header_text{layout.header};
    const QString chip{ChipText(index)};
    if (!chip.isEmpty()) {
        const QFontMetrics metrics{header_font};
        const int chip_width{std::min(layout.header.width(), GUIUtil::TextWidth(metrics, chip) + CHIP_SLACK + 2 * CHIP_PADDING)};
        QRect chip_rect{layout.header};
        if (option.direction == Qt::RightToLeft) {
            chip_rect.setRight(layout.header.left() + chip_width - 1);
            header_text.setLeft(chip_rect.right() + 1 + CHIP_SPACING);
        } else {
            chip_rect.setLeft(layout.header.right() - chip_width + 1);
            header_text.setRight(chip_rect.left() - 1 - CHIP_SPACING);
        }
        painter->save();
        painter->setPen(program_color);
        painter->setBrush(Qt::NoBrush);
        painter->drawRoundedRect(QRectF(chip_rect).adjusted(0.5, 0.5, -0.5, -0.5), 3, 3);
        painter->restore();
        fext::DrawProgramLine(*painter, m_layouts, chip, header_font, program_color, Qt::LeftToRight,
                              chip_rect.adjusted(CHIP_PADDING, 0, -CHIP_PADDING, 0), chip_rect);
    }
    const QString header{index.data(FextMessageModel::CardHeaderRole).toString()};
    fext::DrawProgramLine(*painter, m_layouts, header, header_font, program_color, option.direction, header_text, layout.header);

    // The message, or the program's text in its place.
    if (index.data(FextMessageModel::ProgramTextRole).toBool()) {
        fext::DrawProgramLine(*painter, m_layouts, text, program_font, program_color, option.direction, layout.message, layout.message);
    } else {
        const QColor color{option.palette.color(group, selected ? QPalette::HighlightedText : QPalette::Text)};
        fext::DrawMessageLine(*painter, m_layouts, text, cell.font, color, layout.message, layout.message,
                              index.data(FextMessageModel::CutRole).toBool());
    }
    painter->restore();
}
