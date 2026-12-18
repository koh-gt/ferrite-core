// Copyright (c) 2026 The Ferrite Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <qt/fext/fexthistorydialog.h>

#include <opreturn/options.h>
#include <qt/fext/fexttexts.h>
#include <qt/fext/safeconnect.h>
#include <qt/forms/ui_fexthistorydialog.h>

#include <algorithm>
#include <limits>

#include <QCheckBox>
#include <QEvent>
#include <QLabel>
#include <QListWidget>
#include <QPushButton>
#include <QSignalBlocker>
#include <QSpinBox>

namespace {

using fext::GuardPlace;
using opreturn::State;

constexpr uint64_t MIB{uint64_t{1} << 20};

//! A size limit in whole MiB as the spin box can show it: rounded up, and at most the largest int.
int LimitMib(uint64_t bytes)
{
    const uint64_t mib{bytes / MIB + (bytes % MIB != 0)};
    return int(std::min<uint64_t>(mib, uint64_t(std::numeric_limits<int>::max())));
}

} // namespace

// The definition of the constant member, which may be used by reference (C++14 needs it).
constexpr int FextHistoryDialog::MAX_LISTED_RANGES;

FextHistoryDialog::FextHistoryDialog(QWidget* parent) : QDialog(parent), ui(new Ui::FextHistoryDialog)
{
    ui->setupUi(this);
    ui->sizeLimitHint->setText(tr("0 (no limit) or from %1 to %2 MiB").arg(fext::NumberText(opreturn::MIN_MAX_SIZE_MIB), fext::NumberText(opreturn::MAX_MAX_SIZE_MIB)));
    ui->sizeLimit->setRange(0, int(opreturn::MAX_MAX_SIZE_MIB));
    // The user's choices go to the page, which calls the index; the switches then wait for what the index reports.
    fext::SafeConnect(ui->recordSwitch, &QCheckBox::clicked, this, GuardPlace::PAGE, [this](bool checked) { Q_EMIT recordSwitched(checked); });
    fext::SafeConnect(ui->mempoolSwitch, &QCheckBox::clicked, this, GuardPlace::PAGE, [this](bool checked) { Q_EMIT mempoolSwitched(checked); });
    // With keyboard tracking off, a value counts when the user presses Enter, leaves the box or steps it.
    fext::SafeConnect(ui->sizeLimit, static_cast<void (QSpinBox::*)(int)>(&QSpinBox::valueChanged), this, GuardPlace::PAGE, [this](int mib) {
        if (mib != m_shown_limit_mib) Q_EMIT sizeLimitChosen(mib);
    });
    fext::SafeConnect(ui->rebuildButton, &QPushButton::clicked, this, GuardPlace::PAGE, [this](bool) { Q_EMIT rebuildRequested(); });
    fext::SafeConnect(ui->closeButton, &QPushButton::clicked, this, GuardPlace::PAGE, [this](bool) { close(); });
    // The box's focus policy (in the form) keeps the wheel from giving it the focus; this keeps the wheel from
    // stepping it without the focus, which a spin box otherwise does.
    ui->sizeLimit->installEventFilter(this);
    showFacts(m_facts);
}

bool FextHistoryDialog::eventFilter(QObject* watched, QEvent* event)
{
    return fext::Guard(GuardPlace::PAGE, false, [&] {
        if (watched == ui->sizeLimit && event->type() == QEvent::Wheel && !ui->sizeLimit->hasFocus()) {
            event->ignore();
            return true;
        }
        return QDialog::eventFilter(watched, event);
    });
}

FextHistoryDialog::~FextHistoryDialog()
{
    delete ui;
}

void FextHistoryDialog::showFacts(const Facts& facts)
{
    m_facts = facts;
    showState();
    showSwitches();
    showSizeLimit(false);
    if (m_facts.visibility != m_listed || !m_listed) showGaps();
}

void FextHistoryDialog::refuseSizeLimit()
{
    showSizeLimit(true);
}

