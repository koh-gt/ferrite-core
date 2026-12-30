// Copyright (c) 2026 The Ferrite Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_QT_FEXT_FEXTTEXTS_H
#define BITCOIN_QT_FEXT_FEXTTEXTS_H

#include <interfaces/opreturn.h>
#include <opreturn/coverage.h>

#include <cstdint>

#include <QString>

/**
 * The program's own texts that more than one part of the FEXT tab shows: the text of a missing range of the history
 * (a gap row of the list and a line of the history dialog), sizes, counts of blocks, dates and the names of the
 * OP_RETURN index's states. Each is a translation (tr()) of a constant English text, with numbers filled in by one
 * QString::arg call; none holds a string from the index or from a message.
 *
 * Any thread may call them (they read the application's translators and the default locale).
 */
namespace fext {

//! Why a range of the history has no data: a reason of opreturn::GapReason, or the heights below the floor.
enum class GapKind {
    PENDING,    //!< not read yet
    PRUNED,     //!< its blocks were deleted before the index read them
    UNREADABLE, //!< its blocks could not be read
    SKIPPED,    //!< left for the next start
    TRIMMED,    //!< below the floor: removed to keep the index under its size limit
};

GapKind KindOf(opreturn::GapReason reason);

//! "History missing: blocks 12 to 19 (pruned before FEXT read them)", and the like for each kind.
QString GapText(GapKind kind, int32_t lo, int32_t hi);

//! A number with the separators of the locale: "1,234,567".
QString NumberText(int64_t number);

//! A fee rate given in atoms for 1,000 virtual bytes, as the number of atoms for one: "1.00", or "1.234" where it has a
//! third decimal.
QString RateNumberText(int64_t atoms_per_kvb);

//! "1 block" or "1,234 blocks".
QString BlocksText(uint64_t blocks);

/**
 * A size in bytes, in binary units, as the size of the index and its limit are given: "980 KiB", "412 MiB",
 * "1.5 GiB", "4.0 TiB". Rounded up, so that a size the user must make room for is never given as smaller than it
 * is, and then in the largest unit of which it is at least 1 ("1 MiB" for 1,048,575 bytes); MiB and smaller in
 * whole units, GiB and larger with one decimal.
 */
QString SizeText(uint64_t bytes);

//! A size limit in whole MiB, as the history dialog's box shows it: "1,848 MiB". Not SizeText: a limit is chosen in
//! MiB, and a question about it names the number the user chose, not one rounded up to a tenth of a GiB.
QString LimitText(int64_t mib);

//! The date of a block time (seconds since 1970) in the short format of the default locale, as NumberText's numbers.
QString DateText(int64_t time);

//! The state of the index as the history dialog names it, with the reason of a failure.
QString StateText(opreturn::State state, opreturn::FailReason reason);

//! The note under a switch whose option was set when the program started; `setting` is the option as the
//! program read it, its first name and value (fext::StartOptions).
QString ExplicitOptionNote(const QString& setting);

} // namespace fext

#endif // BITCOIN_QT_FEXT_FEXTTEXTS_H
