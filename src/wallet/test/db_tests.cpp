// Copyright (c) 2018-2019 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <atomic>
#include <memory>
#include <string>
#include <thread>

#include <boost/test/unit_test.hpp>

#include <fs.h>
#include <streams.h>
#include <test/util/setup_common.h>
#include <util/time.h>
#include <util/translation.h>
#include <wallet/bdb.h>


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

// The environment of a directory goes with the last database there. Another thread can open one at that moment.
BOOST_AUTO_TEST_CASE(database_is_opened_while_last_one_is_closed)
{
    const auto open_and_close = [] {
        DatabaseOptions options;
        options.verify = false;
        DatabaseStatus status;
        bilingual_str error;
        size_t opened{0};
        for (int i = 0; i < 10000; ++i) opened += MakeBerkeleyDatabase(GetDataDir() / "last_one", options, status, error) != nullptr;
        return opened;
    };
    size_t opened_by_other{0};
    std::thread other([&] { opened_by_other = open_and_close(); });
    BOOST_CHECK(open_and_close() > 0U);
    other.join();
    BOOST_CHECK(opened_by_other > 0U);
}

BOOST_AUTO_TEST_SUITE_END()
