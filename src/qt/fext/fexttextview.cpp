// Copyright (c) 2026 The Ferrite Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <qt/fext/fexttextview.h>

#include <qt/fext/fextstyle.h>
#include <qt/fext/safeconnect.h>

#include <algorithm>

#include <QAction>
#include <QContextMenuEvent>
#include <QKeyEvent>
#include <QKeySequence>
#include <QMenu>
#include <QTextBlock>
#include <QTextCursor>
#include <QTextDocument>
#include <QTextOption>

namespace {

//! The text of a run of blocks from `first` on, from position `start` to `end` of the document: each block's part
//! within the range, with a line feed between two blocks except before one that continues a line.
QString TextOf(QTextBlock block, int start, int end)
{
    QString text;
    bool first{true};
    for (; block.isValid() && block.position() <= end; block = block.next()) {
        if (!first && block.userState() != FextTextView::CONTINUATION) text += QChar(QChar::LineFeed);
        first = false;
        // A block's length counts the separator after it, which is not part of its text.
        const int from{std::max(start, block.position()) - block.position()};
        const int to{std::min(end, block.position() + block.length() - 1) - block.position()};
        if (to > from) text += block.text().mid(from, to - from);
    }
    return text;
}

} // namespace

// The definition of the constant member, which may be used by reference (C++14 needs it).
constexpr int FextTextView::CONTINUATION;

FextTextView::FextTextView(QWidget* parent) : QPlainTextEdit(parent)
{
    setReadOnly(true);
    setUndoRedoEnabled(false);
    setAcceptDrops(false);
    // Selectable with the mouse and the keyboard; links are never offered (there are none in plain text).
    setTextInteractionFlags(Qt::TextSelectableByMouse | Qt::TextSelectableByKeyboard);
    setWordWrapMode(QTextOption::WrapAtWordBoundaryOrAnywhere);
    // Tab leaves the view, as it leaves the other controls of the window.
    setTabChangesFocus(true);
}

void FextTextView::showBlocks(const std::vector<fext::DisplayBlock>& blocks)
{
    QString text;
    int size{0};
    for (const fext::DisplayBlock& block : blocks) size += block.text.text().size() + 1;
    text.reserve(size);
    for (size_t i = 0; i < blocks.size(); ++i) {
        if (i > 0) text += QChar(QChar::LineFeed);
        text += blocks[i].text.text();
    }
    // A display block holds no line break (DisplayMap made each a line feed, and the blocks are cut there), so the
    // document has exactly a paragraph per block.
    setPlainText(text);
    QTextBlock paragraph{document()->firstBlock()};
    for (const fext::DisplayBlock& block : blocks) {
        if (!paragraph.isValid()) break;
        paragraph.setUserState(block.continuation ? CONTINUATION : -1);
        paragraph = paragraph.next();
    }
}

void FextTextView::appendBlocks(const std::vector<fext::DisplayBlock>& blocks, size_t from, size_t to)
{
    to = std::min(to, blocks.size());
    if (from >= to) return;
    QString text;
    for (size_t i = from; i < to; ++i) {
        text += QChar(QChar::LineFeed);
        text += blocks[i].text.text();
    }
    // A cursor of its own at the end: the view's cursor, its selection and its scroll position stay where they are.
    QTextCursor cursor{document()};
    cursor.movePosition(QTextCursor::End);
    cursor.insertText(text);
    QTextBlock paragraph{document()->lastBlock()};
    for (size_t i = to; i > from && paragraph.isValid(); --i) {
        paragraph.setUserState(blocks[i - 1].continuation ? CONTINUATION : -1);
        paragraph = paragraph.previous();
    }
}

QString FextTextView::copiedText() const
{
    return TextOf(document()->firstBlock(), 0, document()->characterCount());
}

QMimeData* FextTextView::createMimeDataFromSelection() const
{
    const QString text{fext::Guard(fext::GuardPlace::PAGE, QString{}, [&] {
        const QTextCursor cursor{textCursor()};
        if (!cursor.hasSelection()) return QString{};
        return TextOf(document()->findBlock(cursor.selectionStart()), cursor.selectionStart(), cursor.selectionEnd());
    })};
    // Plain text only: QPlainTextEdit's own would also offer HTML.
    return fext::PlainMimeData(text);
}

bool FextTextView::canInsertFromMimeData(const QMimeData*) const
{
    // Nothing is pasted or dropped into a message.
    return false;
}

void FextTextView::insertFromMimeData(const QMimeData*)
{
}

void FextTextView::contextMenuEvent(QContextMenuEvent* event)
{
    // Qt's own menu of a read-only view: Copy and Select All, which copy through createMimeDataFromSelection.
    fext::Guard(fext::GuardPlace::PAGE, [&] { QPlainTextEdit::contextMenuEvent(event); });
}

FextIdLabel::FextIdLabel(QWidget* parent) : QLabel(parent)
{
    setTextFormat(Qt::PlainText);
    setOpenExternalLinks(false);
    setTextInteractionFlags(Qt::TextSelectableByMouse | Qt::TextSelectableByKeyboard);
    // After the flags, which set the click focus: Tab reaches it.
    setFocusPolicy(Qt::StrongFocus);
    setWordWrap(false);
    setFont(fext::FixedPitchFont());
}

QString FextIdLabel::copiedText() const
{
    return hasSelectedText() ? selectedText() : text();
}

bool FextIdLabel::event(QEvent* event)
{
    // Ctrl+C is the label's own copy, also where a shortcut of the window has the same keys.
    if (event->type() == QEvent::ShortcutOverride && static_cast<QKeyEvent*>(event)->matches(QKeySequence::Copy)) {
        event->accept();
        return true;
    }
    return QLabel::event(event);
}

void FextIdLabel::keyPressEvent(QKeyEvent* event)
{
    if (!event->matches(QKeySequence::Copy)) {
        QLabel::keyPressEvent(event);
        return;
    }
    event->accept();
    fext::Guard(fext::GuardPlace::PAGE, [&] { fext::CopyToClipboard(copiedText()); });
}

void FextIdLabel::contextMenuEvent(QContextMenuEvent* event)
{
    event->accept();
    fext::Guard(fext::GuardPlace::PAGE, [&] {
        // A menu of its own, in place of Qt's, whose Copy would add HTML. popup() returns at once, and the menu
        // deletes itself when it closes, or goes with the label.
        QMenu* const menu{new QMenu(this)};
        menu->setAttribute(Qt::WA_DeleteOnClose);
        QAction* const copy{menu->addAction(tr("Copy"))};
        const QString text{copiedText()};
        fext::SafeConnect(copy, &QAction::triggered, menu, fext::GuardPlace::PAGE, [text](bool) { fext::CopyToClipboard(text); });
        menu->popup(event->globalPos());
    });
}
