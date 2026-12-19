// Copyright (c) 2026 The Ferrite Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_FEXT_LOG_H
#define BITCOIN_FEXT_LOG_H

#include <cstddef>
#include <cstdint>
#include <string>

/**
 * The only way the FEXT GUI writes to the debug log (the OP_RETURN index has its own, opreturn/log.h). A line is
 * "FEXT:", the fixed text of an event and at most one argument, which is a name from a fixed table below. So no
 * byte of a message, no address, no amount and nothing a user typed can reach the log through FEXT code; the
 * safety lint refuses every other logging call in FEXT files.
 *
 * Any thread may call Log. It never throws.
 */
namespace fext {

enum class LogEvent : uint8_t {
    HOOK_CAUGHT = 0,     //!< argument: the number of the GUI hook whose body threw (FextExtension::Hook)
    RECORD_NOT_MADE = 1, //!< after the node's base initialization the extension found no OP_RETURN index
    GUARD_CAUGHT = 2,    //!< argument: the GuardPlace of the FEXT code that threw
};

//! The number of events; every value below it is a LogEvent.
static constexpr size_t LOG_EVENT_COUNT{3};

//! The number of GUI hooks the log names; FextExtension::Hook has exactly this many (a static_assert there).
static constexpr size_t HOOK_COUNT{10};

/**
 * Where FEXT code that Qt or a thread calls caught an exception (safeconnect.h): each place where an exception
 * could otherwise leave FEXT code and end the program.
 */
enum class GuardPlace : uint8_t {
    LIST_MODEL = 0,     //!< the message list's model, which the table asks for rows and cells
    LIST_PAINT = 1,     //!< the painting of the message list's cells
    LIST_VIEW = 2,      //!< the message table's own handling of its layout and keys
    PAGE = 3,           //!< the FEXT page: its slots, timers and buttons
    TAB_SWITCH = 4,     //!< the FEXT tab action and the switching between the wallet and the FEXT page
    LOADER = 5,         //!< a job of the loader thread
    NOTIFICATION = 6,   //!< passing a notification of the OP_RETURN index on to the page
};

//! The number of guard places; every value below it is a GuardPlace.
static constexpr size_t GUARD_PLACE_COUNT{7};

//! The line Log writes for an event, without its newline. An argument out of range is written as "?".
std::string FormatLogLine(LogEvent event, int64_t argument = 0);

/**
 * How many lines one event of one place (hook or guard place) writes: the first LOG_LINES_IN_FULL in full, then one
 * line per LOG_LINES_EVERY events with the count so far. A place that throws at every call (data() runs thousands
 * of times a second, and a message chooses the row) cannot fill the log.
 */
static constexpr uint64_t LOG_LINES_IN_FULL{10};
static constexpr uint64_t LOG_LINES_EVERY{1000};

//! Writes the line of an event to the debug log, within the bound above. Never throws. Any thread.
void Log(LogEvent event, int64_t argument = 0) noexcept;

//! Forgets how often each place wrote. For tests.
void ResetLogCountsForTest();

} // namespace fext

#endif // BITCOIN_FEXT_LOG_H
