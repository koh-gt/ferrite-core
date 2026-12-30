// Copyright (c) 2019 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <chain.h>
#include <chainparams.h>
#include <clientversion.h>
#include <consensus/validation.h>
#include <flatfile.h>
#include <key.h>
#include <script/interpreter.h>
#include <script/script.h>
#include <streams.h>
#include <test/util/setup_common.h>
#include <undo.h>
#include <util/system.h>
#include <validation.h>

#include <limits>

#include <boost/test/unit_test.hpp>

BOOST_FIXTURE_TEST_SUITE(flatfile_tests, BasicTestingSetup)

BOOST_AUTO_TEST_CASE(flatfile_filename)
{
    const auto data_dir = GetDataDir();

    FlatFilePos pos(456, 789);

    FlatFileSeq seq1(data_dir, "a", 16 * 1024);
    BOOST_CHECK_EQUAL(seq1.FileName(pos), data_dir / "a00456.dat");

    FlatFileSeq seq2(data_dir / "a", "b", 16 * 1024);
    BOOST_CHECK_EQUAL(seq2.FileName(pos), data_dir / "a" / "b00456.dat");
}

BOOST_AUTO_TEST_CASE(flatfile_open)
{
    const auto data_dir = GetDataDir();
    FlatFileSeq seq(data_dir, "a", 16 * 1024);

    std::string line1("A purely peer-to-peer version of electronic cash would allow online "
                      "payments to be sent directly from one party to another without going "
                      "through a financial institution.");
    std::string line2("Digital signatures provide part of the solution, but the main benefits are "
                      "lost if a trusted third party is still required to prevent double-spending.");

    size_t pos1 = 0;
    size_t pos2 = pos1 + GetSerializeSize(line1, CLIENT_VERSION);

    // Write first line to file.
    {
        CAutoFile file(seq.Open(FlatFilePos(0, pos1)), SER_DISK, CLIENT_VERSION);
        file << LIMITED_STRING(line1, 256);
    }

    // Attempt to append to file opened in read-only mode.
    {
        CAutoFile file(seq.Open(FlatFilePos(0, pos2), true), SER_DISK, CLIENT_VERSION);
        BOOST_CHECK_THROW(file << LIMITED_STRING(line2, 256), std::ios_base::failure);
    }

    // Append second line to file.
    {
        CAutoFile file(seq.Open(FlatFilePos(0, pos2)), SER_DISK, CLIENT_VERSION);
        file << LIMITED_STRING(line2, 256);
    }

    // Read text from file in read-only mode.
    {
        std::string text;
        CAutoFile file(seq.Open(FlatFilePos(0, pos1), true), SER_DISK, CLIENT_VERSION);

        file >> LIMITED_STRING(text, 256);
        BOOST_CHECK_EQUAL(text, line1);

        file >> LIMITED_STRING(text, 256);
        BOOST_CHECK_EQUAL(text, line2);
    }

    // Read text from file with position offset.
    {
        std::string text;
        CAutoFile file(seq.Open(FlatFilePos(0, pos2)), SER_DISK, CLIENT_VERSION);

        file >> LIMITED_STRING(text, 256);
        BOOST_CHECK_EQUAL(text, line2);
    }

    // Ensure another file in the sequence has no data.
    {
        std::string text;
        CAutoFile file(seq.Open(FlatFilePos(1, pos2)), SER_DISK, CLIENT_VERSION);
        BOOST_CHECK_THROW(file >> LIMITED_STRING(text, 256), std::ios_base::failure);
    }
}

