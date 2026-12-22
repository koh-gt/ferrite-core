// Copyright (c) 2026 The Ferrite Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <fext/moderation.h>

#include <fext/query.h>
#include <fext/text.h>
#include <opreturn/format.h>
#include <opreturn/script.h>
#include <script/standard.h>
#include <test/util/opreturn.h>
#include <test/util/setup_common.h>

#include <boost/test/unit_test.hpp>

#include <chrono>
#include <memory>
#include <string>
#include <vector>

using namespace fext;
using opreturn::RowKey;
using opreturn::RowView;
using opreturn::TxBrief;
using opreturn::test::FakeRecord;
using opreturn::test::OneDataPush;

namespace {

Span<const unsigned char> Bytes(const std::string& text)
{
    return MakeUCharSpan(text);
}

const TextKey KEY{0x0123456789abcdefULL, 0xfedcba9876543210ULL};
const TextKey OTHER_KEY{1, 2};

uint256 Id(uint32_t n)
{
    uint256 id;
    WriteLE32(id.begin(), n);
    *(id.end() - 1) = 0x5a;
    return id;
}

CScript Payer(uint32_t n)
{
    uint160 key;
    WriteLE32(key.begin(), n);
    return GetScriptForDestination(PKHash(key));
}

std::vector<unsigned char> TextScript(const std::string& text)
{
    return OneDataPush(std::vector<unsigned char>(text.begin(), text.end()));
}

//! A row of transaction `n` paid by Payer(n), with this text.
RowView Row(uint32_t n, const std::string& text, uint32_t vout = 0)
{
    RowView row;
    row.key = {int32_t(n), 0};
    row.vout = vout;
    const std::vector<unsigned char> script{TextScript(text)};
    const opreturn::ParsedScript parsed{opreturn::ParseOpReturn(script, opreturn::PARSE_FACTS)};
    row.flags = parsed.flags;
    row.script_size = uint32_t(script.size());
    row.data_size = uint32_t(parsed.data_size);
    row.script_prefix = script;
    row.tx.txid = Id(n);
    row.tx.paid_by_kind = opreturn::PaidByKind::SCRIPT;
    row.tx.paid_by = Payer(n);
    row.tx.n_rows = 1;
    return row;
}

Optional<uint64_t> TextHashOf(const std::string& text, const TextKey& key = KEY)
{
    return TextHash(key, Bytes(text));
}

} // namespace

BOOST_FIXTURE_TEST_SUITE(fext_moderation_tests, BasicTestingSetup)

//! Texts that look alike share their hash: letter case, white space, invisible characters, direction controls, tag
//! characters and combining marks do not change it; other letters do, and so does another key. A text with nothing
//! visible has no hash.
BOOST_AUTO_TEST_CASE(text_hash_of_skeleton)
{
    const Optional<uint64_t> plain{TextHashOf("Buy cheap coins now")};
    BOOST_REQUIRE(plain);
    for (const std::string& alike : {std::string{"BUY CHEAP COINS NOW"}, std::string{"Buy\xC2\xA0" "cheap\tcoins  now"},
                                     std::string{"Bu\xE2\x80\x8By che\xE2\x80\x8D" "ap co\xE2\x81\xA0ins now"},
                                     std::string{"Buy cheap \xE2\x80\xAE" "coins now"}, std::string{"Buy ch\xF3\xA0\x81\xA5" "eap coins now"},
                                     std::string{"Bu\xCC\x81y cheap coins now"}, std::string{"buycheapcoinsnow"}}) {
        BOOST_CHECK_MESSAGE(TextHashOf(alike) == plain, alike);
    }
    BOOST_CHECK(TextHashOf("Buy cheap coins later") != plain);
    BOOST_CHECK(TextHashOf("Buy cheap coins now", OTHER_KEY) != plain);
    for (const std::string& blank : {std::string{}, std::string{"   \n\t"}, std::string{"\xE2\x80\x8B\xE2\x80\x8F"}, std::string{"\xCC\x81\xCC\x82"}}) {
        BOOST_CHECK(!TextHashOf(blank));
    }
}

