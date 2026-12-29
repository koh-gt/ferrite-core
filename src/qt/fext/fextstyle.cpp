// Copyright (c) 2026 The Ferrite Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <qt/fext/fextstyle.h>

#include <qt/guiutil.h>

#include <algorithm>
#include <cmath>

#include <QFontMetrics>
#include <QImage>
#include <QList>
#include <QPixmap>
#include <QSize>
#include <QString>

namespace fext {
namespace {
//! The space a row of the list has around its line of text, in pixels.
constexpr int ROW_SPACE{6};
//! The size of a card's header font against the message's.
constexpr qreal CARD_HEADER_SCALE{5.0 / 6.0};

//! The relative luminance of a colour, as the contrast of text is measured (WCAG 2).
double Luminance(const QColor& colour)
{
    const auto linear = [](double c) { return c <= 0.03928 ? c / 12.92 : std::pow((c + 0.055) / 1.055, 2.4); };
    return 0.2126 * linear(colour.redF()) + 0.7152 * linear(colour.greenF()) + 0.0722 * linear(colour.blueF());
}

double Contrast(const QColor& a, const QColor& b)
{
    const double la{Luminance(a)};
    const double lb{Luminance(b)};
    return (std::max(la, lb) + 0.05) / (std::min(la, lb) + 0.05);
}
} // namespace

int RowHeight(const QFont& font)
{
    return QFontMetrics(font).height() + ROW_SPACE;
}

QFont ProgramTextFont(QFont font)
{
    font.setItalic(true);
    return font;
}

QColor ProgramTextColor(const QPalette& palette, bool selected)
{
    if (selected) return palette.color(QPalette::Active, QPalette::HighlightedText);
    // Between the text's colour and the background's, nearer the text: grey that stays easy to read (about 5.7 to 1
    // against white with black text), in light and dark palettes alike. The disabled text colour of many styles is
    // too faint for a line of text.
    const QColor text{palette.color(QPalette::Text)};
    const QColor base{palette.color(QPalette::Base)};
    const auto mix = [](int t, int b) { return (3 * t + 2 * b) / 5; };
    return QColor(mix(text.red(), base.red()), mix(text.green(), base.green()), mix(text.blue(), base.blue()));
}

QColor ProblemColour(const QColor& background)
{
    const QColor dark{0xb0, 0x20, 0x20};
    const QColor light{0xff, 0x99, 0x99};
    return Contrast(dark, background) >= Contrast(light, background) ? dark : light;
}

QFont FixedPitchFont()
{
    return GUIUtil::fixedPitchFont();
}

QFont CardHeaderFont(QFont font)
{
    // Five sixths of the size, in whichever unit the font was given.
    if (font.pointSizeF() > 0) {
        font.setPointSizeF(font.pointSizeF() * CARD_HEADER_SCALE);
    } else if (font.pixelSize() > 0) {
        font.setPixelSize(std::max(1, int(font.pixelSize() * CARD_HEADER_SCALE)));
    }
    return font;
}

QIcon ColoredIcon(const QString& name, const QColor& color)
{
    const QIcon source{name};
    QIcon colored;
    QList<QSize> sizes{source.availableSizes()};
    if (sizes.isEmpty()) sizes << QSize(32, 32);
    for (const QSize& size : sizes) {
        QImage image{source.pixmap(size).toImage().convertToFormat(QImage::Format_ARGB32)};
        for (int y = 0; y < image.height(); ++y) {
            QRgb* const line{reinterpret_cast<QRgb*>(image.scanLine(y))};
            for (int x = 0; x < image.width(); ++x) line[x] = qRgba(color.red(), color.green(), color.blue(), qAlpha(line[x]));
        }
        colored.addPixmap(QPixmap::fromImage(image));
    }
    return colored;
}

QIcon StateIcon(MessageState state, const QColor& color)
{
    switch (state) {
    case MessageState::CONFIRMED:
        return ColoredIcon(QStringLiteral(":/icons/transaction_confirmed"), color);
    case MessageState::UNCONFIRMED:
        // The clock, as the wallet's list has it for a transaction on its way.
        return ColoredIcon(QStringLiteral(":/icons/transaction_1"), color);
    case MessageState::CONFIRMING:
        return ColoredIcon(QStringLiteral(":/icons/transaction_3"), color);
    }
    return {};
}

QIcon BannerIcon(const QColor& color)
{
    return ColoredIcon(QStringLiteral(":/icons/warning"), color);
}

} // namespace fext
