// Copyright (c) 2011-2019 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#ifdef HAVE_CONFIG_H
#include <config/bitcoin-config.h>
#endif

#include <qt/walletmodeltransaction.h>

#include <policy/policy.h>

WalletModelTransaction::WalletModelTransaction(const QList<SendCoinsRecipient> &_recipients) :
    recipients(_recipients),
    fee(0)
{
}

QList<SendCoinsRecipient> WalletModelTransaction::getRecipients() const
{
    return recipients;
}

CTransactionRef& WalletModelTransaction::getWtx()
{
    return wtx;
}

unsigned int WalletModelTransaction::getTransactionSize()
{
    return wtx ? GetVirtualTransactionSize(*wtx) : 0;
}

CAmount WalletModelTransaction::getTransactionFee() const
{
    return fee;
}

void WalletModelTransaction::setTransactionFee(const CAmount& newFee)
{
    fee = newFee;
}

// With "Subtract fee from amount" the recipients get less than the user typed. This sets the amount of each recipient to
// what the transaction pays it, so that the user is asked to confirm the amounts that are sent.
//
// The outputs that pay the recipients are in the order of the recipients. Two kinds of outputs pay none of them:
// - The change. In the transparent part it is the output at nChangePosRet, where the wallet says that it put it (-1 for
//   none). interfaces::Wallet::isChange() cannot tell here: it takes for change every output to an address of the wallet
//   that is not in its address book. That misses a change address that the user chose, and it takes a payment to an own
//   address without an entry in the address book for change. In the MWEB part the wallet knows its change by the key.
// - The pegin output, which moves the transparent inputs into the MWEB, where the recipient or the kernel gets them.
// A pegout pays its recipients from its kernel.
void WalletModelTransaction::reassignAmounts(interfaces::Wallet& wallet, int nChangePosRet)
{
    std::vector<CAmount> paid;
    // The transparent outputs come first, so an index below their number is their index in the transaction.
    const std::vector<CTxOutput> outputs = wtx->GetOutputs();
    for (size_t i = 0; i < outputs.size(); ++i) {
        const CTxOutput& output = outputs[i];
        const bool change = output.IsMWEB() ? wallet.isChange(output) : static_cast<int>(i) == nChangePosRet;
        const bool pegin = !output.IsMWEB() && output.GetScriptPubKey().IsMWEBPegin();
        if (!change && !pegin) paid.push_back(wallet.getValue(output));
    }
    for (const PegOutCoin& pegout : wtx->mweb_tx.GetPegOuts()) {
        paid.push_back(pegout.GetAmount());
    }

    for (size_t i = 0; i < paid.size() && static_cast<int>(i) < recipients.size(); ++i) {
        recipients[i].amount = paid[i];
    }
}

CAmount WalletModelTransaction::getTotalTransactionAmount() const
{
    CAmount totalTransactionAmount = 0;
    for (const SendCoinsRecipient &rcp : recipients)
    {
        totalTransactionAmount += rcp.amount;
    }
    return totalTransactionAmount;
}
