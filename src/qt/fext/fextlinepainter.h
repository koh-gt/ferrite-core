// Copyright (c) 2026 The Ferrite Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_QT_FEXT_FEXTLINEPAINTER_H
#define BITCOIN_QT_FEXT_FEXTLINEPAINTER_H

#include <QCache>
#include <QString>
#include <QTextLayout>
#include <QtGlobal>
#include <qnamespace.h>

QT_BEGIN_NAMESPACE
class QColor;
class QFont;
class QPainter;
class QRect;
QT_END_NAMESPACE

/**
 * How the FEXT tab draws one line of text in a rectangle of an item view: the two delegates (the table's message
 * column, fextmessagedelegate.h, and the chat cards, fextcarddelegate.h) draw every text of a row through these two
 * functions, so that a message and program text are drawn the same way in both views.
 *
 * A message is anyone's text: it is laid out alone in a QTextLayout (never in a widget that could interpret it),
 * in the direction of its own first strong character and kept to that side of its rectangle, and clipped, so that
 * no mark, tall glyph or direction control of one message draws outside its rectangle. When it is longer than the
 * rectangle, or known to be cut, an ellipsis of the program's own, in a layout of its own, takes the end of the
 * rectangle on the message's side, and the message is drawn up to the last boundary of a grapheme cluster that fits
 * before it. Program text (a gap in the history, a placeholder, the header of a card) never shares a layout with a
 * message.
 *
 * GUI thread only; the painter's state is the same after each call as before it.
 */
namespace fext {

/**
 * The lines a delegate keeps laid out: a text is laid out at most once per text, width, font and direction, so that
 * a screen painted again lays out nothing. At most KEPT lines (a few screens), least recently used out first. Each
 * delegate keeps its own.
 */
class LineLayouts
{
public:
    //! One line of text, laid out alone in the font, with the direction and alignment given.
    struct Line {
        Line(const QString& text, const QFont& font, Qt::LayoutDirection direction, qreal width);
        qreal naturalWidth() const { return line.isValid() ? line.naturalTextWidth() : 0; }
        qreal height() const { return line.isValid() ? line.height() : 0; }
        QTextLayout layout;
        QTextLine line;
    };
    static constexpr int KEPT{512};

    LineLayouts();
    //! The kept line of `text`, laid out now if it is not kept. It stays valid through one more call: the least
    //! recently used line goes first.
    const Line& get(const QString& text, const QFont& font, Qt::LayoutDirection direction, int width);

private:
    QCache<QString, Line> m_lines;
};

/**
 * Draws `text`, a message's display text on one line, in `area`, vertically centred, clipped to `area` and
 * `clip`. `cut`: the text is only a part of the message, so the ellipsis is drawn even when the text fits.
 * Lays out the text and the ellipsis only when `layouts` does not keep them (at most PREVIEW_CODE_POINTS code
 * points in the list).
 */
void DrawMessageLine(QPainter& painter, LineLayouts& layouts, const QString& text, const QFont& font,
                     const QColor& color, const QRect& area, const QRect& clip, bool cut);

/**
 * Draws program text on one line in `area`, vertically centred, in the window's direction `direction`, clipped to
 * `clip`. It is the program's own text, so Qt may elide it at its end where it does not fit.
 */
void DrawProgramLine(QPainter& painter, LineLayouts& layouts, const QString& text, const QFont& font,
                     const QColor& color, Qt::LayoutDirection direction, const QRect& area, const QRect& clip);

} // namespace fext

#endif // BITCOIN_QT_FEXT_FEXTLINEPAINTER_H
