// Copyright (c) 2026 The Ferrite Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <interfaces/opreturn.h>
#include <opreturn/log.h>
#include <opreturn/names.h>
#include <opreturn/options.h>
#include <opreturn/script.h>
#include <test/util/opreturn.h>
#include <test/util/setup_common.h>
#include <tinyformat.h>
#include <util/system.h>

#include <boost/test/unit_test.hpp>

#include <limits>
#include <string>
#include <vector>

using namespace opreturn;
using opreturn::test::HOSTILE_MARKER;
using opreturn::test::HostileCorpus;
using opreturn::test::HostileSample;
using opreturn::test::LogLines;

namespace {

bool EndsWith(const std::string& text, const std::string& end)
{
    return text.size() >= end.size() && text.compare(text.size() - end.size(), end.size(), end) == 0;
}

} // namespace

BOOST_FIXTURE_TEST_SUITE(opreturn_log_tests, BasicTestingSetup)

BOOST_AUTO_TEST_CASE(formats_fixed)
{
    for (size_t i = 0; i < LOG_EVENT_COUNT; ++i) {
        const LogEvent event = LogEvent(uint8_t(i));
        const LogEventFormat& format = GetLogEventFormat(event);
        BOOST_CHECK(format.event == event);
        // One line of printable ASCII, whose only directives are "%s", one for each argument, the first first.
        const std::string text = format.text;
        BOOST_CHECK(!text.empty());
        for (const char c : text) BOOST_CHECK(c >= 0x20 && c < 0x7f);
        size_t directives = 0;
        for (size_t at = text.find('%'); at != std::string::npos; at = text.find('%', at + 2)) {
            BOOST_CHECK(at + 1 < text.size() && text[at + 1] == 's');
            ++directives;
        }
        const size_t arguments = (format.a != LogArg::NONE ? 1 : 0) + (format.b != LogArg::NONE ? 1 : 0) +
                                 (format.c != LogArg::NONE ? 1 : 0);
        BOOST_CHECK_EQUAL(directives, arguments);
        BOOST_CHECK(arguments <= LOG_MAX_ARGUMENTS);
        BOOST_CHECK(format.a != LogArg::NONE || format.b == LogArg::NONE);
        BOOST_CHECK(format.b != LogArg::NONE || format.c == LogArg::NONE);

        // The line is the record's prefix, a space and the text, and Log writes it once with its newline.
        const std::string line = FormatLogLine(event, 2, 3, 4);
        BOOST_CHECK(line.compare(0, std::string(LOG_PREFIX).size() + 1, std::string(LOG_PREFIX) + " ") == 0);
        BOOST_CHECK(line.find('\n') == std::string::npos);
        BOOST_CHECK(line.find('%') == std::string::npos);
        const LogLines lines;
        Log(event, 2, 3, 4);
        const std::vector<std::string> written = lines.Containing(LOG_PREFIX);
        if (format.bench && !LogAcceptCategory(BCLog::BENCH)) {
            BOOST_CHECK(written.empty());
        } else {
            BOOST_REQUIRE_EQUAL(written.size(), 1U);
            BOOST_CHECK(EndsWith(written[0], line + "\n"));
        }
    }
    // A value that is no event reads the table's first entry, never past its end.
    BOOST_CHECK(GetLogEventFormat(LogEvent(uint8_t(LOG_EVENT_COUNT))).event == LogEvent::OPTION_IGNORED);
    BOOST_CHECK(GetLogEventFormat(LogEvent(uint8_t{255})).event == LogEvent::OPTION_IGNORED);
}