BOOST_AUTO_TEST_CASE(plain_ascii)
{
    BOOST_CHECK(IsPlainAscii(Bytes("")));
    BOOST_CHECK(IsPlainAscii(Bytes("Hello, world!\nSecond line ~")));
    BOOST_CHECK(IsPlainAscii(Bytes("tab\there, and lines that end with CR LF\r\nor CR\r")));
    for (const std::string& other : {std::string{"vertical tab\v"}, std::string{"form feed\f"}, std::string{"caf\xC3\xA9"},
                                     std::string{"zero\xE2\x80\x8Bwidth"}, std::string{"nul", 4}, std::string{"del\x7f"}, std::string{"escape\x1b[1m"}}) {
        BOOST_CHECK_MESSAGE(!IsPlainAscii(Bytes(other)), other);
    }
}

//! The first message met with a text stays shown, also when it is met again; every other one is a repeat; a full
//! table remembers no new text, which then stays shown.
BOOST_AUTO_TEST_CASE(met_texts)
{
    MetTexts met;
    BOOST_CHECK(met.Meet(10, 1) == MetTexts::Met::FIRST);
    BOOST_CHECK(met.Meet(10, 2) == MetTexts::Met::REPEAT);
    BOOST_CHECK(met.Meet(10, 1) == MetTexts::Met::FIRST);
    BOOST_CHECK(met.Meet(11, 2) == MetTexts::Met::FIRST);
    // A hash of 0 and one that collides in its slot are texts like the others.
    BOOST_CHECK(met.Meet(0, 3) == MetTexts::Met::FIRST);
    BOOST_CHECK(met.Meet(0, 4) == MetTexts::Met::REPEAT);
    BOOST_CHECK(met.Meet(10 + MetTexts::SLOTS, 5) == MetTexts::Met::FIRST);
    BOOST_CHECK_EQUAL(met.Count(), 4U);
    for (uint64_t text = 1000; met.Count() < MetTexts::MAX_TEXTS; ++text) met.Meet(text * 7919, text);
    BOOST_CHECK(met.Full());
    const uint64_t new_text{uint64_t{1} << 40};
    BOOST_CHECK(met.Meet(new_text, 99) == MetTexts::Met::UNTRACKED);
    BOOST_CHECK(met.Meet(new_text, 98) == MetTexts::Met::UNTRACKED);
    BOOST_CHECK(met.Meet(10, 2) == MetTexts::Met::REPEAT);
    BOOST_CHECK(met.Untracked());
    met.Clear();
    BOOST_CHECK_EQUAL(met.Count(), 0U);
    BOOST_CHECK(!met.Untracked());
    BOOST_CHECK(met.Meet(10, 2) == MetTexts::Met::FIRST);

    // A table made smaller for a test: 8 slots hold 6 texts; it says when a text was not remembered.
    MetTexts::SetSlotsForTest(8);
    MetTexts small;
    for (uint64_t text = 1; text <= 6; ++text) BOOST_CHECK(small.Meet(text, text) == MetTexts::Met::FIRST);
    BOOST_CHECK(small.Full() && !small.Untracked());
    BOOST_CHECK(small.Meet(7, 7) == MetTexts::Met::UNTRACKED);
    BOOST_CHECK(small.Untracked());
    BOOST_CHECK(small.Meet(1, 8) == MetTexts::Met::REPEAT);
    MetTexts::SetSlotsForTest(0);

    // A first message hidden by hand hands its text over to the next message met with it.
    MetTexts handed;
    BOOST_CHECK(handed.Meet(20, MessageId(KEY, Id(1), 0)) == MetTexts::Met::FIRST);
    BOOST_CHECK(handed.Meet(20, MessageId(KEY, Id(2), 0)) == MetTexts::Met::REPEAT);
    handed.SetHidden({COutPoint(Id(1), 0)}, KEY);
    BOOST_CHECK(handed.Meet(20, MessageId(KEY, Id(2), 0)) == MetTexts::Met::FIRST);
    BOOST_CHECK(handed.Meet(20, MessageId(KEY, Id(3), 0)) == MetTexts::Met::REPEAT);
    BOOST_CHECK(handed.Meet(20, MessageId(KEY, Id(2), 0)) == MetTexts::Met::FIRST);

    // IsRepeat says of a message what Meet would say, and enters nothing: asked first, a message is no text's first.
    MetTexts asked;
    BOOST_CHECK(!asked.IsRepeat(30, 1));
    BOOST_CHECK_EQUAL(asked.Count(), 0U);
    BOOST_CHECK(asked.Meet(30, 2) == MetTexts::Met::FIRST);
    BOOST_CHECK(asked.IsRepeat(30, 1));
    BOOST_CHECK(!asked.IsRepeat(30, 2));
    BOOST_CHECK(!asked.IsRepeat(31, 1));
    // A hash of 0, and one that collides in its slot with a text met.
    BOOST_CHECK(asked.Meet(0, 3) == MetTexts::Met::FIRST);
    BOOST_CHECK(asked.IsRepeat(0, 4) && !asked.IsRepeat(0, 3));
    BOOST_CHECK(!asked.IsRepeat(30 + MetTexts::SLOTS, 1));
    BOOST_CHECK_EQUAL(asked.Count(), 2U);
    // A text whose first message was hidden by hand is free for the next message, as Meet has it.
    BOOST_CHECK(handed.IsRepeat(20, MessageId(KEY, Id(3), 0)));
    handed.SetHidden({COutPoint(Id(2), 0)}, KEY);
    BOOST_CHECK(!handed.IsRepeat(20, MessageId(KEY, Id(3), 0)));
    // A full table: a text that it does not hold is no repeat, and asking does not count as a text not remembered.
    MetTexts::SetSlotsForTest(8);
    MetTexts full;
    for (uint64_t text = 1; text <= 6; ++text) BOOST_CHECK(full.Meet(text, text) == MetTexts::Met::FIRST);
    BOOST_CHECK(!full.IsRepeat(7, 7) && full.IsRepeat(1, 8));
    BOOST_CHECK(full.Full() && !full.Untracked());
    MetTexts::SetSlotsForTest(0);
}

