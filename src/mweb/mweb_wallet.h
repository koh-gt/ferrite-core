#pragma once

#include <amount.h>
#include <key.h>
#include <mw/models/block/Block.h>
#include <mw/models/tx/Transaction.h>
#include <mw/models/wallet/Coin.h>
#include <mw/models/wallet/StealthAddress.h>
#include <mw/wallet/Keychain.h>
#include <streams.h>
#include <util/strencodings.h>
#include <boost/optional.hpp>
#include <boost/variant.hpp>
#include <map>
#include <set>

class CWallet;

namespace MWEB {

class Wallet
{
    CWallet* m_pWallet;
    std::map<mw::Hash, mw::Coin> m_coins;

public:
    Wallet(CWallet* pWallet)
        : m_pWallet(pWallet) {}

    bool IsChange(const StealthAddress& address) const;
    bool GetCoin(const mw::Hash& output_id, mw::Coin& coin) const;

    // Loops through the transactions in the wallet and attempts to fill
    // in missing information for mw::Coin's.
    // Intended to be called after unlocking an encrypted wallet.
    bool UpgradeCoins();

    // An encrypted wallet stores no private key in clear, and so it does not store the keys that spend its coins:
    // it calculates them when it needs them, which it can only while it is unlocked.
    // Adds the key to 'coin', which may be a copy. Returns false if the coin still has no key, as in a locked wallet.
    bool AddSpendKey(mw::Coin& coin) const;

    // Removes the spend keys from the stored coins of an encrypted wallet, except for a key that AddSpendKey() could
    // not calculate again. If there are any, the wallet first loses the flag WALLET_FLAG_UNENCRYPTED_KEYS_REMOVED.
    // Returns false if the file could not be written.
    bool RemoveSpendKeys();

    // Whether the wallet stores a spend key. If it is encrypted, that is one that RemoveSpendKeys() has to leave.
    bool HasSpendKeys() const;

    std::vector<mw::Coin> RewindOutputs(const CTransaction& tx);
    bool RewindOutput(const Output& output, mw::Coin& coin);

    bool GetStealthAddress(const mw::Coin& coin, StealthAddress& address) const;
    bool GetStealthAddress(const uint32_t index, StealthAddress& address) const;

    void LoadToWallet(const mw::Coin& coin);
    void SaveToWallet(const std::vector<mw::Coin>& coins);

private:
    mw::Keychain::Ptr GetKeychain() const;
};

struct WalletTxInfo
{
    // When connecting a block, if an output is found that belongs to us,
    // we check if we have a CWalletTx that created it.
    // If none is found, then we assume it is a newly received coin,
    // so we create an empty transaction and store the received coin here.
    boost::optional<mw::Coin> received_coin;

    // When connecting a block, if one of the wallet's coins is spent,
    // we check if we have a CWalletTx that spent it.
    // If none is found, then we assume it was spent by another wallet,
    // so we create an empty Transaction and store the spent hash here.
    boost::optional<mw::Hash> spent_input;

    // The hash that the wallet keeps the entry under: the output ID of the received coin or of the spent
    // input. Where the wallet already keeps the receipt of a coin under its output ID, the entry for the
    // spend of that coin has a hash of its own instead (see SpendWithOwnHash()).
    mutable uint256 hash;

    WalletTxInfo()
        : received_coin(boost::none), spent_input(boost::none), hash() { }
    WalletTxInfo(mw::Coin received)
        : received_coin(std::move(received)), spent_input(boost::none), hash(received_coin->output_id.vec()) {}
    WalletTxInfo(mw::Hash spent)
        : received_coin(boost::none), spent_input(std::move(spent)), hash(spent_input->vec()) {}

    // The entry for the spend of the output 'spent' under a hash that no output ID or transaction ID has.
    // The wallet file keeps such an entry in a record of its own type (see WalletBatch::WriteTx()).
    static WalletTxInfo SpendWithOwnHash(const mw::Hash& spent);

    bool HasOwnSpendHash() const { return spent_input && hash != uint256(spent_input->vec()); }

    SERIALIZE_METHODS(WalletTxInfo, obj)
    {
        bool received = !!obj.received_coin;
        READWRITE(received);

        if (received) {
            mw::Coin coin;
            SER_WRITE(obj, coin = *obj.received_coin);
            READWRITE(coin);
            SER_READ(obj, obj.hash = uint256(coin.output_id.vec()));
            SER_READ(obj, obj.received_coin = boost::make_optional<mw::Coin>(std::move(coin)));
        } else {
            mw::Hash output_id;
            SER_WRITE(obj, output_id = *obj.spent_input);
            READWRITE(output_id);
            SER_READ(obj, obj.hash = uint256(output_id.vec()));
            SER_READ(obj, obj.spent_input = boost::make_optional<mw::Hash>(std::move(output_id)));
        }
    }

    static WalletTxInfo FromHex(const std::string& str)
    {
        std::vector<uint8_t> bytes = ParseHex(str);
        CDataStream stream((const char*)bytes.data(), (const char*)bytes.data() + bytes.size(), SER_DISK, PROTOCOL_VERSION);

        WalletTxInfo wtx_info;
        stream >> wtx_info;
        return wtx_info;
    }

    std::string ToHex() const
    {
        CDataStream stream(SER_DISK, PROTOCOL_VERSION);
        stream << *this;
        return HexStr(std::vector<uint8_t>{stream.begin(), stream.end()});
    }

    const uint256& GetHash() const {
        return hash;
    }
};

} // namespace MWEB