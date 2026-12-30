// Copyright (c) 2026 The Ferrite Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <fext/log.h>

#include <logging.h>
#include <opreturn/names.h>

#include <atomic>

namespace fext {
namespace {

//! The hooks' names, in the order of FextExtension::Hook.
const char* const HOOK_NAMES[HOOK_COUNT]{
    "attachNode",
    "wrapCentralWidget",
    "addTabActions",
    "addToolBarActions",
    "windowTitle",
    "usageHeader",
    "extendSendPage",
    "prepareSend",
    "describeSend",
    "clearSendPage",
    "guardSend",
    "reviewSend",
};

//! The guard places' names, in the order of GuardPlace. Each starts with "the ", so that every line of a caught
//! error starts "FEXT: an unexpected error in the ", which contrib/devtools/fext-node-logs.py looks for.
const char* const GUARD_PLACE_NAMES[GUARD_PLACE_COUNT]{
    "the message list",
    "the painting of the message list",
    "the message table",
    "the FEXT page",
    "the FEXT tab action",
    "the FEXT loader",
    "the passing on of a notification",
};
static_assert(uint8_t(GuardPlace::NOTIFICATION) + 1 == GUARD_PLACE_COUNT, "a name for every guard place");

//! A name from a table, or "?" for a number outside it.
template <size_t N>
const char* NameOf(const char* const (&names)[N], int64_t number)
{
    return number >= 0 && number < int64_t(N) ? names[number] : "?";
}

} // namespace

std::string FormatLogLine(LogEvent event, int64_t argument)
{
    std::string line{"FEXT: "};
    switch (event) {
    case LogEvent::HOOK_CAUGHT:
        line += "an unexpected error in the ";
        line += NameOf(HOOK_NAMES, argument);
        line += " hook was caught";
        break;
    case LogEvent::RECORD_NOT_MADE:
        line += opreturn::RECORD_NOUN;
        line += " could not be made";
        break;
    case LogEvent::GUARD_CAUGHT:
        line += "an unexpected error in ";
        line += NameOf(GUARD_PLACE_NAMES, argument);
        line += " was caught";
        break;
    }
    return line;
}

namespace {
//! How often each event of each place was logged: the hooks, the record, the guard places, and one more for an
//! argument out of range.
constexpr size_t COUNTERS{HOOK_COUNT + 1 + GUARD_PLACE_COUNT + 1};
std::atomic<uint64_t> g_counts[COUNTERS];

std::atomic<uint64_t>& CountOf(LogEvent event, int64_t argument)
{
    switch (event) {
    case LogEvent::HOOK_CAUGHT:
        if (argument >= 0 && argument < int64_t(HOOK_COUNT)) return g_counts[argument];
        break;
    case LogEvent::RECORD_NOT_MADE:
        return g_counts[HOOK_COUNT];
    case LogEvent::GUARD_CAUGHT:
        if (argument >= 0 && argument < int64_t(GUARD_PLACE_COUNT)) return g_counts[HOOK_COUNT + 1 + argument];
        break;
    }
    return g_counts[COUNTERS - 1];
}
} // namespace

void Log(LogEvent event, int64_t argument) noexcept
{
    try {
        const uint64_t count{++CountOf(event, argument)};
        if (count <= LOG_LINES_IN_FULL) {
            LogPrintf("%s\n", FormatLogLine(event, argument));
        } else if (count % LOG_LINES_EVERY == 0) {
            LogPrintf("%s (%u times so far)\n", FormatLogLine(event, argument), count);
        }
    } catch (...) {
        // Nothing is left to report to: the log itself failed.
    }
}

void ResetLogCountsForTest()
{
    for (std::atomic<uint64_t>& count : g_counts) count = 0;
}

} // namespace fext
