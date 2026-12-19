// Copyright (c) 2026 The Ferrite Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

// Tests of the filter of searchopreturns (opreturn/filter.h): each key, the keys together, the linear search and its
// bound, the script bytes a search examines and the outputs it cannot decide, and the payer's text.

#include <opreturn/filter.h>

#include <interfaces/opreturn.h>
#include <key.h>
#include <key_io.h>
#include <opreturn/format.h>
#include <opreturn/script.h>
#include <random.h>
#include <script/script.h>
#include <script/standard.h>
#include <test/util/opreturn.h>
#include <test/util/setup_common.h>
#include <util/strencodings.h>

#include <boost/test/unit_test.hpp>

#include <algorithm>
#include <functional>
#include <string>
#include <vector>

using namespace opreturn;

namespace {

//! The script of the coin that pays for the transactions below.
CScript PayerScript()
{
    return CScript() << OP_DUP << OP_HASH160 << std::vector<unsigned char>(20, 0x42) << OP_EQUALVERIFY << OP_CHECKSIG;
}

//! A transaction's brief as the index writes it: paid by PayerScript, or by a payer of another kind.
TxBrief Paid(PaidByKind kind = PaidByKind::SCRIPT)
{
    TxBrief tx;
    tx.paid_by_kind = kind;
    if (kind == PaidByKind::SCRIPT) tx.paid_by = PayerScript();
    return tx;
}

//! The row the index gives for an output with `script`: its facts, and the script's head.
RowView RowOf(const std::vector<unsigned char>& script, const TxBrief& tx = Paid())
{
    const ParsedScript parsed = ParseOpReturn(script, PARSE_FACTS);
    RowView row;
    row.flags = parsed.flags;
    row.script_size = uint32_t(script.size());
    row.data_size = uint32_t(parsed.data_size);
    row.script_prefix.assign(script.begin(), script.begin() + std::min<size_t>(script.size(), SCRIPT_HEAD_SIZE));
    row.tx = tx;
    return row;
}

std::vector<unsigned char> Bytes(const std::string& text) { return {text.begin(), text.end()}; }

//! OP_RETURN and one push of `data`.
std::vector<unsigned char> PushScript(const std::vector<unsigned char>& data) { return test::OneDataPush(data); }
std::vector<unsigned char> TextScript(const std::string& text) { return PushScript(Bytes(text)); }

//! OP_RETURN, `zeros` pushes of no bytes (OP_0), then one push of `data`: data that begins after the script's head.
std::vector<unsigned char> LateDataScript(size_t zeros, const std::vector<unsigned char>& data)
{
    std::vector<unsigned char> script{OP_RETURN};
    script.insert(script.end(), zeros, OP_0);
    const std::vector<unsigned char> push = PushScript(data);
    script.insert(script.end(), push.begin() + 1, push.end());
    return script;
}

//! Examines the row of an output with `script`, reading its first piece as the index does; `pieces` counts the reads.
Match Test(const OutputFilter& filter, const std::vector<unsigned char>& script, const TxBrief& tx = Paid(), int* pieces = nullptr)
{
    return Examine(filter, RowOf(script, tx), [&](std::vector<unsigned char>& out) {
        if (pieces) ++*pieces;
        out.assign(script.begin(), script.begin() + std::min(script.size(), SEARCHED_SCRIPT_BYTES));
        return true;
    });
}

OutputFilter Contains(const std::string& text)
{
    OutputFilter filter;
    filter.contains.emplace_back(Bytes(text));
    return filter;
}

OutputFilter Prefix(const std::string& text)
{
    OutputFilter filter;
    filter.prefix = Bytes(text);
    return filter;
}

} // namespace

BOOST_FIXTURE_TEST_SUITE(opreturn_filter_tests, BasicTestingSetup)

