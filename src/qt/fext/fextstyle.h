// Copyright (c) 2026 The Ferrite Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_QT_FEXT_FEXTSTYLE_H
#define BITCOIN_QT_FEXT_FEXTSTYLE_H

#include <QColor>
#include <QFont>
#include <QIcon>
#include <QPalette>

/**
 * How the FEXT tab looks: its fonts, its colours and its icons. No colour, font or icon ever comes from a
 * message: each is chosen here from the program's palette and resources. Colours come from QPalette roles, so the
 * system's light, dark and high-contrast themes apply. The icons are those of the transaction list and the
 * warnings of ferrite-qt, so the tab needs no images of its own yet.
 *
 * GUI thread only (fonts and icons are made from the application's state).
 */
namespace fext {

//! The height of a row of the message list: one line of the font, and 6 pixels of space.
int RowHeight(const QFont& font);

//! The font of program text shown where a message would be: a gap in the history, a message not read yet or
//! not readable, a message with nothing visible. Italic, so that it cannot be taken for a message.
QFont ProgramTextFont(QFont font);

//! The colour of such program text: a grey between the palette's text and background colours, nearer the text, or
//! the highlighted text colour on a selected row.
QColor ProgramTextColor(const QPalette& palette, bool selected);

/**
 * The red of a problem that a line of the tab states, on the line's background: of a dark and a light red, the one that
 * stands out more. Each has a contrast of at least 4.5:1 on the backgrounds of the usual light themes (the dark red,
 * 5.9:1 on #efefef) and dark ones (the light red, 6.0:1 on #353535).
 */
QColor ProblemColour(const QColor& background);

//! The font of addresses and transaction ids: of fixed pitch, so that a look-alike character shows as different.
QFont FixedPitchFont();

//! The font of a chat card's header line: smaller than the message's, so that the two are told apart at a glance.
QFont CardHeaderFont(QFont font);

//! The state of a message, as the first column of the list shows it.
enum class MessageState {
    CONFIRMED,   //!< in a block the OP_RETURN index has written
    UNCONFIRMED, //!< in this node's mempool
    CONFIRMING,  //!< in a block that the OP_RETURN index has not written yet
};

//! An icon of the GUI's resources drawn in one colour (its alpha kept), as the wallet's list draws its icons: so
//! that it shows on light and dark palettes alike.
QIcon ColoredIcon(const QString& name, const QColor& color);

//! The icon of a message's state in the list (confirmed, unconfirmed: the clock, confirming), in `color` (the
//! view's text colour).
QIcon StateIcon(MessageState state, const QColor& color);

//! The icon of the failed banner, in `color` (the banner's text colour). The other banners report a normal state
//! and have none.
QIcon BannerIcon(const QColor& color);

} // namespace fext

#endif // BITCOIN_QT_FEXT_FEXTSTYLE_H
