// Copyright (c) 2026 The Ferrite Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <qt/fext/displaytext.h>

#include <fext/text.h>
#include <key_io.h>
#include <qt/fext/fextstyle.h>
#include <uint256.h>

#include <algorithm>
#include <cstdint>
#include <string>
#include <vector>

#include <QApplication>
#include <QClipboard>
#include <QCoreApplication>
#include <QLabel>
#include <QMessageBox>
#include <QPushButton>

namespace fext {
namespace {

static_assert(sizeof(uint) == sizeof(uint32_t), "QString::fromUcs4 takes the code points as they are stored");

//! The boxes FEXT shows, in a translation context of their own, "FextDialogs".
class FextDialogs
{
    Q_DECLARE_TR_FUNCTIONS(FextDialogs)

public:
    static bool AskToConfirm(QWidget* parent, const QString& question, const QString& accept)
    {
        QMessageBox box(parent);
        box.setIcon(QMessageBox::Question);
        box.setWindowTitle(tr("FEXT"));
        box.setTextFormat(Qt::PlainText);
        box.setText(question);
        QPushButton* const accept_button{box.addButton(accept, QMessageBox::AcceptRole)};
        QPushButton* const cancel_button{box.addButton(QMessageBox::Cancel)};
        box.setDefaultButton(cancel_button);
        box.setEscapeButton(cancel_button);
        box.exec();
        return box.clickedButton() == accept_button;
    }

    static void ShowNotice(QWidget* parent, const QString& text)
    {
        QMessageBox* const box{new QMessageBox(parent)};
        box->setAttribute(Qt::WA_DeleteOnClose);
        box->setIcon(QMessageBox::Information);
        box->setWindowTitle(tr("FEXT"));
        box->setTextFormat(Qt::PlainText);
        box->setText(text);
        box->setStandardButtons(QMessageBox::Ok);
        box->open();
    }
};

//! Text of ASCII characters made by the program (hexadecimal digits, the characters of an address).
QString AsciiText(const std::string& ascii)
{
    return QString::fromLatin1(ascii.data(), int(ascii.size()));
}

} // namespace

DisplayText MakeDisplayText(const Mapped& mapped, size_t max_code_points, bool* cut)
{
    const std::vector<uint32_t>& text = mapped.Text();
    size_t keep{text.size()};
    if (keep > max_code_points) {
        // The boundaries up to the limit are those of the whole text: a boundary depends on the code points before
        // it and on one after it, which the prefix holds.
        const std::vector<uint32_t> prefix(text.begin(), text.begin() + max_code_points + 1);
        const std::vector<size_t> breaks = GraphemeBreaks(prefix);
        // The last entry is the end of the prefix, which is not a boundary of the text.
        keep = 0;
        for (size_t i = 0; i + 1 < breaks.size(); ++i) {
            if (breaks[i] <= max_code_points) keep = breaks[i];
        }
    }
    if (cut) *cut = keep < text.size();
    return DisplayText{QString::fromUcs4(text.data(), int(keep))};
}

QString TxidText(const uint256& txid)
{
    return AsciiText(txid.GetHex());
}

QString AddressText(const CTxDestination& destination)
{
    if (!IsValidDestination(destination)) return {};
    return AsciiText(EncodeDestination(destination));
}

void CopyToClipboard(const QString& text)
{
    QApplication::clipboard()->setText(text, QClipboard::Clipboard);
}

QLabel* AddressLabel(const QString& address, QWidget* parent)
{
    QLabel* const label{new QLabel(parent)};
    label->setTextFormat(Qt::PlainText);
    label->setTextInteractionFlags(Qt::TextSelectableByMouse);
    label->setFont(FixedPitchFont());
    label->setText(address);
    return label;
}

bool AskToConfirm(QWidget* parent, const QString& question, const QString& accept)
{
    return FextDialogs::AskToConfirm(parent, question, accept);
}

void ShowNotice(QWidget* parent, const QString& text)
{
    FextDialogs::ShowNotice(parent, text);
}

} // namespace fext