BOOST_AUTO_TEST_CASE(flatfile_allocate)
{
    const auto data_dir = GetDataDir();
    FlatFileSeq seq(data_dir, "a", 100);

    bool out_of_space;

    BOOST_CHECK_EQUAL(seq.Allocate(FlatFilePos(0, 0), 1, out_of_space), 100U);
    BOOST_CHECK_EQUAL(fs::file_size(seq.FileName(FlatFilePos(0, 0))), 100U);
    BOOST_CHECK(!out_of_space);

    BOOST_CHECK_EQUAL(seq.Allocate(FlatFilePos(0, 99), 1, out_of_space), 0U);
    BOOST_CHECK_EQUAL(fs::file_size(seq.FileName(FlatFilePos(0, 99))), 100U);
    BOOST_CHECK(!out_of_space);

    BOOST_CHECK_EQUAL(seq.Allocate(FlatFilePos(0, 99), 2, out_of_space), 101U);
    BOOST_CHECK_EQUAL(fs::file_size(seq.FileName(FlatFilePos(0, 99))), 200U);
    BOOST_CHECK(!out_of_space);
}

BOOST_AUTO_TEST_CASE(flatfile_flush)
{
    const auto data_dir = GetDataDir();
    FlatFileSeq seq(data_dir, "a", 100);

    bool out_of_space;
    seq.Allocate(FlatFilePos(0, 0), 1, out_of_space);

    // Flush without finalize should not truncate file.
    seq.Flush(FlatFilePos(0, 1));
    BOOST_CHECK_EQUAL(fs::file_size(seq.FileName(FlatFilePos(0, 1))), 100U);

    // Flush with finalize should truncate file.
    seq.Flush(FlatFilePos(0, 1), true);
    BOOST_CHECK_EQUAL(fs::file_size(seq.FileName(FlatFilePos(0, 1))), 1U);
}

BOOST_AUTO_TEST_CASE(flatfile_large_position_serialization)
{
    // A position is stored as before: with as many bytes as its value needs, so that older files are read the same.
    for (const uint32_t pos : {uint32_t{0}, uint32_t{127}, uint32_t{128}, uint32_t{0x08000000}, std::numeric_limits<uint32_t>::max()}) {
        CDataStream now(SER_DISK, CLIENT_VERSION);
        now << FlatFilePos(3, pos);
        CDataStream before(SER_DISK, CLIENT_VERSION);
        before << VARINT(uint32_t{3}) << VARINT(pos);
        BOOST_CHECK(now.str() == before.str());
    }

    // Positions past 4 GiB keep their value.
    const uint64_t large{(uint64_t{1} << 32) + 1000};
    CDataStream ss(SER_DISK, CLIENT_VERSION);
    ss << FlatFilePos(3, large);
    FlatFilePos read;
    ss >> read;
    BOOST_CHECK_EQUAL(read.nFile, 3);
    BOOST_CHECK_EQUAL(read.nPos, large);
    BOOST_CHECK(read != FlatFilePos(3, 1000));

    CBlockFileInfo info;
    info.nSize = large;
    info.nUndoSize = large + 1;
    ss << info;
    CBlockFileInfo info_read;
    ss >> info_read;
    BOOST_CHECK_EQUAL(info_read.nSize, large);
    BOOST_CHECK_EQUAL(info_read.nUndoSize, large + 1);
}

