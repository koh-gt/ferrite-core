// Copyright (c) 2026 The Ferrite Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <clientversion.h>
#include <fs.h>
#include <interfaces/chain.h>
#include <key.h>
#include <mw/models/tx/Output.h>
#include <mw/models/tx/Transaction.h>
#include <mw/models/wallet/Coin.h>
#include <mw/wallet/Keychain.h>
#include <mweb/mweb_wallet.h>
#include <script/standard.h>
#include <test/util/logging.h>
#include <test/util/setup_common.h>
#include <util/strencodings.h>
#include <util/translation.h>
#include <validation.h>
#include <validationinterface.h>
#include <wallet/coincontrol.h>
#include <wallet/scriptpubkeyman.h>
#include <wallet/wallet.h>
#include <wallet/walletdb.h>

#include <boost/test/unit_test.hpp>

#include <iterator>
#include <map>
#include <memory>
#include <string>
#include <vector>

// The private keys in the file of an encrypted wallet. A wallet that is not encrypted stores the key that spends an MWEB
// coin with the coin. An encrypted wallet does not: it calculates the key from the private key of the coin's address when
// it needs it. Nothing else in its file holds a private key that is not encrypted.
namespace {

const SecureString PASSPHRASE{"passphrase"};
//! The start of a private key that is not encrypted, as a wallet stores it (see CKey::GetPrivKey()).
const std::string UNENCRYPTED_KEY{"\x30\x81\xd3\x02\x01\x01\x04\x20", 8};

using Records = std::map<std::string, std::string>;

//! A wallet in a file, as the tests look into that file.
struct SpendKeyTestingSetup : public TestChain100Setup {
    const fs::path m_directory = GetDataDir() / "spendkeys";
    std::unique_ptr<interfaces::Chain> m_chain = interfaces::MakeChain(m_node);
    std::shared_ptr<CWallet> m_wallet;

    SpendKeyTestingSetup() { Load(); }
    ~SpendKeyTestingSetup() { if (m_wallet) Unload(); }

    std::unique_ptr<WalletDatabase> OpenDatabase() const
    {
        DatabaseOptions options;
        DatabaseStatus status;
        bilingual_str error;
        std::unique_ptr<WalletDatabase> database = MakeWalletDatabase(m_directory.string(), options, status, error);
        BOOST_REQUIRE_MESSAGE(database, error.original);
        return database;
    }

    //! Load the wallet, and return whether it rewrote its file.
    bool Load()
    {
        bool rewritten{false};
        DebugLogHelper log_line("Rewrote the file of the encrypted wallet", [&rewritten](const std::string* line) {
            rewritten = rewritten || line != nullptr;
            return false;
        });
        bilingual_str error;
        std::vector<bilingual_str> warnings;
        m_wallet = CWallet::Create(*m_chain, m_directory.string(), OpenDatabase(), /* wallet_creation_flags */ 0, error, warnings);
        BOOST_REQUIRE_MESSAGE(m_wallet, error.original);
        const bilingual_str warning = m_wallet->GetUnencryptedKeysWarning();
        BOOST_CHECK(warning.empty() || (!warnings.empty() && warnings.back().original == warning.original));
        m_wallet->postInitProcess();
        return rewritten;
    }

    void Unload()
    {
        SyncWithValidationInterfaceQueue();
        m_wallet->m_chain_notifications_handler.reset();
        UnloadWallet(std::move(m_wallet));
        m_wallet.reset();
    }

    //! Put directories in the way, so that the wallet file cannot be rewritten, or remove them.
    void BlockRewrite(bool block) const
    {
        for (int i = 1; i <= 100; ++i) {
            const fs::path directory = m_directory / strprintf("wallet.dat.rewrite-%d", i);
            BOOST_REQUIRE(block ? fs::create_directory(directory) : fs::remove(directory));
        }
    }

    //! Whether the wallet says that its file holds keys that had to stay.
    bool WarnsOfKeysThatStay() const
    {
        const std::string warning = m_wallet->GetUnencryptedKeysWarning().original;
        return warning.find("holds private keys of MWEB coins that are not encrypted") != std::string::npos;
    }

    //! Every record of the wallet file. The wallet must not be loaded.
    Records ReadRecords() const
    {
        Records records;
        std::unique_ptr<WalletDatabase> database = OpenDatabase();
        std::unique_ptr<DatabaseBatch> batch = database->MakeBatch();
        BOOST_REQUIRE(batch->StartCursor());
        while (true) {
            CDataStream key(SER_DISK, CLIENT_VERSION), value(SER_DISK, CLIENT_VERSION);
            bool complete;
            const bool read = batch->ReadAtCursor(key, value, complete);
            if (complete) break;
            BOOST_REQUIRE(read);
            records[key.str()] = value.str();
        }
        batch->CloseCursor();
        return records;
    }