BOOST_AUTO_TEST_CASE(arguments_from_tables)
{
    for (const Option option : {Option::INDEX, Option::MAX_SIZE, Option::REINDEX, Option::MEMPOOL}) {
        BOOST_CHECK_EQUAL(FormatLogArgument(LogArg::OPTION, int64_t(option)), OptionName(option));
    }
    BOOST_CHECK_EQUAL(FormatLogArgument(LogArg::OPTION, int64_t(Option::MEMPOOL) + 1), "?");
    BOOST_CHECK_EQUAL(FormatLogArgument(LogArg::OPTION, -1), "?");
    BOOST_CHECK_EQUAL(FormatLogArgument(LogArg::INTEGER, 0), "0");
    BOOST_CHECK_EQUAL(FormatLogArgument(LogArg::INTEGER, -5), "-5");
    BOOST_CHECK_EQUAL(FormatLogArgument(LogArg::INTEGER, std::numeric_limits<int64_t>::min()), "-9223372036854775808");
    BOOST_CHECK_EQUAL(FormatLogArgument(LogArg::INTEGER, std::numeric_limits<int64_t>::max()), "9223372036854775807");
    BOOST_CHECK_EQUAL(FormatLogArgument(LogArg::NONE, 7), "");
    BOOST_CHECK_EQUAL(FormatLogLine(LogEvent::OPTION_IGNORED, int64_t(Option::REINDEX)),
                      strprintf("%s off, so %s is ignored", LOG_PREFIX, OptionName(Option::REINDEX)));
    BOOST_CHECK_EQUAL(FormatLogLine(LogEvent::STORED_CHOICE_IGNORED, int64_t(Option::MAX_SIZE)),
                      strprintf("%s the stored choice for %s is out of range and is ignored", LOG_PREFIX, OptionName(Option::MAX_SIZE)));
    BOOST_CHECK_EQUAL(FormatLogLine(LogEvent::OPTION_IGNORED, 99), strprintf("%s off, so ? is ignored", LOG_PREFIX));

    // States and fail reasons by their names; a value that is none is "?".
    const char* const states[]{"OFF", "OPENING", "RUNNING", "BACKFILLING", "PAUSED_LOW_DISK", "STOPPING", "STOPPED", "FAILED"};
    for (uint8_t i = 0; i < STATE_COUNT; ++i) BOOST_CHECK_EQUAL(FormatLogArgument(LogArg::STATE, i), states[i]);
    BOOST_CHECK_EQUAL(FormatLogArgument(LogArg::STATE, STATE_COUNT), "?");
    BOOST_CHECK_EQUAL(FormatLogArgument(LogArg::STATE, -1), "?");
    const char* const reasons[]{"NONE", "OPEN_FAILED", "NEWER_FORMAT", "OTHER_CHAIN", "WRITE_FAILED", "READ_FAILED", "INTERNAL"};
    for (uint8_t i = 0; i < FAIL_REASON_COUNT; ++i) BOOST_CHECK_EQUAL(FormatLogArgument(LogArg::REASON, i), reasons[i]);
    BOOST_CHECK_EQUAL(FormatLogArgument(LogArg::REASON, FAIL_REASON_COUNT), "?");
    BOOST_CHECK_EQUAL(FormatLogArgument(LogArg::REASON, -1), "?");
    BOOST_CHECK_EQUAL(FormatLogLine(LogEvent::STATE, int64_t(State::RUNNING)), strprintf("%s state RUNNING", LOG_PREFIX));
    BOOST_CHECK_EQUAL(FormatLogLine(LogEvent::FAILED, int64_t(FailReason::WRITE_FAILED)), strprintf("%s state FAILED (WRITE_FAILED)", LOG_PREFIX));
    // The line of a block written takes three numbers: the height, the rows and the microseconds.
    BOOST_CHECK_EQUAL(FormatLogLine(LogEvent::BLOCK, 120, 3, 456), strprintf("%s block 120, 3 rows, 456 us", LOG_PREFIX));
    BOOST_CHECK(GetLogEventFormat(LogEvent::BLOCK).bench);
    BOOST_CHECK(GetLogEventFormat(LogEvent::CS_MAIN_HELD).bench);
    BOOST_CHECK(!GetLogEventFormat(LogEvent::STATE).bench);
    BOOST_CHECK(!GetLogEventFormat(LogEvent::FAILED).bench);
    // The lines the functional tests and operators read of the older blocks, the size limit and the disk: an older
    // block's line only with -debug=bench, as a connected block's; the others always.
    BOOST_CHECK_EQUAL(FormatLogLine(LogEvent::OLDER_BLOCK, 7, 2, 30), strprintf("%s older block 7, 2 rows, 30 us", LOG_PREFIX));
    BOOST_CHECK(GetLogEventFormat(LogEvent::OLDER_BLOCK).bench);
    BOOST_CHECK_EQUAL(FormatLogLine(LogEvent::BACKFILL_DONE, 10, 1, 0),
                      strprintf("%s older blocks read: 10 heights pruned, 1 unreadable, 0 left unread", LOG_PREFIX));
    BOOST_CHECK_EQUAL(FormatLogLine(LogEvent::TRIMMED, 500, 104857601, 104857600),
                      strprintf("%s removed the heights below 500: its files held 104857601 bytes, over the size limit of 104857600 bytes", LOG_PREFIX));
    BOOST_CHECK_EQUAL(FormatLogLine(LogEvent::DISK_LOW, 3, 1100),
                      strprintf("%s the disk has 3 MiB free and the index needs 1100 MiB free to write, so it waits", LOG_PREFIX));
    for (const LogEvent event : {LogEvent::BACKFILL_PROGRESS, LogEvent::BACKFILL_DONE, LogEvent::DISK_LOW, LogEvent::TRIMMED,
                                 LogEvent::STALE_ERASED, LogEvent::UNDO_UNREADABLE, LogEvent::UNREADABLE_FULL, LogEvent::GAPS_RESET}) {
        BOOST_CHECK(!GetLogEventFormat(event).bench);
    }
    // The list of unconfirmed outputs: its switches always, its state at each snapshot only with -debug=bench.
    BOOST_CHECK_EQUAL(FormatLogLine(LogEvent::MEMPOOL_ON, 12, 3, 1),
                      strprintf("%s the list of unconfirmed outputs is on: it took 12 transactions of the mempool, 3 more wait for room, and 1 did not fit", LOG_PREFIX));
    BOOST_CHECK_EQUAL(FormatLogLine(LogEvent::MEMPOOL_OFF), strprintf("%s the list of unconfirmed outputs is off", LOG_PREFIX));
    BOOST_CHECK_EQUAL(FormatLogLine(LogEvent::MEMPOOL_LIST, 5, 6, 7),
                      strprintf("%s unconfirmed outputs: 5 transactions, 6 outputs, 7 transactions not kept", LOG_PREFIX));
    BOOST_CHECK(!GetLogEventFormat(LogEvent::MEMPOOL_ON).bench);
    BOOST_CHECK(!GetLogEventFormat(LogEvent::MEMPOOL_OFF).bench);
    BOOST_CHECK(GetLogEventFormat(LogEvent::MEMPOOL_LIST).bench);
}

