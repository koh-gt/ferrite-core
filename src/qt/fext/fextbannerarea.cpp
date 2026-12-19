// Copyright (c) 2026 The Ferrite Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <qt/fext/fextbannerarea.h>

#include <opreturn/names.h>
#include <qt/fext/fextbanner.h>
#include <qt/fext/fexttexts.h>
#include <qt/fext/safeconnect.h>

#include <algorithm>
#include <limits>

#include <QCoreApplication>
#include <QLatin1String>
#include <QLocale>
#include <QPushButton>
#include <QVBoxLayout>

namespace fext {
namespace {

using opreturn::State;

size_t SlotOf(BannerId id)
{
    return size_t(id);
}

//! The banners' texts, in a translation context of their own, "FextBanners".
class FextBanners
{
    Q_DECLARE_TR_FUNCTIONS(FextBanners)

public:
    static QString Failed(opreturn::FailReason reason)
    {
        switch (reason) {
        case opreturn::FailReason::OPEN_FAILED:
            return tr("The FEXT record could not be opened. Your wallet is not affected.");
        case opreturn::FailReason::NEWER_FORMAT:
            return tr("The FEXT record was made by a newer version of this program.");
        case opreturn::FailReason::OTHER_CHAIN:
            return tr("The FEXT record belongs to another network.");
        case opreturn::FailReason::NONE:
        case opreturn::FailReason::WRITE_FAILED:
        case opreturn::FailReason::READ_FAILED:
        case opreturn::FailReason::INTERNAL:
            break;
        }
        return tr("The FEXT record stopped after an error. Messages already stored can still be read.");
    }

    //! While the list of unconfirmed messages is kept, they are what the list shows; while it is not, nothing.
    static QString Off(bool mempool_kept)
    {
        if (mempool_kept) return tr("The FEXT record is off. Only unconfirmed messages are shown.");
        return tr("The FEXT record is off. Turn it on to see messages from the blocks.");
    }

    static QString GuardCaught()
    {
        return tr("Something in the FEXT tab went wrong and was stopped; the tab goes on working. The debug log has a line about it. "
                  "Your wallet is not affected.");
    }

    static QString LowDisk(uint64_t needed_bytes)
    {
        return tr("Low disk space: FEXT has stopped recording new messages. It continues when %1 are free.").arg(SizeText(needed_bytes));
    }

    static QString Opening() { return tr("Opening the FEXT record…"); }

    static QString Backfilling(int32_t height, int32_t tip, uint64_t left)
    {
        return tr("Reading older blocks for messages: block %1 of %2 (%3 left). Older messages appear at the top.")
            .arg(NumberText(height), NumberText(tip), BlocksText(left));
    }

    static QString CatchingUp(uint64_t behind)
    {
        return tr("The node is still catching up (%1 behind). Messages appear as blocks arrive.").arg(BlocksText(behind));
    }

    static QString PrunedHistory(int32_t oldest, int64_t oldest_time)
    {
        return tr("Only recent history is available on this computer: messages from block %1 (%2) onward.")
            .arg(NumberText(oldest), DateText(oldest_time));
    }

    static QString BlocksOnly()
    {
        return tr("This node does not receive unconfirmed transactions (-blocksonly). Messages appear when they are mined.");
    }

    static QString Trimmed(int32_t floor, uint64_t cap_bytes)
    {
        return tr("Messages older than block %1 were removed to keep the FEXT record under %2.").arg(NumberText(floor), SizeText(cap_bytes));
    }

    //! `blocks_recorded`: the record runs or will run, so that a transaction left out appears once a block holds it;
    //! not while the record is off or has failed, and then the text does not say so.
    static QString UnconfirmedDropped(uint64_t dropped, bool blocks_recorded)
    {
        // The number is the only one the index has: the transactions the full list left out since it started, which
        // never goes down (MempoolSnapshot::dropped). A transaction can hold several messages, and one left out may
        // have been mined since: the text says so, and nothing about the messages missing now.
        if (dropped == 1) {
            if (!blocks_recorded) {
                return tr("Some unconfirmed messages are not shown: the list was full, and 1 transaction has been left out since the list started.");
            }
            return tr("Some unconfirmed messages are not shown: the list was full, and 1 transaction has been left out since the list started. "
                      "It appears once a block holds it.");
        }
        const QString number{NumberText(int64_t(std::min<uint64_t>(dropped, std::numeric_limits<int64_t>::max())))};
        if (!blocks_recorded) {
            return tr("Some unconfirmed messages are not shown: the list was full, and %1 transactions have been left out since the list started.")
                .arg(number);
        }
        return tr("Some unconfirmed messages are not shown: the list was full, and %1 transactions have been left out since the list started. "
                  "They appear once a block holds them.")
            .arg(number);
    }

