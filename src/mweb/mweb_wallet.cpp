#include <mweb/mweb_wallet.h>
#include <hash.h>
#include <wallet/wallet.h>
#include <wallet/coincontrol.h>
#include <util/bip32.h>

using namespace MWEB;

WalletTxInfo WalletTxInfo::SpendWithOwnHash(const mw::Hash& spent)
{
    WalletTxInfo info(spent);
    // The tag must never change: the hash is the key of the entry in the wallet file.
    info.hash = (TaggedHash("Ferrite MWEB spent output") << spent).GetSHA256();
    return info;
}

bool Wallet::UpgradeCoins()
{
    mw::Keychain::Ptr keychain = GetKeychain();
    if (!keychain || !keychain->HasSpendSecret()) {
        return false;
    }

    // Loop through transactions and try upgrading output coins
    for (const auto& entry : m_pWallet->mapWallet) {
        RewindOutputs(*entry.second.tx);
    }

    return true;
}

bool Wallet::AddSpendKey(mw::Coin& coin) const
{
    mw::Keychain::Ptr keychain = GetKeychain();
    if (keychain) {
        coin.spend_key = keychain->CalculateOutputKey(coin);
    }

    return coin.HasSpendKey();
}

bool Wallet::RemoveSpendKeys()
{
    AssertLockHeld(m_pWallet->cs_wallet);

    const LegacyScriptPubKeyMan* spk_man = m_pWallet->GetLegacyScriptPubKeyMan();
    const auto removable = [&](const mw::Coin& coin) {
        // The wallet can calculate the key again from the shared secret and the private key of the coin's address.
        return coin.HasSpendKey() && coin.HasSharedSecret() && coin.HasAddress() && spk_man && spk_man->HaveKey(coin.address->B().GetID());
    };

    std::vector<mw::Coin*> coins;
    for (auto& entry : m_coins) {
        if (removable(entry.second)) coins.push_back(&entry.second);
    }
    std::vector<CWalletTx*> receipts;
    for (auto& entry : m_pWallet->mapWallet) {
        const boost::optional<WalletTxInfo>& info = entry.second.mweb_wtx_info;
        if (info && info->received_coin && removable(*info->received_coin)) receipts.push_back(&entry.second);
    }
    if (coins.empty() && receipts.empty()) {
        return true;
    }

    // The file can be a copy that was made while a program had it open, without the log files. The database refuses to
    // change such a file until Flush() has taken the places in the log files out of it.
    m_pWallet->GetDatabase().Flush();

    // The file holds the keys until it is rewritten, also after they are out of the records.
    m_pWallet->UnsetWalletFlag(WALLET_FLAG_UNENCRYPTED_KEYS_REMOVED);
    WalletBatch batch(m_pWallet->GetDatabase());
    for (mw::Coin* coin : coins) {
        coin->spend_key = boost::none;
        if (!batch.WriteMWEBCoin(*coin)) return false;
    }
    for (CWalletTx* wtx : receipts) {
        wtx->mweb_wtx_info->received_coin->spend_key = boost::none;
        if (!batch.RemoveSpendKeyFromTx(wtx->GetHash())) return false;
    }

    return true;
}

bool Wallet::HasSpendKeys() const
{
    AssertLockHeld(m_pWallet->cs_wallet);

    for (const auto& entry : m_coins) {
        if (entry.second.HasSpendKey()) return true;
    }
    for (const auto& entry : m_pWallet->mapWallet) {
        const boost::optional<WalletTxInfo>& info = entry.second.mweb_wtx_info;
        if (info && info->received_coin && info->received_coin->HasSpendKey()) return true;
    }
    return false;
}

std::vector<mw::Coin> Wallet::RewindOutputs(const CTransaction& tx)
{
    std::vector<mw::Coin> coins;

    if (tx.HasMWEBTx()) {
        for (const Output& output : tx.mweb_tx.m_transaction->GetOutputs()) {
            mw::Coin mweb_coin;
            if (RewindOutput(output, mweb_coin)) {
                coins.push_back(mweb_coin);
            }
        }
    }

    return coins;
}

bool Wallet::RewindOutput(const Output& output, mw::Coin& coin)
{
    mw::Keychain::Ptr keychain = GetKeychain();

    if (GetCoin(output.GetOutputID(), coin) && coin.IsMine()) {
        // If the coin has the shared secret, it's fully rewound: that is what the wallet needs to spend it (see
        // AddSpendKey()).
        // If not, try rewinding further if we have the master spend key (i.e. wallet is unlocked).
        if (coin.HasSharedSecret() || !keychain || !keychain->HasSpendSecret()) {
            return true;
        }
    }

    if (!keychain || !keychain->RewindOutput(output, coin)) {
        return false;
    }

    mw::Coin& stored_coin = m_coins[coin.output_id];
    if (m_pWallet->IsCrypted()) {
        // If a key is stored, RemoveSpendKeys() removes it at the next load, which also rewrites the file. If the key only left
        // its record here, it could stay in a part of the file that is not in use.
        coin.spend_key = stored_coin.spend_key;
    }

    stored_coin = coin;
    // Coins are recognized while processing network data, one batch per coin,
    // so closing the batch must not force a database flush: anyone who can
    // relay a standard transaction to this wallet's addresses could otherwise
    // buy hundreds of synchronous disk syncs per transaction. The wallet's
    // periodic flush provides durability, as it does for the transaction
    // records written on the same code paths.
    WalletBatch(m_pWallet->GetDatabase(), /* _fFlushOnClose */ false).WriteMWEBCoin(coin);
    return true;
}

bool Wallet::IsChange(const StealthAddress& address) const
{
    StealthAddress change_addr;
    return GetStealthAddress(mw::CHANGE_INDEX, change_addr) && change_addr == address;
}

bool Wallet::GetStealthAddress(const mw::Coin& coin, StealthAddress& address) const
{
    if (coin.HasAddress()) {
        address = *coin.address;
        return true;
    }

    return GetStealthAddress(coin.address_index, address);
}

bool Wallet::GetStealthAddress(const uint32_t index, StealthAddress& address) const
{
    mw::Keychain::Ptr keychain = GetKeychain();
    if (!keychain || index == mw::UNKNOWN_INDEX || index == mw::CUSTOM_KEY) {
        return false;
    }

    if (keychain->GetSpendSecret().IsNull()) {
        return false;
    }

    address = keychain->GetStealthAddress(index);
    return true;
}

void Wallet::LoadToWallet(const mw::Coin& coin)
{
    m_coins[coin.output_id] = coin;
}

void Wallet::SaveToWallet(const std::vector<mw::Coin>& coins)
{
    WalletBatch batch(m_pWallet->GetDatabase());
    for (const mw::Coin& coin : coins) {
        m_coins[coin.output_id] = coin;
        batch.WriteMWEBCoin(coin);
    }
}

bool Wallet::GetCoin(const mw::Hash& output_id, mw::Coin& coin) const
{
    auto iter = m_coins.find(output_id);
    if (iter != m_coins.end()) {
        coin = iter->second;
        return true;
    }

    coin.Reset();
    return false;
}

mw::Keychain::Ptr Wallet::GetKeychain() const
{
    auto spk_man = m_pWallet->GetScriptPubKeyMan(OutputType::MWEB, false);
    return spk_man ? spk_man->GetMWEBKeychain() : nullptr;
}