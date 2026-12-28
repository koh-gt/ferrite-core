// Copyright (c) 2026 The Ferrite Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <qt/fext/fextlinepainter.h>

#include <algorithm>

#include <QChar>
#include <QColor>
#include <QFont>
#include <QFontMetrics>
#include <QPainter>
#include <QPointF>
#include <QRect>
#include <QRectF>
#include <QTextOption>

namespace fext {
namespace {

//! The ellipsis that marks a cut message.
const QChar ELLIPSIS{0x2026};

//! Draws a laid-out line at `left`, centred in the height of `area`, clipped to `clip`.
void Draw(QPainter& painter, const LineLayouts::Line& line, qreal left, const QRect& area, const QRectF& clip)
{
    painter.save();
    painter.setClipRect(clip, Qt::IntersectClip);
    line.layout.draw(&painter, QPointF(left, area.top() + (area.height() - line.height()) / 2));
    painter.restore();
}

} // namespace

LineLayouts::Line::Line(const QString& text, const QFont& font, Qt::LayoutDirection direction, qreal width)
    : layout(text, font)
{
    QTextOption option;
    option.setWrapMode(QTextOption::NoWrap);
    option.setTextDirection(direction);
    option.setAlignment(direction == Qt::RightToLeft ? Qt::AlignRight : Qt::AlignLeft);
    layout.setTextOption(option);
    // Keep the shaped glyphs with the line. Otherwise Qt discards them at endLayout() and shapes them again to draw.
    layout.setCacheEnabled(true);
    layout.beginLayout();
    line = layout.createLine();
    if (line.isValid()) line.setLineWidth(width);
    layout.endLayout();
}

LineLayouts::LineLayouts() : m_lines(KEPT) {}

const LineLayouts::Line& LineLayouts::get(const QString& text, const QFont& font, Qt::LayoutDirection direction, int width)
{
    QString key{text};
    key += QChar(0);
    key += QString::number(width);
    key += QLatin1Char(direction == Qt::RightToLeft ? 'r' : 'l');
    key += font.key();
    if (Line* const kept{m_lines.object(key)}) return *kept;
    Line* const made{new Line(text, font, direction, qreal(width))};
    m_lines.insert(key, made);
    return *made;
}

void DrawMessageLine(QPainter& painter, LineLayouts& layouts, const QString& text, const QFont& font,
                     const QColor& color, const QRect& area, const QRect& clip, bool cut)
{
    if (text.isEmpty() || area.width() <= 0) return;
    painter.save();
    painter.setPen(color);
    // A message takes its direction from its own first strong character, and keeps to its side of the rectangle.
    const Qt::LayoutDirection direction{text.isRightToLeft() ? Qt::RightToLeft : Qt::LeftToRight};
    const LineLayouts::Line& whole{layouts.get(text, font, direction, area.width())};
    const QRect text_clip{area.intersected(clip)};
    if (!cut && whole.naturalWidth() <= area.width()) {
        // Most messages fit: the one layout that measured the text draws it.
        Draw(painter, whole, area.left(), area, text_clip);
    } else {
        // The ellipsis gets the end of the rectangle, on the message's side, and the message the rest, drawn by the
        // layout that measured it up to the last boundary of a grapheme cluster that fits, so that no glyph is cut
        // in half.
        const LineLayouts::Line& mark{layouts.get(QString(ELLIPSIS), font, Qt::LeftToRight, area.width())};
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
        Draw(painter, whole, area.left(), area, shown.intersected(QRectF(text_clip)));
        Draw(painter, mark, rtl ? area.left() : area.right() - mark.naturalWidth(), area, text_clip);
    }
    painter.restore();
}

void DrawProgramLine(QPainter& painter, LineLayouts& layouts, const QString& text, const QFont& font,
                     const QColor& color, Qt::LayoutDirection direction, const QRect& area, const QRect& clip)
{
    if (text.isEmpty() || area.width() <= 0) return;
    painter.save();
    painter.setPen(color);
    // Qt::ElideRight cuts the end of the text: on its left in a right-to-left language.
    const QString shown{QFontMetrics(font).elidedText(text, Qt::ElideRight, area.width())};
    Draw(painter, layouts.get(shown, font, direction, area.width()), area.left(), area, area.intersected(clip));
    painter.restore();
}

} // namespace fext