    static QString ReindexSet()
    {
        return tr("%1 is set (in ferrite.conf or on the command line): the FEXT record is rebuilt at every start while it stays set.")
            .arg(QLatin1String(opreturn::OptionName(opreturn::Option::REINDEX)));
    }

    static QString ListsSetAside(const QStringList& names)
    {
        if (names.size() == 1) return tr("A list of hidden or muted messages could not be read and was set aside as %1. FEXT started without it.").arg(names.front());
        return tr("%1 lists of hidden or muted messages could not be read and were set aside as %2. FEXT started without them.")
            .arg(NumberText(names.size()), names.join(QStringLiteral(", ")));
    }

    static QString ListsLeft(const QStringList& names)
    {
        return tr("Hidden or muted lists could not be read, and could not be renamed (%1): FEXT started without them and does not change these files.")
            .arg(names.join(QStringLiteral(", ")));
    }

    static QString ListsNewer(const QStringList& names)
    {
        return tr("Hidden or muted lists made by a newer version are not used (%1): FEXT started without them and does not change these files.")
            .arg(names.join(QStringLiteral(", ")));
    }

    static QString ListsNotRegular(const QStringList& names)
    {
        return tr("Hidden or muted lists that are not regular files are not used (%1): FEXT started without them and does not change these files.")
            .arg(names.join(QStringLiteral(", ")));
    }

    static QString WhyHistoryMissing(const QString& prune_gb, const QString& lo, const QString& hi, const QString& chain_gb)
    {
        return tr("This node keeps only the newest blocks (pruning, %1 GB). FEXT can only read messages from blocks that are on this computer. "
                  "Blocks %2 to %3 had been deleted before FEXT read them. To get those messages, the node must download the whole chain "
                  "again (-reindex, about %4 GB of download), or you can read them on a node that does not prune.")
            .arg(prune_gb, lo, hi, chain_gb);
    }