//! A file whose first line names its list and a version above this program's (all digits, without a leading zero) was
//! made by a newer version (left alone, not set aside), whatever the number of its digits; any other first line was
//! not, whatever follows it.
BOOST_AUTO_TEST_CASE(newer_versions_known)
{
    BOOST_CHECK(MadeByNewerVersion(ListKind::HIDDEN_MESSAGES, Bytes("fext-hidden-messages 2\nanything at all\n")));
    BOOST_CHECK(MadeByNewerVersion(ListKind::HIDDEN_MESSAGES, Bytes("fext-hidden-messages 2")));
    BOOST_CHECK(MadeByNewerVersion(ListKind::HIDDEN_MESSAGES, Bytes("fext-hidden-messages 10\n")));
    BOOST_CHECK(MadeByNewerVersion(ListKind::HIDDEN_TEXTS, Bytes("fext-hidden-texts 3 0123456789abcdef\r\n")));
    BOOST_CHECK(MadeByNewerVersion(ListKind::MUTED_PAYERS, Bytes("fext-muted-payers 123456789012345678901234567890\n")));
    BOOST_CHECK(MadeByNewerVersion(ListKind::TEXT_KEY, Bytes("fext-text-key 2\n")));
    // More digits than any integer of the program holds, and a first line longer than this program writes.
    const std::string fifty_digits{"12345678901234567890123456789012345678901234567890"};
    BOOST_CHECK(MadeByNewerVersion(ListKind::HIDDEN_MESSAGES, Bytes("fext-hidden-messages " + fifty_digits + "\n")));
    BOOST_CHECK(MadeByNewerVersion(ListKind::HIDDEN_TEXTS, Bytes("fext-hidden-texts " + fifty_digits + fifty_digits + " 0123456789abcdef\n")));
    for (const std::string& not_newer : {std::string{"fext-hidden-messages 1\n"}, std::string{"fext-hidden-messages 0\n"}, std::string{"fext-hidden-messages 01\n"},
                                         std::string{"fext-hidden-messages 02\n"}, std::string{"fext-hidden-messages 0" + fifty_digits + "\n"},
                                         std::string{"fext-muted-payers 2\n"}, std::string{"fext-hidden-messages 2x\n"}, std::string{"fext-hidden-messages  2\n"},
                                         std::string{"fext-hidden-messages -2\n"}, std::string{"fext-hidden-messages\n"}, std::string{"\xff fext-hidden-messages 2\n"},
                                         std::string{}}) {
        BOOST_CHECK_MESSAGE(!MadeByNewerVersion(ListKind::HIDDEN_MESSAGES, Bytes(not_newer)), not_newer);
    }
}

