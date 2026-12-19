// Copyright (c) 2026 The Ferrite Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <qt/fext/fextunits.h>

#include <qt/bitcoinunits.h>

namespace fext {

int DefaultUnit()
{
    return BitcoinUnits::BTC;
}

std::function<QString(CAmount)> AmountFormatter(int unit)
{
    return [unit](CAmount amount) { return BitcoinUnits::formatWithUnit(unit, amount); };
}

} // namespace fext