    static QString WhyHistoryMissingManual(const QString& lo, const QString& hi, const QString& chain_gb)
    {
        return tr("This node keeps only the newest blocks (pruning). FEXT can only read messages from blocks that are on this computer. "
                  "Blocks %1 to %2 had been deleted before FEXT read them. To get those messages, the node must download the whole chain "
                  "again (-reindex, about %3 GB of download), or you can read them on a node that does not prune.")
            .arg(lo, hi, chain_gb);
    }
};

} // namespace

void AddSnapshotFacts(BannerFacts& facts, const opreturn::Visibility& visibility)
{
    facts.pending_heights = visibility.GapHeights(opreturn::GapReason::PENDING);
    facts.pruned_below_oldest = {0, -1};
    if (!visibility.gaps) return;
    const int32_t oldest{facts.status.oldest_visible};
    // The lowest such gap (the gaps are in height order). Not the hull of them all: a gap between two of them may
    // have another reason, and its blocks were not deleted.
    for (const opreturn::GapRange& gap : *visibility.gaps) {
        if (gap.reason != opreturn::GapReason::PRUNED || oldest < 0 || gap.hi >= oldest) continue;
        facts.pruned_below_oldest = {gap.lo, gap.hi};
        return;
    }
}

std::vector<BannerContent> DecideBanners(const BannerFacts& facts)
{
    const opreturn::RecordStatus& status{facts.status};
    const bool attached{facts.attached};
    std::vector<BannerContent> banners;
    // Each condition and the field its numbers come from; the list ends in the order of BannerId.
    if (attached && status.state == State::FAILED) banners.push_back({BannerId::RECORD_FAILED, FextBanners::Failed(status.reason)});
    // One fixed line, whatever was caught and wherever: what and where is in the debug log.
    if (facts.guard_caught) banners.push_back({BannerId::GUARD_CAUGHT, FextBanners::GuardCaught()});
    if (attached && status.state == State::PAUSED_LOW_DISK) banners.push_back({BannerId::LOW_DISK, FextBanners::LowDisk(status.disk_needed_bytes)});
    if (attached && status.state == State::OFF) banners.push_back({BannerId::RECORD_OFF, FextBanners::Off(facts.mempool_kept)});
    // Until the extension hands the page the index, and while the index opens.
    if (!attached || status.state == State::OPENING) banners.push_back({BannerId::OPENING, FextBanners::Opening()});
    if (attached && status.node_known && status.initial_download) {
        banners.push_back({BannerId::CATCHING_UP, FextBanners::CatchingUp(uint64_t(std::max<int64_t>(0, int64_t{status.header_tip} - status.node_tip)))});
    }
    if (attached && status.state == State::BACKFILLING && status.backfill_height >= 0) {
        banners.push_back({BannerId::BACKFILLING, FextBanners::Backfilling(status.backfill_height, status.live_tip, facts.pending_heights)});
    }
    // History is missing below the oldest visible block of a pruned node: blocks deleted before the index read
    // them, or heights removed for the size limit (the floor; no height below the floor is in a gap).
    const bool missing_below{facts.pruned_below_oldest.lo <= facts.pruned_below_oldest.hi || status.floor > 0};
    if (attached && status.pruned && status.oldest_visible >= 0 && missing_below) {
        banners.push_back({BannerId::PRUNED_HISTORY, FextBanners::PrunedHistory(status.oldest_visible, status.oldest_visible_time)});
    }
    // A limit removed after a trim leaves the floor where it was, but no limit to name.
    if (attached && status.floor > 0 && status.cap_bytes > 0) banners.push_back({BannerId::TRIMMED, FextBanners::Trimmed(status.floor, status.cap_bytes)});
    // The unconfirmed list does not depend on the record: it can be kept while the record is off or has failed, when
    // no block's messages appear.
    const bool blocks_recorded{!attached || (status.state != State::OFF && status.state != State::FAILED)};
    if (facts.unconfirmed_dropped > 0) {
        banners.push_back({BannerId::UNCONFIRMED_DROPPED, FextBanners::UnconfirmedDropped(facts.unconfirmed_dropped, blocks_recorded)});
    }
    if (facts.options.blocks_only) banners.push_back({BannerId::BLOCKS_ONLY, FextBanners::BlocksOnly()});
    if (facts.options.reindex && (status.explicit_options & opreturn::EXPLICIT_REINDEX)) banners.push_back({BannerId::REINDEX_SET, FextBanners::ReindexSet()});
    // The names are the program's own (a list's file name and the time it was set aside), never a message's. Every
    // list not used is named, each in the sentence of why.
    QStringList lists;
    if (!facts.lists_set_aside.isEmpty()) lists << FextBanners::ListsSetAside(facts.lists_set_aside);
    if (!facts.lists_left.isEmpty()) lists << FextBanners::ListsLeft(facts.lists_left);
    if (!facts.lists_newer.isEmpty()) lists << FextBanners::ListsNewer(facts.lists_newer);
    if (!facts.lists_not_regular.isEmpty()) lists << FextBanners::ListsNotRegular(facts.lists_not_regular);
    if (!lists.isEmpty()) banners.push_back({BannerId::LISTS_SET_ASIDE, lists.join(QLatin1Char(' '))});
    return banners;
}

QString WhyHistoryMissingText(uint64_t prune_target_bytes, opreturn::HeightRange missing, uint64_t chain_gb)
{
    const QString lo{NumberText(missing.lo)};
    const QString hi{NumberText(missing.hi)};
    const QString chain{NumberText(int64_t(std::min<uint64_t>(chain_gb, std::numeric_limits<int64_t>::max())))};
    // Manual pruning has no target.
    if (prune_target_bytes == std::numeric_limits<uint64_t>::max()) return FextBanners::WhyHistoryMissingManual(lo, hi, chain);
    // The target in decimal gigabytes, as the size of the chain is given, with one decimal.
    return FextBanners::WhyHistoryMissing(QLocale().toString(prune_target_bytes / 1e9, 'f', 1), lo, hi, chain);
}

} // namespace fext

