#include <wallet/reserve.h>
#include <wallet/scriptpubkeyman.h>
#include <wallet/wallet.h>

bool ReserveDestination::GetReservedDestination(CTxDestination& dest, bool internal)
{
    m_untracked = false;
    m_spk_man = pwallet->GetScriptPubKeyMan(type, internal);
    if (!m_spk_man) {
        return false;
    }

    if (nIndex == -1) {
        m_spk_man->TopUp();

        CKeyPool keypool;
        int64_t reserved_index;
        if (!m_spk_man->GetReservedDestination(type, internal, address, reserved_index, keypool)) {
            return false;
        }
        nIndex = reserved_index;
        fInternal = keypool.fInternal;
        // A legacy watch-only pool stores public keys, but the wallet may watch just
        // one script for each key. Check the actual destination before keeping it.
        if (pwallet->IsWalletFlagSet(WALLET_FLAG_DISABLE_PRIVATE_KEYS) && pwallet->GetLegacyScriptPubKeyMan() &&
            type != OutputType::MWEB && pwallet->IsMine(address) == ISMINE_NO) {
            ReturnDestination();
            m_untracked = true;
            return false;
        }
    }
    dest = address;
    return true;
}

bilingual_str ReserveDestination::GetError() const
{
    if (!m_untracked) return _("Error: Keypool ran out, please call keypoolrefill first");
    return fInternal
        ? _("The watch-only wallet does not track this change address. Choose the change type imported for the next internal key.")
        : _("The watch-only wallet does not track this address. Choose the address type imported for the next receiving key.");
}

void ReserveDestination::KeepDestination()
{
    if (nIndex != -1) {
        m_spk_man->KeepDestination(nIndex, type);
    }
    nIndex = -1;
    address = CNoDestination();
}

void ReserveDestination::ReturnDestination()
{
    if (nIndex != -1) {
        KeyPurpose purpose = (type == OutputType::MWEB) ? KeyPurpose::MWEB : (fInternal ? KeyPurpose::INTERNAL : KeyPurpose::EXTERNAL);
        m_spk_man->ReturnDestination(nIndex, purpose, address);
    }
    nIndex = -1;
    address = CNoDestination();
}