// Copyright (c) 2018-2019 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <algorithm>
#include <atomic>
#include <chrono>
#include <iterator>
#include <memory>
#include <set>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include <boost/test/unit_test.hpp>

#include <fs.h>
#include <interfaces/chain.h>
#include <streams.h>
#include <test/util/setup_common.h>
#include <tinyformat.h>
#include <util/time.h>
#include <util/translation.h>
#include <wallet/bdb.h>
#include <wallet/wallet.h>
#include <wallet/walletdb.h>

#ifndef WIN32
#include <fcntl.h>
#include <signal.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <unistd.h>
#endif


static std::unique_ptr<BerkeleyDatabase> OpenDatabase(const fs::path& path, bool verify = true)
{
    DatabaseOptions options;
    options.verify = verify;
    DatabaseStatus status;
    bilingual_str error;
    std::unique_ptr<BerkeleyDatabase> database = MakeBerkeleyDatabase(path, options, status, error);
    BOOST_REQUIRE_MESSAGE(database, error.original);
    return database;
}

#ifndef WIN32
//! As on a full disk, no file can get longer than the limit, until this is gone. Do not use the test macros before that,
//! because the limit also applies to a file that they write to.
class FileSizeLimit
{
    rlimit m_before;
    void (*m_handler)(int);

public:
    explicit FileSizeLimit(rlim_t size)
    {
        if (getrlimit(RLIMIT_FSIZE, &m_before) != 0) throw std::runtime_error("getrlimit failed");
        rlimit limit = m_before;
        limit.rlim_cur = size;
        if (setrlimit(RLIMIT_FSIZE, &limit) != 0) throw std::runtime_error("setrlimit failed");
        m_handler = signal(SIGXFSZ, SIG_IGN);
    }
    ~FileSizeLimit()
    {
        setrlimit(RLIMIT_FSIZE, &m_before);
        signal(SIGXFSZ, m_handler);
    }
};
#endif

BOOST_FIXTURE_TEST_SUITE(db_tests, BasicTestingSetup)

BOOST_AUTO_TEST_CASE(getwalletenv_file)
{
    std::string test_name = "test_name.dat";
    const fs::path datadir = GetDataDir();
    fs::path file_path = datadir / test_name;
    #if BOOST_VERSION >= 107700
        std::ofstream f(BOOST_FILESYSTEM_C_STR(file_path));
    #else
        std::ofstream f(file_path.BOOST_FILESYSTEM_C_STR);
    #endif // BOOST_VERSION >= 107700
        f.close();
    	
    std::string filename;
    std::shared_ptr<BerkeleyEnvironment> env = GetWalletEnv(file_path, filename);
    BOOST_CHECK(filename == test_name);
    BOOST_CHECK(env->Directory() == datadir);
}

BOOST_AUTO_TEST_CASE(getwalletenv_directory)
{
    std::string expected_name = "wallet.dat";
    const fs::path datadir = GetDataDir();

    std::string filename;
    std::shared_ptr<BerkeleyEnvironment> env = GetWalletEnv(datadir, filename);
    BOOST_CHECK(filename == expected_name);
    BOOST_CHECK(env->Directory() == datadir);
}

BOOST_AUTO_TEST_CASE(getwalletenv_g_dbenvs_multiple)
{
    fs::path datadir = GetDataDir() / "1";
    fs::path datadir_2 = GetDataDir() / "2";
    std::string filename;

    std::shared_ptr<BerkeleyEnvironment> env_1 = GetWalletEnv(datadir, filename);
    std::shared_ptr<BerkeleyEnvironment> env_2 = GetWalletEnv(datadir, filename);
    std::shared_ptr<BerkeleyEnvironment> env_3 = GetWalletEnv(datadir_2, filename);

    BOOST_CHECK(env_1 == env_2);
    BOOST_CHECK(env_2 != env_3);
}

