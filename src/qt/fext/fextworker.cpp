// Copyright (c) 2026 The Ferrite Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <qt/fext/fextworker.h>

#include <qt/fext/safeconnect.h>
#include <util/threadnames.h>

#include <condition_variable>
#include <deque>
#include <thread>
#include <utility>

/**
 * What the worker thread works with. The handle and the thread share it, so that the thread can end after the
 * handle (and the window or page that owned it) has gone. The members above `stop` are guarded by `mutex`.
 */
struct FextWorker::Shared {
    explicit Shared(std::shared_ptr<interfaces::OpReturnRecord> record_in) : record(std::move(record_in)) {}

    Mutex mutex;
    std::condition_variable wake;
    std::deque<Work> queue GUARDED_BY(mutex);
    //! Null once stopped: the thread takes its own copy for each piece of work.
    std::shared_ptr<interfaces::OpReturnRecord> record GUARDED_BY(mutex);
    std::atomic<bool> stop{false};
};

namespace {

std::atomic<size_t> g_running_threads{0};

//! The worker thread: one piece of work at a time until stopped. It holds the shared state, and the index while
//! work runs.
void Run(const std::shared_ptr<FextWorker::Shared> shared)
{
    util::ThreadRename("fext-worker");
    while (true) {
        FextWorker::Work work;
        std::shared_ptr<interfaces::OpReturnRecord> record;
        {
            WAIT_LOCK(shared->mutex, lock);
            shared->wake.wait(lock, [&]() EXCLUSIVE_LOCKS_REQUIRED(shared->mutex) { return shared->stop.load() || !shared->queue.empty(); });
            if (shared->stop.load()) break;
            work = std::move(shared->queue.front());
            shared->queue.pop_front();
            record = shared->record;
        }
        // Work must not throw; should it, the program goes on and the work counts as done, having posted nothing. The
        // work of the windows and the copies guards its own read, so that one that throws reaches them as a read that
        // failed (a window that heard nothing would wait for it forever).
        fext::Guard(fext::GuardPlace::LOADER, [&] { work(*record, shared->stop); });
        // The work and its references go before the thread waits again, or ends.
        work = nullptr;
        record.reset();
    }
    --g_running_threads;
}

} // namespace

FextWorker::FextWorker(std::shared_ptr<interfaces::OpReturnRecord> record) : m_shared(std::make_shared<Shared>(std::move(record)))
{
    // Counted before it starts, so that it is never missed; not counted if it cannot be started.
    ++g_running_threads;
    try {
        // The thread is left to end by itself (stop()): it holds everything it uses.
        std::thread(Run, m_shared).detach();
    } catch (...) {
        --g_running_threads;
        throw;
    }
}

FextWorker::~FextWorker()
{
    stop();
}

void FextWorker::submit(Work work)
{
    {
        LOCK(m_shared->mutex);
        if (m_shared->stop.load()) return;
        m_shared->queue.push_back(std::move(work));
    }
    m_shared->wake.notify_one();
}

void FextWorker::stop()
{
    // The withdrawn work goes after the lock is released: what it holds is not destroyed under the worker's mutex.
    std::deque<Work> withdrawn;
    {
        LOCK(m_shared->mutex);
        if (m_shared->stop.load()) return;
        m_shared->stop.store(true);
        withdrawn.swap(m_shared->queue);
        m_shared->record.reset();
    }
    m_shared->wake.notify_all();
}

bool FextWorker::stopped() const
{
    return m_shared->stop.load();
}

size_t FextWorker::RunningThreads()
{
    return g_running_threads.load();
}

bool FextWorker::WaitForThreads(std::chrono::milliseconds limit)
{
    const auto deadline{std::chrono::steady_clock::now() + limit};
    while (g_running_threads.load() > 0) {
        if (std::chrono::steady_clock::now() >= deadline) return false;
        std::this_thread::sleep_for(std::chrono::milliseconds{5});
    }
    return true;
}

void FextReply::clear()
{
    LOCK(m_mutex);
    m_target = nullptr;
}

bool FextReply::live() const
{
    LOCK(m_mutex);
    return m_target != nullptr;
}