//! Each list's file reads back as the list it was written from; repeated entries are left out; a CR before each LF
//! is allowed.
BOOST_AUTO_TEST_CASE(files_round_trip)
{
    const std::vector<HiddenMessage> messages{{Id(1), 0, 120, 1700000000}, {Id(2), 7, -1, 0}, {Id(3), 4294967295U, 2147483647, 9223372036854775807LL}};
    std::vector<HiddenMessage> messages_read;
    const std::string messages_file{WriteHiddenMessages(messages)};
    BOOST_CHECK(messages_file.compare(0, 23, "fext-hidden-messages 1\n") == 0);
    BOOST_REQUIRE(ParseHiddenMessages(Bytes(messages_file), messages_read));
    BOOST_REQUIRE_EQUAL(messages_read.size(), messages.size());
    for (size_t i = 0; i < messages.size(); ++i) {
        BOOST_CHECK(messages_read[i].txid == messages[i].txid && messages_read[i].vout == messages[i].vout &&
                    messages_read[i].height == messages[i].height && messages_read[i].added == messages[i].added);
    }
    BOOST_REQUIRE(ParseHiddenMessages(Bytes(messages_file + messages_file.substr(messages_file.find('\n') + 1)), messages_read));
    BOOST_CHECK_EQUAL(messages_read.size(), messages.size());

    const std::vector<MutedPayer> payers{{Payer(1), 5}, {CScript() << OP_TRUE, 6}};
    std::vector<MutedPayer> payers_read;
    BOOST_REQUIRE(ParseMutedPayers(Bytes(WriteMutedPayers(payers)), payers_read));
    BOOST_REQUIRE_EQUAL(payers_read.size(), 2U);
    BOOST_CHECK(payers_read[0].script == payers[0].script && payers_read[1].script == payers[1].script && payers_read[1].added == 6);

    const std::vector<HiddenText> texts{{*TextHashOf("spam"), 7, "spam \xE2\x86\xB5 more"}, {0, 8, ""}};
    std::vector<HiddenText> texts_read;
    const std::string texts_file{WriteHiddenTexts(texts, KEY)};
    BOOST_REQUIRE(ParseHiddenTexts(Bytes(texts_file), KEY, texts_read));
    BOOST_REQUIRE_EQUAL(texts_read.size(), 2U);
    BOOST_CHECK(texts_read[0].hash == texts[0].hash && texts_read[0].sample == texts[0].sample && texts_read[1].sample.empty());
    // Hashes made with another key are not used with this one.
    BOOST_CHECK(!ParseHiddenTexts(Bytes(texts_file), OTHER_KEY, texts_read));

    TextKey key_read;
    BOOST_REQUIRE(ParseTextKey(Bytes(WriteTextKey(KEY)), key_read));
    BOOST_CHECK(key_read == KEY);

    std::string crlf;
    for (const char c : WriteMutedPayers(payers)) crlf += c == '\n' ? std::string{"\r\n"} : std::string{c};
    BOOST_CHECK(ParseMutedPayers(Bytes(crlf), payers_read));
    // An empty list is its first line alone.
    BOOST_CHECK(ParseHiddenMessages(Bytes(WriteHiddenMessages({})), messages_read) && messages_read.empty());
}

