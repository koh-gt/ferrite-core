// Copyright (c) 2019-2025 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <fs.h>
#include <logging.h>
#include <logging/timer.h>
#include <scheduler.h>
#include <test/util/setup_common.h>
#include <util/string.h>
#include <util/system.h>

#include <chrono>
#include <cstring>
#include <fstream>
#include <future>
#include <string>
#include <thread>
#include <vector>

#include <boost/test/unit_test.hpp>

namespace {

using Status = BCLog::LogRateLimiter::Status;

//! A scheduler with its thread, which gives out limiters that it resets
struct ScopedScheduler {
    CScheduler scheduler;
    std::thread thread{[this] { scheduler.serviceQueue(); }};

    ~ScopedScheduler()
    {
        scheduler.stop();
        thread.join();
    }

    void MockForwardAndSync(std::chrono::seconds duration)
    {
        scheduler.MockForward(duration);
        std::promise<void> promise;
        scheduler.scheduleFromNow([&promise] { promise.set_value(); }, std::chrono::milliseconds{0});
        promise.get_future().wait();
    }

    std::shared_ptr<BCLog::LogRateLimiter> GetLimiter(uint64_t max_bytes, std::chrono::seconds window)
    {
        return BCLog::LogRateLimiter::Create([this](std::function<void()> func, std::chrono::milliseconds w) {
            scheduler.scheduleEvery(std::move(func), w);
        }, max_bytes, window);
    }
};

//! Sends the log to a file of its own, without timestamps, and puts everything back at the end
struct LogSetup : public BasicTestingSetup {
    const fs::path m_prev_path{LogInstance().m_file_path};
    const bool m_prev_print_to_file{LogInstance().m_print_to_file};
    const bool m_prev_timestamps{LogInstance().m_log_timestamps};
    const bool m_prev_threadnames{LogInstance().m_log_threadnames};
    const uint32_t m_prev_categories{LogInstance().GetCategoryMask()};

    LogSetup()
    {
        LogInstance().m_file_path = GetDataDir() / "tmp_debug.log";
        LogInstance().m_reopen_file = true;
        LogInstance().m_print_to_file = true;
        LogInstance().m_log_timestamps = false;
        LogInstance().m_log_threadnames = false;
        LogInstance().DisableCategory(BCLog::ALL);
        LogInstance().SetRateLimiting(nullptr);
        LogPrintf("Open the file of this test\n");
    }

    ~LogSetup()
    {
        LogInstance().SetRateLimiting(nullptr);
        LogInstance().m_file_path = m_prev_path;
        LogInstance().m_reopen_file = true;
        LogPrintf("Open the usual file again\n");
        LogInstance().m_print_to_file = m_prev_print_to_file;
        LogInstance().m_log_timestamps = m_prev_timestamps;
        LogInstance().m_log_threadnames = m_prev_threadnames;
        LogInstance().DisableCategory(BCLog::ALL);
        LogInstance().EnableCategory(BCLog::LogFlags(m_prev_categories));
    }

    //! The lines that were added to the file since the last call
    std::vector<std::string> NewLines()
    {
        std::ifstream file{LogInstance().m_file_path.string()};
        std::vector<std::string> lines;
        std::string line;
        for (size_t i = 0; std::getline(file, line); ++i) {
            if (i >= m_lines_read) lines.push_back(line);
        }
        m_lines_read += lines.size();
        return lines;
    }

private:
    size_t m_lines_read{0};
};

bool StartsWith(const std::string& str, const std::string& prefix) { return str.compare(0, prefix.size(), prefix) == 0; }

enum class Place {
    PRINTF_1,
    PRINTF_2,
    ERROR_1,
    ERROR_2,
    CATEGORY,
    UNLIMITED,
};

void LogFrom(Place place, const std::string& message)
{
    switch (place) {
    case Place::PRINTF_1: LogPrintf("%s\n", message); return;
    case Place::PRINTF_2: LogPrintf("%s\n", message); return;
    case Place::ERROR_1: error("%s", message); return;
    case Place::ERROR_2: error("%s", message); return;
    case Place::CATEGORY: LogPrint(BCLog::HTTP, "%s\n", message); return;
    case Place::UNLIMITED: LogPrintfUnlimited("%s\n", message); return;
    } // no default case, so the compiler can warn about missing cases
}

LogLocation LocationOf(const LogFormat& format) { return format.location; }

} // namespace