BOOST_AUTO_TEST_CASE(finder_agrees_with_plain_search)
{
    // Over two letters, so that needles match in part again and again: the search finds exactly what a plain search
    // finds, within its bound of comparisons. The inputs come from a fixed seed.
    FastRandomContext rng{uint256S("f17e")};
    for (int i = 0; i < 5000; ++i) {
        std::vector<unsigned char> needle(1 + rng.randrange(12));
        for (unsigned char& byte : needle) byte = 'a' + rng.randbool();
        std::vector<unsigned char> data(rng.randrange(80));
        for (unsigned char& byte : data) byte = 'a' + rng.randbool();
        const BytesFinder finder{needle};
        size_t comparisons = 0;
        const bool found = finder.FoundIn(data, &comparisons);
        BOOST_CHECK_EQUAL(found, std::search(data.begin(), data.end(), needle.begin(), needle.end()) != data.end());
        BOOST_CHECK_LE(comparisons, 2 * data.size());
    }
    // The ends of the data, a needle as long as the data, and one longer.
    const BytesFinder abc{Bytes("abc")};
    BOOST_CHECK(abc.FoundIn(Bytes("abcxx")));
    BOOST_CHECK(abc.FoundIn(Bytes("xxabc")));
    BOOST_CHECK(abc.FoundIn(Bytes("abc")));
    BOOST_CHECK(!abc.FoundIn(Bytes("ab")));
    BOOST_CHECK(!abc.FoundIn({}));
    BOOST_CHECK(!abc.FoundIn(Bytes("abxabdab")));
}

BOOST_AUTO_TEST_CASE(worst_case_linear)
{
    // A needle and data chosen together to make a plain search compare 256 bytes at almost every position of the data:
    // 255 times "a" and a "b", against 65,536 times "a". The search makes at most two comparisons per byte of data.
    std::vector<unsigned char> needle(MAX_NEEDLE_SIZE - 1, 'a');
    needle.push_back('b');
    const BytesFinder finder{needle};
    const std::vector<unsigned char> data(SEARCHED_SCRIPT_BYTES, 'a');
    size_t comparisons = 0;
    BOOST_CHECK(!finder.FoundIn(data, &comparisons));
    BOOST_CHECK_LE(comparisons, 131072U);
    // Found at the very end, within the same bound.
    std::vector<unsigned char> ending(data.begin(), data.end() - 1);
    ending.push_back('b');
    comparisons = 0;
    BOOST_CHECK(finder.FoundIn(ending, &comparisons));
    BOOST_CHECK_LE(comparisons, 131072U);
}

BOOST_AUTO_TEST_CASE(every_key)
{
    const std::vector<unsigned char> hello = TextScript("hello world");

    // contains and text: the data contains the bytes, anywhere, compared exactly (no case folding).
    BOOST_CHECK(Test(Contains("lo w"), hello) == Match::YES);
    BOOST_CHECK(Test(Contains("hello world"), hello) == Match::YES);
    BOOST_CHECK(Test(Contains("Hello"), hello) == Match::NO);
    BOOST_CHECK(Test(Contains("hello world!"), hello) == Match::NO);
    // A script that is not push-only: its data is every byte after OP_RETURN.
    const std::vector<unsigned char> not_push_only{OP_RETURN, OP_DUP, 'a', 'b'};
    BOOST_CHECK(Test(Contains("\x76" "ab"), not_push_only) == Match::YES);

    // prefix: the data starts with the bytes.
    BOOST_CHECK(Test(Prefix("hello"), hello) == Match::YES);
    BOOST_CHECK(Test(Prefix("hello world"), hello) == Match::YES);
    BOOST_CHECK(Test(Prefix("world"), hello) == Match::NO);
    BOOST_CHECK(Test(Prefix("hello world!"), hello) == Match::NO);
    BOOST_CHECK(Test(Prefix("\x76"), not_push_only) == Match::YES);

    // paid_by: the transaction's first input spends a coin with this script. A payer that is not a known script
    // matches no script, not even an empty one.
    OutputFilter paid;
    paid.paid_by = PayerScript();
    BOOST_CHECK(Test(paid, hello) == Match::YES);
    paid.paid_by = CScript() << OP_TRUE;
    BOOST_CHECK(Test(paid, hello) == Match::NO);
    for (const CScript& script : {PayerScript(), CScript()}) {
        paid.paid_by = script;
        for (const PaidByKind kind : {PaidByKind::PENDING, PaidByKind::UNAVAILABLE, PaidByKind::COINBASE, PaidByKind::HOGEX}) {
            BOOST_CHECK(Test(paid, hello, Paid(kind)) == Match::NO);
        }
    }

    // min_data_size and max_data_size: both ends are in the range.
    OutputFilter sizes;
    sizes.min_data_size = 11;
    BOOST_CHECK(Test(sizes, hello) == Match::YES);
    sizes.min_data_size = 12;
    BOOST_CHECK(Test(sizes, hello) == Match::NO);
    sizes = {};
    sizes.max_data_size = 11;
    BOOST_CHECK(Test(sizes, hello) == Match::YES);
    sizes.max_data_size = 10;
    BOOST_CHECK(Test(sizes, hello) == Match::NO);

    // flags: all of them; not_flags: none of them.
    OutputFilter flags;
    flags.flags = ROW_PUSH_ONLY | ROW_UTF8;
    BOOST_CHECK(Test(flags, hello) == Match::YES);
    flags.flags = ROW_PUSH_ONLY | ROW_EMPTY;
    BOOST_CHECK(Test(flags, hello) == Match::NO);
    flags = {};
    flags.not_flags = ROW_EMPTY | ROW_PARSE_ERROR;
    BOOST_CHECK(Test(flags, hello) == Match::YES);
    flags.not_flags = ROW_EMPTY | ROW_UTF8;
    BOOST_CHECK(Test(flags, hello) == Match::NO);

    // A filter without data keys reads no script.
    int pieces = 0;
    OutputFilter facts;
    facts.flags = ROW_PUSH_ONLY;
    facts.min_data_size = 60000;
    BOOST_CHECK(Test(facts, test::MakeScript(70000, 'x'), Paid(), &pieces) == Match::YES);
    BOOST_CHECK_EQUAL(pieces, 0);
}