//! A file that is not exactly the format is refused as a whole: the caller sets it aside.
BOOST_AUTO_TEST_CASE(damaged_files_refused)
{
    const std::string good{WriteHiddenMessages({{Id(1), 0, 120, 1700000000}})};
    const std::string entry{good.substr(good.find('\n') + 1)};
    std::vector<HiddenMessage> out;
    BOOST_CHECK(ParseHiddenMessages(Bytes(good), out));
    const std::string txid{Id(1).GetHex()};
    for (const std::string& bad : {
             std::string{},                                                     // no first line
             std::string{"fext-hidden-messages 1"},                             // no LF at the end
             std::string{"fext-hidden-messages 2\n"},                           // a newer version
             std::string{"fext-muted-payers 1\n"},                              // another list
             std::string{"fext-hidden-messages 1 x\n"},                         // a field too many
             std::string{"fext-hidden-messages 1\n" + txid + " 0 120\n"},       // a field too few
             std::string{"fext-hidden-messages 1\n" + txid + " 0 120 1700000000 9\n"},
             std::string{"fext-hidden-messages 1\n" + txid + "  0 120 1700000000\n"}, // two spaces
             std::string{"fext-hidden-messages 1\n" + txid.substr(1) + " 0 120 1700000000\n"},
             std::string{"fext-hidden-messages 1\nZ" + txid.substr(1) + " 0 120 1700000000\n"},
             std::string{"fext-hidden-messages 1\nA" + txid.substr(1) + " 0 120 1700000000\n"}, // upper case
             std::string{"fext-hidden-messages 1\n" + txid + " 4294967296 120 1700000000\n"},   // vout too large
             std::string{"fext-hidden-messages 1\n" + txid + " 00 120 1700000000\n"},           // leading zero
             std::string{"fext-hidden-messages 1\n" + txid + " +1 120 1700000000\n"},
             std::string{"fext-hidden-messages 1\n" + txid + " 0 -2 1700000000\n"},             // height below -1
             std::string{"fext-hidden-messages 1\n" + txid + " 0 120 -5\n"},                    // a time before 1970
             std::string{"fext-hidden-messages 1\n" + txid + " 0 120 99999999999999999999\n"},  // out of range
             std::string{"fext-hidden-messages 1\n" + txid + " 0 120 1700000000\n", 23 + 64} + std::string{"\0", 1} + "\n",
             good + "\xC3\xA9\n",                                               // not ASCII
             good + "\n",                                                       // an empty line
         }) {
        BOOST_CHECK_MESSAGE(!ParseHiddenMessages(Bytes(bad), out), bad);
        BOOST_CHECK(out.empty());
    }
    // More entries than the list holds, and more bytes than such a list can have.
    std::string many{"fext-hidden-messages 1\n"};
    for (uint32_t n = 0; n <= MAX_HIDDEN_MESSAGES; ++n) many += Id(n).GetHex() + " 0 1 2\n";
    BOOST_CHECK(!ParseHiddenMessages(Bytes(many), out));
    BOOST_CHECK(!ParseHiddenMessages(Bytes(good + std::string(MaxFileBytes(ListKind::HIDDEN_MESSAGES), 'a')), out));

    std::vector<MutedPayer> payers;
    // A script longer than the longest that has an address.
    BOOST_CHECK(!ParseMutedPayers(Bytes("fext-muted-payers 1\n" + std::string(2 * (MAX_MUTED_SCRIPT_BYTES + 1), 'a') + " 0\n"), payers));
    BOOST_CHECK(!ParseMutedPayers(Bytes("fext-muted-payers 1\nabc 0\n"), payers));
    std::vector<HiddenText> texts;
    const std::string texts_header{WriteHiddenTexts({}, KEY)};
    BOOST_CHECK(ParseHiddenTexts(Bytes(texts_header), KEY, texts));
    BOOST_CHECK(!ParseHiddenTexts(Bytes("fext-hidden-texts 1\n"), KEY, texts));
    BOOST_CHECK(!ParseHiddenTexts(Bytes(texts_header + "0123456789abcdef 1 " + std::string(2 * (MAX_TEXT_SAMPLE_BYTES + 1), 'a') + "\n"), KEY, texts));
    BOOST_CHECK(!ParseHiddenTexts(Bytes(texts_header + "0123456789abcde 1 -\n"), KEY, texts));
    TextKey key;
    BOOST_CHECK(!ParseTextKey(Bytes("fext-text-key 1\n0123\n"), key));
    BOOST_CHECK(!ParseTextKey(Bytes(WriteTextKey(KEY) + "\n"), key));
}

//! The written files stay within the bounds a reader takes: a full list at its longest fits.
BOOST_AUTO_TEST_CASE(full_lists_fit)
{
    std::vector<HiddenMessage> messages;
    for (uint32_t n = 0; n < MAX_HIDDEN_MESSAGES; ++n) messages.push_back({Id(n), 4294967295U, -1, 9223372036854775807LL});
    const std::string messages_file{WriteHiddenMessages(messages)};
    BOOST_CHECK(messages_file.size() <= MaxFileBytes(ListKind::HIDDEN_MESSAGES));
    std::vector<HiddenMessage> read;
    BOOST_CHECK(ParseHiddenMessages(Bytes(messages_file), read) && read.size() == MAX_HIDDEN_MESSAGES);
    std::vector<HiddenText> texts;
    for (uint32_t n = 0; n < MAX_HIDDEN_TEXTS; ++n) texts.push_back({n, 9223372036854775807LL, std::string(MAX_TEXT_SAMPLE_BYTES, 'x')});
    BOOST_CHECK(WriteHiddenTexts(texts, KEY).size() <= MaxFileBytes(ListKind::HIDDEN_TEXTS));
    std::vector<MutedPayer> payers;
    for (uint32_t n = 0; n < MAX_MUTED_PAYERS; ++n) {
        const std::vector<unsigned char> bytes(MAX_MUTED_SCRIPT_BYTES, uint8_t(n));
        payers.push_back({CScript(bytes.begin(), bytes.end()), 9223372036854775807LL});
    }
    BOOST_CHECK(WriteMutedPayers(payers).size() <= MaxFileBytes(ListKind::MUTED_PAYERS));
    // A sample is cut before a sequence that would not fit whole.
    BOOST_CHECK_EQUAL(CutUtf8("ab\xE2\x86\xB5" "c", 4), "ab");
    BOOST_CHECK_EQUAL(CutUtf8("ab\xE2\x86\xB5" "c", 5), "ab\xE2\x86\xB5");
}

