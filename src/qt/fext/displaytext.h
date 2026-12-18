// Copyright (c) 2026 The Ferrite Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_QT_FEXT_DISPLAYTEXT_H
#define BITCOIN_QT_FEXT_DISPLAYTEXT_H

#include <script/standard.h>

#include <cstddef>
#include <limits>
#include <utility>

#include <QString>

class uint256;

QT_BEGIN_NAMESPACE
class QLabel;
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

/**
 * The only door from data to text on the screen. A message is shown only as a DisplayText, and a DisplayText can
 * only be made from what the display rules of fext/text.h made (fext::Mapped, which only DisplayMap makes), so no
 * widget can be handed decoded text, let alone bytes. Holding a DisplayText is the proof that its text went
 * through DisplayMap. It is shown as plain text only, in an item view of the FEXT tab.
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

    QString m_text;
};

//! A transaction id in hexadecimal, as the node writes it (64 digits).
QString TxidText(const uint256& txid);

//! An address in the encoding of the network, or an empty text for a destination without one.
QString AddressText(const CTxDestination& destination);

//! Puts `text` on the clipboard as plain text, the only format the tab ever puts there. GUI thread.
void CopyToClipboard(const QString& text);

/**
 * An address (as AddressText made it) in a label of its own: plain text, in the fixed-pitch font, so that a
 * look-alike character shows as different, and selectable, so that the user can copy it. The label is named for
 * screen readers by its caller (never by the address). GUI thread.
 */
QLabel* AddressLabel(const QString& address, QWidget* parent);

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
