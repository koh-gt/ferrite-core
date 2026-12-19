// Copyright (c) 2026 The Ferrite Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_QT_FEXT_FEXTWORKER_H
#define BITCOIN_QT_FEXT_FEXTWORKER_H

#include <interfaces/opreturn.h>
#include <sync.h>
#include <threadsafety.h>

#include <atomic>
#include <chrono>
#include <cstddef>
#include <functional>
#include <memory>

#include <QMetaObject>
#include <QObject>

/**
 * The FEXT tab's worker threads: the reads that the tab makes for one message or for a file rather than for the
 * list. The windows of one message (the details window, the transaction view) and the copy actions read with one
 * worker, an export with another; the list's own reads stay with its loader (fextloader.h). So a window never waits
 * for the list, the list never waits for a window, and an export of many messages holds up neither.
 *
 * Threads. The GUI thread never reads the index (a read may wait for the disk). It hands a worker work, a function
 * that reads with the index and posts what it made through a FextReply to the window that asked; the worker's thread
 * ("fext-worker") runs the work it is given one after the other, in the order given. Work keeps the rules of the
 * index's interface: one snapshot per operation, and a look at the removal counter after the last read.
 *
 * Bounds. The queue holds what the tab's windows ask: each window has at most one read out and one more asked for
 * (fextmessagedialog.h, fexttransactiondialog.h), there are at most a few windows, a copy action replaces the one
 * before it, and an export has a worker of its own; so the queue stays short and its memory small.
 *
 * Lifetime. As the loader's: the owner holds the handle; stop() withdraws the queued work, tells the running work to
 * stop at its next look at the flag it is given, lets go of the worker's reference to the index and leaves the
 * thread to end by itself, so the GUI thread never waits. The thread holds the index by a reference of its own while
 * work runs. A window that goes clears its reply first, so that nothing made after that reaches it.
 */
class FextWorker
{
public:
    /**
     * Work for the thread: it reads with `record` and looks at `stop` between its reads, and returns when it is set
     * (the program may be ending: work that is told to stop makes nothing more of what it reads). It must not
     * throw; an exception is caught all the same, and the work then counts as done without having posted anything:
     * work that someone waits for guards its reads itself and posts a failed read instead.
     */
    using Work = std::function<void(interfaces::OpReturnRecord& record, const std::atomic<bool>& stop)>;

    //! Starts the thread, which holds `record` until stop() (and, while work runs, a little longer).
    explicit FextWorker(std::shared_ptr<interfaces::OpReturnRecord> record);
    //! stop().
    ~FextWorker();
    FextWorker(const FextWorker&) = delete;
    FextWorker& operator=(const FextWorker&) = delete;

    //! Queues work, to run after the work queued before it; nothing once stopped. GUI thread.
    void submit(Work work);
    //! Withdraws the queued work, tells the running work to stop and lets the thread end by itself, without
    //! waiting for it. Idempotent. GUI thread.
    void stop();
    //! Whether stop() was called. GUI thread.
    bool stopped() const;

    //! The worker threads of the process that have not ended yet.
    static size_t RunningThreads();
    /**
     * Waits until no worker thread runs, at most `limit`; whether none runs. For the end of the program, after the
     * GUI has gone (main.cpp): never while the GUI is live, which never waits for a worker.
     */
    static bool WaitForThreads(std::chrono::milliseconds limit);

    struct Shared;

private:
    std::shared_ptr<Shared> m_shared;
};

/**
 * Posts what work made to the object that asked for it, until that object clears it. Work runs on a worker's thread
 * and the window that asked can close at any time; the reply is the one thing of the window that the work holds (by
 * shared pointer), and it reaches the window only while the window lives.
 *
 * Any thread may post and ask live(); clear() is the target's, on the GUI thread, before it goes. A post holds the
 * reply's mutex only while Qt queues the call, which never waits for the GUI thread.
 */
class FextReply
{
public:
    explicit FextReply(QObject* target) : m_target(target) {}

    //! After it returns, no call reaches the target, and live() is false. GUI thread.
    void clear();
    //! Whether the target still wants what the work makes; work that finds it false stops. Any thread.
    bool live() const;

    /**
     * Queues target->method(value) on the target's thread; false once cleared. `type` is the name the value's
     * type is registered with (qRegisterMetaType). Any thread.
     */
    template <typename T>
    bool post(const char* method, const char* type, const T& value)
    {
        LOCK(m_mutex);
        if (!m_target) return false;
        return QMetaObject::invokeMethod(m_target, method, Qt::QueuedConnection, QArgument<T>(type, value));
    }

private:
    mutable Mutex m_mutex;
    QObject* m_target GUARDED_BY(m_mutex);
};

#endif // BITCOIN_QT_FEXT_FEXTWORKER_H