//! The rules of the lists: a muted payer and a hidden message by the row's facts; a hidden text by the hash of the
//! text in the script's head, whatever invisible characters a copy holds; repeated texts by the order the rows are
//! decided in.
BOOST_AUTO_TEST_CASE(rules_of_the_lists)
{
    auto set{std::make_shared<ModerationSet>()};
    set->key = KEY;
    set->muted.insert(Payer(2));
    set->hidden.insert(COutPoint(Id(3), 1));
    set->texts.insert(*TextHashOf("hidden words"));
    RowFilter filter;
    filter.moderation = set;
    BOOST_CHECK(PassesRules(Row(1, "a"), filter));
    BOOST_CHECK(!PassesRules(Row(2, "a"), filter));
    BOOST_CHECK(PassesRules(Row(3, "a", 0), filter));
    BOOST_CHECK(!PassesRules(Row(3, "a", 1), filter));
    BOOST_CHECK(ReadsText(filter));
    MetTexts met;
    BOOST_CHECK(PassesHeadRules(Row(4, "other words"), filter, &met));
    BOOST_CHECK(!PassesHeadRules(Row(4, "HIDDEN \xE2\x80\x8Bwords"), filter, &met));
    BOOST_CHECK(!PassesHeadRules(Row(4, "hid\xC2\xAD" "den\xC2\xA0words"), filter, &met));
    // Without a text rule nothing is read.
    RowFilter rules_only;
    rules_only.moderation = std::make_shared<ModerationSet>();
    BOOST_CHECK(!ReadsText(rules_only));

    filter.hide_repeated = true;
    BOOST_CHECK(PassesHeadRules(Row(5, "repeated"), filter, &met));
    BOOST_CHECK(!PassesHeadRules(Row(6, "REPEATED"), filter, &met));
    BOOST_CHECK(PassesHeadRules(Row(5, "repeated"), filter, &met));
    // A text with nothing visible is never a repeat.
    BOOST_CHECK(PassesHeadRules(Row(7, "\xE2\x80\x8B"), filter, &met));
    BOOST_CHECK(PassesHeadRules(Row(8, "\xE2\x80\x8B"), filter, &met));

    // ASCII only and the search read the data, as far as the search reads.
    RowFilter ascii;
    ascii.ascii_only = true;
    const std::vector<unsigned char> plain{TextScript("plain text\nline two")};
    const std::vector<unsigned char> accented{TextScript("caf\xC3\xA9")};
    const uint16_t plain_flags{opreturn::ParseOpReturn(plain, opreturn::PARSE_FACTS).flags};
    const uint16_t accented_flags{opreturn::ParseOpReturn(accented, opreturn::PARSE_FACTS).flags};
    BOOST_CHECK(MatchesText(plain, plain_flags, ascii, nullptr) == MatchResult::MATCH);
    BOOST_CHECK(MatchesText(accented, accented_flags, ascii, nullptr) == MatchResult::NO_MATCH);
    ascii.text = std::make_shared<const TextNeedle>(std::string{"LINE"});
    BOOST_CHECK(MatchesText(plain, plain_flags, ascii, nullptr) == MatchResult::MATCH);
}

