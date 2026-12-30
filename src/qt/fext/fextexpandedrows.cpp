// Copyright (c) 2026 The Ferrite Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <qt/fext/fextexpandedrows.h>

#include <qt/fext/fextworker.h>

#include <algorithm>
#include <cmath>

#include <QColor>
#include <QFontMetrics>
#include <QPainter>
#include <QRect>
#include <QString>
#include <QTextLine>
#include <QTextOption>

// The definitions C++14 needs for constants that are used by reference.
constexpr size_t FextExpandedRows::MAX_ROWS;
constexpr int FextExpandedRows::MAX_LINES;
constexpr size_t FextExpandedRows::TEXT_CODE_POINTS;

FextExpandedRows::Row::~Row()
{
    if (reply) reply->clear();
}

void FextExpandedRows::Row::layOut(const QFont& new_font, int new_width)
{
    if (state != State::SHOWN || (width == new_width && font == new_font)) return;
    font = new_font;
    width = new_width;
    lines.clear();
    text_height = 0;
    more = cut;
    // Empty lines at the message's end show nothing.
    size_t blocks{text.size()};
    while (blocks > 1 && text[blocks - 1].text.isEmpty()) --blocks;
    // Never lower than a line of the font, so that a font with an odd line cannot make the lines overlap.
    const qreal least{qreal(QFontMetrics(font).height())};
    int count{0};
    for (size_t i = 0; i < blocks; ++i) {
        if (count == MAX_LINES) {
            more = true;
            return;
        }
        const QString& string{text[i].text.text()};
        Line line;
        line.top = text_height;
        line.layout = std::make_unique<QTextLayout>(string, font);
        const Qt::LayoutDirection direction{string.isRightToLeft() ? Qt::RightToLeft : Qt::LeftToRight};
        QTextOption option;
        option.setWrapMode(QTextOption::WrapAtWordBoundaryOrAnywhere);
        option.setTextDirection(direction);
        option.setAlignment(direction == Qt::RightToLeft ? Qt::AlignRight : Qt::AlignLeft);
        line.layout->setTextOption(option);
        line.layout->setCacheEnabled(true);
        line.layout->beginLayout();
        qreal height{0};
        for (; count < MAX_LINES; ++count) {
            QTextLine part{line.layout->createLine()};
            if (!part.isValid()) break;
            part.setLineWidth(std::max(1, width));
            part.setPosition(QPointF(0, height));
            height += std::max(least, part.height());
            // The end of the last line that is shown: the rest of the paragraph is not.
            if (count + 1 == MAX_LINES && part.textStart() + part.textLength() < string.length()) more = true;
        }
        line.layout->endLayout();
        text_height += height;
        lines.push_back(std::move(line));
    }
}

int FextExpandedRows::Row::height(const QFont& new_font, int new_width, int row_height)
{
    if (state == State::READING) return row_height;
    if (state == State::FAILED) return 2 * row_height;
    layOut(new_font, new_width);
    // The space a row of one line has above and below it.
    const int space{std::max(0, row_height - QFontMetrics(new_font).height())};
    return std::max(row_height, int(std::ceil(text_height)) + space) + (more ? row_height : 0);
}

void FextExpandedRows::Row::draw(QPainter& painter, const QColor& color, const QRect& area, const QRect& clip, int row_height)
{
    if (area.width() <= 0) return;
    painter.save();
    painter.setPen(color);
    painter.setClipRect(area.intersected(clip), Qt::IntersectClip);
    const int above{std::max(0, row_height - QFontMetrics(font).height()) / 2};
    for (const Line& line : lines) line.layout->draw(&painter, QPointF(area.left(), area.top() + above + line.top));
    painter.restore();
}

FextExpandedRows::Row* FextExpandedRows::find(int row)
{
    for (Row& expanded : m_rows) {
        if (expanded.index.isValid() && expanded.index.row() == row) return &expanded;
    }
    return nullptr;
}

FextExpandedRows::Row* FextExpandedRows::findTicket(uint64_t ticket)
{
    for (Row& expanded : m_rows) {
        if (expanded.ticket == ticket) return &expanded;
    }
    return nullptr;
}

FextExpandedRows::Row& FextExpandedRows::add(const QModelIndex& index, const uint256& txid, uint32_t vout)
{
    m_rows.emplace_back();
    Row& row{m_rows.back()};
    row.index = index;
    row.txid = txid;
    row.vout = vout;
    return row;
}

void FextExpandedRows::remove(const Row* row)
{
    m_rows.remove_if([row](const Row& other) { return &other == row; });
}

void FextExpandedRows::dropGone()
{
    m_rows.remove_if([](const Row& row) { return !row.index.isValid(); });
}
