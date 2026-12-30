// Copyright (c) 2026 The Ferrite Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <qt/fext/fextsortbar.h>

#include <qt/fext/fexttexts.h>
#include <qt/fext/safeconnect.h>

#include <QHBoxLayout>
#include <QLabel>
#include <QToolButton>

using fext::GuardPlace;
using fext::SortKey;

QString FextSortBar::OrderText(const fext::SortOrder& order)
{
    switch (order.key) {
    case SortKey::CHAIN:
        return tr("Newest at the bottom");
    case SortKey::NEWEST:
        return tr("Newest first");
    case SortKey::PAID_BY:
        return order.descending ? tr("Paid by, Z to A") : tr("Paid by, A to Z");
    case SortKey::SIZE:
        return order.descending ? tr("Largest first") : tr("Smallest first");
    case SortKey::FEE_RATE:
        return order.descending ? tr("Highest fee rate first") : tr("Lowest fee rate first");
    case SortKey::BURNED:
        return order.descending ? tr("Most burned first") : tr("Least burned first");
    }
    return {};
}

FextSortBar::FextSortBar(QWidget* parent)
    : QWidget(parent), m_label(new QLabel(this)), m_stop(new QToolButton(this)), m_refresh(new QToolButton(this)), m_chain(new QToolButton(this))
{
    QHBoxLayout* const layout{new QHBoxLayout(this)};
    layout->setContentsMargins(4, 0, 4, 0);
    layout->setSpacing(6);
    m_label->setTextFormat(Qt::PlainText);
    m_label->setTextInteractionFlags(Qt::NoTextInteraction);
    m_label->setWordWrap(true);
    layout->addWidget(m_label, 1);
    for (QToolButton* const button : {m_stop, m_refresh, m_chain}) {
        button->setFocusPolicy(Qt::TabFocus);
        layout->addWidget(button);
    }
    // As with the search's line: the name is the bar's, so that a screen reader reads the label's text.
    setAccessibleName(tr("Order of the list"));
    m_stop->setText(tr("Stop"));
    m_stop->setAccessibleName(tr("Stop sorting"));
    m_refresh->setText(tr("Refresh"));
    m_refresh->setAccessibleName(tr("Sort again with the messages there are now"));
    m_refresh->setToolTip(tr("Sort again with the messages there are now"));
    m_chain->setText(tr("Back to chain order"));
    m_chain->setToolTip(tr("Show the newest messages at the bottom, and follow new ones"));
    fext::SafeConnect(m_stop, &QToolButton::clicked, this, GuardPlace::PAGE, [this](bool) { Q_EMIT stopClicked(); });
    fext::SafeConnect(m_refresh, &QToolButton::clicked, this, GuardPlace::PAGE, [this](bool) { Q_EMIT refreshClicked(); });
    fext::SafeConnect(m_chain, &QToolButton::clicked, this, GuardPlace::PAGE, [this](bool) { Q_EMIT chainClicked(); });
    hide();
}

void FextSortBar::showState(const FextSortedModel::State& state)
{
    if (state.order.key == SortKey::CHAIN) {
        m_label->clear();
        hide();
        return;
    }
    const QString order{OrderText(state.order)};
    const QString shown{fext::NumberText(int64_t(state.shown))};
    const QString found{fext::NumberText(int64_t(state.found))};
    const QString read{fext::NumberText(int64_t(state.read))};
    // Sentences of their own after the main one.
    QString notes;
    if (state.ready && !state.reading) {
        if (state.failed) notes += tr(" The FEXT record could not be read again.");
        if (state.new_messages) {
            notes += tr(" New messages arrived.");
        } else if (state.changed) {
            notes += tr(" The messages have changed since.");
        }
        if (state.history_missing) notes += tr(" Part of the history is not on this computer.");
        if (state.failed_blocks == 1) notes += tr(" 1 block could not be read.");
        if (state.failed_blocks > 1) notes += tr(" %1 blocks could not be read.").arg(fext::NumberText(int64_t(state.failed_blocks)));
        if (state.searched_in_part == 1) notes += tr(" 1 long message was searched only in part.");
        if (state.searched_in_part > 1) notes += tr(" %1 long messages were searched only in part.").arg(fext::NumberText(int64_t(state.searched_in_part)));
        if (state.unconfirmed_partial) notes += tr(" Long unconfirmed messages can only be searched in part.");
        if (state.unreadable == 1) notes += tr(" 1 message could not be read.");
        if (state.unreadable > 1) notes += tr(" %1 messages could not be read.").arg(fext::NumberText(int64_t(state.unreadable)));
    }
    if (state.reading) {
        m_label->setText(tr("%1: sorting, %2 messages read so far.").arg(order, read));
    } else if (state.failed && !state.ready) {
        m_label->setText(tr("%1: the FEXT record could not be read. Try again with Refresh.").arg(order));
    } else if (!state.ready) {
        m_label->setText(tr("%1.").arg(order));
    } else if (!state.read_all) {
        m_label->setText(tr("%1: the newest %2 messages.").arg(order, shown) + notes);
    } else if (state.found > state.shown) {
        m_label->setText(tr("%1: the first %2 of %3 messages.").arg(order, shown, found) + notes);
    } else if (state.shown == 1) {
        m_label->setText(tr("%1: 1 message.").arg(order) + notes);
    } else {
        m_label->setText(tr("%1: %2 messages.").arg(order, shown) + notes);
    }
    // The two take each other's place, and the keyboard focus with it.
    const bool focused{m_stop->hasFocus() || m_refresh->hasFocus()};
    (state.reading ? m_stop : m_refresh)->show();
    show();
    if (focused) (state.reading ? m_stop : m_refresh)->setFocus();
    (state.reading ? m_refresh : m_stop)->hide();
}

QString FextSortBar::text() const
{
    return isHidden() ? QString{} : m_label->text();
}
