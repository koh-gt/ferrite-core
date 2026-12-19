// Copyright (c) 2026 The Ferrite Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_QT_FEXT_FEXTUNITS_H
#define BITCOIN_QT_FEXT_FEXTUNITS_H

#include <amount.h>

#include <functional>

#include <QString>

/**
 * Amounts in the FEXT tab, written as the rest of the GUI writes them. The plain GUI's unit code
 * (qt/bitcoinunits.h) does not compile under the FEXT tab's strict string rules, so this file, in qt/libfext_qt.a,
 * is the one place that uses it, and hands the tab a function. GUI thread only.
 */
namespace fext {

//! The unit used while no wallet is loaded (BitcoinUnits::Unit).
int DefaultUnit();

//! Writes an amount in `unit` (a BitcoinUnits::Unit) with the unit's name.
std::function<QString(CAmount)> AmountFormatter(int unit);

} // namespace fext

#endif // BITCOIN_QT_FEXT_FEXTUNITS_H