void FextHistoryDialog::showState()
{
    const opreturn::RecordStatus& status{m_facts.status};
    // Until the page has the index, the index is being opened (as the page's banner says).
    const State state{m_facts.has_status ? status.state : State::OPENING};
    const opreturn::FailReason reason{m_facts.has_status ? status.reason : opreturn::FailReason::NONE};
    ui->stateValue->setText(fext::StateText(state, reason));
    if (state == State::OFF && status.size_bytes == 0) {
        // Only the record's worker measures its files: a record off since the start has files that nothing measured.
        ui->sizeValue->setText(tr("Not known while the record is off"));
    } else if (status.cap_bytes > 0) {
        ui->sizeValue->setText(tr("%1 of %2").arg(fext::SizeText(status.size_bytes), fext::SizeText(status.cap_bytes)));
    } else {
        ui->sizeValue->setText(tr("%1 (no limit)").arg(fext::SizeText(status.size_bytes)));
    }
    ui->messagesValue->setText(tr("%1 (in %2)").arg(fext::NumberText(int64_t(status.rows)), fext::BlocksText(status.blocks)));
    if (status.oldest_visible >= 0 && status.live_tip >= 0) {
        ui->historyValue->setText(tr("From block %1 (%2) to block %3").arg(fext::NumberText(status.oldest_visible),
                                                                          fext::DateText(status.oldest_visible_time), fext::NumberText(status.live_tip)));
    } else {
        ui->historyValue->setText(tr("No block read yet"));
    }
}

void FextHistoryDialog::showSwitches()
{
    const opreturn::RecordStatus& status{m_facts.status};
    // A switch the index would ignore is not offered: before init has loaded it (the node is not known yet) and
    // once it has stopped with the node. A failed record takes no switch either: Rebuild makes it again.
    const bool switches{m_facts.attached && status.node_known && status.state != State::STOPPED};
    ui->recordSwitch->setEnabled(switches && status.state != State::FAILED);
    ui->recordSwitch->setChecked(m_facts.record_kept);
    ui->mempoolSwitch->setEnabled(switches);
    ui->mempoolSwitch->setChecked(m_facts.mempool_on);
    ui->sizeLimit->setEnabled(switches);
    // Rebuild needs the record kept: while it is off, a rebuild would run it for this session against the stored
    // choice, and leave it off and stale at the next start.
    ui->rebuildButton->setEnabled(switches && status.state != State::OFF);

    // The notes under the switches whose option was set when the program started, under either of its names.
    const auto show_note = [&](QLabel* label, uint8_t bit, const QString& setting) {
        label->setVisible(status.explicit_options & bit);
        label->setText(fext::ExplicitOptionNote(setting));
    };
    show_note(ui->recordNote, opreturn::EXPLICIT_RECORD, m_facts.options.record_setting);
    show_note(ui->mempoolNote, opreturn::EXPLICIT_MEMPOOL, m_facts.options.mempool_setting);
    show_note(ui->sizeLimitNote, opreturn::EXPLICIT_MAXSIZE, m_facts.options.max_size_setting);
}

void FextHistoryDialog::showSizeLimit(bool force)
{
    const int limit_mib{LimitMib(m_facts.status.cap_bytes)};
    if (limit_mib == m_shown_limit_mib && !force) return;
    m_shown_limit_mib = limit_mib;
    // A pruned node's default limit can lie above what may be set: the box shows it all the same.
    const QSignalBlocker blocker{ui->sizeLimit};
    ui->sizeLimit->setMaximum(std::max(int(opreturn::MAX_MAX_SIZE_MIB), m_shown_limit_mib));
    ui->sizeLimit->setValue(m_shown_limit_mib);
}

void FextHistoryDialog::showGaps()
{
    m_listed = m_facts.visibility;
    ui->gapList->clear();
    const opreturn::VisibilityRef& visibility{m_facts.visibility};
    const size_t gaps{visibility && visibility->gaps ? visibility->gaps->size() : 0};
    const bool trimmed{visibility && visibility->floor > 0};
    const size_t ranges{gaps + (trimmed ? 1 : 0)};
    // The newest ranges first, from the end of the snapshot's list (at most MAX_LISTED_RANGES of up to
    // opreturn::MAX_GAP_RANGES): the cost does not grow with the list.
    int listed{0};
    for (size_t i = gaps; i > 0 && listed < MAX_LISTED_RANGES; --i, ++listed) {
        const opreturn::GapRange& gap{(*visibility->gaps)[i - 1]};
        ui->gapList->addItem(fext::GapText(fext::KindOf(gap.reason), gap.lo, gap.hi));
    }
    // The heights below the floor are the oldest.
    if (trimmed && listed < MAX_LISTED_RANGES) {
        ui->gapList->addItem(fext::GapText(fext::GapKind::TRIMMED, 0, visibility->floor - 1));
        ++listed;
    }
    if (ranges == 0) {
        ui->gapsMore->setText(tr("None"));
    } else if (ranges == size_t(listed) + 1) {
        ui->gapsMore->setText(tr("1 older range is not listed."));
    } else if (ranges > size_t(listed)) {
        ui->gapsMore->setText(tr("%1 older ranges are not listed.").arg(fext::NumberText(int64_t(ranges - listed))));
    } else {
        ui->gapsMore->clear();
    }
    ui->gapsMore->setVisible(!ui->gapsMore->text().isEmpty());
}
