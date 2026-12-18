// Copyright (c) 2026 The Ferrite Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_QT_FEXT_FEXTBANNERAREA_H
#define BITCOIN_QT_FEXT_FEXTBANNERAREA_H

#include <interfaces/opreturn.h>
#include <opreturn/coverage.h>
#include <qt/fext/fextsettings.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <vector>

#include <QString>
#include <QStringList>
#include <QWidget>

class FextBanner;

QT_BEGIN_NAMESPACE
class QPushButton;
class QVBoxLayout;
QT_END_NAMESPACE

/**
 * The banners above the FEXT list: the one place where the page decides which banners show, with which texts, and
 * in which order.
 *
 * DecideBanners() turns what the page knows (BannerFacts: the index's status, a few facts of its current snapshot,
 * asked together, and of the list of unconfirmed outputs, and the options the program was started with) into the
 * banners that apply, each with its text and its numbers filled in. It is a function of its facts alone, so the
 * banners follow the index's state and not the order in which notifications came; every number comes from the
 * field the banner names below. The texts are the program's own (tr()), never a string from the index or from a
 * message.
 *
 *   RECORD_OFF           the index is off                     - (one of two texts: whether the  Turn on…
 *                                                             unconfirmed list is kept)
 *   RECORD_FAILED        the index has failed                 its FailReason                    Rebuild…, Details
 *   GUARD_CAUGHT         a guard of the tab caught an         - (one fixed line; safeconnect.h) Close
 *                        exception
 *   LOW_DISK             paused for low disk space            disk_needed_bytes                 History…
 *   OPENING              no index yet, or it opens            -                                 -
 *   BACKFILLING          reading older blocks                 backfill_height, live_tip,        -
 *                                                             GapHeights(PENDING)
 *   CATCHING_UP          the node is in its initial download  header_tip - node_tip             -
 *   PRUNED_HISTORY       a pruned node misses older history   oldest_visible and its time (a    Why?, Close
 *                                                             PRUNED gap or a floor below it)
 *   BLOCKS_ONLY          -blocksonly                          -                                 Close
 *   TRIMMED              older history removed for the size   floor, cap_bytes                  History…, Close
 *                        limit
 *   UNCONFIRMED_DROPPED  the unconfirmed list was full        MempoolSnapshot::dropped          Close
 *   REINDEX_SET          the index is rebuilt at every start  (its option, under either name)   Close
 *   LISTS_SET_ASIDE      a hidden or muted list is not used:  the names of the files, by why   Close
 *                        damaged and set aside, or left as    (the program's own names)
 *                        it is (fextmoderation.h)
 *
 * (History… is the button "History on this computer…".)
 *
 * FextBannerArea shows them: newest on top, at most MAX_SHOWN at once (banners that came in the same update are
 * ordered by BannerId, the more urgent on top), so that a banner that has stood for a while keeps its place while its
 * numbers change. A banner without Close (RECORD_OFF, RECORD_FAILED, LOW_DISK, OPENING, BACKFILLING, CATCHING_UP)
 * is always among them, as the user cannot close it to make room; the places that remain go to the banners that came
 * last. A banner with Close is closed for the session: it stays hidden while the page lives, whatever its numbers
 * do. A banner's label is set again only when its text changed, and the banners are laid out again only when which
 * ones show, or their order, changed: notifications, which come up to four times a second, change nothing on the
 * screen but numbers.
 *
 * GUI thread only. Costs per update: one pass over the banners (BANNER_COUNT).
 */