//! A scan applies the lists' rules to every row it decides, and hides repeated texts in the order it reads: newest
//! first, the newest copy stays.
BOOST_AUTO_TEST_CASE(scan_with_the_lists)
{
    FakeRecord record;
    const std::vector<std::string> texts{"same text", "muted", "hidden", "SAME \xE2\x80\x8Btext", "caf\xC3\xA9", "same text"};
    for (size_t h = 0; h < texts.size(); ++h) {
        const RowView row{Row(uint32_t(h), texts[h])};
        record.AddRow({int32_t(h), 0}, TextScript(texts[h]), row.tx);
    }
    record.Show({{0, int32_t(texts.size()) - 1}});
    auto set{std::make_shared<ModerationSet>()};
    set->key = KEY;
    set->muted.insert(Payer(1));
    set->hidden.insert(COutPoint(Id(2), 0));
    RowFilter filter;
    filter.moderation = set;
    filter.hide_repeated = true;
    // Time for every row: what the scans find must not depend on how fast the computer is.
    ScanRequest request;
    request.slice = std::chrono::minutes{1};
    MetTexts met;
    ScanResult result{Scan(record, request, filter, nullptr, &met)};
    BOOST_REQUIRE_EQUAL(result.found.size(), 2U);
    BOOST_CHECK(result.found[0] == (RowKey{5, 0}));
    BOOST_CHECK(result.found[1] == (RowKey{4, 0}));
    // Read again (a list read anew): the same rows, the copy shown stays the one met first.
    result = Scan(record, request, filter, nullptr, &met);
    BOOST_CHECK_EQUAL(result.found.size(), 2U);
    filter.ascii_only = true;
    result = Scan(record, request, filter, nullptr, &met);
    BOOST_REQUIRE_EQUAL(result.found.size(), 1U);
    BOOST_CHECK(result.found[0] == (RowKey{5, 0}));

    // Each row decided on its own, newest first with a table of its own, as a scan decides it.
    filter.ascii_only = false;
    MetTexts one_by_one;
    ScanResult reads;
    reads.visibility = record.getVisibility();
    std::vector<unsigned char> script;
    std::vector<RowKey> passed;
    for (int32_t h = int32_t(texts.size()) - 1; h >= 0; --h) {
        RowView row;
        BOOST_REQUIRE(record.readRow({h, 0}, row, reads.visibility) == opreturn::ReadResult::FOUND);
        if (DecideRow(record, row, filter, nullptr, &one_by_one, script, reads) == MatchResult::MATCH) passed.push_back(row.key);
    }
    BOOST_CHECK(passed == (std::vector<RowKey>{{5, 0}, {4, 0}}));
}