using fext::BannerId;

FextBannerArea::FextBannerArea(QWidget* parent) : QWidget(parent), m_layout(new QVBoxLayout(this))
{
    m_layout->setContentsMargins(0, 0, 0, 0);
    m_layout->setSpacing(2);
    // Each banner's accessible name is the program's name for it, which its text then follows.
    makeBanner(BannerId::RECORD_OFF)->setAccessibleName(tr("The FEXT record is off"));
    QPushButton* const turn_on{banner(BannerId::RECORD_OFF)->addButton(tr("Turn on…"))};
    turn_on->setAccessibleName(tr("Turn the FEXT record on"));
    fext::SafeConnect(turn_on, &QPushButton::clicked, this, fext::GuardPlace::PAGE, [this](bool) { Q_EMIT historyClicked(); });

    makeBanner(BannerId::RECORD_FAILED)->setAccessibleName(tr("The FEXT record has stopped"));
    m_rebuild_button = banner(BannerId::RECORD_FAILED)->addButton(tr("Rebuild…"));
    m_rebuild_button->setAccessibleName(tr("Rebuild the FEXT record"));
    fext::SafeConnect(m_rebuild_button, &QPushButton::clicked, this, fext::GuardPlace::PAGE, [this](bool) { Q_EMIT rebuildClicked(); });
    QPushButton* const details{banner(BannerId::RECORD_FAILED)->addButton(tr("Details"))};
    details->setAccessibleName(tr("Details of the FEXT record"));
    fext::SafeConnect(details, &QPushButton::clicked, this, fext::GuardPlace::PAGE, [this](bool) { Q_EMIT historyClicked(); });

    makeBanner(BannerId::GUARD_CAUGHT)->setAccessibleName(tr("FEXT met an unexpected error"));
    makeBanner(BannerId::LOW_DISK)->setAccessibleName(tr("Low disk space"));
    makeBanner(BannerId::TRIMMED)->setAccessibleName(tr("Older messages removed"));
    for (const BannerId id : {BannerId::LOW_DISK, BannerId::TRIMMED}) {
        QPushButton* const history{banner(id)->addButton(tr("History on this computer…"))};
        history->setAccessibleName(tr("History on this computer"));
        fext::SafeConnect(history, &QPushButton::clicked, this, fext::GuardPlace::PAGE, [this](bool) { Q_EMIT historyClicked(); });
    }
    makeBanner(BannerId::OPENING)->setAccessibleName(tr("Opening the FEXT record"));
    makeBanner(BannerId::CATCHING_UP)->setAccessibleName(tr("The node is still catching up"));
    makeBanner(BannerId::BACKFILLING)->setAccessibleName(tr("Reading older blocks"));
    makeBanner(BannerId::PRUNED_HISTORY)->setAccessibleName(tr("Only recent history"));
    m_why_button = banner(BannerId::PRUNED_HISTORY)->addButton(tr("Why?"));
    m_why_button->setAccessibleName(tr("Why only recent history is available"));
    fext::SafeConnect(m_why_button, &QPushButton::clicked, this, fext::GuardPlace::PAGE, [this](bool) { Q_EMIT whyClicked(); });
    makeBanner(BannerId::UNCONFIRMED_DROPPED)->setAccessibleName(tr("Unconfirmed messages left out"));
    makeBanner(BannerId::BLOCKS_ONLY)->setAccessibleName(tr("Unconfirmed transactions not received"));
    makeBanner(BannerId::REINDEX_SET)->setAccessibleName(tr("The FEXT record is rebuilt at every start"));
    makeBanner(BannerId::LISTS_SET_ASIDE)->setAccessibleName(tr("Hidden and muted lists not used"));
    for (const BannerId id : {BannerId::GUARD_CAUGHT, BannerId::PRUNED_HISTORY, BannerId::TRIMMED, BannerId::UNCONFIRMED_DROPPED, BannerId::BLOCKS_ONLY,
                              BannerId::REINDEX_SET, BannerId::LISTS_SET_ASIDE}) {
        addCloseButton(id);
    }
}

