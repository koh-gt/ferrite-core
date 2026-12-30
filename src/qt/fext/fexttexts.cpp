// Copyright (c) 2026 The Ferrite Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <qt/fext/fexttexts.h>

#include <QCoreApplication>
#include <QDate>
#include <QDateTime>
#include <QLocale>

namespace fext {
namespace {

//! The texts' translation context, "FextTexts".
class FextTexts
{
    Q_DECLARE_TR_FUNCTIONS(FextTexts)

public:
    static QString Gap(GapKind kind, const QString& lo, const QString& hi)
    {
        switch (kind) {
        case GapKind::PENDING:
            return tr("History not read yet: blocks %1 to %2").arg(lo, hi);
        case GapKind::SKIPPED:
            return tr("History not read in this session: blocks %1 to %2 (tried again at the next start)").arg(lo, hi);
        case GapKind::PRUNED:
            return tr("History missing: blocks %1 to %2 (pruned before FEXT read them)").arg(lo, hi);
        case GapKind::UNREADABLE:
            return tr("History missing: blocks %1 to %2 (could not be read; tried again at the next start)").arg(lo, hi);
        case GapKind::TRIMMED:
            return tr("History missing: blocks %1 to %2 (removed to stay under the size limit)").arg(lo, hi);
        }
        return {};
    }

    static QString Blocks(uint64_t blocks)
    {
        return blocks == 1 ? tr("1 block") : tr("%1 blocks").arg(QLocale().toString(qulonglong(blocks)));
    }

    //! A size in a unit, `number` already formatted.
    static QString Size(const QString& number, int unit)
    {
        switch (unit) {
        case 0:
            return tr("%1 B").arg(number);
        case 1:
            return tr("%1 KiB").arg(number);
        case 2:
            return tr("%1 MiB").arg(number);
        case 3:
            return tr("%1 GiB").arg(number);
        }
        return tr("%1 TiB").arg(number);
    }

    static QString State(opreturn::State state, opreturn::FailReason reason)
    {
        switch (state) {
        case opreturn::State::OFF:
            return tr("Off");
        case opreturn::State::OPENING:
            return tr("Opening");
        case opreturn::State::RUNNING:
            return tr("Up to date with the node");
        case opreturn::State::BACKFILLING:
            return tr("Reading older blocks");
        case opreturn::State::PAUSED_LOW_DISK:
            return tr("Paused: not enough disk space");
        case opreturn::State::STOPPING:
            return tr("Stopping");
        case opreturn::State::STOPPED:
            return tr("Stopped");
        case opreturn::State::FAILED:
            break;
        }
        switch (reason) {
        case opreturn::FailReason::OPEN_FAILED:
            return tr("Failed: it could not be opened");
        case opreturn::FailReason::NEWER_FORMAT:
            return tr("Failed: it was made by a newer version of this program");
        case opreturn::FailReason::OTHER_CHAIN:
            return tr("Failed: it belongs to another network");
        case opreturn::FailReason::WRITE_FAILED:
            return tr("Failed: it could not be written");
        case opreturn::FailReason::READ_FAILED:
            return tr("Failed: it could not be read");
        case opreturn::FailReason::NONE:
        case opreturn::FailReason::INTERNAL:
            break;
        }
        return tr("Failed after an error");
    }

    static QString ExplicitOption(const QString& setting)
    {
        return tr("Set by %1 (in ferrite.conf or on the command line). Your choice here lasts until the program restarts.").arg(setting);
    }
};

//! The binary units of SizeText, each 1,024 times the one before: B, KiB, MiB, GiB, TiB.
constexpr int LAST_UNIT{4};
//! The unit of a size limit: MiB.
constexpr int MIB_UNIT{2};
//! From this unit on, sizes have one decimal (GiB).
constexpr int FIRST_DECIMAL_UNIT{3};

//! The size in whole units of `unit_bytes`, rounded up.
uint64_t WholeUnitsUp(uint64_t bytes, uint64_t unit_bytes)
{
    return bytes / unit_bytes + (bytes % unit_bytes != 0);
}

//! The size in tenths of `unit_bytes` (a decimal unit: at least a GiB), rounded up. The rest is below the unit (at
//! most 2^40 bytes), so ten times it fits, and so does ten times the whole units.
uint64_t TenthsUp(uint64_t bytes, uint64_t unit_bytes)
{
    const uint64_t rest{bytes % unit_bytes};
    return bytes / unit_bytes * 10 + (rest * 10 + unit_bytes - 1) / unit_bytes;
}

} // namespace

GapKind KindOf(opreturn::GapReason reason)
{
    switch (reason) {
    case opreturn::GapReason::PENDING:
        return GapKind::PENDING;
    case opreturn::GapReason::PRUNED:
        return GapKind::PRUNED;
    case opreturn::GapReason::UNREADABLE:
        return GapKind::UNREADABLE;
    case opreturn::GapReason::SKIPPED:
        return GapKind::SKIPPED;
    }
    return GapKind::PENDING;
}

QString GapText(GapKind kind, int32_t lo, int32_t hi)
{
    return FextTexts::Gap(kind, NumberText(lo), NumberText(hi));
}

QString NumberText(int64_t number)
{
    return QLocale().toString(qlonglong(number));
}

QString RateNumberText(int64_t atoms_per_kvb)
{
    return QLocale().toString(double(atoms_per_kvb) / 1000, 'f', atoms_per_kvb % 10 == 0 ? 2 : 3);
}

QString BlocksText(uint64_t blocks)
{
    return FextTexts::Blocks(blocks);
}

QString SizeText(uint64_t bytes)
{
    // The unit is chosen after rounding: the size goes up a unit while, rounded up as that unit shows it, it would be
    // 1,024 or more of it, but no further than TiB. So a size just below a unit is "1 MiB" or "1.0 GiB", not
    // "1,024 KiB" or "1,024 MiB".
    int unit{0};
    uint64_t unit_bytes{1};
    const auto too_large = [&] { return unit < FIRST_DECIMAL_UNIT ? WholeUnitsUp(bytes, unit_bytes) >= 1024 : TenthsUp(bytes, unit_bytes) >= 10240; };
    while (unit < LAST_UNIT && too_large()) {
        unit_bytes *= 1024;
        ++unit;
    }
    if (unit < FIRST_DECIMAL_UNIT) return FextTexts::Size(QLocale().toString(qulonglong(WholeUnitsUp(bytes, unit_bytes))), unit);
    return FextTexts::Size(QLocale().toString(TenthsUp(bytes, unit_bytes) / 10.0, 'f', 1), unit);
}

QString LimitText(int64_t mib)
{
    return FextTexts::Size(NumberText(mib), MIB_UNIT);
}

QString DateText(int64_t time)
{
    // The default locale, as every number of the tab: the program's language, not the system's.
    return QLocale().toString(QDateTime::fromMSecsSinceEpoch(time * 1000).date(), QLocale::ShortFormat);
}

QString StateText(opreturn::State state, opreturn::FailReason reason)
{
    return FextTexts::State(state, reason);
}

QString ExplicitOptionNote(const QString& setting)
{
    return FextTexts::ExplicitOption(setting);
}

} // namespace fext
