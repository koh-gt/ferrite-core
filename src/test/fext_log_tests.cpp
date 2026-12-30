// Copyright (c) 2026 The Ferrite Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

/**
 * The FEXT GUI's log lines (fext/log.h): each event writes one fixed line, whose only argument is a name from a
 * fixed table, so nothing that a message or a user chose can reach the debug log through FEXT code.
 */

#include <fext/log.h>

#include <test/util/opreturn.h>
#include <test/util/setup_common.h>

#include <boost/test/unit_test.hpp>

#include <string>
#include <vector>

BOOST_FIXTURE_TEST_SUITE(fext_log_tests, BasicTestingSetup)

BOOST_AUTO_TEST_CASE(fixed_lines)
{
    // The two lines the extension wrote before this file existed are unchanged, so that the check of the
    // functional tests' logs (contrib/devtools/fext-node-logs.py) still finds them.
    BOOST_CHECK_EQUAL(fext::FormatLogLine(fext::LogEvent::HOOK_CAUGHT, 0), "FEXT: an unexpected error in the attachNode hook was caught");
    BOOST_CHECK_EQUAL(fext::FormatLogLine(fext::LogEvent::HOOK_CAUGHT, 9), "FEXT: an unexpected error in the clearSendPage hook was caught");
    BOOST_CHECK_EQUAL(fext::FormatLogLine(fext::LogEvent::RECORD_NOT_MADE), "FEXT: the OP_RETURN index could not be made");
    BOOST_CHECK_EQUAL(fext::FormatLogLine(fext::LogEvent::GUARD_CAUGHT, int64_t(fext::GuardPlace::LIST_MODEL)),
                      "FEXT: an unexpected error in the message list was caught");
    // Every caught error, of a hook or of the tab's code, starts as the log check looks for it.
    for (int64_t place = 0; place < int64_t(fext::GUARD_PLACE_COUNT); ++place) {
        const std::string line{fext::FormatLogLine(fext::LogEvent::GUARD_CAUGHT, place)};
        BOOST_CHECK_MESSAGE(line.rfind("FEXT: an unexpected error in the ", 0) == 0, line);
        BOOST_CHECK(line.find('?') == std::string::npos);
    }
    BOOST_CHECK_EQUAL(fext::FormatLogLine(fext::LogEvent::HOOK_CAUGHT, 10), "FEXT: an unexpected error in the guardSend hook was caught");
    BOOST_CHECK_EQUAL(fext::FormatLogLine(fext::LogEvent::HOOK_CAUGHT, 11), "FEXT: an unexpected error in the reviewSend hook was caught");
    for (int64_t hook = 0; hook < int64_t(fext::HOOK_COUNT); ++hook) {
        BOOST_CHECK(fext::FormatLogLine(fext::LogEvent::HOOK_CAUGHT, hook).find('?') == std::string::npos);
    }
    // A number outside a table is written as "?", never read past the table.
    BOOST_CHECK_EQUAL(fext::FormatLogLine(fext::LogEvent::HOOK_CAUGHT, int64_t(fext::HOOK_COUNT)), "FEXT: an unexpected error in the ? hook was caught");
    BOOST_CHECK_EQUAL(fext::FormatLogLine(fext::LogEvent::GUARD_CAUGHT, -1), "FEXT: an unexpected error in ? was caught");
}

BOOST_AUTO_TEST_CASE(written_once)
{
    // Log writes exactly its line, once, to the debug log.
    fext::ResetLogCountsForTest();
    const opreturn::test::LogLines log;
    fext::Log(fext::LogEvent::GUARD_CAUGHT, int64_t(fext::GuardPlace::LOADER));
    BOOST_CHECK_EQUAL(log.Containing("FEXT: an unexpected error in the FEXT loader was caught").size(), 1U);
    BOOST_CHECK_EQUAL(log.Containing("FEXT:").size(), 1U);
}

BOOST_AUTO_TEST_CASE(bounded_per_place)
{
    // A place that throws at every call writes its first lines in full, then one line per thousand with the count;
    // the count of each place is its own.
    fext::ResetLogCountsForTest();
    const opreturn::test::LogLines log;
    for (int i = 0; i < 5000; ++i) fext::Log(fext::LogEvent::GUARD_CAUGHT, int64_t(fext::GuardPlace::LIST_MODEL));
    const std::string line{"FEXT: an unexpected error in the message list was caught"};
    BOOST_CHECK_EQUAL(log.Containing(line).size(), fext::LOG_LINES_IN_FULL + 5);
    BOOST_CHECK_EQUAL(log.Containing(line + "\n").size(), fext::LOG_LINES_IN_FULL);
    for (const char* count : {"1000", "2000", "3000", "4000", "5000"}) {
        BOOST_CHECK_EQUAL(log.Containing(line + " (" + count + " times so far)").size(), 1U);
    }
    fext::Log(fext::LogEvent::GUARD_CAUGHT, int64_t(fext::GuardPlace::LOADER));
    BOOST_CHECK_EQUAL(log.Containing("FEXT: an unexpected error in the FEXT loader was caught\n").size(), 1U);
    BOOST_CHECK_EQUAL(log.Containing("FEXT:").size(), fext::LOG_LINES_IN_FULL + 6);
    fext::ResetLogCountsForTest();
}

BOOST_AUTO_TEST_SUITE_END()