    //! Whether a file in the wallet's directory holds the bytes. That includes the parts of the wallet file that are not
    //! in use, and the log files of the database.
    bool FilesHold(const std::string& bytes)
    {
        if (m_wallet) m_wallet->Flush();
        for (const fs::directory_entry& entry : fs::recursive_directory_iterator(m_directory)) {
            if (!fs::is_regular_file(entry.path())) continue;
            fsbridge::ifstream file(entry.path(), std::ios::binary);
            const std::string content{std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
            if (content.find(bytes) != std::string::npos) return true;
        }
        return false;
    }

    //! Whether such a file holds the key, as bytes or as hexadecimal text.
    bool FilesHold(const SecretKey& key)
    {
        return FilesHold(std::string(key.vec().begin(), key.vec().end())) || FilesHold(HexStr(key.vec()));
    }

    //! An output that pays to a new MWEB address of the wallet.
    Output PayWallet(CAmount amount)
    {
        CTxDestination dest;
        std::string error;
        BOOST_REQUIRE_MESSAGE(m_wallet->GetNewDestination(OutputType::MWEB, "", dest, error), error);
        return Output::Create(nullptr, SecretKey::Random(), boost::get<StealthAddress>(dest), amount);
    }

    //! The wallet receives the output with the transaction that creates it.
    void ReceiveInTransaction(const Output& output)
    {
        Kernel kernel = Kernel::Create(BlindingFactor::Random(), boost::none, 0, boost::none, std::vector<PegOutCoin>{}, boost::none);
        CMutableTransaction tx;
        tx.mweb_tx = MWEB::Tx{mw::Transaction::Create(BlindingFactor::Random(), BlindingFactor::Random(),
                                                      std::vector<Input>{}, std::vector<Output>{output}, std::vector<Kernel>{std::move(kernel)})};
        m_wallet->transactionAddedToMempool(MakeTransactionRef(std::move(tx)), 0);
        BOOST_REQUIRE(StoredCoin(output).IsMine());
    }

    //! The wallet finds the output in a block without that transaction, and keeps an entry that holds the coin.
    void ReceiveInBlock(const Output& output, const uint256& block_hash)
    {
        LOCK(m_wallet->cs_wallet);
        mw::Coin coin;
        BOOST_REQUIRE(m_wallet->GetMWWallet()->RewindOutput(output, coin));
        const CWalletTx::Confirmation confirm{CWalletTx::Status::CONFIRMED, 1, block_hash, 0};
        BOOST_REQUIRE(m_wallet->AddToWallet(MakeTransactionRef(), MWEB::WalletTxInfo(coin), confirm) != nullptr);
    }
    void ReceiveInBlock(const Output& output) { ReceiveInBlock(output, WITH_LOCK(cs_main, return ::ChainActive()[1]->GetBlockHash())); }

    mw::Coin StoredCoin(const Output& output) const
    {
        mw::Coin coin;
        LOCK(m_wallet->cs_wallet);
        BOOST_REQUIRE(m_wallet->GetMWWallet()->GetCoin(output.GetOutputID(), coin));
        return coin;
    }

    //! The coin in the entry that ReceiveInBlock() made.
    mw::Coin& EntryCoin(const Output& output) EXCLUSIVE_LOCKS_REQUIRED(m_wallet->cs_wallet)
    {
        return *m_wallet->mapWallet.at(uint256(output.GetOutputID().vec())).mweb_wtx_info->received_coin;
    }

    //! The key that spends the output, or none if the wallet cannot calculate it.
    boost::optional<SecretKey> SpendKey(const Output& output) const
    {
        mw::Coin coin = StoredCoin(output);
        coin.spend_key = boost::none;
        const bool added = m_wallet->GetMWWallet()->AddSpendKey(coin);
        BOOST_CHECK_EQUAL(added, coin.HasSpendKey());
        if (coin.HasSpendKey()) BOOST_CHECK(PublicKey::From(*coin.spend_key) == output.Ko());
        return coin.spend_key;
    }

    //! Store the keys with the coins in the wallet file, as earlier versions do in encrypted wallets.
    void StoreSpendKeys(const std::vector<std::pair<Output, SecretKey>>& in_transactions, const std::vector<std::pair<Output, SecretKey>>& in_blocks)
    {
        LOCK(m_wallet->cs_wallet);
        for (const auto& coins : {in_transactions, in_blocks}) {
            for (const auto& output_and_key : coins) {
                mw::Coin coin = StoredCoin(output_and_key.first);
                coin.spend_key = output_and_key.second;
                m_wallet->GetMWWallet()->SaveToWallet({coin});
            }
        }
        const std::unique_ptr<DatabaseBatch> batch = m_wallet->GetDatabase().MakeBatch();
        for (const auto& output_and_key : in_blocks) {
            const auto key = std::make_pair(DBKeys::TX, uint256(output_and_key.first.GetOutputID().vec()));
            CWalletTx wtx(nullptr /* pwallet */, MakeTransactionRef());
            BOOST_REQUIRE(batch->Read(key, wtx));
            wtx.mweb_wtx_info->received_coin->spend_key = output_and_key.second;
            BOOST_REQUIRE(batch->Write(key, wtx));
        }
    }
};

} // namespace

BOOST_FIXTURE_TEST_SUITE(mweb_spend_key_tests, SpendKeyTestingSetup)

// A wallet that is not encrypted keeps the keys. encryptwallet takes them out of memory and out of every file. The wallet
// calculates them again as soon as it is unlocked, and stores none for a coin that it receives later, whether it is
// locked then or not.
BOOST_AUTO_TEST_CASE(EncryptedWalletStoresNoSpendKeys)
{
    std::vector<Output> in_transactions{PayWallet(1 * COIN)}, in_blocks{PayWallet(2 * COIN)};
    ReceiveInTransaction(in_transactions[0]);
    ReceiveInBlock(in_blocks[0]);
    std::vector<SecretKey> keys;
    for (const Output& output : {in_transactions[0], in_blocks[0]}) {
        BOOST_REQUIRE(StoredCoin(output).HasSpendKey());
        keys.push_back(*StoredCoin(output).spend_key);
        BOOST_CHECK(SpendKey(output) == keys.back());
    }
    Unload();
    BOOST_CHECK(!Load());
    for (const SecretKey& key : keys) BOOST_CHECK(FilesHold(key));
    BOOST_CHECK(FilesHold(UNENCRYPTED_KEY));
    BOOST_CHECK(StoredCoin(in_transactions[0]).spend_key == keys[0]);
    BOOST_CHECK(StoredCoin(in_blocks[0]).spend_key == keys[1]);

    const auto listed_coins = [this] {
        LOCK(m_wallet->cs_wallet);
        size_t count{0};
        for (const auto& coins : m_wallet->ListCoins()) count += coins.second.size();
        return count;
    };
    WITH_LOCK(m_wallet->cs_wallet, m_wallet->LockCoin(in_blocks[0].GetOutputID()));
    BOOST_CHECK_EQUAL(listed_coins(), 1U);

    BOOST_REQUIRE(m_wallet->EncryptWallet(PASSPHRASE));
    const auto check_no_keys = [&] {
        for (const Output& output : in_transactions) BOOST_CHECK(!StoredCoin(output).HasSpendKey());
        for (const Output& output : in_blocks) {
            BOOST_CHECK(!StoredCoin(output).HasSpendKey());
            LOCK(m_wallet->cs_wallet);
            BOOST_CHECK(!EntryCoin(output).HasSpendKey());
        }
        for (const SecretKey& key : keys) BOOST_CHECK(!FilesHold(key));
        BOOST_CHECK(!FilesHold(UNENCRYPTED_KEY));
    };
    check_no_keys();
    // The coin that lockunspent locked stays in the list of coins, in a locked wallet too.
    BOOST_CHECK_EQUAL(listed_coins(), 1U);

    for (const bool unlocked : {false, true}) {
        in_transactions.push_back(PayWallet(3 * COIN));
        in_blocks.push_back(PayWallet(4 * COIN));
        ReceiveInTransaction(in_transactions.back());
        ReceiveInBlock(in_blocks.back());
        BOOST_CHECK(!SpendKey(in_transactions[0]));
        BOOST_CHECK(!SpendKey(in_blocks.back()));
        BOOST_REQUIRE(m_wallet->Unlock(PASSPHRASE));
        if (unlocked) {
            in_transactions.push_back(PayWallet(5 * COIN));
            in_blocks.push_back(PayWallet(6 * COIN));
            ReceiveInTransaction(in_transactions.back());
            ReceiveInBlock(in_blocks.back());
        }
        BOOST_CHECK(SpendKey(in_transactions[0]) == keys[0]);
        BOOST_CHECK(SpendKey(in_blocks[0]) == keys[1]);
        for (const Output& output : {in_transactions.back(), in_blocks.back()}) {
            const boost::optional<SecretKey> key = SpendKey(output);
            BOOST_REQUIRE(key);
            keys.push_back(*key);
        }
        check_no_keys();
        m_wallet->Lock();
        check_no_keys();
    }

    Unload();
    BOOST_CHECK(!Load());
    check_no_keys();
    BOOST_REQUIRE(m_wallet->Unlock(PASSPHRASE));
    BOOST_CHECK(SpendKey(in_transactions[0]) == keys[0]);
    BOOST_CHECK(SpendKey(in_blocks[0]) == keys[1]);
}

// The keys from before the wallet was encrypted leave its file when the file is rewritten. If that was not possible, the
// user is told, and the next load does it, also if the wallet has no MWEB coin. So it does for a wallet that an earlier
// version encrypted, which does not have the flag. That happens once, and nothing but the flag changes in the records.
BOOST_AUTO_TEST_CASE(FileIsRewrittenUntilNoUnencryptedKeyIsLeft)
{
    BOOST_CHECK(m_wallet->GetUnencryptedKeysWarning().empty());
    BlockRewrite(true);
    BOOST_REQUIRE(m_wallet->EncryptWallet(PASSPHRASE));
    BOOST_CHECK(!m_wallet->GetUnencryptedKeysWarning().empty());
    BOOST_CHECK(FilesHold(UNENCRYPTED_KEY));
    Unload();
    BOOST_CHECK(!Load());
    BOOST_CHECK(!m_wallet->GetUnencryptedKeysWarning().empty());
    BOOST_CHECK(FilesHold(UNENCRYPTED_KEY));
    BOOST_CHECK(m_wallet->Unlock(PASSPHRASE));
    Unload();
    BlockRewrite(false);
    BOOST_CHECK(Load());
    BOOST_CHECK(m_wallet->GetUnencryptedKeysWarning().empty());
    BOOST_CHECK(!FilesHold(UNENCRYPTED_KEY));
    BOOST_CHECK(m_wallet->Unlock(PASSPHRASE));
    m_wallet->Lock();

    Unload();
    const Records records = ReadRecords();
    BOOST_CHECK(!Load());
    m_wallet->UnsetWalletFlag(WALLET_FLAG_UNENCRYPTED_KEYS_REMOVED);
    Unload();
    BOOST_CHECK(ReadRecords() != records);
    BOOST_CHECK(Load());
    BOOST_CHECK(m_wallet->Unlock(PASSPHRASE));
    m_wallet->Lock();
    Unload();
    BOOST_CHECK(ReadRecords() == records);
    BOOST_CHECK(!Load());
}

// An encrypted wallet that an earlier version stored with the keys loses them when it is loaded, and nothing else. A
// key that the wallet could not calculate again stays and spends its coin, which each load tells the user, and a record
// that cannot be read stays. The wallet tool, which has no chain, does not write to the file.
BOOST_AUTO_TEST_CASE(StoredSpendKeysRemovedOnLoad)
{
    BOOST_REQUIRE(m_wallet->EncryptWallet(PASSPHRASE));
    BOOST_REQUIRE(m_wallet->Unlock(PASSPHRASE));
    const Output in_transaction = PayWallet(1 * COIN), in_block = PayWallet(2 * COIN), no_secret = PayWallet(3 * COIN), no_key = PayWallet(4 * COIN);
    for (const Output& output : {in_transaction, no_secret, no_key}) ReceiveInTransaction(output);
    // The chain has lost this block, so the entry is unconfirmed in memory after the load, but not in the file.
    ReceiveInBlock(in_block, uint256::ONE);
    const SecretKey key1 = *SpendKey(in_transaction), key2 = *SpendKey(in_block), key3 = *SpendKey(no_secret), key4 = *SpendKey(no_key);
    const StealthAddress address = *StoredCoin(no_key).address;
    m_wallet->Lock();
    Unload();
    const Records records_without_keys = ReadRecords();

    for (const bool with_bad_record : {false, true}) {
        Load();
        StoreSpendKeys({{in_transaction, key1}, {no_secret, key3}, {no_key, key4}}, {{in_block, key2}});
        {
            // Without the shared secret, nothing but the stored key spends the coin. The same holds for an address whose
            // private key the wallet does not have.
            LOCK(m_wallet->cs_wallet);
            mw::Coin coin1 = StoredCoin(no_secret), coin2 = StoredCoin(no_key);
            coin1.shared_secret = boost::none;
            coin2.address = StealthAddress(PublicKey::From(SecretKey::Random()), PublicKey::From(SecretKey::Random()));
            m_wallet->GetMWWallet()->SaveToWallet({coin1, coin2});
        }
        if (with_bad_record) {
            BOOST_REQUIRE(m_wallet->GetDatabase().MakeBatch()->Write(std::make_pair(std::string("mweb_coin"), uint256::ONE), std::string("bad")));
        }
        Unload();
        Records records = ReadRecords();
        BOOST_CHECK(records != records_without_keys);
        for (const SecretKey& key : {key1, key2, key3, key4}) BOOST_CHECK(FilesHold(key));

        {
            CWallet tool_wallet(nullptr, "", OpenDatabase());
            bool first_run;
            BOOST_CHECK(tool_wallet.LoadWallet(first_run) == (with_bad_record ? DBErrors::NONCRITICAL_ERROR : DBErrors::LOAD_OK));
        }
        BOOST_CHECK(ReadRecords() == records);

        // If the file cannot be rewritten, the keys are out of its records, but still in the file. The next load knows.
        BlockRewrite(true);
        BOOST_CHECK(!Load());
        BOOST_CHECK(!StoredCoin(in_transaction).HasSpendKey());
        BOOST_CHECK(FilesHold(key1));
        BOOST_CHECK(!m_wallet->GetUnencryptedKeysWarning().empty());
        BOOST_CHECK(!WarnsOfKeysThatStay());
        Unload();
        BlockRewrite(false);

        BOOST_CHECK(Load());
        BOOST_CHECK(WarnsOfKeysThatStay());
        BOOST_CHECK(!StoredCoin(in_transaction).HasSpendKey());
        BOOST_CHECK(!StoredCoin(in_block).HasSpendKey());
        for (const Output& output : {no_secret, no_key}) {
            mw::Coin coin = StoredCoin(output);
            BOOST_CHECK(m_wallet->GetMWWallet()->AddSpendKey(coin));
            BOOST_CHECK(coin.spend_key == (output == no_key ? key4 : key3));
        }
        BOOST_CHECK(!FilesHold(key1));
        BOOST_CHECK(!FilesHold(key2));
        BOOST_CHECK(FilesHold(key3));
        BOOST_CHECK(FilesHold(key4));
        Unload();

        // The records of the two coins and of the entry are what the wallet stores itself. The others did not change.
        size_t changed{0};
        for (const auto& record : ReadRecords()) {
            const auto before = records.find(record.first);
            BOOST_REQUIRE(before != records.end());
            if (record.second != before->second) {
                ++changed;
                BOOST_CHECK(record.second == records_without_keys.at(record.first));
            }
            records.erase(before);
        }
        BOOST_CHECK_EQUAL(changed, 3U);
        BOOST_CHECK(records.empty());

        // The next load finds nothing to do, and the wallet can spend all of its coins. It has the transaction that
        // created the third one, so it finds the shared secret there once it is unlocked.
        BOOST_CHECK(!Load());
        BOOST_CHECK(WarnsOfKeysThatStay());
        BOOST_REQUIRE(m_wallet->Unlock(PASSPHRASE));
        BOOST_CHECK(SpendKey(in_transaction) == key1);
        BOOST_CHECK(SpendKey(in_block) == key2);
        BOOST_CHECK(SpendKey(no_secret) == key3);
        BOOST_CHECK(SpendKey(no_key) == key4);
        m_wallet->Lock();
        BOOST_CHECK(WarnsOfKeysThatStay());
        Unload();

        // So the load after that takes the key of the third coin out of the file too.
        BOOST_CHECK(Load());
        BOOST_CHECK(!FilesHold(key3));
        BOOST_CHECK(FilesHold(key4));
        BOOST_CHECK(WarnsOfKeysThatStay());
        Unload();
    }

    // Once no key is left, the user is not told any more.
    Load();
    mw::Coin coin = StoredCoin(no_key);
    coin.address = address;
    WITH_LOCK(m_wallet->cs_wallet, m_wallet->GetMWWallet()->SaveToWallet({coin}));
    Unload();
    BOOST_CHECK(Load());
    BOOST_CHECK(m_wallet->GetUnencryptedKeysWarning().empty());
    BOOST_CHECK(!FilesHold(key4));
    BOOST_REQUIRE(m_wallet->Unlock(PASSPHRASE));
    BOOST_CHECK(SpendKey(no_key) == key4);
}

// The key can also be in the entry for a coin that the wallet found in a block without its transaction.
BOOST_AUTO_TEST_CASE(KeyThatStaysInEntryIsReported)
{
    BOOST_REQUIRE(m_wallet->EncryptWallet(PASSPHRASE));
    BOOST_REQUIRE(m_wallet->Unlock(PASSPHRASE));
    const Output output = PayWallet(1 * COIN);
    ReceiveInBlock(output);
    const SecretKey key = *SpendKey(output);
    {
        LOCK(m_wallet->cs_wallet);
        CWalletTx& entry = m_wallet->mapWallet.at(uint256(output.GetOutputID().vec()));
        entry.mweb_wtx_info->received_coin->spend_key = key;
        entry.mweb_wtx_info->received_coin->shared_secret = boost::none;
        BOOST_REQUIRE(WalletBatch(m_wallet->GetDatabase()).WriteTx(entry));
    }
    Unload();
    for (int i = 0; i < 2; ++i) {
        BOOST_CHECK(!Load());
        BOOST_CHECK(WarnsOfKeysThatStay());
        BOOST_CHECK(FilesHold(key));
        Unload();
    }
    Load();
    // A full transaction now takes the place of the receipt. The stored coin has all it needs to
    // calculate its key. The warning has to stay until the next load rewrites the file.
    ReceiveInTransaction(output);
    {
        LOCK(m_wallet->cs_wallet);
        CTransactionRef tx;
        for (const auto& item : m_wallet->mapWallet) {
            if (item.second.tx->HasMWEBTx()) tx = item.second.tx;
        }
        BOOST_REQUIRE(tx);
        const auto block_hash = WITH_LOCK(cs_main, return ::ChainActive()[1]->GetBlockHash());
        const CWalletTx::Confirmation confirm{CWalletTx::Status::CONFIRMED, 1, block_hash, 0};
        BOOST_REQUIRE(m_wallet->AddToWallet(tx, boost::none, confirm));
        BOOST_CHECK_EQUAL(m_wallet->mapWallet.count(uint256(output.GetOutputID().vec())), 0U);
    }
    BOOST_CHECK(!m_wallet->GetUnencryptedKeysWarning().empty());
    Unload();
    BOOST_CHECK(Load());
    BOOST_CHECK(!FilesHold(key));
    BOOST_CHECK(m_wallet->GetUnencryptedKeysWarning().empty());
    BOOST_REQUIRE(m_wallet->Unlock(PASSPHRASE));
    BOOST_CHECK(SpendKey(output) == key);
}

// The file can be a copy that somebody made while a program had the wallet open. Its pages name places in log files that
// are not there, so the database refuses to change them. The copy loses its keys too, and can be used after that.
BOOST_AUTO_TEST_CASE(StoredSpendKeysRemovedFromCopyOfOpenFile)
{
    BOOST_REQUIRE(m_wallet->EncryptWallet(PASSPHRASE));
    BOOST_REQUIRE(m_wallet->Unlock(PASSPHRASE));
    const Output output = PayWallet(1 * COIN);
    ReceiveInTransaction(output);
    const SecretKey key = *SpendKey(output);
    for (int i = 0; i < 100; ++i) StoreSpendKeys({{output, key}}, {});
    m_wallet->Flush();
    StoreSpendKeys({{output, key}}, {});
    const fs::path file = m_directory / "wallet.dat", copy = GetDataDir() / "copy.dat";
    fs::copy_file(file, copy);
    Unload();
    fs::remove_all(m_directory / "database");
    fs::rename(copy, file);

    BOOST_CHECK(Load());
    BOOST_CHECK(!FilesHold(key));
    BOOST_REQUIRE(m_wallet->Unlock(PASSPHRASE));
    BOOST_CHECK(SpendKey(output) == key);
    BOOST_CHECK(m_wallet->GetDatabase().MakeBatch()->Write(std::string("new record"), 1));
}

// The address index of a coin counts the addresses of one HD seed. After the wallet got a new seed, the key of a coin
// that an address of the earlier seed received still comes from that address. The key for the same index of the new
// seed, which an earlier version could store with the coin, is not used. The same holds for an address whose key does
// not come from the wallet's MWEB keychain.
BOOST_AUTO_TEST_CASE(SpendKeyComesFromAddress)
{
    LegacyScriptPubKeyMan& spk_man = *m_wallet->GetLegacyScriptPubKeyMan();
    const Output earlier = PayWallet(1 * COIN);
    ReceiveInTransaction(earlier);
    const SecretKey key = *StoredCoin(earlier).spend_key;
    const uint32_t index = StoredCoin(earlier).address_index;
    BOOST_CHECK(SpendKey(earlier) == key);

    {
        LOCK(m_wallet->cs_wallet);
        spk_man.SetHDSeed(spk_man.GenerateNewSeed());
        BOOST_REQUIRE(spk_man.NewKeyPool());
    }
    BOOST_CHECK(SpendKey(earlier) == key);
    mw::Coin coin = StoredCoin(earlier);
    coin.address = boost::none;
    coin.spend_key = boost::none;
    BOOST_REQUIRE(m_wallet->GetMWWallet()->AddSpendKey(coin));
    const SecretKey key_of_new_seed = *coin.spend_key;
    BOOST_CHECK(key_of_new_seed != key);
    coin = StoredCoin(earlier);
    coin.spend_key = key_of_new_seed;
    BOOST_REQUIRE(m_wallet->GetMWWallet()->AddSpendKey(coin));
    BOOST_CHECK(*coin.spend_key == key);

    const SecretKey custom_key = SecretKey::Random();
    CKey custom;
    custom.Set(custom_key.vec().begin(), custom_key.vec().end(), true);
    {
        LOCK(spk_man.cs_KeyStore);
        BOOST_REQUIRE(spk_man.AddKeyPubKey(custom, custom.GetPubKey()));
        spk_man.LoadKeyMetadata(custom.GetPubKey().GetID(), CKeyMetadata(1));
    }
    const PublicKey custom_pubkey = PublicKey::From(custom_key);
    const StealthAddress custom_address(custom_pubkey.Mul(spk_man.GetMWEBKeychain()->GetScanSecret()), custom_pubkey);
    const Output to_custom = Output::Create(nullptr, SecretKey::Random(), custom_address, 2 * COIN);
    ReceiveInTransaction(to_custom);
    BOOST_CHECK_EQUAL(StoredCoin(to_custom).address_index, mw::CUSTOM_KEY);
    const boost::optional<SecretKey> key_for_custom = SpendKey(to_custom);
    BOOST_CHECK(key_for_custom);

    // The same in an encrypted wallet, also after an earlier version stored the key of the new seed.
    BOOST_REQUIRE(m_wallet->EncryptWallet(PASSPHRASE));
    BOOST_CHECK(!FilesHold(key));
    BOOST_CHECK(!SpendKey(earlier));
    BOOST_CHECK(!SpendKey(to_custom));
    StoreSpendKeys({{earlier, key_of_new_seed}}, {});
    BOOST_CHECK(FilesHold(key_of_new_seed));
    Unload();
    BOOST_CHECK(Load());
    BOOST_CHECK(!FilesHold(key_of_new_seed));
    BOOST_CHECK_EQUAL(StoredCoin(earlier).address_index, index);
    BOOST_REQUIRE(m_wallet->Unlock(PASSPHRASE));
    BOOST_CHECK(SpendKey(earlier) == key);
    BOOST_CHECK(SpendKey(to_custom) == key_for_custom);
}

// An earlier version could keep the key pool of a wallet that got a new seed. The next MWEB addresses then combined a key
// of the earlier seed with the scan key of the new one. The wallet has the key of a coin that such an address received,
// also after it was encrypted, got one more seed and was loaded again.
BOOST_AUTO_TEST_CASE(SpendKeyOfAddressFromTwoSeeds)
{
    LegacyScriptPubKeyMan& spk_man = *m_wallet->GetLegacyScriptPubKeyMan();
    WITH_LOCK(m_wallet->cs_wallet, spk_man.SetHDSeed(spk_man.GenerateNewSeed()));
    const Output in_transaction = PayWallet(1 * COIN);
    const Output in_block = PayWallet(2 * COIN);
    ReceiveInTransaction(in_transaction);
    ReceiveInBlock(in_block);
    const auto metadata = spk_man.GetMetadata(*StoredCoin(in_transaction).address);
    BOOST_REQUIRE(metadata);
    BOOST_CHECK(metadata->hd_seed_id != spk_man.GetHDChain().seed_id);

    // SpendKey() checks that a key belongs to the output.
    const boost::optional<SecretKey> key = SpendKey(in_transaction), key_in_block = SpendKey(in_block);
    BOOST_CHECK(key && key_in_block);

    BOOST_REQUIRE(m_wallet->EncryptWallet(PASSPHRASE));
    BOOST_REQUIRE(m_wallet->Unlock(PASSPHRASE));
    {
        LOCK(m_wallet->cs_wallet);
        spk_man.SetHDSeed(spk_man.GenerateNewSeed());
        BOOST_REQUIRE(spk_man.NewKeyPool());
    }
    Unload();
    Load();
    BOOST_REQUIRE(m_wallet->Unlock(PASSPHRASE));
    BOOST_CHECK(SpendKey(in_transaction) == key);
    BOOST_CHECK(SpendKey(in_block) == key_in_block);
}

// A payment from an MWEB coin needs the coin's key, so a locked wallet does not build one. It says why where nothing
// else is missing: a payment with MWEB change needs the change address first, which a locked wallet cannot calculate.
BOOST_AUTO_TEST_CASE(LockedWalletBuildsNoPaymentFromMWEBCoin)
{
    {
        LegacyScriptPubKeyMan& spk_man = *m_wallet->GetLegacyScriptPubKeyMan();
        LOCK(spk_man.cs_KeyStore);
        BOOST_REQUIRE(spk_man.AddKeyPubKey(coinbaseKey, coinbaseKey.GetPubKey()));
    }
    const CScript coinbase_script = GetScriptForRawPubKey(coinbaseKey.GetPubKey());
    CreateAndProcessBlock({}, coinbase_script); // the first coinbase of the chain is mature then
    SyncWithValidationInterfaceQueue();
    const CTransactionRef coinbase = m_coinbase_txns[0];
    const CWalletTx::Confirmation confirm{CWalletTx::Status::CONFIRMED, 1, WITH_LOCK(cs_main, return ::ChainActive()[1]->GetBlockHash()), 0};
    BOOST_REQUIRE(WITH_LOCK(m_wallet->cs_wallet, return m_wallet->AddToWallet(coinbase, boost::none, confirm)) != nullptr);
    BOOST_REQUIRE(m_wallet->EncryptWallet(PASSPHRASE));
    const Output output = PayWallet(5 * COIN);
    ReceiveInBlock(output);

    CCoinControl from_coin;
    from_coin.m_feerate = CFeeRate(10000);
    from_coin.fOverrideFeeRate = true;
    from_coin.Select(output.GetOutputID());
    CCoinControl from_coin_and_coinbase = from_coin;
    from_coin_and_coinbase.Select(COutPoint(coinbase->GetHash(), 0));
    from_coin_and_coinbase.destChange = PKHash(coinbaseKey.GetPubKey());
    const StealthAddress mweb_address(PublicKey::From(SecretKey::Random()), PublicKey::From(SecretKey::Random()));
    const std::vector<std::pair<CRecipient, CCoinControl>> payments{
        {CRecipient{coinbase_script, 4 * COIN, /* fSubtractFeeFromAmount */ false}, from_coin},
        {CRecipient{mweb_address, coinbase->vout[0].nValue, /* fSubtractFeeFromAmount */ false}, from_coin_and_coinbase},
    };
    const auto create = [&](const std::pair<CRecipient, CCoinControl>& payment, CTransactionRef& tx) {
        CAmount fee;
        int change_pos = -1;
        bilingual_str error;
        FeeCalculation fee_calc;
        LOCK(m_wallet->cs_wallet);
        const bool created = m_wallet->CreateTransaction({payment.first}, tx, fee, change_pos, error, payment.second, fee_calc);
        BOOST_CHECK_EQUAL(created, error.original.empty());
        return error.original;
    };

    CTransactionRef tx;
    BOOST_CHECK_EQUAL(create(payments[0], tx), "Failed to retrieve change stealth address");
    BOOST_CHECK_EQUAL(create(payments[1], tx), "The wallet cannot calculate the key that spends one of its MWEB coins. If the wallet is locked, unlock it first.");
    BOOST_REQUIRE(m_wallet->Unlock(PASSPHRASE));
    for (const auto& payment : payments) {
        BOOST_CHECK_EQUAL(create(payment, tx), "");
        BOOST_REQUIRE_EQUAL(tx->mweb_tx.GetSpentIDs().size(), 1U);
        BOOST_CHECK(*tx->mweb_tx.GetSpentIDs().begin() == output.GetOutputID());
    }
}

BOOST_AUTO_TEST_SUITE_END()
