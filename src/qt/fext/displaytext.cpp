// Copyright (c) 2026 The Ferrite Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <qt/fext/displaytext.h>

#include <fext/text.h>
#include <key_io.h>
#include <qt/fext/fextstyle.h>
#include <uint256.h>
#include <util/strencodings.h>

#include <algorithm>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

#include <QApplication>
#include <QClipboard>
#include <QCoreApplication>
#include <QLabel>
#include <QMessageBox>
#include <QMimeData>
#include <QPushButton>
#include <QVector>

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

std::vector<DisplayBlock> MakeDisplayBlocks(const Mapped& mapped, size_t max_code_points, size_t block_code_points, bool* cut)
{
    const std::vector<uint32_t>& text = mapped.Text();
    block_code_points = std::max<size_t>(block_code_points, 1);
    // The boundaries of the grapheme clusters of the part kept, and the end of that part.
    std::vector<size_t> breaks;
    size_t keep{text.size()};
    if (text.size() > max_code_points) {
        // As in MakeDisplayText: the boundaries up to the limit are those of the whole text, and the end of the
        // prefix is not one.
        const std::vector<uint32_t> prefix(text.begin(), text.begin() + max_code_points + 1);
        breaks = GraphemeBreaks(prefix);
        breaks.pop_back();
        while (breaks.size() > 1 && breaks.back() > max_code_points) breaks.pop_back();
        keep = breaks.back();
    } else {
        breaks = GraphemeBreaks(text);
    }
    if (cut) *cut = keep < text.size();

    std::vector<DisplayBlock> blocks;
    // The boundary last used: lines and blocks are made in order, so the search for a boundary goes on from there.
    size_t at{0};
    const auto add_line = [&](size_t from, size_t to) {
        bool continuation{false};
        while (to - from > block_code_points) {
            // The last boundary after `from` within block_code_points of it. After DisplayMap a cluster has at most
            // 33 code points, so there is one for blocks of that size or more; a smaller block cuts a cluster.
            while (at + 1 < breaks.size() && breaks[at + 1] <= from + block_code_points) ++at;
            const size_t end{breaks[at] > from ? breaks[at] : from + block_code_points};
            blocks.push_back(DisplayBlock{DisplayText{QString::fromUcs4(text.data() + from, int(end - from))}, continuation});
            continuation = true;
            from = end;
        }
        blocks.push_back(DisplayBlock{DisplayText{QString::fromUcs4(text.data() + from, int(to - from))}, continuation});
    };
    size_t line_start{0};
    for (size_t i = 0; i < keep; ++i) {
        if (text[i] != LINE_FEED) continue;
        add_line(line_start, i);
        line_start = i + 1;
    }
    add_line(line_start, keep);
    return blocks;
}

std::vector<DisplayBlock> MakeHexLines(Span<const unsigned char> bytes, size_t max_bytes, bool* cut)
{
    static constexpr char DIGITS[]{"0123456789abcdef"};
    //! The pairs of hex digits of a line come in two groups of this many.
    static constexpr size_t GROUP{HEX_LINE_BYTES / 2};
    const size_t shown{std::min(bytes.size(), max_bytes)};
    if (cut) *cut = shown < bytes.size();
    std::vector<DisplayBlock> lines;
    lines.reserve((shown + HEX_LINE_BYTES - 1) / HEX_LINE_BYTES);
    std::string line;
    for (size_t offset = 0; offset < shown; offset += HEX_LINE_BYTES) {
        const size_t count{std::min(HEX_LINE_BYTES, shown - offset)};
        line.clear();
        // The offset in eight hex digits: a script is far shorter than 4 GiB.
        for (int shift = 28; shift >= 0; shift -= 4) line += DIGITS[(uint32_t(offset) >> shift) & 0xf];
        line += ' ';
        for (size_t i = 0; i < HEX_LINE_BYTES; ++i) {
            if (i % GROUP == 0) line += ' ';
            if (i < count) {
                line += DIGITS[bytes[offset + i] >> 4];
                line += DIGITS[bytes[offset + i] & 0xf];
            } else {
                // A short last line keeps the text column where the other lines have it.
                line += "  ";
            }
            line += ' ';
        }
        line += ' ';
        for (size_t i = 0; i < count; ++i) {
            const unsigned char byte{bytes[offset + i]};
            line += byte >= 0x20 && byte <= 0x7e ? char(byte) : '.';
        }
        lines.push_back(DisplayBlock{DisplayText{AsciiText(line)}, false});
    }
    return lines;
}

QString HexText(Span<const unsigned char> bytes)
{
    return AsciiText(HexStr(bytes));
}

DisplayText DataText(const QString& ascii)
{
    const QVector<uint> code_points{ascii.toUcs4()};
    return MakeDisplayText(DisplayMap(std::vector<uint32_t>(code_points.begin(), code_points.end()), DisplayMode::ONE_LINE));
}

void SetPlain(QLabel& label, const DisplayText& text)
{
    label.setTextFormat(Qt::PlainText);
    label.setText(text.text());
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

void OnClipboardChange(QObject* context, std::function<void()> changed)
{
    QObject::connect(QApplication::clipboard(), &QClipboard::dataChanged, context, std::move(changed));
}

QMimeData* PlainMimeData(const QString& text)
{
    QMimeData* const data{new QMimeData};
    data->setText(text);
    return data;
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