BOOST_FIXTURE_TEST_SUITE(logging_tests, BasicTestingSetup)

BOOST_AUTO_TEST_CASE(logging_timer)
{

    SetMockTime(1);
    auto sec_timer = BCLog::Timer<std::chrono::seconds>("tests", "end_msg");
    SetMockTime(2);
    BOOST_CHECK_EQUAL(sec_timer.LogMsg("test secs"), "tests: test secs (1.00s)");

    SetMockTime(1);
    auto ms_timer = BCLog::Timer<std::chrono::milliseconds>("tests", "end_msg");
    SetMockTime(2);
    BOOST_CHECK_EQUAL(ms_timer.LogMsg("test ms"), "tests: test ms (1000.00ms)");

    SetMockTime(1);
    auto micro_timer = BCLog::Timer<std::chrono::microseconds>("tests", "end_msg");
    SetMockTime(2);
    BOOST_CHECK_EQUAL(micro_timer.LogMsg("test micros"), "tests: test micros (1000000.00μs)");

    SetMockTime(0);
}

BOOST_AUTO_TEST_CASE(log_format_location)
{
    // Each call has its own place in the code, though the text is the same.
    const LogLocation first{LocationOf("text")};
    const LogLocation second{LocationOf("text")};
#ifdef HAVE_CALLER_LOCATION
    BOOST_CHECK_EQUAL(second.line, first.line + 1);
    BOOST_CHECK(std::strstr(first.file, "logging_tests.cpp") != nullptr);
    BOOST_CHECK(!LogLocationEqual()(first, second));
#endif

    // The name counts and not its address, because each object file has its own copy of the name of a header.
    const std::string name{first.file};
    const LogLocation copy{name.c_str(), first.line};
    BOOST_CHECK(copy.file != first.file);
    BOOST_CHECK(LogLocationEqual()(first, copy));
    BOOST_CHECK_EQUAL(LogLocationHasher()(first), LogLocationHasher()(copy));
}

BOOST_AUTO_TEST_CASE(log_limit_stats)
{
    BCLog::LogRateLimiter::Stats stats{BCLog::RATELIMIT_MAX_BYTES};
    BOOST_CHECK_EQUAL(stats.m_available_bytes, uint64_t{1024 * 1024});
    BOOST_CHECK_EQUAL(stats.m_dropped_bytes, uint64_t{0});
    BOOST_CHECK(!stats.m_suppressed);

    const uint64_t half{BCLog::RATELIMIT_MAX_BYTES / 2};
    BOOST_CHECK(stats.Consume(half));
    BOOST_CHECK_EQUAL(stats.m_available_bytes, half);
    BOOST_CHECK(stats.Consume(half));
    BOOST_CHECK_EQUAL(stats.m_available_bytes, uint64_t{0});
    BOOST_CHECK_EQUAL(stats.m_dropped_bytes, uint64_t{0});
    BOOST_CHECK(!stats.m_suppressed);

    // The first over-limit entry enters suppression and is still written as "Last log entry", so 0 bytes dropped yet.
    BOOST_CHECK(!stats.Consume(500));
    BOOST_CHECK_EQUAL(stats.m_available_bytes, uint64_t{0});
    BOOST_CHECK_EQUAL(stats.m_dropped_bytes, uint64_t{0});
    BOOST_CHECK(stats.m_suppressed);

    // Subsequent entries are dropped and counted exactly.
    BOOST_CHECK(!stats.Consume(500));
    BOOST_CHECK_EQUAL(stats.m_available_bytes, uint64_t{0});
    BOOST_CHECK_EQUAL(stats.m_dropped_bytes, uint64_t{500});
}