namespace fext {

//! The banners, in the order used for banners that come in the same update: the more urgent first.
enum class BannerId : uint8_t {
    RECORD_FAILED,       //!< the index has failed
    GUARD_CAUGHT,        //!< the tab's code met an unexpected error, which a guard caught (safeconnect.h)
    LOW_DISK,            //!< paused for low disk space
    RECORD_OFF,          //!< the index is off
    OPENING,             //!< the page has no index yet, or it opens
    CATCHING_UP,         //!< the node is in its initial download
    BACKFILLING,         //!< reading older blocks
    PRUNED_HISTORY,      //!< a pruned node misses older history
    TRIMMED,             //!< older history removed for the size limit
    UNCONFIRMED_DROPPED, //!< the unconfirmed list was full
    BLOCKS_ONLY,         //!< -blocksonly
    REINDEX_SET,         //!< the index is rebuilt at every start
    LISTS_SET_ASIDE,     //!< a hidden or muted list is not used: set aside, or left as it is
};
static constexpr size_t BANNER_COUNT{13};

//! What the banners are decided from.
struct BannerFacts {
    //! The page has the index (it has been handed it and has not let go of it).
    bool attached{false};
    //! The index's status, asked right before the snapshot that the facts below come from.
    opreturn::RecordStatus status;
    //! The heights still to read, Visibility::GapHeights(GapReason::PENDING) of the index's current snapshot.
    uint64_t pending_heights{0};
    //! The lowest of the snapshot's PRUNED gaps below its oldest visible height (Why? names its blocks); lo above
    //! hi: none.
    opreturn::HeightRange pruned_below_oldest{0, -1};
    //! MempoolSnapshot::dropped of the list of unconfirmed outputs; 0 while the list is off.
    uint64_t unconfirmed_dropped{0};
    //! The list of unconfirmed outputs is kept (the index gives a snapshot of it).
    bool mempool_kept{false};
    //! The options the program was started with.
    StartOptions options;
    //! A guard of the tab caught an exception since the page was made (fext::GuardCatches()).
    bool guard_caught{false};
    //! The files of the hidden and muted lists that are not used: the names the damaged ones were set aside as, and
    //! the names of those left as they are: damaged but not renamed, made by a newer version, not regular files.
    QStringList lists_set_aside;
    QStringList lists_left;
    QStringList lists_newer;
    QStringList lists_not_regular;
};

//! Fills pending_heights and pruned_below_oldest from a snapshot. One pass over its gaps (at most MAX_GAP_RANGES).
void AddSnapshotFacts(BannerFacts& facts, const opreturn::Visibility& visibility);

//! A banner that applies: which, and its text.
struct BannerContent {
    BannerId id;
    QString text;
};

//! The banners that the facts call for, in the order of BannerId, each with its text.
std::vector<BannerContent> DecideBanners(const BannerFacts& facts);

/**
 * The box of PRUNED_HISTORY's Why?: why a pruned node misses older history, and what would bring it back.
 * `prune_target_bytes` is the node's prune target (the largest uint64_t with manual pruning), `missing` the range of
 * blocks deleted before the index read them, `chain_gb` the size of the whole chain to download, in GB.
 */
QString WhyHistoryMissingText(uint64_t prune_target_bytes, opreturn::HeightRange missing, uint64_t chain_gb);

} // namespace fext

/**
 * The area of the banners; see the top of this file. It owns one FextBanner per BannerId, made at once and hidden
 * while it does not apply, and passes their buttons' clicks on as signals; Close is its own.
 */
class FextBannerArea : public QWidget
{
    Q_OBJECT

public:
    //! The most banners shown at once.
    static constexpr int MAX_SHOWN{3};

    explicit FextBannerArea(QWidget* parent = nullptr);

    //! Shows the banners that apply now (DecideBanners), as the top of this file says.
    void setBanners(const std::vector<fext::BannerContent>& banners);
    //! Whether Rebuild… of RECORD_FAILED may be pressed: only while the index acts on it.
    void setRebuildEnabled(bool enabled);
    //! Whether PRUNED_HISTORY offers Why?: only when blocks were deleted before the index read them.
    void setWhyShown(bool shown);

    //! For tests: the banners shown, top to bottom, and the widget of a banner.
    std::vector<fext::BannerId> shownBanners() const;
    FextBanner* banner(fext::BannerId id) const;

Q_SIGNALS:
    //! Turn on…, Details and History on this computer… (RECORD_OFF, RECORD_FAILED, LOW_DISK, TRIMMED): the
    //! history dialog.
    void historyClicked();
    //! Rebuild… (RECORD_FAILED): the page asks the user to confirm.
    void rebuildClicked();
    //! Why? (PRUNED_HISTORY).
    void whyClicked();

private:
    //! What the area knows of each banner.
    struct Slot {
        FextBanner* banner{nullptr};
        bool wanted{false};    //!< it applies now
        bool closed{false};    //!< the user closed it for the session
        bool closable{false};  //!< it has a Close button
        uint64_t since{0};     //!< when it began to apply (the area's count of updates), for the order
    };

    FextBanner* makeBanner(fext::BannerId id);
    void addCloseButton(fext::BannerId id);
    //! Shows the banners that apply and are not closed, newest on top: those without Close, and the newest of the
    //! others, MAX_SHOWN in all.
    void layOut();

    QVBoxLayout* m_layout;
    QPushButton* m_rebuild_button{nullptr};
    QPushButton* m_why_button{nullptr};
    std::array<Slot, fext::BANNER_COUNT> m_slots;
    //! The banners shown, top to bottom, as last laid out.
    std::vector<fext::BannerId> m_shown;
    uint64_t m_updates{0};
};

#endif // BITCOIN_QT_FEXT_FEXTBANNERAREA_H