FextBanner* FextBannerArea::makeBanner(BannerId id)
{
    // Of the banners only the failed record's shows the warning icon: the others tell a state, not a fault.
    FextBanner* const banner{new FextBanner(this, /*warning=*/id == BannerId::RECORD_FAILED)};
    banner->hide();
    m_slots[fext::SlotOf(id)].banner = banner;
    return banner;
}

void FextBannerArea::setRebuildEnabled(bool enabled)
{
    m_rebuild_button->setEnabled(enabled);
}

void FextBannerArea::setWhyShown(bool shown)
{
    m_why_button->setVisible(shown);
}

void FextBannerArea::addCloseButton(BannerId id)
{
    m_slots[fext::SlotOf(id)].closable = true;
    QPushButton* const close{m_slots[fext::SlotOf(id)].banner->addButton(tr("Close"))};
    close->setAccessibleName(tr("Close this banner"));
    fext::SafeConnect(close, &QPushButton::clicked, this, fext::GuardPlace::PAGE, [this, id](bool) {
        m_slots[fext::SlotOf(id)].closed = true;
        layOut();
    });
}

void FextBannerArea::setBanners(const std::vector<fext::BannerContent>& banners)
{
    ++m_updates;
    std::array<bool, fext::BANNER_COUNT> wanted{};
    for (const fext::BannerContent& content : banners) {
        Slot& slot{m_slots[fext::SlotOf(content.id)]};
        wanted[fext::SlotOf(content.id)] = true;
        if (!slot.wanted) slot.since = m_updates;
        // A label is set again only when its text changed.
        if (slot.banner->text() != content.text) slot.banner->setText(content.text);
    }
    for (size_t i = 0; i < fext::BANNER_COUNT; ++i) m_slots[i].wanted = wanted[i];
    layOut();
}

void FextBannerArea::layOut()
{
    std::vector<BannerId> order;
    for (size_t i = 0; i < fext::BANNER_COUNT; ++i) {
        if (m_slots[i].wanted && !m_slots[i].closed) order.push_back(BannerId(i));
    }
    // Newest on top; of those that came in one update, the more urgent (the lower BannerId) on top.
    std::stable_sort(order.begin(), order.end(), [this](BannerId a, BannerId b) { return m_slots[fext::SlotOf(a)].since > m_slots[fext::SlotOf(b)].since; });
    // At most MAX_SHOWN. A banner without Close keeps its place whatever came after it, since the user cannot close
    // it to make room (at most two of them apply at once: the index's state, and the node catching up); the places
    // that remain go to the newest of the others.
    if (order.size() > size_t(MAX_SHOWN)) {
        const size_t fixed{size_t(std::count_if(order.begin(), order.end(), [this](BannerId id) { return !m_slots[fext::SlotOf(id)].closable; }))};
        size_t room{fixed < size_t(MAX_SHOWN) ? size_t(MAX_SHOWN) - fixed : 0};
        std::vector<BannerId> kept;
        for (const BannerId id : order) {
            if (!m_slots[fext::SlotOf(id)].closable) {
                kept.push_back(id);
            } else if (room > 0) {
                kept.push_back(id);
                --room;
            }
        }
        order = std::move(kept);
    }
    if (order == m_shown) return;
    m_shown = order;
    // Only the banners shown are in the layout, in their order; the others are hidden children of the area.
    for (const Slot& slot : m_slots) {
        m_layout->removeWidget(slot.banner);
        slot.banner->hide();
    }
    for (const BannerId id : order) {
        FextBanner* const shown{banner(id)};
        m_layout->addWidget(shown);
        shown->show();
    }
}

std::vector<BannerId> FextBannerArea::shownBanners() const
{
    return m_shown;
}

FextBanner* FextBannerArea::banner(BannerId id) const
{
    return m_slots[fext::SlotOf(id)].banner;
}