BOOST_AUTO_TEST_CASE(getwalletenv_g_dbenvs_free_instance)
{
    fs::path datadir = GetDataDir() / "1";
    fs::path datadir_2 = GetDataDir() / "2";
    std::string filename;

    std::shared_ptr <BerkeleyEnvironment> env_1_a = GetWalletEnv(datadir, filename);
    std::shared_ptr <BerkeleyEnvironment> env_2_a = GetWalletEnv(datadir_2, filename);
    env_1_a.reset();

    std::shared_ptr<BerkeleyEnvironment> env_1_b = GetWalletEnv(datadir, filename);
    std::shared_ptr<BerkeleyEnvironment> env_2_b = GetWalletEnv(datadir_2, filename);

    BOOST_CHECK(env_1_a != env_1_b);
    BOOST_CHECK(env_2_a == env_2_b);
}

// The library writes whole pages to a file. The parts of a page that hold no record do not show what was in the memory
// before that the library uses for the page.
BOOST_AUTO_TEST_CASE(file_holds_no_earlier_memory)
{
    const std::string text = "in memory, but in no record";
    // Leave the text behind in memory that is free again. The blocks between keep that memory in the program.
    std::vector<std::string> blocks(2000, std::string(6000, ' '));
    for (std::string& block : blocks) {
        for (size_t pos = 0; pos + text.size() <= block.size(); pos += text.size()) block.replace(pos, text.size(), text);
    }
    for (size_t i = 0; i < blocks.size(); i += 2) std::string().swap(blocks[i]);
    const fs::path dir = GetDataDir() / "earlier_memory";
    const std::unique_ptr<BerkeleyDatabase> database = OpenDatabase(dir);
    for (int i = 0; i < 1000; ++i) BOOST_REQUIRE(database->MakeBatch()->Write(i, std::string(100, 'x')));
    const auto file_holds_text = [&] {
        database->Flush();
        fsbridge::ifstream file(dir / "wallet.dat", std::ios::binary);
        const std::string content{std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
        BOOST_CHECK(content.find(std::string(100, 'x')) != std::string::npos);
        return content.find(text) != std::string::npos;
    };
    BOOST_CHECK(!file_holds_text());
    BOOST_CHECK(database->Rewrite());
    BOOST_CHECK(!file_holds_text());
}

// Rewrite() writes a new file, which takes the place of the old one when it is complete.
BOOST_AUTO_TEST_CASE(rewrite_replaces_file_when_new_one_is_complete)
{
    const fs::path dir = GetDataDir() / "rewrite";
    const std::unique_ptr<BerkeleyDatabase> database = OpenDatabase(dir);
    for (const std::string key : {"a", "b"}) BOOST_REQUIRE(database->MakeBatch()->Write(key, 1));
    const auto value = [&](const std::string& key) {
        int value{0};
        database->MakeBatch()->Read(key, value);
        return value;
    };
    const auto names = [&] {
        std::set<std::string> names;
        for (const fs::directory_entry& entry : fs::recursive_directory_iterator(dir)) names.insert(entry.path().string());
        return names;
    };

    // Whatever is there already stays as it is: a backup of the user, the new file of an earlier version, which can be the
    // only complete one, or what an interrupted rewrite left behind.
    std::vector<fs::path> files;
    for (const std::string name : {"wallet.dat.rewrite", "wallet.dat.rewrite.tmp", "__db.wallet.dat.rewrite.tmp", "wallet.dat.rewrite-1",
                                   "wallet.dat.rewrite-2/new.dat", "wallet.dat.rewrite-2/__db.new.dat", "new.dat", "__db.new.dat"}) {
        files.push_back(dir / name);
        fs::create_directories(files.back().parent_path());
        fsbridge::ofstream(files.back()) << "text";
    }
    const std::set<std::string> names_before = names();
    BOOST_CHECK(database->Rewrite("\x01" "b"));
    BOOST_CHECK(names() == names_before);
    for (const fs::path& file : files) BOOST_CHECK_MESSAGE(fs::exists(file) && fs::file_size(file) == 4, file.string());
    BOOST_CHECK_EQUAL(value("a"), 1);
    BOOST_CHECK_EQUAL(value("b"), 0);

#ifndef WIN32
    // There is a wallet file at any time.
    std::atomic<bool> done{false};
    size_t missing{0};
    std::thread observer([&] { while (!done) missing += !fs::exists(dir / "wallet.dat"); });
    for (int i = 0; i < 20; ++i) BOOST_CHECK(database->Rewrite());
    done = true;
    observer.join();
    BOOST_CHECK_EQUAL(missing, 0U);
#endif

    // If the new file cannot be written, the old one stays as it is and in use.
    const auto check_failure = [&](int number) {
        BOOST_CHECK_EQUAL(value("a"), 1);
        BOOST_CHECK(database->MakeBatch()->Write(std::string("b"), number));
        BOOST_CHECK_EQUAL(value("b"), number);
    };
#ifndef WIN32
    bool rewritten;
    {
        const FileSizeLimit limit{1};
        rewritten = database->Rewrite("\x01" "a");
    }
    BOOST_CHECK(!rewritten);
    BOOST_CHECK(names() == names_before);
    check_failure(2);
#endif
    for (int i = 3; i <= 100; ++i) fs::create_directory(dir / strprintf("wallet.dat.rewrite-%d", i));
    BOOST_CHECK(!database->Rewrite("\x01" "a"));
    check_failure(3);
}

// The wallet files of one directory share a database environment. While one of them is opened, another thread can load or
// unload another one, which closes the environment and opens it again.
BOOST_AUTO_TEST_CASE(file_is_opened_while_another_one_is_reloaded)
{
    const fs::path dir = GetDataDir() / "same_directory";
    {
        const std::unique_ptr<BerkeleyDatabase> large = OpenDatabase(dir / "large");
        for (int i = 0; i < 2000; ++i) BOOST_REQUIRE(large->MakeBatch()->Write(i, std::string(1000, 'x')));
        large->Close();
    }
    const std::unique_ptr<BerkeleyDatabase> small = OpenDatabase(dir);
    fs::rename(dir / "large" / "wallet.dat", dir / "large.dat");

    std::atomic<bool> done{false};
    std::thread reload([&] {
        while (!done) {
            small->ReloadDbEnv();
            UninterruptibleSleep(std::chrono::milliseconds{1});
        }
    });
    for (int i = 0; i < 20; ++i) {
        std::string value;
        BOOST_CHECK(OpenDatabase(dir / "large.dat")->MakeBatch()->Read(i, value));
        BOOST_CHECK_EQUAL(value.size(), 1000U);
    }
    done = true;
    reload.join();
}

// A batch that could not open the database does not count as a user of it. Else nothing could close the database any more.
BOOST_AUTO_TEST_CASE(failed_batch_does_not_use_database)
{
    const fs::path dir = GetDataDir() / "failed_batch";
    fs::create_directories(dir);
    fsbridge::ofstream(dir / "database") << "a file in the place of the directory for the log files";
    DatabaseOptions options;
    DatabaseStatus status;
    bilingual_str error;
    BOOST_CHECK(!MakeBerkeleyDatabase(dir, options, status, error));
    BOOST_CHECK(status == DatabaseStatus::FAILED_VERIFY);
    BOOST_CHECK(!error.empty());
    const std::unique_ptr<BerkeleyDatabase> database = OpenDatabase(dir, /* verify */ false);
    BOOST_CHECK_THROW(database->MakeBatch(), std::runtime_error);
    BOOST_CHECK_EQUAL(database->m_refcount, 0);
    fs::remove(dir / "database");
    BOOST_CHECK(database->MakeBatch()->Write(std::string("a"), 1));
}

// If the data of the log files cannot be moved to the wallet file, the log files stay. The next start needs them.
BOOST_AUTO_TEST_CASE(log_files_stay_while_file_needs_them)
{
    const fs::path dir = GetDataDir() / "needed_logs";
    std::unique_ptr<BerkeleyDatabase> database = OpenDatabase(dir);
    const auto write = [&](int first) {
        bool written{true};
        for (int i = first; i < first + 100; ++i) written &= database->MakeBatch()->Write(i, std::string(100, 'x'));
        return written;
    };
    // While another file is in its place, the wallet file cannot get the data.
    const auto replace_file = [&] {
        database->env->CloseDb("wallet.dat");
        fs::rename(dir / "wallet.dat", dir / "away.dat");
        fsbridge::ofstream(dir / "wallet.dat") << "not a wallet file";
    };
    const auto restore_file = [&] { fs::rename(dir / "away.dat", dir / "wallet.dat"); };

    BOOST_CHECK(write(0));
    replace_file();
    BOOST_CHECK(!database->Backup((dir / "backup.dat").string()));
    BOOST_CHECK(!database->Rewrite());
    BOOST_CHECK(!database->PeriodicFlush());
    BOOST_CHECK(!database->ReloadDbEnv());
    restore_file();
    BOOST_CHECK(write(100));

    replace_file();
    database->Close();
    BOOST_CHECK(fs::exists(dir / "database"));
    restore_file();
    database.reset();
    database = OpenDatabase(dir);
    BOOST_CHECK(write(200));
    for (int i = 0; i < 300; ++i) BOOST_CHECK(database->MakeBatch()->Exists(i));
    database->Close();
    BOOST_CHECK(!fs::exists(dir / "database"));
}

// If the program cannot move the changes of a wallet to its file, it tries again later, also if there is no new change.
BOOST_AUTO_TEST_CASE(failed_move_is_tried_again)
{
    const fs::path dir = GetDataDir() / "moved_later";
    const std::unique_ptr<interfaces::Chain> chain = interfaces::MakeChain(m_node);
    const std::shared_ptr<CWallet> wallet = std::make_shared<CWallet>(chain.get(), "", OpenDatabase(dir));
    BerkeleyDatabase& database = dynamic_cast<BerkeleyDatabase&>(wallet->GetDatabase());
    AddWallet(wallet);
    int64_t now = GetTime();
    const auto write = [&](int value) { return WalletBatch(database).WriteMinVersion(value); };
    const auto run_after = [&](int64_t seconds) {
        SetMockTime(now += seconds);
        MaybeCompactWalletDB();
        return database.nLastFlushed == database.nUpdateCounter;
    };
    const auto make_backup = [&] { return database.Backup((dir / "backup.dat").string()); };

    BOOST_CHECK(write(1));
    BOOST_CHECK(!run_after(0));
    BOOST_CHECK(run_after(2));

    BOOST_CHECK(write(2));
    database.env->CloseDb("wallet.dat");
    fs::rename(dir / "wallet.dat", dir / "away.dat");
    fsbridge::ofstream(dir / "wallet.dat") << "not a wallet file";
    BOOST_CHECK(!run_after(0));
    BOOST_CHECK(!run_after(2));
    BOOST_CHECK(!make_backup());
    fs::rename(dir / "away.dat", dir / "wallet.dat");
    BOOST_CHECK(!run_after(2)); // Not at once: each attempt adds lines to files.
    BOOST_CHECK(run_after(60));

    // The wallet file has the change now, without the log files.
    fs::create_directories(dir / "copy");
    fs::copy_file(dir / "wallet.dat", dir / "copy" / "wallet.dat");
    int value{0};
    BOOST_CHECK(OpenDatabase(dir / "copy")->MakeBatch()->Read(DBKeys::MINVERSION, value));
    BOOST_CHECK_EQUAL(value, 2);
    SetMockTime(0);
    RemoveWallet(wallet, nullopt);
}

#ifndef WIN32
// After a failed attempt to open the files of a directory, another program can use them, and no file stays open.
BOOST_AUTO_TEST_CASE(directory_is_free_after_failed_attempt_to_open)
{
    const fs::path dir = GetDataDir() / "free_again";
    // This is higher if more of those below are in use.
    const auto tenth_free_descriptor = [] {
        std::vector<int> descriptors;
        while (descriptors.size() < 10) descriptors.push_back(dup(STDIN_FILENO));
        for (const int descriptor : descriptors) close(descriptor);
        return descriptors.back();
    };
    // A lock only keeps other processes out.
    const auto other_process_can_lock = [&] {
        const std::string path = (dir / ".walletlock").string();
        const pid_t pid = fork();
        if (pid == 0) {
            struct flock lock{};
            lock.l_type = F_WRLCK;
            lock.l_whence = SEEK_SET;
            const int fd = open(path.c_str(), O_RDWR);
            _exit(fd != -1 && fcntl(fd, F_SETLK, &lock) == 0 ? 0 : 1);
        }
        int status{-1};
        BOOST_REQUIRE_EQUAL(waitpid(pid, &status, 0), pid);
        return WIFEXITED(status) && WEXITSTATUS(status) == 0;
    };
    const auto opens = [&] {
        DatabaseOptions options;
        DatabaseStatus status;
        bilingual_str error;
        return MakeBerkeleyDatabase(dir, options, status, error) != nullptr;
    };

    // Once the directory for the log files cannot be made, and once the library cannot use the log file in it.
    for (const std::string name : {"database", "database/log.0000000001"}) {
        fs::remove_all(dir);
        fs::create_directories((dir / name).parent_path());
        fsbridge::ofstream(dir / name) << std::string(1000, 'x');
        const int descriptor = tenth_free_descriptor();
        BOOST_CHECK(!opens());
        BOOST_CHECK(other_process_can_lock());
        BOOST_CHECK_EQUAL(tenth_free_descriptor(), descriptor);
        fs::remove_all(dir / "database");
        BOOST_CHECK(opens());
        const std::unique_ptr<BerkeleyDatabase> database = OpenDatabase(dir);
        BOOST_CHECK(!other_process_can_lock());
    }
}

// The wallet file must not get a change whose record is not in the log files, also not while the database is closed.
BOOST_AUTO_TEST_CASE(file_gets_no_change_that_log_files_do_not_have)
{
    const fs::path dir = GetDataDir() / "unlogged";
    std::unique_ptr<BerkeleyDatabase> database = OpenDatabase(dir);
    const auto write = [&](int key, size_t size) { return database->MakeBatch()->Write(key, std::string(size, 'x')); };
    for (int i = 0; i < 60; ++i) BOOST_CHECK(write(0, 3000));

    bool written;
    {
        const FileSizeLimit limit{100000}; // The log file is longer than this, the wallet file is not.
        // The long value has a page of its own, the last one of the file. The library cannot free it, but has already
        // changed the first page of the file in memory.
        written = write(0, 1);
        database->Close();
        database.reset();
    }
    BOOST_CHECK(!written);
    database = OpenDatabase(dir);
    std::string value;
    BOOST_CHECK(database->MakeBatch()->Read(0, value));
    BOOST_CHECK_EQUAL(value.size(), 3000);
    BOOST_CHECK(write(0, 1));
}

// The data of the log files is moved to the wallet file in two steps, and the second one changes every page of the file
// without a record. If it cannot write some of the pages, they have to get into the file before the next change is made. Else
// that change would be lost if the program is killed, or the wallet file would be impossible to open.
BOOST_AUTO_TEST_CASE(next_change_waits_for_rest_of_failed_move)
{
    constexpr int KEYS{3000}, CHANGED{10}; // Every key that CHANGED divides gets a new value.
    const auto text = [](char value) { return std::string(1000, value); };
    const fs::path dir = GetDataDir() / "failed_move";
    const std::unique_ptr<BerkeleyDatabase> database = OpenDatabase(dir);

    for (const bool room_for_change : {false, true}) {
        {
            const std::unique_ptr<DatabaseBatch> batch = database->MakeBatch();
            for (int i = 0; i < KEYS; ++i) BOOST_REQUIRE(batch->Write(i, text('a')));
        }
        BOOST_REQUIRE_GT(fs::file_size(dir / "wallet.dat"), 3U << 20);
        const char value = room_for_change ? 'c' : 'b';
        std::vector<bool> written;
        const auto change = [&] {
            const std::unique_ptr<DatabaseBatch> batch = database->MakeBatch(/* flush_on_close */ false);
            for (int i = 0; i < KEYS; i += CHANGED) written.push_back(batch->Write(i, text(value)));
        };
        bool moved;
        {
            // The end of the wallet file cannot be written now. The log files are shorter than the limit.
            const FileSizeLimit limit{fs::file_size(dir / "wallet.dat") - (1 << 18)};
            database->env->CloseDb("wallet.dat");
            moved = database->env->CheckpointLSN("wallet.dat");
            if (!room_for_change) change();
        }
        if (room_for_change) change();
        BOOST_CHECK(!moved);

        // Open the files as they would be if the program was killed now.
        const fs::path copy = GetDataDir() / strprintf("failed_move_%c", value);
        fs::create_directories(copy / "database");
        fs::copy_file(dir / "wallet.dat", copy / "wallet.dat");
        for (const fs::directory_entry& file : fs::directory_iterator(dir / "database")) {
            fs::copy_file(file.path(), copy / "database" / file.path().filename());
        }
        const std::unique_ptr<BerkeleyDatabase> after_kill = OpenDatabase(copy);
        const std::unique_ptr<DatabaseBatch> batch = after_kill->MakeBatch();
        size_t lost{0};
        for (int i = 0; i < KEYS; ++i) {
            std::string found;
            BOOST_REQUIRE(batch->Read(i, found));
            const bool changed = i % CHANGED == 0 && written[i / CHANGED];
            lost += found != text(changed ? value : 'a');
        }
        BOOST_CHECK_EQUAL(lost, 0U);
        BOOST_CHECK_EQUAL(std::count(written.begin(), written.end(), true), room_for_change ? KEYS / CHANGED : 0);
    }
}

// If a transaction cannot be written, the program gets that as a result, also after another environment was closed.
BOOST_AUTO_TEST_CASE(failed_transaction_gives_result_after_other_environment_was_closed)
{
    const std::unique_ptr<BerkeleyDatabase> database = OpenDatabase(GetDataDir() / "failed_transaction");
    BOOST_CHECK(database->MakeBatch()->Write(1, 1));
    const std::unique_ptr<BerkeleyDatabase> other = OpenDatabase(GetDataDir() / "other_environment");
    BOOST_CHECK(other->MakeBatch()->Write(1, 1));
    other->Close();

    const std::unique_ptr<DatabaseBatch> batch = database->MakeBatch();
    BOOST_CHECK(batch->TxnBegin());
    BOOST_CHECK(batch->Write(1, 2));
    bool committed{true}, thrown{false};
    {
        const FileSizeLimit limit{1};
        try {
            committed = batch->TxnCommit();
        } catch (const std::exception&) {
            thrown = true;
        }
    }
    BOOST_CHECK(!thrown);
    BOOST_CHECK(!committed);
    int value{0};
    BOOST_CHECK(batch->Read(1, value));
    BOOST_CHECK_EQUAL(value, 1);
    BOOST_CHECK(batch->Write(1, 3));
}
#endif

// The log files that are left belong to the damaged file, which can need them. They can damage a backup that is put in its
// place.
BOOST_AUTO_TEST_CASE(error_for_damaged_file_names_folder_of_log_files)
{
    const fs::path dir = GetDataDir() / "damaged";
    fs::create_directories(dir);
    fsbridge::ofstream(dir / "wallet.dat") << "not a wallet file";
    const std::unique_ptr<BerkeleyDatabase> database = OpenDatabase(dir, /* verify */ false);
    bilingual_str error;
    BOOST_CHECK(!database->Verify(error));
    BOOST_CHECK(error.original.find(strprintf("move the wallet file and the folder %s", dir / "database")) != std::string::npos);
}

// The environment of a directory goes with the last database there. Another thread can open one at that moment.
BOOST_AUTO_TEST_CASE(database_is_opened_while_last_one_is_closed)
{
    // While one thread has the database open, the attempts of the other one fail. On a busy computer that can be thousands in
    // a row, so count those that succeed.
    constexpr int COUNT{5000};
    const auto open_and_close = [] {
        DatabaseOptions options;
        options.verify = false;
        DatabaseStatus status;
        bilingual_str error;
        int opened{0};
        const auto start = std::chrono::steady_clock::now();
        while (opened < COUNT && std::chrono::steady_clock::now() - start < std::chrono::minutes{2}) {
            opened += MakeBerkeleyDatabase(GetDataDir() / "last_one", options, status, error) != nullptr;
        }
        return opened;
    };
    int opened_by_other{0};
    std::thread other([&] { opened_by_other = open_and_close(); });
    BOOST_CHECK_EQUAL(open_and_close(), COUNT);
    other.join();
    BOOST_CHECK_EQUAL(opened_by_other, COUNT);
}

BOOST_AUTO_TEST_SUITE_END()