BOOST_AUTO_TEST_CASE(log_rate_limiter)
{
    const uint64_t max_bytes{1024};
    const std::chrono::minutes window{1};
    ScopedScheduler scheduler;
    const std::shared_ptr<BCLog::LogRateLimiter> limiter{scheduler.GetLimiter(max_bytes, window)};
    const LogLocation place_1{"file.cpp", 1};
    const LogLocation place_2{"file.cpp", 2};

    BOOST_CHECK(!limiter->SuppressionsActive());
    limiter->Reset();
    BOOST_CHECK(!limiter->SuppressionsActive());

    // Nothing is dropped until more than max_bytes were logged.
    BOOST_CHECK(limiter->Consume(place_1, max_bytes - 1) == Status::UNSUPPRESSED);
    BOOST_CHECK(limiter->Consume(place_1, 1) == Status::UNSUPPRESSED);
    BOOST_CHECK(!limiter->SuppressionsActive());
    BOOST_CHECK(limiter->Consume(place_1, 1) == Status::NEWLY_SUPPRESSED);
    BOOST_CHECK(limiter->SuppressionsActive());
    BOOST_CHECK(limiter->Consume(place_1, 1) == Status::STILL_SUPPRESSED);

    // One place does not use up what another can log.
    BOOST_CHECK(limiter->Consume(place_2, max_bytes) == Status::UNSUPPRESSED);
    BOOST_CHECK(limiter->Consume(place_2, 1) == Status::NEWLY_SUPPRESSED);

    // A new window starts afresh.
    scheduler.MockForwardAndSync(window);
    BOOST_CHECK(!limiter->SuppressionsActive());
    BOOST_CHECK(limiter->Consume(place_1, max_bytes) == Status::UNSUPPRESSED);
    BOOST_CHECK(limiter->Consume(place_2, max_bytes) == Status::UNSUPPRESSED);
}