BOOST_AUTO_TEST_CASE(combinations)
{
    // Every key given and satisfied matches; each one broken alone does not.
    const std::vector<unsigned char> script = TextScript("{\"p\":\"fec-20\",\"op\":\"mint\"}");
    const auto all = [] {
        OutputFilter filter = Prefix("{\"p\":");
        filter.contains.emplace_back(Bytes("fec-20"));
        filter.contains.emplace_back(Bytes("\"mint\""));
        filter.paid_by = PayerScript();
        filter.min_data_size = 10;
        filter.max_data_size = 100;
        filter.flags = ROW_UTF8;
        filter.not_flags = ROW_MULTI_PUSH;
        return filter;
    };
    BOOST_CHECK(Test(all(), script) == Match::YES);
    const std::vector<std::function<void(OutputFilter&)>> breaks{
        [](OutputFilter& f) { f.prefix = Bytes("{\"q\":"); },
        [](OutputFilter& f) { f.contains[0] = BytesFinder{Bytes("fec-21")}; },
        [](OutputFilter& f) { f.contains[1] = BytesFinder{Bytes("\"burn\"")}; },
        [](OutputFilter& f) { f.paid_by = CScript() << OP_TRUE; },
        [](OutputFilter& f) { f.min_data_size = 100; },
        [](OutputFilter& f) { f.max_data_size = 10; },
        [](OutputFilter& f) { f.flags |= ROW_EMPTY; },
        [](OutputFilter& f) { f.not_flags |= ROW_UTF8; },
    };
    for (const auto& broken : breaks) {
        OutputFilter filter = all();
        broken(filter);
        BOOST_CHECK(Test(filter, script) == Match::NO);
    }
}

