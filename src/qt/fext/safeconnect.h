// Copyright (c) 2026 The Ferrite Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_QT_FEXT_SAFECONNECT_H
#define BITCOIN_QT_FEXT_SAFECONNECT_H

#include <fext/log.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <stdexcept>
#include <tuple>
#include <type_traits>
#include <utility>

#include <QObject>

/**
 * Guards that keep an exception inside FEXT code. An exception that leaves a Qt slot, a Qt virtual function or a
 * thread's function ends the whole program (GuiMain's handler shows a box and exits; a thread calls
 * std::terminate), and the wallet with it. So every place where Qt or a thread enters FEXT code runs that code
 * through Guard: a slot connected with SafeConnect, each Qt virtual function a FEXT class overrides (data(),
 * paint(), event handlers), each method the loader posts to by name, and each job of the loader thread. A caught
 * exception writes one line to the debug log, naming the place and nothing else, and the guarded code gives its
 * neutral value: an empty QVariant, zero rows, nothing painted, nothing done.
 *
 * No box is shown: a place such as data() runs many times a second, and a box there would come back as often and
 * would turn the event loop inside a model update. The log line says that something went wrong, and the FEXT page
 * shows a banner of one fixed line (GuardCatches()).
 *
 * Header only. Any thread may use it.
 */
namespace fext {

//! A function the guards call first with their place; a test sets one to make a place throw. Null in the program.
using GuardTestHook = void (*)(GuardPlace place);

//! The hook every guard reads. One object for the whole program (a static of an inline function).
inline std::atomic<GuardTestHook>& GuardTestHookRef()
{
    static std::atomic<GuardTestHook> hook{nullptr};
    return hook;
}

//! Places of the tab's own code that a test can make throw, outside any guard, to test what catches it there.
enum class TestFault {
    NONE,
    PAGE_CONSTRUCTED, //!< FextPage's constructor, after its form is set up
    LOADER_STARTED,   //!< FextLoader's constructor, where starting the thread can throw
};

//! The fault every such place reads. NONE in the program.
inline std::atomic<TestFault>& TestFaultRef()
{
    static std::atomic<TestFault> fault{TestFault::NONE};
    return fault;
}

//! Throws when a test chose this place.
inline void TestFaultAt(TestFault place)
{
    if (TestFaultRef().load(std::memory_order_relaxed) == place) throw std::runtime_error("a fault a test chose");
}

//! How many exceptions the guards have caught in this program. The FEXT page shows a banner when it grows.
inline std::atomic<uint64_t>& GuardCatches()
{
    static std::atomic<uint64_t> catches{0};
    return catches;
}

/**
 * Runs body() and returns what it returns; if it throws, writes the place's line to the log and returns fallback.
 * Never throws.
 */
template <typename Result, typename Body>
Result Guard(GuardPlace place, Result fallback, Body&& body) noexcept
{
    try {
        if (const GuardTestHook hook = GuardTestHookRef().load(std::memory_order_relaxed)) hook(place);
        return body();
    } catch (...) {
        GuardCatches().fetch_add(1, std::memory_order_relaxed);
        Log(LogEvent::GUARD_CAUGHT, int64_t(place));
        return fallback;
    }
}

//! Runs body(); if it throws, writes the place's line to the log. Never throws.
template <typename Body>
void Guard(GuardPlace place, Body&& body) noexcept
{
    try {
        if (const GuardTestHook hook = GuardTestHookRef().load(std::memory_order_relaxed)) hook(place);
        body();
    } catch (...) {
        GuardCatches().fetch_add(1, std::memory_order_relaxed);
        Log(LogEvent::GUARD_CAUGHT, int64_t(place));
    }
}

namespace detail {
//! Calls the slot with the signal's arguments when it takes them all ...
template <typename Slot, typename... Args>
auto CallSlot(const Slot& slot, int, Args&&... args) -> decltype(slot(std::forward<Args>(args)...), void())
{
    slot(std::forward<Args>(args)...);
}

template <typename Slot, typename Tuple, size_t... I>
auto CallPrefix(const Slot& slot, Tuple&& args, std::index_sequence<I...>) -> decltype(slot(std::get<I>(std::forward<Tuple>(args))...), void())
{
    slot(std::get<I>(std::forward<Tuple>(args))...);
}

//! ... and without the last one otherwise: Qt passes a private tag after the arguments of signals such as
//! QTimer::timeout and QAbstractItemModel::rowsInserted, which a slot cannot name.
template <typename Slot, typename... Args, typename = std::enable_if_t<(sizeof...(Args) > 0)>>
auto CallSlot(const Slot& slot, long, Args&&... args)
    -> decltype(CallPrefix(slot, std::forward_as_tuple(std::forward<Args>(args)...), std::make_index_sequence<sizeof...(Args) - 1>()))
{
    CallPrefix(slot, std::forward_as_tuple(std::forward<Args>(args)...), std::make_index_sequence<sizeof...(Args) - 1>());
}
} // namespace detail

/**
 * QObject::connect of a signal to a callable that runs inside Guard. The connection ends when the sender or
 * `context` is destroyed, and the callable runs in the thread of `context`, as with QObject::connect. The callable
 * takes all the signal's arguments. A signal with a private tag (QTimer::timeout and the like) must not be connected
 * this way across threads: a queued call does not carry the tag, which the generic lambda would read.
 */
template <typename Sender, typename Signal, typename Slot>
QMetaObject::Connection SafeConnect(Sender* sender, Signal signal, const QObject* context, GuardPlace place, Slot slot)
{
    return QObject::connect(sender, signal, context, [place, slot](auto&&... args) {
        Guard(place, [&] { detail::CallSlot(slot, 0, std::forward<decltype(args)>(args)...); });
    });
}

} // namespace fext

#endif // BITCOIN_QT_FEXT_SAFECONNECT_H