BOOST_FIXTURE_TEST_CASE(log_file_rate_limit, LogSetup)
{
    LogInstance().EnableCategory(BCLog::HTTP);
    NewLines();

    // Room for ten lines of 1024 bytes, each with its end of line
    const size_t num_lines{10};
    const std::string line(1023, 'a');
    const std::chrono::minutes window{20};
    ScopedScheduler scheduler;
    LogInstance().SetRateLimiting(scheduler.GetLimiter(num_lines * 1024, window));

    // The console and the callbacks go on getting every message, without the file-only "[*] " prefix.
    size_t callback_lines{0};
    size_t callback_marked{0};
    const auto callback = LogInstance().PushBackCallback([&](const std::string& s) {
        callback_lines += s.find("dropped from the file") != std::string::npos;
        callback_marked += StartsWith(s, "[*] ");
    });

    for (size_t i = 0; i < num_lines; ++i) {
        LogFrom(Place::PRINTF_1, line);
        BOOST_CHECK(NewLines() == std::vector<std::string>{line});
    }

    // The first message over the limit comes with a line that says so, and the next ones are dropped.
    LogFrom(Place::PRINTF_1, "one more");
    std::vector<std::string> lines{NewLines()};
    BOOST_REQUIRE_EQUAL(lines.size(), size_t{2});
    BOOST_CHECK(StartsWith(lines[0], "[*] Excessive logging detected from "));
    BOOST_CHECK_EQUAL(lines[1], "[*] one more");
    LogFrom(Place::PRINTF_1, "dropped from the file");
    LogFrom(Place::PRINTF_1, "dropped from the file");
    BOOST_CHECK(NewLines().empty());
    BOOST_CHECK_EQUAL(callback_lines, size_t{2});
    BOOST_CHECK_EQUAL(callback_marked, size_t{0});

    // Another place in the code still reaches the file, and its line shows that others are missing.
    LogFrom(Place::PRINTF_2, "from the second place");
    BOOST_CHECK(NewLines() == std::vector<std::string>{"[*] from the second place"});
    BOOST_CHECK_EQUAL(callback_marked, size_t{0});

    // Calls to error have a limit each as well, and not one for all.
    for (size_t i = 0; i < num_lines + 5; ++i) LogFrom(Place::ERROR_1, line);
    BOOST_CHECK_EQUAL(NewLines().size(), num_lines + 1); // the line that says so, and one line less for the longer text
    LogFrom(Place::ERROR_2, "from the second error");
    BOOST_CHECK(NewLines() == std::vector<std::string>{"[*] ERROR: from the second error"});

    // Debug categories and messages that are always wanted have no limit.
    for (const Place place : {Place::CATEGORY, Place::UNLIMITED}) {
        for (size_t i = 0; i < num_lines + 5; ++i) LogFrom(place, line);
        BOOST_CHECK_EQUAL(NewLines().size(), num_lines + 5);
    }

    // After the window, the file says the exact byte count missing and takes messages again.
    scheduler.MockForwardAndSync(window);
    lines = NewLines();
    BOOST_REQUIRE_EQUAL(lines.size(), size_t{2});
    bool saw_exact_dropped{false};
    for (const std::string& s : lines) {
        BOOST_CHECK(StartsWith(s, "Restarting logging from "));
        if (s.find(": 44 bytes were dropped during the last ") != std::string::npos) {
            saw_exact_dropped = true;
        }
    }
    BOOST_CHECK(saw_exact_dropped);
    LogFrom(Place::PRINTF_1, line);
    BOOST_CHECK(NewLines() == std::vector<std::string>{line});

    // Without a limiter there is no limit.
    LogInstance().SetRateLimiting(nullptr);
    for (size_t i = 0; i < num_lines + 5; ++i) LogFrom(Place::PRINTF_1, line);
    BOOST_CHECK_EQUAL(NewLines().size(), num_lines + 5);
    LogInstance().DeleteCallback(callback);
}

BOOST_FIXTURE_TEST_CASE(log_file_rate_limit_no_file, LogSetup)
{
    // When logging to file is disabled (-nodebuglogfile), rate limiting does not activate or emit banners.
    ScopedScheduler scheduler;
    auto limiter = scheduler.GetLimiter(64, BCLog::RATELIMIT_WINDOW);
    LogInstance().SetRateLimiting(limiter);
    LogInstance().m_print_to_file = false;

    size_t banners{0};
    size_t marked{0};
    const auto callback = LogInstance().PushBackCallback([&](const std::string& s) {
        banners += s.find("Suppressing logging to disk") != std::string::npos;
        marked += StartsWith(s, "[*] ");
    });

    for (int i = 0; i < 20; ++i) LogFrom(Place::PRINTF_1, "console-only message");
    BOOST_CHECK(!limiter->SuppressionsActive());
    BOOST_CHECK_EQUAL(banners, size_t{0});
    BOOST_CHECK_EQUAL(marked, size_t{0});
    LogInstance().DeleteCallback(callback);
}

BOOST_FIXTURE_TEST_CASE(log_file_rate_limit_within_line, LogSetup)
{
    // A message can come in parts. The line about the limit starts on a line of its own then.
    ScopedScheduler scheduler;
    LogInstance().SetRateLimiting(scheduler.GetLimiter(10, BCLog::RATELIMIT_WINDOW));
    NewLines();
    LogPrintf("start "); /* Continued */
    LogPrintf("then the end of the line\n");
    const std::vector<std::string> lines{NewLines()};
    BOOST_REQUIRE_EQUAL(lines.size(), size_t{3});
    BOOST_CHECK_EQUAL(lines[0], "start ");
    BOOST_CHECK(StartsWith(lines[1], "Excessive logging detected from "));
    BOOST_CHECK_EQUAL(lines[2], "then the end of the line"); // no mark, since it goes on with a line
}

BOOST_AUTO_TEST_SUITE_END()