BOOST_AUTO_TEST_CASE(searched_bytes_bound)
{
    // A script of 70,000 bytes, one push: its data begins at byte 6 of the script, so the first piece of 65,536 bytes
    // holds its first 65,530 bytes. Only those are searched; the piece is read once.
    const size_t header = 6;
    const auto with_needle_at = [&](size_t at) {
        std::vector<unsigned char> data(70000 - header, 'x');
        if (at != SIZE_MAX) std::copy_n("needle", 6, data.begin() + at);
        const std::vector<unsigned char> script = PushScript(data);
        BOOST_REQUIRE_EQUAL(script.size(), 70000U);
        return script;
    };
    int pieces = 0;
    BOOST_CHECK(Test(Contains("needle"), with_needle_at(1000), Paid(), &pieces) == Match::YES);
    BOOST_CHECK(Test(Contains("needle"), with_needle_at(SEARCHED_SCRIPT_BYTES - header - 6), Paid(), &pieces) == Match::YES);
    BOOST_CHECK_EQUAL(pieces, 2);
    // Across the end of the piece, after it, or nowhere: not known.
    BOOST_CHECK(Test(Contains("needle"), with_needle_at(SEARCHED_SCRIPT_BYTES - header - 3)) == Match::UNKNOWN);
    BOOST_CHECK(Test(Contains("needle"), with_needle_at(69000)) == Match::UNKNOWN);
    BOOST_CHECK(Test(Contains("needle"), with_needle_at(SIZE_MAX)) == Match::UNKNOWN);
    // But a key the searched bytes contradict decides.
    OutputFilter both = Contains("needle");
    both.prefix = Bytes("y");
    BOOST_CHECK(Test(both, with_needle_at(69000)) == Match::NO);
    both.prefix = Bytes("x");
    BOOST_CHECK(Test(both, with_needle_at(69000)) == Match::UNKNOWN);
    // A cheap key that fails decides before any script is read.
    pieces = 0;
    both.min_data_size = 70000;
    BOOST_CHECK(Test(both, with_needle_at(1000), Paid(), &pieces) == Match::NO);
    BOOST_CHECK_EQUAL(pieces, 0);

    // A script longer than its head but within the piece is searched whole: no match is a decided no.
    const std::vector<unsigned char> medium = PushScript(std::vector<unsigned char>(60000, 'x'));
    BOOST_CHECK(Test(Contains("needle"), medium) == Match::NO);
    // So is a long script whose data all lies in the piece (pushes of no bytes follow it).
    std::vector<unsigned char> padded = TextScript("short data");
    padded.insert(padded.end(), 70000 - padded.size(), OP_0);
    BOOST_CHECK(Test(Contains("needle"), padded) == Match::NO);

    // prefix: the head decides when its data is long enough, without a read...
    pieces = 0;
    BOOST_CHECK(Test(Prefix("xxx"), with_needle_at(1000), Paid(), &pieces) == Match::YES);
    BOOST_CHECK(Test(Prefix("xxy"), with_needle_at(1000), Paid(), &pieces) == Match::NO);
    BOOST_CHECK_EQUAL(pieces, 0);
    // ...and the piece when the data begins after the head.
    const std::vector<unsigned char> late = LateDataScript(5000, Bytes("{\"p\":\"fec-20\"}"));
    BOOST_CHECK(Test(Prefix("{\"p\":"), late, Paid(), &pieces) == Match::YES);
    BOOST_CHECK(Test(Prefix("{\"q\":"), late, Paid(), &pieces) == Match::NO);
    BOOST_CHECK_EQUAL(pieces, 2);
    // Data that begins after the piece cannot be tested.
    BOOST_CHECK(Test(Prefix("{\"p\":"), LateDataScript(70000, Bytes("{\"p\":"))) == Match::UNKNOWN);

    // A piece that cannot be read.
    BOOST_CHECK(Examine(Contains("needle"), RowOf(with_needle_at(1000)), [](std::vector<unsigned char>&) { return false; }) == Match::FAILED);
}

BOOST_AUTO_TEST_CASE(paid_by_mweb_refused)
{
    // An MWEB address is refused: it has no script, and the script GetScriptForDestination makes of it is empty, which
    // would match every output paid by a coin with an empty script.
    const StealthAddress mweb = StealthAddress::Random();
    CScript script;
    BOOST_CHECK(ParsePayer(EncodeDestination(mweb), script) == PayerText::MWEB);
    BOOST_CHECK(GetScriptForDestination(mweb).empty());
    OutputFilter empty_payer;
    empty_payer.paid_by = GetScriptForDestination(mweb);
    TxBrief paid_by_empty = Paid();
    paid_by_empty.paid_by = CScript();
    BOOST_CHECK(Test(empty_payer, TextScript("anything"), paid_by_empty) == Match::YES);

    // An address of this chain gives its script.
    CKey key;
    key.MakeNewKey(true);
    for (const CTxDestination& destination : std::vector<CTxDestination>{PKHash(key.GetPubKey()), WitnessV0KeyHash(key.GetPubKey())}) {
        script = CScript();
        BOOST_CHECK(ParsePayer(EncodeDestination(destination), script) == PayerText::SCRIPT);
        BOOST_CHECK(script == GetScriptForDestination(destination));
    }
    // Otherwise a script in hex, in either case, of 1 to 10,000 bytes.
    const std::string payer_hex = HexStr(PayerScript());
    BOOST_CHECK(ParsePayer(payer_hex, script) == PayerText::SCRIPT);
    BOOST_CHECK(script == PayerScript());
    BOOST_CHECK(ParsePayer(ToUpper(payer_hex), script) == PayerText::SCRIPT);
    BOOST_CHECK(script == PayerScript());
    BOOST_CHECK(ParsePayer(std::string(2 * MAX_SCRIPT_SIZE, 'a'), script) == PayerText::SCRIPT);
    BOOST_CHECK_EQUAL(script.size(), size_t{MAX_SCRIPT_SIZE});
    for (const std::string& text : {std::string{}, std::string(2 * MAX_SCRIPT_SIZE + 2, 'a'), std::string("abc"),
                                    std::string("zz"), std::string(" 51"), payer_hex + " "}) {
        BOOST_CHECK(ParsePayer(text, script) == PayerText::INVALID);
    }
}

BOOST_AUTO_TEST_SUITE_END()