// The files of these tests have a hole of 4 GiB, which takes no space except on the usual file system of Windows.
#ifndef WIN32
BOOST_AUTO_TEST_CASE(flatfile_large_position_file)
{
    FlatFileSeq seq(GetDataDir(), "a", 16 * 1024);

    for (const uint64_t large : {(uint64_t{1} << 31) + 1000, (uint64_t{1} << 32) + 1000}) {
        const std::string near_text{"near the start"};
        const std::string far_text{"far from the start"};
        const uint64_t end{large + GetSerializeSize(far_text, CLIENT_VERSION)};
        {
            CAutoFile file(seq.Open(FlatFilePos(0, 1000)), SER_DISK, CLIENT_VERSION);
            file << near_text;
        }
        {
            CAutoFile file(seq.Open(FlatFilePos(0, large)), SER_DISK, CLIENT_VERSION);
            BOOST_REQUIRE(!file.IsNull());
            BOOST_CHECK_EQUAL(FileTell64(file.Get()), static_cast<int64_t>(large));
            file << far_text;
            BOOST_CHECK_EQUAL(FileTell64(file.Get()), static_cast<int64_t>(end));
        }
        BOOST_CHECK_EQUAL(fs::file_size(seq.FileName(FlatFilePos(0, 0))), end);
        std::string text;
        CAutoFile(seq.Open(FlatFilePos(0, 1000), true), SER_DISK, CLIENT_VERSION) >> text;
        BOOST_CHECK_EQUAL(text, near_text);
        CAutoFile(seq.Open(FlatFilePos(0, large), true), SER_DISK, CLIENT_VERSION) >> text;
        BOOST_CHECK_EQUAL(text, far_text);

        // A file ends where its last data does.
        {
            CAutoFile file(seq.Open(FlatFilePos(0, end + 5000)), SER_DISK, CLIENT_VERSION);
            file << near_text;
        }
        BOOST_CHECK(seq.Flush(FlatFilePos(0, end), true));
        BOOST_CHECK_EQUAL(fs::file_size(seq.FileName(FlatFilePos(0, 0))), end);
        fs::remove(seq.FileName(FlatFilePos(0, 0)));
    }
}

BOOST_FIXTURE_TEST_CASE(undo_data_past_4_gib, TestChain100Setup)
{
    // The file of the undo data is full to just past 4 GiB when the next block is connected.
    const uint64_t large{(uint64_t{1} << 32) + 8};
    CBlockFileInfo* const info{GetBlockFileInfo(0)};
    BOOST_REQUIRE_GT(info->nUndoSize, uint64_t{0});
    info->nUndoSize = large;

    const CScript script{CScript() << ToByteVector(coinbaseKey.GetPubKey()) << OP_CHECKSIG};
    CMutableTransaction spend;
    spend.vin.emplace_back(COutPoint(m_coinbase_txns[0]->GetHash(), 0));
    spend.vout.emplace_back(11 * CENT, script);
    std::vector<unsigned char> sig;
    BOOST_CHECK(coinbaseKey.Sign(SignatureHash(script, spend, 0, SIGHASH_ALL, 0, SigVersion::BASE), sig));
    sig.push_back(SIGHASH_ALL);
    spend.vin[0].scriptSig << sig;
    const CBlock block{CreateAndProcessBlock({spend}, script)};

    CBlockIndex* tip;
    {
        LOCK(cs_main);
        tip = ::ChainActive().Tip();
        BOOST_REQUIRE(tip->GetBlockHash() == block.GetHash());

        // Its undo data is there, after the eight bytes that go before it, and in the undo files its size is counted.
        BOOST_CHECK_EQUAL(tip->GetUndoPos().nPos, large + 8);
        BOOST_CHECK_GT(info->nUndoSize, large + 40);
        CBlockUndo undo;
        BOOST_REQUIRE(UndoReadFromDisk(undo, tip));
        BOOST_REQUIRE_EQUAL(undo.vtxundo.size(), 1U);
        BOOST_REQUIRE_EQUAL(undo.vtxundo[0].vprevout.size(), 1U);
        BOOST_CHECK(undo.vtxundo[0].vprevout[0].out == m_coinbase_txns[0]->vout[0]);

        // The undo data of the earlier blocks is as it was.
        for (const CBlockIndex* index = tip->pprev; index->pprev; index = index->pprev) {
            BOOST_CHECK_MESSAGE(UndoReadFromDisk(undo, index), "undo data of block " << index->nHeight);
        }
    }

    // So every one of these blocks can be taken off the chain again.
    BlockValidationState state;
    CBlockIndex* const first{WITH_LOCK(cs_main, return ::ChainActive()[1])};
    BOOST_CHECK(InvalidateBlock(state, Params(), first));
    BOOST_CHECK_EQUAL(WITH_LOCK(cs_main, return ::ChainActive().Height()), 0);
}
#endif // WIN32

BOOST_AUTO_TEST_SUITE_END()