BOOST_AUTO_TEST_CASE(no_input_in_log)
{
    const std::vector<HostileSample> corpus = HostileCorpus();
    BOOST_REQUIRE(!corpus.empty());
    for (const HostileSample& sample : corpus) {
        const std::string value(sample.bytes.begin(), sample.bytes.end());
        BOOST_REQUIRE(value.find(HOSTILE_MARKER) != std::string::npos);

        // As the size limit, under either name: refused with the fixed message, which repeats nothing of the value.
        for (const char* name : {OptionName(Option::MAX_SIZE), OptionAlias(Option::MAX_SIZE)}) {
            ArgsManager args;
            args.ForceSetArg(name, value);
            const LogLines lines;
            Options options;
            std::string error;
            BOOST_CHECK(!ResolveOptions(args, {}, {}, /*gui_host=*/false, options, error));
            BOOST_CHECK_EQUAL(error, strprintf("%s must be 0 (no limit) or from 100 to 4194304 MiB", name));
            for (const std::string& line : lines.Lines()) BOOST_CHECK(line.find(HOSTILE_MARKER) == std::string::npos);
        }
        // As the values of an option that is logged when it has no effect, under both names: the lines name the
        // options only.
        {
            ArgsManager args;
            args.ForceSetArg(OptionName(Option::REINDEX), value);
            args.ForceSetArg(OptionAlias(Option::REINDEX), value);
            args.ForceSetArg(OptionAlias(Option::MAX_SIZE), "200");
            const LogLines lines;
            Options options;
            std::string error;
            BOOST_CHECK(ResolveOptions(args, {}, {}, /*gui_host=*/false, options, error));
            BOOST_CHECK_EQUAL(lines.Containing(LOG_PREFIX).size(), 2U);
            for (const std::string& line : lines.Lines()) BOOST_CHECK(line.find(HOSTILE_MARKER) == std::string::npos);
        }
        // As one of two names of an option set to different values: the message names the two names only.
        {
            ArgsManager args;
            args.ForceSetArg(OptionName(Option::INDEX), value);
            args.ForceSetArg(OptionAlias(Option::INDEX), args.GetBoolArg(OptionName(Option::INDEX), false) ? "0" : "1");
            const LogLines lines;
            Options options;
            std::string error;
            BOOST_CHECK(!ResolveOptions(args, {}, {}, /*gui_host=*/false, options, error));
            BOOST_CHECK_EQUAL(error, strprintf("%s is another name for %s, and the two are set to different values: remove %s",
                                               OptionAlias(Option::INDEX), OptionName(Option::INDEX), OptionAlias(Option::INDEX)));
            for (const std::string& line : lines.Lines()) BOOST_CHECK(line.find(HOSTILE_MARKER) == std::string::npos);
        }
        // Parsing it as data, whole or as a prefix, logs nothing at all.
        {
            const LogLines lines;
            const std::vector<unsigned char> script = opreturn::test::OneDataPush(sample.bytes);
            const ParsedScript parsed = ParseOpReturn(script);
            ParseOpReturnPrefix(Span<const unsigned char>{script}.first(script.size() / 2), parsed.flags);
            BOOST_CHECK(lines.Lines().empty());
        }
    }
}

BOOST_AUTO_TEST_SUITE_END()
