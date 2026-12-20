// Copyright (c) 2026 The Ferrite Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <qt/fext/fextbanner.h>

#include <qt/fext/fextstyle.h>
#include <qt/fext/safeconnect.h>

#include <QEvent>
#include <QHBoxLayout>
#include <QLabel>
#include <QPushButton>
#include <QStyle>

namespace {
//! The size of a banner's icon, in pixels.
constexpr int ICON_SIZE{16};
} // namespace

FextBanner::FextBanner(QWidget* parent, bool warning) : QFrame(parent)
{
    setFrameShape(QFrame::StyledPanel);
    setAutoFillBackground(true);
    setBackgroundRole(QPalette::AlternateBase);
    QHBoxLayout* const layout{new QHBoxLayout(this)};
    if (warning) {
        m_icon = new QLabel(this);
        m_icon->setTextFormat(Qt::PlainText);
        m_icon->setTextInteractionFlags(Qt::NoTextInteraction);
        layout->addWidget(m_icon);
        updateIcon();
    }
    m_label = new QLabel(this);
    m_label->setTextFormat(Qt::PlainText);
    m_label->setTextInteractionFlags(Qt::NoTextInteraction);
    m_label->setWordWrap(true);
    m_label->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Preferred);
    layout->addWidget(m_label, 1);
}

void FextBanner::changeEvent(QEvent* event)
{
    fext::Guard(fext::GuardPlace::PAGE, [&] {
        QFrame::changeEvent(event);
        if (event->type() == QEvent::PaletteChange) updateIcon();
    });
}

void FextBanner::updateIcon()
{
    if (m_icon) m_icon->setPixmap(fext::BannerIcon(palette().color(QPalette::WindowText)).pixmap(ICON_SIZE, ICON_SIZE));
}

void FextBanner::setText(const QString& text)
{
    m_label->setText(text);
}

QString FextBanner::text() const
{
    return m_label->text();
}

QPushButton* FextBanner::addButton(const QString& text)
{
    QPushButton* const button{new QPushButton(text, this)};
    button->setAutoDefault(false);
    layout()->addWidget(button);
    return button;
}