//! What replacing a filter does to the rows it passes: a switch turned on, a higher minimum fee rate and an entry added
//! to a list only hide (hidden messages alone are told by their ids); hidden messages taken out alone show only those
//! messages (told by their ids too); a switch turned off, a lower rate, another entry taken out, a message shown again
//! with any other change, another key of the hidden texts, a table of texts met that starts again, and another search
//! may show rows.
BOOST_AUTO_TEST_CASE(filters_compared)
{
    const auto lists = [](std::vector<COutPoint> hidden, std::vector<CScript> muted, std::vector<uint64_t> texts, TextKey key = KEY,
                          uint64_t repeated_epoch = 1) {
        auto set{std::make_shared<ModerationSet>()};
        set->hidden.insert(hidden.begin(), hidden.end());
        set->muted.insert(muted.begin(), muted.end());
        set->texts.insert(texts.begin(), texts.end());
        set->key = key;
        set->repeated_epoch = repeated_epoch;
        return set;
    };
    RowFilter before;
    before.moderation = lists({COutPoint(Id(1), 0)}, {Payer(1)}, {7});
    RowFilter after{before};
    after.moderation = lists({COutPoint(Id(1), 0)}, {Payer(1)}, {7});
    BOOST_CHECK(CompareFilters(before, after) == FilterChange::SAME);

    // A message hidden, told by its id; shown again, told by its id too.
    after.moderation = lists({COutPoint(Id(1), 0), COutPoint(Id(2), 1)}, {Payer(1)}, {7});
    std::vector<COutPoint> hidden;
    std::vector<COutPoint> shown;
    BOOST_CHECK(CompareFilters(before, after, &hidden, &shown) == FilterChange::HIDES_MESSAGES);
    BOOST_CHECK(hidden == std::vector<COutPoint>{COutPoint(Id(2), 1)});
    BOOST_CHECK(shown.empty());
    hidden.clear();
    BOOST_CHECK(CompareFilters(after, before, &hidden, &shown) == FilterChange::SHOWS_MESSAGES);
    BOOST_CHECK(shown == std::vector<COutPoint>{COutPoint(Id(2), 1)});
    BOOST_CHECK(hidden.empty());
    // Both at once (one shown again, another hidden), or shown again with a payer muted or a rule tightened: OTHER.
    RowFilter swapped{before};
    swapped.moderation = lists({COutPoint(Id(2), 1)}, {Payer(1)}, {7});
    BOOST_CHECK(CompareFilters(before, swapped) == FilterChange::OTHER);
    RowFilter shown_and_muted{before};
    shown_and_muted.moderation = lists({}, {Payer(1), Payer(2)}, {7});
    BOOST_CHECK(CompareFilters(before, shown_and_muted) == FilterChange::OTHER);
    RowFilter shown_and_stricter{before};
    shown_and_stricter.moderation = lists({}, {Payer(1)}, {7});
    shown_and_stricter.min_fee_rate = 1000;
    BOOST_CHECK(CompareFilters(before, shown_and_stricter) == FilterChange::OTHER);
    shown_and_stricter.min_fee_rate = 0;
    BOOST_CHECK(CompareFilters(before, shown_and_stricter) == FilterChange::SHOWS_MESSAGES);
    // A payer muted, or a text hidden (with a message too): the loader decides which rows.
    after.moderation = lists({COutPoint(Id(1), 0)}, {Payer(1), Payer(2)}, {7});
    BOOST_CHECK(CompareFilters(before, after) == FilterChange::HIDES);
    BOOST_CHECK(CompareFilters(after, before) == FilterChange::OTHER);
    after.moderation = lists({COutPoint(Id(1), 0), COutPoint(Id(2), 1)}, {Payer(1)}, {7, 8});
    BOOST_CHECK(CompareFilters(before, after) == FilterChange::HIDES);
    BOOST_CHECK(CompareFilters(after, before) == FilterChange::OTHER);
    // Another key gives the hidden texts other hashes.
    after.moderation = lists({COutPoint(Id(1), 0)}, {Payer(1)}, {7}, OTHER_KEY);
    BOOST_CHECK(CompareFilters(before, after) == FilterChange::OTHER);
    // A list of the same version (as the store numbers its changes) is not looked at: it is the same list.
    auto versioned_before{lists({COutPoint(Id(1), 0)}, {Payer(1)}, {7})};
    auto versioned_after{lists({COutPoint(Id(1), 0)}, {}, {7})};
    versioned_before->muted_version = versioned_after->muted_version = 5;
    RowFilter same_version{before};
    same_version.moderation = versioned_before;
    after.moderation = versioned_after;
    BOOST_CHECK(CompareFilters(same_version, after) == FilterChange::SAME);
    versioned_after->muted_version = 6;
    BOOST_CHECK(CompareFilters(same_version, after) == FilterChange::OTHER);

    // The switches, and the minimum fee rate (above its bound it counts as the bound).
    for (bool RowFilter::*rule : {&RowFilter::ascii_only, &RowFilter::hide_repeated}) {
        after = before;
        after.*rule = true;
        BOOST_CHECK(CompareFilters(before, after) == FilterChange::HIDES);
        BOOST_CHECK(CompareFilters(after, before) == FilterChange::OTHER);
    }
    after = before;
    after.hide_repeated = true;
    RowFilter restarted{after};
    restarted.moderation = lists({COutPoint(Id(1), 0)}, {Payer(1)}, {7}, KEY, 2);
    BOOST_CHECK(CompareFilters(after, restarted) == FilterChange::OTHER);
    after = before;
    after.min_fee_rate = 1000;
    BOOST_CHECK(CompareFilters(before, after) == FilterChange::HIDES);
    BOOST_CHECK(CompareFilters(after, before) == FilterChange::OTHER);
    before.min_fee_rate = MAX_MIN_FEE_RATE;
    after.min_fee_rate = MAX_MIN_FEE_RATE + 1;
    BOOST_CHECK(CompareFilters(before, after) == FilterChange::SAME);
    before.min_fee_rate = 0;

    // A search, or how far it reads.
    after = before;
    after.text = std::make_shared<const TextNeedle>(std::string{"words"});
    BOOST_CHECK(CompareFilters(before, after) == FilterChange::OTHER);
    RowFilter searched{after};
    searched.ascii_only = true;
    BOOST_CHECK(CompareFilters(after, searched) == FilterChange::HIDES);
    after = before;
    after.whole_messages = true;
    BOOST_CHECK(CompareFilters(before, after) == FilterChange::OTHER);
    after = before;
    after.paid_by = Payer(3);
    BOOST_CHECK(CompareFilters(before, after) == FilterChange::OTHER);
}

BOOST_AUTO_TEST_SUITE_END()
