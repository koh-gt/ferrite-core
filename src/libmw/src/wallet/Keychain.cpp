#include <mw/wallet/Keychain.h>
#include <mw/crypto/Hasher.h>
#include <mw/crypto/SecretKeys.h>
#include <mw/exceptions/CryptoException.h>
#include <mw/models/tx/OutputMask.h>
#include <wallet/scriptpubkeyman.h>
#include <key_io.h>

MW_NAMESPACE

bool Keychain::RewindOutput(const Output& output, mw::Coin& coin) const
{
    if (!output.HasStandardFields()) {
        return false;
    }

    if (!output.Ko().IsValid() || !output.Ke().IsValid()) {
        return false;
    }

    try {
        assert(!GetScanSecret().IsNull());
        PublicKey shared_secret = output.Ke().Mul(GetScanSecret());
        uint8_t view_tag = Hashed(EHashTag::TAG, shared_secret)[0];
        if (view_tag != output.GetViewTag()) {
            return false;
        }

        SecretKey t = SecretKey::FromHash(Hashed(EHashTag::DERIVE, shared_secret));
        PublicKey B_i = output.Ko().Div(SecretKey::FromHash(Hashed(EHashTag::OUT_KEY, t)));

        // Check if B_i belongs to wallet
        StealthAddress address(B_i.Mul(m_scanSecret), B_i);
        auto pMetadata = m_spk_man.GetMetadata(address);
        if (!pMetadata) {
            return false;
        }

        // Calc blinding factor and unmask nonce and amount.
        OutputMask mask = OutputMask::FromShared(t);
        uint64_t value = mask.MaskValue(output.GetMaskedValue());
        BigInt<16> n = mask.MaskNonce(output.GetMaskedNonce());

        if (mask.SwitchCommit(value) != output.GetCommitment()) {
            return false;
        }

        // Calculate Carol's sending key 's' and check that s*B ?= Ke
        SecretKey s = SecretKey::FromHash(Hasher(EHashTag::SEND_KEY)
            .Append(address.A())
            .Append(address.B())
            .Append(value)
            .Append(n)
            .hash());
        if (output.Ke() != address.B().Mul(s)) {
            return false;
        }

        mw::Coin rewound_coin;

        // v0.21.2 incorrectly generated MWEB keys from the pre-split keypool for upgraded wallets.
        // These keys will not have an mweb_index, so we set the address_index as CUSTOM_KEY.
        rewound_coin.address_index = pMetadata->mweb_index.get_value_or(CUSTOM_KEY);
        rewound_coin.blind = boost::make_optional(mask.GetRawBlind());
        rewound_coin.amount = value;
        rewound_coin.output_id = output.GetOutputID();
        rewound_coin.address = address;
        rewound_coin.shared_secret = boost::make_optional(std::move(t));
        rewound_coin.spend_key = CalculateOutputKey(rewound_coin);

        coin = std::move(rewound_coin);
        return true;
    } catch (const CryptoException&) {
        return false;
    }
}

boost::optional<SecretKey> Keychain::CalculateOutputKey(const mw::Coin& coin) const
{
    auto derive_output_key = [](const SecretKey& spend_key, const SecretKey& shared_secret) -> SecretKey {
        return SecretKeys::From(spend_key)
            .Mul(SecretKey::FromHash(Hashed(EHashTag::OUT_KEY, shared_secret)))
            .Total();
    };

    // The private key of the coin's address, which the wallet stores like any other private key. It comes first
    // because it fits the coin in every case. The address index does not: the keychain of a new HD seed gives other
    // keys for the same indices, and an address whose key is not from an MWEB keychain (CUSTOM_KEY) has no index.
    CKey key;
    if (coin.HasSharedSecret() && coin.HasAddress() && m_spk_man.GetKey(coin.address->B().GetID(), key)) {
        return derive_output_key(SecretKey(key.begin()), *coin.shared_secret);
    }

    // The key that the wallet stored with the coin.
    if (coin.HasSpendKey()) {
        return coin.spend_key;
    }

    // Watch-only or locked wallets will not have the spend secret.
    if (!HasSpendSecret() || !coin.HasSharedSecret() || !coin.IsMine() || coin.address_index == CUSTOM_KEY) {
        return boost::none;
    }

    return derive_output_key(GetSpendKey(coin.address_index), *coin.shared_secret);
}

StealthAddress Keychain::GetStealthAddress(const uint32_t index) const
{
    assert(!m_spendSecret.IsNull());

    PublicKey Bi = PublicKey::From(GetSpendKey(index));
    PublicKey Ai = Bi.Mul(m_scanSecret);

    return StealthAddress(Ai, Bi);
}

SecretKey Keychain::GetSpendKey(const uint32_t index) const
{
    assert(!m_spendSecret.IsNull());

    SecretKey mi = SecretKey::FromHash(Hasher(EHashTag::ADDRESS)
        .Append<uint32_t>(index)
        .Append(m_scanSecret)
        .hash());

    return SecretKeys::From(m_spendSecret).Add(mi).Total();
}

END_NAMESPACE
