// Copyright (c) 2026 The Ferrite Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_QT_FEXT_DISPLAYTEXT_H
#define BITCOIN_QT_FEXT_DISPLAYTEXT_H

#include <script/standard.h>
#include <span.h>

#include <cstddef>
#include <functional>
#include <limits>
#include <utility>
#include <vector>

#include <QString>

class uint256;

QT_BEGIN_NAMESPACE
class QLabel;
class QMimeData;
class QObject;
class QWidget;
QT_END_NAMESPACE

namespace fext {
class DisplayText;
class Mapped;

/**
 * The text DisplayMap made, as Qt shows it: at most `max_code_points` code points, cut at the last boundary of a
 * grapheme cluster within that limit, so that a cut never splits a letter from its marks or an emoji sequence.
 * With `cut`, it says whether anything was left out. Costs time linear in the code points kept.
 */
DisplayText MakeDisplayText(const Mapped& mapped, size_t max_code_points = std::numeric_limits<size_t>::max(), bool* cut = nullptr);

struct DisplayBlock;

/**
 * The only door from data to text on the screen. A message is shown only as a DisplayText, and a DisplayText can
 * only be made from what the display rules of fext/text.h made (fext::Mapped, which only DisplayMap makes), so no
 * widget can be handed decoded text, let alone bytes. Holding a DisplayText is the proof that its text went
 * through DisplayMap. It is shown as plain text only: in an item view of the FEXT tab, in a text view
 * (fexttextview.h), or in a label through SetPlain. The one other maker is MakeHexLines, whose text is the
 * program's own picture of bytes (hex digits, spaces, dots and the printable ASCII characters), not decoded text.
 *
 * This file (displaytext.cpp) is also the one FEXT file that may turn bytes or code points into a QString and the
 * one that shows a message box (AskToConfirm, ShowNotice); the safety lint refuses both everywhere else. Its other functions make text of
 * values that are not message text: hexadecimal ids and addresses, which hold only ASCII letters and digits.
 *
 * A DisplayText is a value: any thread may make, copy and read one (the loader thread makes them).
 */
class DisplayText
{
public:
    //! An empty text.
    DisplayText() = default;

    const QString& text() const { return m_text; }
    bool isEmpty() const { return m_text.isEmpty(); }

private:
    explicit DisplayText(QString text) : m_text(std::move(text)) {}
    friend DisplayText MakeDisplayText(const Mapped& mapped, size_t max_code_points, bool* cut);
    friend std::vector<DisplayBlock> MakeDisplayBlocks(const Mapped& mapped, size_t max_code_points, size_t block_code_points, bool* cut);
    friend std::vector<DisplayBlock> MakeHexLines(Span<const unsigned char> bytes, size_t max_bytes, bool* cut);

    QString m_text;
};

/**
 * A paragraph of a text view (fexttextview.h): a line of the text, or a part of a line that is longer than a block
 * may be. A QPlainTextEdit lays out a paragraph as a whole, so that one line of a quarter of a million characters
 * would hold the GUI for a long time; cut into blocks, it shows as fast as many short lines.
 */
struct DisplayBlock {
    DisplayText text;
    //! The block goes on with the line of the block before it: copying joins the two without a line break.
    bool continuation{false};
};

/**
 * Text that DisplayMap made in MULTI_LINE mode, as the blocks of a text view: a block per line, and a line longer
 * than `block_code_points` cut into blocks at the last boundary of a grapheme cluster within that many code points,
 * every block after the first of its line a continuation. At most `max_code_points` code points of the text (line
 * breaks included) are kept, cut at the last boundary of a grapheme cluster within that limit; `cut` says whether
 * anything was left out. A cut never splits a letter from its marks or an emoji sequence: after DisplayMap a
 * cluster has at most 33 code points, so a boundary always lies within that many. Costs time linear in the code
 * points kept.
 */
std::vector<DisplayBlock> MakeDisplayBlocks(const Mapped& mapped, size_t max_code_points, size_t block_code_points, bool* cut = nullptr);

//! The bytes a line of a hex view shows (MakeHexLines).
static constexpr size_t HEX_LINE_BYTES{16};

/**
 * Bytes as the lines of a hex view, a block per line: the offset of the line's first byte in eight hex digits, the
 * line's HEX_LINE_BYTES bytes as two groups of eight pairs of hex digits, and the same bytes as text, a byte from
 * 0x20 to 0x7E as that ASCII character and every other byte as '.'. So no byte shows as anything but the 95
 * printable ASCII characters. At most `max_bytes` bytes (the lines of the first ones); `cut` says whether bytes were
 * left out. Costs time linear in the bytes shown.
 */
std::vector<DisplayBlock> MakeHexLines(Span<const unsigned char> bytes, size_t max_bytes, bool* cut = nullptr);

//! Bytes in lowercase hexadecimal, two digits a byte: what the copy actions copy as hex. Linear in the bytes.
QString HexText(Span<const unsigned char> bytes);

/**
 * A text the program made of chain data that is not a message (an id in hexadecimal, an address), as a
 * DisplayText for a label: mapped by the display rules on one line as any text, which leaves its ASCII letters and
 * digits as they are.
 */
DisplayText DataText(const QString& ascii);

/**
 * Shows a DisplayText in a label of the details window, the transaction view or the mute dialog, as plain text (it
 * sets Qt::PlainText first): the way data from the chain reaches a label. GUI thread.
 */
void SetPlain(QLabel& label, const DisplayText& text);

//! A transaction id in hexadecimal, as the node writes it (64 digits).
QString TxidText(const uint256& txid);

//! An address in the encoding of the network, or an empty text for a destination without one.
QString AddressText(const CTxDestination& destination);

//! Puts `text` on the clipboard as plain text, the only format the tab ever puts there. GUI thread.
void CopyToClipboard(const QString& text);
//! Calls `changed` whenever the clipboard's content changes, whoever changed it (the tab or another program), for as
//! long as `context` lives. GUI thread.
void OnClipboardChange(QObject* context, std::function<void()> changed);

//! Data for a copy or a drag out of a text view: `text` as plain text, the only format the tab ever offers. The
//! caller owns it.
QMimeData* PlainMimeData(const QString& text);

/**
 * Asks the user to confirm an action, in a modal box with a plain-text question (`question`, program text only)
 * and two buttons: `accept` and Cancel, which is the default, so that Enter alone does not confirm. Returns
 * whether the user chose `accept`. GUI thread only; runs a nested event loop.
 */
bool AskToConfirm(QWidget* parent, const QString& question, const QString& accept);

/**
 * Shows `text`, program text only, in a box with OK above `parent`, and returns at once: the box is not run in an
 * event loop of its own, it is a child of `parent`, and it goes when the user closes it or with `parent`. GUI
 * thread only.
 */
void ShowNotice(QWidget* parent, const QString& text);

} // namespace fext

#endif // BITCOIN_QT_FEXT_DISPLAYTEXT_H
