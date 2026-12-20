// Copyright (c) 2026 The Ferrite Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_QT_FEXT_FEXTTEXTVIEW_H
#define BITCOIN_QT_FEXT_FEXTTEXTVIEW_H

#include <qt/fext/displaytext.h>

#include <vector>

#include <QCoreApplication>
#include <QLabel>
#include <QPlainTextEdit>

QT_BEGIN_NAMESPACE
class QMimeData;
QT_END_NAMESPACE

/**
 * The view of a message's text or bytes in the details window: a QPlainTextEdit that shows display blocks
 * (displaytext.h) and nothing else, as plain text.
 *
 *  - Read-only, without undo, wrapping long words anywhere, and taking no drop: nothing can be typed, pasted or
 *    dropped into it.
 *  - Copying and dragging carry plain text only (text/plain), never the HTML that QPlainTextEdit also offers, and
 *    never a list of URLs (the main window would take one for a payment request). A block that continues the line
 *    of the block before it is joined to it with nothing between them, so the text copied has the message's own
 *    line breaks only.
 *  - Each paragraph is laid out by itself, in the direction of its own first strong character, so a message's
 *    direction controls (shown as replacement characters) cannot reorder anything around it.
 *
 * A block is a paragraph of the view's document; a long line comes cut into blocks of at most 2,048 code points
 * (DISPLAY_BLOCK_CODE_POINTS), which keeps the cost of laying out the largest message to a few milliseconds. The
 * blocks that continue a line carry the user state CONTINUATION.
 *
 * GUI thread only. Its overrides run inside a guard (safeconnect.h).
 */
class FextTextView : public QPlainTextEdit
{
public:
    //! The user state of a block that continues the line of the block before it.
    static constexpr int CONTINUATION{1};

    explicit FextTextView(QWidget* parent = nullptr);

    //! Shows the blocks, in place of what the view showed. Costs time linear in their text.
    void showBlocks(const std::vector<fext::DisplayBlock>& blocks);
    /**
     * Adds blocks [from, to) of `blocks` after those the view shows, without moving the view or its selection, so
     * that a long text can be shown in parts, one event each. Costs time linear in their text.
     */
    void appendBlocks(const std::vector<fext::DisplayBlock>& blocks, size_t from, size_t to);
    //! The text that copying all of it gives.
    QString copiedText() const;

protected:
    QMimeData* createMimeDataFromSelection() const override;
    bool canInsertFromMimeData(const QMimeData* source) const override;
    void insertFromMimeData(const QMimeData* source) override;
    void contextMenuEvent(QContextMenuEvent* event) override;
};

/**
 * A label of the windows that shows an id or an address of the chain a user may want to copy: a transaction ID, a
 * block hash, the payer's address. Plain text, never a link, in the fixed-pitch font of ids.
 *
 * The keyboard reaches it: Tab stops at it (Qt gives a selectable label without links the click focus only). Its
 * copy, by Ctrl+C or by Copy in its own menu, puts the selected part, or the whole value when nothing is selected,
 * on the clipboard as plain text only (fext::CopyToClipboard); Qt's own copy of a label would add HTML and a
 * document of a word processor. What a selection by mouse gives the X11 selection stays Qt's.
 *
 * It has no signals or slots, so no moc; tr() comes from Q_DECLARE_TR_FUNCTIONS. Find it with dynamic_cast, not
 * qobject_cast. GUI thread only; its overrides run inside a guard (safeconnect.h).
 */
class FextIdLabel : public QLabel
{
    Q_DECLARE_TR_FUNCTIONS(FextIdLabel)

public:
    explicit FextIdLabel(QWidget* parent);
    //! What a copy takes: the selected part, or the whole value.
    QString copiedText() const;

protected:
    bool event(QEvent* event) override;
    void keyPressEvent(QKeyEvent* event) override;
    void contextMenuEvent(QContextMenuEvent* event) override;
};

#endif // BITCOIN_QT_FEXT_FEXTTEXTVIEW_H
