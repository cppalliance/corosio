//
// Copyright (c) 2026 Michael Vandeberg
//
// Distributed under the Boost Software License, Version 1.0. (See accompanying
// file LICENSE_1_0.txt or copy at http://www.boost.org/LICENSE_1_0.txt)
//
// Official repository: https://github.com/cppalliance/corosio
//

// Test that header file is self-contained.
#include <boost/corosio/random_access_file.hpp>
#include <boost/corosio/error.hpp>

// GCC emits false-positive "may be used uninitialized" warnings
// for structured bindings with co_await expressions
#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC diagnostic ignored "-Wmaybe-uninitialized"
#endif

#include <boost/corosio/io_context.hpp>
#include <boost/corosio/tcp_acceptor.hpp>
#include <boost/corosio/tcp_socket.hpp>
#include <boost/capy/buffers.hpp>
#include <boost/capy/cond.hpp>
#include <boost/capy/ex/await_context.hpp>
#include <boost/capy/ex/run_async.hpp>
#include <boost/capy/ex/strand.hpp>
#include <boost/capy/ex/thread_pool.hpp>
#include <boost/capy/task.hpp>

#include "context.hpp"
#include "pool_teardown.hpp"
#include "test_suite.hpp"

#include <coroutine>
#include <cstdio>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <optional>
#include <atomic>
#include <limits>
#include <latch>
#include <stop_token>
#include <string>
#include <system_error>
#include <tuple>
#include <type_traits>

#include <boost/corosio/detail/platform.hpp>
#include "temp_path.hpp"

#if BOOST_COROSIO_POSIX
#include <cerrno>
#include <fcntl.h>
#include <unistd.h>
#else
#include <boost/corosio/native/detail/iocp/win_windows.hpp>
#endif

#if BOOST_COROSIO_HAS_IOCP
#include <boost/corosio/win_random_access_handle.hpp>
#include <winioctl.h>
#include "win_test_handles.hpp"
#endif

namespace boost::corosio {

using test::temp_file;

template<auto Backend>
struct random_access_file_test
{
    // Construction

    void testConstruction()
    {
        io_context ioc(Backend);
        random_access_file f(ioc);

        BOOST_TEST(!f.is_open());
        BOOST_TEST_PASS();
    }

    void testConstructionFromExecutor()
    {
        io_context ioc(Backend);
        random_access_file f(ioc.get_executor());

        BOOST_TEST(!f.is_open());
        BOOST_TEST_PASS();
    }

    void testMoveConstruct()
    {
        io_context ioc(Backend);
        random_access_file f1(ioc);
        random_access_file f2(std::move(f1));

        BOOST_TEST_PASS();
    }

    // Open / close

    void testOpenReadOnly()
    {
        temp_file tmp("raf_open_ro_", "hello");
        io_context ioc(Backend);
        random_access_file f(ioc);

        BOOST_TEST(!f.open(tmp.path, file_base::read_only));
        BOOST_TEST(f.is_open());

        f.close();
        BOOST_TEST(!f.is_open());
    }

    void testOpenNonexistent()
    {
        io_context ioc(Backend);
        random_access_file f(ioc);

        auto ec = f.open(
            "/tmp/corosio_nonexistent_raf_zzz_12345", file_base::read_only);
        BOOST_TEST(ec == std::errc::no_such_file_or_directory);
        BOOST_TEST(!f.is_open());
    }

    // File metadata

    void testSize()
    {
        std::string data = "0123456789";
        temp_file tmp("raf_size_", data);
        io_context ioc(Backend);
        random_access_file f(ioc);

        BOOST_TEST(!f.open(tmp.path, file_base::read_only));
        auto [size_ec, size_n] = f.size();
        BOOST_TEST(!size_ec);
        BOOST_TEST_EQ(size_n, static_cast<std::uint64_t>(data.size()));
    }

    void testResize()
    {
        temp_file tmp("raf_resize_", "0123456789");
        io_context ioc(Backend);
        random_access_file f(ioc);

        BOOST_TEST(!f.open(tmp.path, file_base::read_write));
        BOOST_TEST(!f.resize(5));
        auto [size_ec, size_n] = f.size();
        BOOST_TEST(!size_ec);
        BOOST_TEST_EQ(size_n, 5u);

#if BOOST_COROSIO_POSIX
        // Larger than off_t can represent: rejected with EOVERFLOW.
        BOOST_TEST(
            f.resize((std::numeric_limits<std::uint64_t>::max)()) ==
            std::errc::value_too_large);
#endif
    }

    // Async read at offset

    void testReadSomeAt()
    {
        std::string data = "ABCDEFGHIJ";
        temp_file tmp("raf_read_", data);
        io_context ioc(Backend);
        random_access_file f(ioc);

        BOOST_TEST(!f.open(tmp.path, file_base::read_only));

        bool completed = false;
        char buf[5]    = {};

        auto task = [](random_access_file& f_ref, char* buf_ptr,
                       bool& done) -> capy::task<> {
            // Read 5 bytes starting at offset 3
            auto [ec, n] = co_await f_ref.read_some_at(
                3, capy::mutable_buffer(buf_ptr, 5));
            BOOST_TEST(!ec);
            BOOST_TEST_EQ(n, 5u);
            done = true;
        };
        capy::run_async(ioc.get_executor())(task(f, buf, completed));

        ioc.run();

        BOOST_TEST(completed);
        BOOST_TEST(std::memcmp(buf, "DEFGH", 5) == 0);
    }

    void testReadSomeAtBeginning()
    {
        std::string data = "hello world";
        temp_file tmp("raf_read0_", data);
        io_context ioc(Backend);
        random_access_file f(ioc);

        BOOST_TEST(!f.open(tmp.path, file_base::read_only));

        bool completed = false;
        char buf[5]    = {};

        auto task = [](random_access_file& f_ref, char* buf_ptr,
                       bool& done) -> capy::task<> {
            auto [ec, n] = co_await f_ref.read_some_at(
                0, capy::mutable_buffer(buf_ptr, 5));
            BOOST_TEST(!ec);
            BOOST_TEST_EQ(n, 5u);
            done = true;
        };
        capy::run_async(ioc.get_executor())(task(f, buf, completed));

        ioc.run();

        BOOST_TEST(completed);
        BOOST_TEST(std::memcmp(buf, "hello", 5) == 0);
    }

    void testReadSomeAtEOF()
    {
        temp_file tmp("raf_eof_", "hi");
        io_context ioc(Backend);
        random_access_file f(ioc);

        BOOST_TEST(!f.open(tmp.path, file_base::read_only));

        bool got_eof = false;

        auto task = [](random_access_file& f_ref,
                       bool& eof_out) -> capy::task<> {
            char buf[64];
            // Read past end of file
            auto [ec, n] = co_await f_ref.read_some_at(
                100, capy::mutable_buffer(buf, sizeof(buf)));
            eof_out = (ec == capy::cond::eof);
        };
        capy::run_async(ioc.get_executor())(task(f, got_eof));

        ioc.run();

        BOOST_TEST(got_eof);
    }

    // Async write at offset

    void testWriteSomeAt()
    {
        temp_file tmp("raf_write_");
        io_context ioc(Backend);
        random_access_file f(ioc);

        BOOST_TEST(!f.open(
            tmp.path,
            file_base::read_write | file_base::create | file_base::truncate));

        bool completed = false;

        auto task = [](random_access_file& f_ref, bool& done) -> capy::task<> {
            // Write "hello" at offset 0
            auto [ec, n] =
                co_await f_ref.write_some_at(0, capy::const_buffer("hello", 5));
            BOOST_TEST(!ec);
            BOOST_TEST_EQ(n, 5u);
            done = true;
        };
        capy::run_async(ioc.get_executor())(task(f, completed));

        ioc.run();

        BOOST_TEST(completed);

        // Verify by reading back
        f.close();
        std::ifstream ifs(tmp.path, std::ios::binary);
        std::string contents(
            (std::istreambuf_iterator<char>(ifs)),
            std::istreambuf_iterator<char>());
        BOOST_TEST_EQ(contents, "hello");
    }

    void testWriteAndReadAtDifferentOffsets()
    {
        temp_file tmp("raf_wroff_");
        io_context ioc(Backend);
        random_access_file f(ioc);

        BOOST_TEST(!f.open(
            tmp.path,
            file_base::read_write | file_base::create | file_base::truncate));

        bool completed = false;

        auto task = [](random_access_file& f_ref, bool& done) -> capy::task<> {
            // Write "AAA" at offset 0
            {
                auto [ec, n] = co_await f_ref.write_some_at(
                    0, capy::const_buffer("AAA", 3));
                BOOST_TEST(!ec);
                BOOST_TEST_EQ(n, 3u);
            }

            // Write "BBB" at offset 3
            {
                auto [ec, n] = co_await f_ref.write_some_at(
                    3, capy::const_buffer("BBB", 3));
                BOOST_TEST(!ec);
                BOOST_TEST_EQ(n, 3u);
            }

            // Read back from offset 0
            char buf[6] = {};
            {
                auto [ec, n] = co_await f_ref.read_some_at(
                    0, capy::mutable_buffer(buf, 6));
                BOOST_TEST(!ec);
                BOOST_TEST_EQ(n, 6u);
            }
            BOOST_TEST(std::memcmp(buf, "AAABBB", 6) == 0);

            // Read back from offset 2 (crossing the boundary)
            char buf2[4] = {};
            {
                auto [ec, n] = co_await f_ref.read_some_at(
                    2, capy::mutable_buffer(buf2, 4));
                BOOST_TEST(!ec);
                BOOST_TEST_EQ(n, 4u);
            }
            BOOST_TEST(std::memcmp(buf2, "ABBB", 4) == 0);

            done = true;
        };
        capy::run_async(ioc.get_executor())(task(f, completed));

        ioc.run();

        BOOST_TEST(completed);
    }

    // Sequential operations

    void testSequentialReads()
    {
        std::string data = "0123456789ABCDEF";
        temp_file tmp("raf_seqrd_", data);
        io_context ioc(Backend);
        random_access_file f(ioc);

        BOOST_TEST(!f.open(tmp.path, file_base::read_only));

        int read_count = 0;

        auto task = [](random_access_file& f_ref,
                       int& count_out) -> capy::task<> {
            char buf[4];

            for (std::uint64_t i = 0; i < 4; ++i)
            {
                auto [ec, n] = co_await f_ref.read_some_at(
                    i * 4, capy::mutable_buffer(buf, 4));
                BOOST_TEST(!ec);
                BOOST_TEST_EQ(n, 4u);
                ++count_out;
            }
        };
        capy::run_async(ioc.get_executor())(task(f, read_count));

        ioc.run();

        BOOST_TEST_EQ(read_count, 4);
    }

    // Cancel

    void testCancelNoOperation()
    {
        temp_file tmp("raf_cancel_", "data");
        io_context ioc(Backend);
        random_access_file f(ioc);

        BOOST_TEST(!f.open(tmp.path, file_base::read_only));
        f.cancel();

        BOOST_TEST_PASS();
    }

    void testCancelOnClosedFile()
    {
        io_context ioc(Backend);
        random_access_file f(ioc);

        // cancel() on a closed file is a no-op (early return).
        f.cancel();
        BOOST_TEST(!f.is_open());
    }

    void testNativeHandleClosedAndOpen()
    {
        temp_file tmp("raf_nh_", "x");
        io_context ioc(Backend);
        random_access_file f(ioc);

        auto const invalid = detail::invalid_native_handle;
        BOOST_TEST(f.native_handle() == invalid);

        BOOST_TEST(!f.open(tmp.path, file_base::read_only));
        BOOST_TEST(f.native_handle() != invalid);
    }

    void testOpenReplacesExisting()
    {
        temp_file tmp1("raf_replace_a_", "first");
        temp_file tmp2("raf_replace_b_", "second");
        io_context ioc(Backend);
        random_access_file f(ioc);

        BOOST_TEST(!f.open(tmp1.path, file_base::read_only));
        BOOST_TEST(f.is_open());

        // Reopen on an already-open file closes the previous handle.
        BOOST_TEST(!f.open(tmp2.path, file_base::read_only));
        BOOST_TEST(f.is_open());
    }

    // Sync data

    void testSyncData()
    {
        temp_file tmp("raf_sync_");
        io_context ioc(Backend);
        random_access_file f(ioc);

        BOOST_TEST(!f.open(
            tmp.path,
            file_base::write_only | file_base::create | file_base::truncate));

        bool completed = false;

        auto task = [](random_access_file& f_ref, bool& done) -> capy::task<> {
            auto [ec, n] =
                co_await f_ref.write_some_at(0, capy::const_buffer("sync", 4));
            BOOST_TEST(!ec);
            BOOST_TEST(!f_ref.sync_data());
            done = true;
        };
        capy::run_async(ioc.get_executor())(task(f, completed));

        ioc.run();

        BOOST_TEST(completed);
    }

    // Concurrent operations

    void testConcurrentReads()
    {
        // 4 coroutines reading different offsets of the same file
        std::string data = "AAAABBBBCCCCDDDD";
        temp_file tmp("raf_conc_rd_", data);
        io_context ioc(Backend);
        random_access_file f(ioc);

        BOOST_TEST(!f.open(tmp.path, file_base::read_only));

        int completed = 0;

        auto reader = [](random_access_file& f_ref, std::uint64_t off,
                         char expected, int& count) -> capy::task<> {
            char buf[4] = {};
            auto [ec, n] =
                co_await f_ref.read_some_at(off, capy::mutable_buffer(buf, 4));
            BOOST_TEST(!ec);
            BOOST_TEST_EQ(n, 4u);
            for (int i = 0; i < 4; ++i)
                BOOST_TEST_EQ(buf[i], expected);
            ++count;
        };

        // Launch 4 concurrent readers on the same file
        capy::run_async(ioc.get_executor())(reader(f, 0, 'A', completed));
        capy::run_async(ioc.get_executor())(reader(f, 4, 'B', completed));
        capy::run_async(ioc.get_executor())(reader(f, 8, 'C', completed));
        capy::run_async(ioc.get_executor())(reader(f, 12, 'D', completed));

        ioc.run();

        BOOST_TEST_EQ(completed, 4);
    }

    void testConcurrentWrites()
    {
        // 4 coroutines writing non-overlapping offsets
        temp_file tmp("raf_conc_wr_");
        io_context ioc(Backend);
        random_access_file f(ioc);

        BOOST_TEST(!f.open(
            tmp.path,
            file_base::read_write | file_base::create | file_base::truncate));
        BOOST_TEST(!f.resize(16));

        int completed = 0;

        auto writer = [](random_access_file& f_ref, std::uint64_t off, char ch,
                         int& count) -> capy::task<> {
            char buf[4];
            std::memset(buf, ch, 4);
            auto [ec, n] =
                co_await f_ref.write_some_at(off, capy::const_buffer(buf, 4));
            BOOST_TEST(!ec);
            BOOST_TEST_EQ(n, 4u);
            ++count;
        };

        capy::run_async(ioc.get_executor())(writer(f, 0, 'W', completed));
        capy::run_async(ioc.get_executor())(writer(f, 4, 'X', completed));
        capy::run_async(ioc.get_executor())(writer(f, 8, 'Y', completed));
        capy::run_async(ioc.get_executor())(writer(f, 12, 'Z', completed));

        ioc.run();

        BOOST_TEST_EQ(completed, 4);

        // Verify file contents
        f.close();
        std::ifstream ifs(tmp.path, std::ios::binary);
        std::string contents(
            (std::istreambuf_iterator<char>(ifs)),
            std::istreambuf_iterator<char>());
        BOOST_TEST_EQ(contents, "WWWWXXXXYYYYZZZZ");
    }

    void testConcurrentReadWrite()
    {
        // Simultaneous read and write at different offsets
        std::string data = "0123456789ABCDEF";
        temp_file tmp("raf_conc_rw_", data);
        io_context ioc(Backend);
        random_access_file f(ioc);

        BOOST_TEST(!f.open(tmp.path, file_base::read_write));

        bool read_done  = false;
        bool write_done = false;

        auto reader = [](random_access_file& f_ref,
                         bool& done) -> capy::task<> {
            char buf[4] = {};
            auto [ec, n] =
                co_await f_ref.read_some_at(0, capy::mutable_buffer(buf, 4));
            BOOST_TEST(!ec);
            BOOST_TEST_EQ(n, 4u);
            done = true;
        };

        auto writer = [](random_access_file& f_ref,
                         bool& done) -> capy::task<> {
            auto [ec, n] =
                co_await f_ref.write_some_at(12, capy::const_buffer("ZZZZ", 4));
            BOOST_TEST(!ec);
            BOOST_TEST_EQ(n, 4u);
            done = true;
        };

        capy::run_async(ioc.get_executor())(reader(f, read_done));
        capy::run_async(ioc.get_executor())(writer(f, write_done));

        ioc.run();

        BOOST_TEST(read_done);
        BOOST_TEST(write_done);
    }

    void testManyConcurrentOps()
    {
        // Stress test: 100 concurrent reads
        constexpr std::size_t num_ops  = 100;
        constexpr std::size_t block_sz = 4;
        std::string data(num_ops * block_sz, 'X');
        for (std::size_t i = 0; i < num_ops; ++i)
            std::memset(data.data() + i * block_sz, 'A' + (i % 26), block_sz);

        temp_file tmp("raf_many_", data);
        io_context ioc(Backend);
        random_access_file f(ioc);

        BOOST_TEST(!f.open(tmp.path, file_base::read_only));

        std::atomic<int> completed{0};

        auto reader = [](random_access_file& f_ref, std::uint64_t off,
                         char expected,
                         std::atomic<int>& count) -> capy::task<> {
            char buf[block_sz] = {};
            auto [ec, n]       = co_await f_ref.read_some_at(
                off, capy::mutable_buffer(buf, block_sz));
            BOOST_TEST(!ec);
            BOOST_TEST_EQ(n, static_cast<std::size_t>(block_sz));
            for (std::size_t i = 0; i < block_sz; ++i)
                BOOST_TEST_EQ(buf[i], expected);
            ++count;
        };

        for (std::size_t i = 0; i < num_ops; ++i)
        {
            capy::run_async(ioc.get_executor())(reader(
                f, i * block_sz, static_cast<char>('A' + (i % 26)), completed));
        }

        ioc.run();

        BOOST_TEST_EQ(completed.load(), num_ops);
    }

    // Destroy the io_context with a file the service still owns. The
    // file and the parked accept share a coroutine frame that the
    // accept never unwinds, so the service reclaims a live implementation
    // at shutdown instead of an empty list.
    void testDestroyWithLiveFile()
    {
        temp_file tmp("raf_teardown_", "hello world");
        // Copy out of the anonymous-namespace type: capturing it
        // by reference gives the lambda a member whose type has
        // internal linkage, which -Wsubobject-linkage rejects.
        auto const path = tmp.path;
        bool resumed    = false;
        {
            io_context ioc(Backend);
            auto keeper = [&]() -> capy::task<> {
                random_access_file f(ioc);
                std::ignore = f.open(path, file_base::read_only);
                tcp_acceptor acc(ioc);
                std::ignore = acc.open();
                std::ignore = acc.bind(endpoint(ipv4_address::loopback(), 0));
                std::ignore = acc.listen();
                tcp_socket peer(ioc);
                std::ignore = co_await acc.accept(peer);
                resumed     = true;
            };
            capy::run_async(ioc.get_executor())(keeper());
            // One handler carries the coroutine to the parked accept.
            std::ignore = ioc.run_one();
        }
        BOOST_TEST(!resumed);
    }

    // The pool refuses work once it has shut down; the service must
    // complete the op inline with the refusal instead of parking it.
    void testReadWriteAtAfterPoolShutdown()
    {
#if BOOST_COROSIO_HAS_URING
        // io_uring reads through the ring, never through the pool.
        if constexpr (
            std::is_same_v<std::remove_const_t<decltype(Backend)>, uring_t>)
            return;
#endif
        temp_file tmp("raf_pool_shut_", "hello world");
        io_context ioc(Backend);
        auto ex = ioc.get_executor();
        random_access_file f(ioc);
        BOOST_TEST(!f.open(tmp.path, file_base::read_write));
        ioc.use_service<detail::thread_pool>().shutdown();

        std::error_code rec, wec;
        int done    = 0;
        auto driver = [&]() -> capy::task<> {
            char buf[16];
            auto [r, rn] = co_await f.read_some_at(
                0, capy::mutable_buffer(buf, sizeof(buf)));
            std::ignore = rn;
            rec         = r;
            ++done;
            auto [w, wn] =
                co_await f.write_some_at(0, capy::const_buffer("x", 1));
            std::ignore = wn;
            wec         = w;
            ++done;
        };
        capy::run_async(ex)(driver());
        ioc.run();

        BOOST_TEST_EQ(done, 2);
        BOOST_TEST(rec == capy::cond::canceled);
        BOOST_TEST(wec == capy::cond::canceled);
    }

    // A read queued behind a worker that is released only once teardown
    // has begun. The pool has to join before the scheduler drains, or
    // the completion the worker posts on its way out is neither run nor
    // destroyed and the operation's keepalive leaks.
    //
    // Teardown abandons the task wherever the work then sits, on the
    // pool queue or the scheduler's, and the task is unwound without
    // resuming.
    void testDestroyWithPoolWorkQueued()
    {
#if BOOST_COROSIO_HAS_URING
        // io_uring reads through the ring, never through the pool.
        if constexpr (
            std::is_same_v<std::remove_const_t<decltype(Backend)>, uring_t>)
            return;
#endif
        temp_file tmp("raf_pool_teardown_", "hello world");
        auto const path = tmp.path;
        bool resumed    = false;
        test::pool_blocker blocker;
        {
            io_context ioc(Backend);
            BOOST_TEST(test::park_pool_worker(ioc, blocker));

            random_access_file f(ioc);
            std::ignore = f.open(path, file_base::read_only);
            auto reader = [&]() -> capy::task<> {
                char buf[16];
                std::ignore = co_await f.read_some_at(
                    0, capy::mutable_buffer(buf, sizeof(buf)));
                resumed = true;
            };

            capy::run_async(ioc.get_executor())(reader());
            std::ignore = ioc.poll_one();
        }
        BOOST_TEST(!resumed);
    }

#if BOOST_COROSIO_POSIX
    // A rejected assign() leaves a read_at queued on the pool alone: a
    // disturbed object would show up as the read completing against
    // the other file.
    void testAssignKeepsQueuedRead()
    {
#if BOOST_COROSIO_HAS_URING
        // No pool on io_uring; this pins the POSIX pool path.
        if constexpr (
            std::is_same_v<std::remove_const_t<decltype(Backend)>, uring_t>)
            return;
#endif
        temp_file tmp1("raf_assign_cancel_a_", "OLDOLDOLD");
        temp_file tmp2("raf_assign_cancel_b_", "NEWNEWNEW");

        // blocker must outlive ioc: the pool joins its workers while
        // the context is being destroyed, and pool_release_gate's
        // shutdown() calls blocker.release() at that point (see
        // pool_teardown.hpp). Declaring it after ioc destroys it first,
        // and ioc's destructor then releases an already-dead object.
        test::pool_blocker blocker;
        io_context ioc(Backend);
        BOOST_TEST(test::park_pool_worker(ioc, blocker));

        random_access_file f(ioc);
        BOOST_TEST(!f.open(tmp1.path, file_base::read_only));

        bool resumed              = false;
        std::error_code result_ec = {};
        std::size_t result_bytes  = 0;
        char buf[16]              = {};

        auto reader = [&]() -> capy::task<> {
            auto [ec, n] = co_await f.read_some_at(
                0, capy::mutable_buffer(buf, sizeof(buf)));
            result_ec    = ec;
            result_bytes = n;
            resumed      = true;
        };
        capy::run_async(ioc.get_executor())(reader());
        // Runs the coroutine up to its first suspension,
        // which posts the read to the pool -- queued behind the parked
        // worker, not yet executed.
        std::ignore = ioc.poll_one();

        int fd2 = ::open(tmp2.path.c_str(), O_RDONLY);
        BOOST_TEST(fd2 >= 0);
        BOOST_TEST(
            f.assign(static_cast<native_handle_type>(fd2)) ==
            error::already_open);

        blocker.release();
        ioc.run();

        BOOST_TEST(resumed);
        BOOST_TEST(!result_ec);
        BOOST_TEST_EQ(result_bytes, 9u);
        BOOST_TEST(std::memcmp(buf, "OLDOLDOLD", 9) == 0);
        ::close(fd2);
    }

    // release() cancels a write queued on the pool. The op has already
    // copied the fd number, so without the cancel it would write into
    // whatever the caller next opens on that number.
    void testReleaseCancelsQueuedWrite()
    {
#if BOOST_COROSIO_HAS_URING
        // No pool on io_uring; this pins the POSIX pool path.
        if constexpr (
            std::is_same_v<std::remove_const_t<decltype(Backend)>, uring_t>)
            return;
#endif
        temp_file tmp1("raf_release_queued_a_", "OLDOLDOLD");
        temp_file tmp2("raf_release_queued_b_", "NEWNEWNEW");

        // blocker must outlive ioc; see testAssignKeepsQueuedRead.
        test::pool_blocker blocker;
        io_context ioc(Backend);
        BOOST_TEST(test::park_pool_worker(ioc, blocker));

        random_access_file f(ioc);
        BOOST_TEST(!f.open(tmp1.path, file_base::read_write));

        bool resumed              = false;
        std::error_code result_ec = {};

        auto writer = [&]() -> capy::task<> {
            auto [ec, n] = co_await f.write_some_at(
                0, capy::const_buffer("XXXXXXXXX", 9));
            std::ignore  = n;
            result_ec    = ec;
            resumed      = true;
        };
        capy::run_async(ioc.get_executor())(writer());
        // Queues the write behind the parked worker.
        std::ignore = ioc.poll_one();

        // Recycle the released number onto the other file.
        auto [rel_ec, rel_h] = f.release();
        BOOST_TEST(!rel_ec);
        int raw = static_cast<int>(rel_h);
        int fd2 = ::open(tmp2.path.c_str(), O_RDWR);
        BOOST_TEST(fd2 >= 0);
        BOOST_TEST_EQ(::dup2(fd2, raw), raw);
        ::close(fd2);

        blocker.release();
        ioc.run();
        ::close(raw);

        BOOST_TEST(resumed);
        BOOST_TEST(result_ec == capy::cond::canceled);
        std::ifstream ifs(tmp2.path, std::ios::binary);
        std::string contents(
            (std::istreambuf_iterator<char>(ifs)),
            std::istreambuf_iterator<char>());
        BOOST_TEST(contents == "NEWNEWNEW");
    }
#endif

    void testResumesOnAwaitingExecutor()
    {
        // The pool-backed op is freed before the coroutine resumes, so
        // only a continuation the awaitable owns can carry it back
        // through the awaiting coroutine's executor.
        temp_file tmp("raf_resume_strand_", std::string(64, 'z'));
        io_context ioc(Backend);
        capy::strand s(ioc.get_executor());
        random_access_file f(ioc);
        BOOST_TEST(!f.open(tmp.path, file_base::read_only));

        bool on_strand = false;
        std::error_code ec;
        char buf[16];
        auto t = [&]() -> capy::task<> {
            [[maybe_unused]] auto [e, n] = co_await f.read_some_at(
                0, capy::mutable_buffer(buf, sizeof(buf)));
            ec        = e;
            on_strand = s.running_in_this_thread();
        };
        capy::run_async(s)(t());
        ioc.run();

        BOOST_TEST(!ec);
        BOOST_TEST(on_strand);
    }

    void testOffsetAbove4GiB()
    {
        temp_file tmp("raf_4gib_", "");
#if BOOST_COROSIO_HAS_IOCP
        {
            // Without the sparse flag NTFS allocates the whole 5 GiB. Set
            // it through a synchronous handle; the one f holds is bound
            // to the completion port.
            test::unique_handle s(::CreateFileW(
                tmp.path.c_str(), GENERIC_READ | GENERIC_WRITE,
                FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_ALWAYS,
                FILE_ATTRIBUTE_NORMAL, nullptr));
            DWORD ret = 0;
            BOOST_TEST(::DeviceIoControl(
                s.get(), FSCTL_SET_SPARSE, nullptr, 0, nullptr, 0, &ret,
                nullptr));
        }
#endif
        io_context ioc(Backend);
        random_access_file f(ioc);
        BOOST_TEST(!f.open(tmp.path, file_base::read_write));
        std::uint64_t const off = (std::uint64_t(5) << 30) + 7;

        std::error_code wec, rec;
        char out[4] = {'w', 'x', 'y', 'z'};
        char in[4]  = {};
        auto t      = [&]() -> capy::task<> {
            [[maybe_unused]] auto [e1, n1] =
                co_await f.write_some_at(off, capy::const_buffer(out, 4));
            wec = e1;
            [[maybe_unused]] auto [e2, n2] =
                co_await f.read_some_at(off, capy::mutable_buffer(in, 4));
            rec = e2;
        };
        capy::run_async(ioc.get_executor())(t());
        ioc.run();

        BOOST_TEST(!wec);
        BOOST_TEST(!rec);
        BOOST_TEST(std::memcmp(in, out, 4) == 0);
    }

#if BOOST_COROSIO_HAS_IOCP
    // A positional read on a regular file completes too fast to cancel,
    // so this pins the concurrent model's stop-token path on a pipe.
    void testStopTokenCancelsReadAt()
    {
        io_context ioc(Backend);
        win_random_access_handle h(ioc);
        auto p = test::make_pipe_pair();
        BOOST_TEST(!h.assign(test::as_native(p.server.release())));

        std::stop_source ss;
        std::error_code ec;
        char buf[8]{};
        auto reader = [&]() -> capy::task<> {
            [[maybe_unused]] auto [e, n] = co_await h.read_some_at(
                0, capy::mutable_buffer(buf, sizeof(buf)));
            ec = e;
        };
        auto stopper = [&]() -> capy::task<> {
            ss.request_stop();
            co_return;
        };
        capy::run_async(ioc.get_executor(), ss.get_token())(reader());
        capy::run_async(ioc.get_executor())(stopper());
        ioc.run();
        BOOST_TEST(ec == capy::cond::canceled);
    }
#endif

    void testAssignOnOpenIsAlreadyOpen()
    {
        temp_file tmp1("raf_open_a_", "first");
        temp_file tmp2("raf_open_b_", "second");
        io_context ioc(Backend);
        random_access_file f(ioc);
        BOOST_TEST(!f.open(tmp1.path, file_base::read_only));
        auto held = f.native_handle();

#if BOOST_COROSIO_HAS_IOCP
        HANDLE h = ::CreateFileW(
            tmp2.path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
            nullptr, OPEN_EXISTING,
            FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OVERLAPPED, nullptr);
        BOOST_TEST(h != INVALID_HANDLE_VALUE);
        auto second = reinterpret_cast<native_handle_type>(h);
#else
        int fd = ::open(tmp2.path.c_str(), O_RDONLY);
        BOOST_TEST(fd >= 0);
        auto second = static_cast<native_handle_type>(fd);
#endif
        BOOST_TEST(f.assign(second) == error::already_open);
        BOOST_TEST(f.assign(held) == error::already_open);
        BOOST_TEST(f.native_handle() == held);

#if BOOST_COROSIO_HAS_IOCP
        ::CloseHandle(h);
#else
        ::close(fd);
#endif
    }

    // A read awaited from a non-io_context executor takes the deferring
    // branch. The queued continuation must survive the next read reusing
    // the recycled op.
    void testDeferredExecutorCompletion()
    {
        std::string data = "ABCDEFGHIJ";
        temp_file tmp("raf_deferred_", data);
        io_context ioc(Backend);
        capy::thread_pool pool(1);
        random_access_file f(ioc);
        BOOST_TEST(!f.open(tmp.path, file_base::read_only));

        std::latch started(1);
        std::latch hold(1);
        std::atomic<bool> c1_done{false};
        std::atomic<bool> c2_done{false};
        char b1[2] = {};
        char b2[2] = {};

        auto reader = [](random_access_file& f, std::uint64_t at, char* b,
                         std::atomic<bool>& done) -> capy::task<> {
            auto [ec, n] =
                co_await f.read_some_at(at, capy::mutable_buffer(b, 2));
            done = !ec && n == 2;
        };

        // Awaited on the pool, so the completion takes the deferring path.
        capy::run_async(pool.get_executor())(reader(f, 0, b1, c1_done));

        // Parked behind the first read on the single worker: once this
        // runs, that read has been issued and its coroutine suspended.
        capy::run_async(pool.get_executor())(
            [](std::latch& s, std::latch& h) -> capy::task<> {
                s.count_down();
                h.wait();
                co_return;
            }(started, hold));
        started.wait();

        // The completion queues the first read's resume into the parked
        // pool and recycles the op.
        ioc.run();
        ioc.restart();

        // Reuses the op while the pool still holds the first continuation.
        capy::run_async(ioc.get_executor())(reader(f, 4, b2, c2_done));
        ioc.run();
        ioc.restart();
        BOOST_TEST(c2_done.load());

        hold.count_down();
        std::latch drained(1);
        capy::run_async(pool.get_executor())(
            [](std::latch& d) -> capy::task<> {
                d.count_down();
                co_return;
            }(drained));
        drained.wait();

        BOOST_TEST(c1_done.load());
        BOOST_TEST(std::memcmp(b1, "AB", 2) == 0);
        BOOST_TEST(std::memcmp(b2, "EF", 2) == 0);
        pool.join();
    }

    // Executor that forwards to io_context's executor while counting dispatches.
    struct counting_executor
    {
        io_context::executor_type inner_;
        int* dispatches_;

        bool operator==(counting_executor const& o) const noexcept
        {
            return inner_ == o.inner_ && dispatches_ == o.dispatches_;
        }

        io_context& context() const noexcept
        {
            return inner_.context();
        }

        void on_work_started() const noexcept
        {
            inner_.on_work_started();
        }

        void on_work_finished() const noexcept
        {
            inner_.on_work_finished();
        }

        std::coroutine_handle<> dispatch(capy::coro_chain&& c) const
        {
            ++(*dispatches_);
            return inner_.dispatch(std::move(c));
        }

        void post(capy::work_item&& w) const
        {
            inner_.post(std::move(w));
        }
    };

    void testEarlyReturnDispatchesThroughExecutor()
    {
        temp_file tmp("raf_early_ex_", "hello");
        io_context ioc(Backend);
        int dispatches = 0;
        counting_executor ex{ioc.get_executor(), &dispatches};

        random_access_file open_f(ioc);
        BOOST_TEST(!open_f.open(tmp.path, file_base::read_write));

        bool done = false;
        auto task = [&]() -> capy::task<> {
            char buf[8] = {};

            // Closed fd (close after creating awaitable so it reaches impl): read_some_at
            {
                random_access_file f(ioc);
                BOOST_TEST(!f.open(tmp.path, file_base::read_write));
                auto aw = f.read_some_at(
                    0, capy::mutable_buffer(buf, sizeof(buf)));
                f.close();
                int before   = dispatches;
                auto [ec, n] = co_await std::move(aw);
                BOOST_TEST(ec == std::errc::bad_file_descriptor);
                BOOST_TEST_EQ(n, 0u);
                BOOST_TEST(dispatches > before);
            }

            // Closed fd (close after creating awaitable so it reaches impl): write_some_at
            {
                random_access_file f(ioc);
                BOOST_TEST(!f.open(tmp.path, file_base::read_write));
                auto aw = f.write_some_at(0, capy::const_buffer("x", 1));
                f.close();
                int before   = dispatches;
                auto [ec, n] = co_await std::move(aw);
                BOOST_TEST(ec == std::errc::bad_file_descriptor);
                BOOST_TEST_EQ(n, 0u);
                BOOST_TEST(dispatches > before);
            }

            // Empty buffer: read_some_at
            {
                int before   = dispatches;
                auto [ec, n] = co_await open_f.read_some_at(
                    0, capy::mutable_buffer(buf, 0));
                BOOST_TEST(!ec);
                BOOST_TEST_EQ(n, 0u);
                BOOST_TEST(dispatches > before);
            }

            // Empty buffer: write_some_at
            {
                int before   = dispatches;
                auto [ec, n] = co_await open_f.write_some_at(
                    0, capy::const_buffer(buf, 0));
                BOOST_TEST(!ec);
                BOOST_TEST_EQ(n, 0u);
                BOOST_TEST(dispatches > before);
            }

#if BOOST_COROSIO_POSIX
            // Pool shutdown refusal: read_some_at and write_some_at
            bool is_uring = false;
#if BOOST_COROSIO_HAS_URING
            if constexpr (
                std::is_same_v<std::remove_const_t<decltype(Backend)>, uring_t>)
                is_uring = true;
#endif
            if (!is_uring)
            {
                ioc.use_service<detail::thread_pool>().shutdown();

                {
                    int before   = dispatches;
                    auto [ec, n] = co_await open_f.read_some_at(
                        0, capy::mutable_buffer(buf, sizeof(buf)));
                    BOOST_TEST(ec == capy::cond::canceled);
                    BOOST_TEST_EQ(n, 0u);
                    BOOST_TEST(dispatches > before);
                }
                {
                    int before   = dispatches;
                    auto [ec, n] = co_await open_f.write_some_at(
                        0, capy::const_buffer("x", 1));
                    BOOST_TEST(ec == capy::cond::canceled);
                    BOOST_TEST_EQ(n, 0u);
                    BOOST_TEST(dispatches > before);
                }
            }
#endif
            done = true;
        };

        capy::run_async(ex)(task());
        ioc.run();
        BOOST_TEST(done);
    }

#if BOOST_COROSIO_POSIX
    void testOpenSetsCloexec()
    {
        temp_file tmp("raf_cloexec_", "data");
        io_context ioc(Backend);
        random_access_file f(ioc);

        BOOST_TEST(!f.open(tmp.path, file_base::read_only));
        int flags = ::fcntl(f.native_handle(), F_GETFD);
        BOOST_TEST(flags >= 0);
        BOOST_TEST((flags & FD_CLOEXEC) != 0);
    }
#endif

#if BOOST_COROSIO_POSIX
    // Adopting a descriptor is refused in the unsafe tier for the
    // same reason opening is, and the caller keeps the descriptor.
    void testAssignSingleThreadedNotSupported()
    {
#if BOOST_COROSIO_HAS_URING
        if constexpr (
            std::is_same_v<std::remove_const_t<decltype(Backend)>, uring_t>)
            return;
#endif
        temp_file tmp("raf_assign_st_", "data");
        io_context_options opts;
        opts.locking = locking_mode::unsafe;
        io_context ioc(Backend, opts, 1);
        random_access_file f(ioc);

        int const fd = ::open(tmp.path.c_str(), O_RDONLY | O_CLOEXEC);
        BOOST_TEST(fd >= 0);
        BOOST_TEST(f.assign(fd) == std::errc::operation_not_supported);
        BOOST_TEST(!f.is_open());
        BOOST_TEST(::fcntl(fd, F_GETFD) >= 0);
        ::close(fd);
    }
#endif

    void run()
    {
#if BOOST_COROSIO_POSIX
        testAssignSingleThreadedNotSupported();
#endif
        testAssignOnOpenIsAlreadyOpen();
        testResumesOnAwaitingExecutor();
        testEarlyReturnDispatchesThroughExecutor();
#if BOOST_COROSIO_POSIX
        testOpenSetsCloexec();
#endif
        testConstruction();
        testConstructionFromExecutor();
        testMoveConstruct();

        testOpenReadOnly();
        testOpenNonexistent();
        testOffsetOverflowFails();

        testSize();
        testResize();

        testReadSomeAt();
        testDeferredExecutorCompletion();
        testReadSomeAtBeginning();
        testReadSomeAtEOF();

        testWriteSomeAt();
        testWriteAndReadAtDifferentOffsets();

        testSequentialReads();

        testCancelNoOperation();
        testCancelOnClosedFile();
        testNativeHandleClosedAndOpen();
        testOpenReplacesExisting();
        testSyncData();

        testConcurrentReads();
        testConcurrentWrites();
        testConcurrentReadWrite();
        testManyConcurrentOps();

        testSyncAll();
        testRelease();
        testAssign();
        testClosedFileErrors();
        testClosedAtOpsComplete();
        testStopRaceReportsTransfer();
        testAssignPipeRejected();
        testAssignRejectsBadHandle();
#if BOOST_COROSIO_POSIX
        testHugeOffsetFails();
#endif
#if BOOST_COROSIO_HAS_IOCP
        testAssignRejectsSynchronousHandle();
        testFailedAssignKeepsHeldFileIocp();
        testReleaseDetachesForReadoption();
        testFileReleaseWithPendingFailsAndKeeps();
        testStopTokenCancelsReadAt();
#endif
        testWrongDirectionIoFails();
        testResizeReadOnlyFails();
        testOffsetAbove4GiB();
        testOpenSyncAllOnWrite();
        testOpenExclusiveExistingFails();
        testOpenExclusiveNewFile();
        testEmptyBufferReadWrite();
        testReadAtPastEofErrorPath();
        testCancelInflightOperation();
        testCancelWithStoppedToken();
        testStopTokenInflight();

#if BOOST_COROSIO_POSIX
        // POSIX file work runs on the pool; IOCP uses overlapped I/O.
        testDestroyWithPoolWorkQueued();
        testReadWriteAtAfterPoolShutdown();
        testAssignKeepsQueuedRead();
        testReleaseCancelsQueuedWrite();
#endif

        testDestroyWithLiveFile();
    }

    // Operations on closed file

    void testClosedAtOpsComplete()
    {
        // Offset I/O on a closed file completes with
        // bad_file_descriptor instead of throwing.
        io_context ioc(Backend);
        random_access_file f(ioc);

        bool done = false;
        auto task = [&]() -> capy::task<> {
            char buf[8];
            auto [e1, n1] = co_await f.read_some_at(
                0, capy::mutable_buffer(buf, sizeof(buf)));
            BOOST_TEST(e1 == std::errc::bad_file_descriptor);
            BOOST_TEST_EQ(n1, 0u);

            auto [e2, n2] =
                co_await f.write_some_at(0, capy::const_buffer("x", 1));
            BOOST_TEST(e2 == std::errc::bad_file_descriptor);
            BOOST_TEST_EQ(n2, 0u);
            done = true;
        };
        capy::run_async(ioc.get_executor())(task());
        ioc.run();
        BOOST_TEST(done);
    }

    void testResizeReadOnlyFails()
    {
        // ftruncate on a read-only descriptor reports a genuine
        // runtime error through the returned code.
        temp_file tmp("raf_resize_ro_", "0123456789");
        io_context ioc(Backend);
        random_access_file f(ioc);

        BOOST_TEST(!f.open(tmp.path, file_base::read_only));
        BOOST_TEST(f.resize(4));
        auto [size_ec, size_n] = f.size();
        BOOST_TEST(!size_ec);
        BOOST_TEST_EQ(size_n, 10u);
    }

    void testAssignRejectsBadHandle()
    {
        io_context ioc(Backend);
        random_access_file f(ioc);
        BOOST_TEST(
            f.assign(static_cast<native_handle_type>(-1)) ==
            std::errc::bad_file_descriptor);
        BOOST_TEST_EQ(f.is_open(), false);
    }

    void testAssignPipeRejected()
    {
        // A pipe has no file position, so validate_file_fd now rejects
        // it at assign() -- before this test relied on fsync/fdatasync
        // surfacing a runtime error on an adopted pipe fd.
        io_context ioc(Backend);
        random_access_file f(ioc);
#if BOOST_COROSIO_HAS_IOCP
        auto p = test::make_pipe_pair();
        BOOST_TEST(
            f.assign(test::as_native(p.server.get())) ==
            std::errc::operation_not_supported);
        BOOST_TEST(!f.is_open());
#else
        int fds[2];
        BOOST_TEST(::pipe(fds) == 0);
        BOOST_TEST(
            f.assign(static_cast<native_handle_type>(fds[1])) ==
            std::errc::operation_not_supported);
        BOOST_TEST(!f.is_open());
        ::close(fds[0]);
        ::close(fds[1]);
#endif
    }

#if BOOST_COROSIO_HAS_IOCP
    void testAssignRejectsSynchronousHandle()
    {
        test::temp_path t("raf_sync");
        auto h = test::open_file(t.path, false);
        io_context ioc(Backend);
        random_access_file f(ioc);
        BOOST_TEST(
            f.assign(test::as_native(h.get())) ==
            std::errc::operation_not_supported);
        BOOST_TEST(!f.is_open());
    }

    void testFailedAssignKeepsHeldFileIocp()
    {
        temp_file tmp("raf_keep_", "hello");
        io_context ioc(Backend);
        random_access_file f(ioc);
        BOOST_TEST(!f.open(tmp.path, file_base::read_only));
        auto const held = f.native_handle();

        auto p = test::make_pipe_pair();
        BOOST_TEST(
            f.assign(test::as_native(p.server.get())) ==
            error::already_open);
        BOOST_TEST_EQ(f.native_handle(), held);

        std::error_code ec;
        std::size_t n = 0;
        char buf[8]{};
        auto reader = [&]() -> capy::task<> {
            auto [rec, rn] = co_await f.read_some_at(
                0, capy::mutable_buffer(buf, sizeof(buf)));
            ec = rec;
            n  = rn;
        };
        capy::run_async(ioc.get_executor())(reader());
        ioc.run();
        BOOST_TEST(!ec);
        BOOST_TEST_EQ(n, 5u);
    }

    void testReleaseDetachesForReadoption()
    {
        temp_file tmp("raf_readopt_", "again");
        native_handle_type raw{};
        {
            io_context ioc1(Backend);
            random_access_file f1(ioc1);
            BOOST_TEST(!f1.open(tmp.path, file_base::read_only));
            auto [rel_ec, rel_h] = f1.release();
            BOOST_TEST(!rel_ec);
            raw = rel_h;
        }
        io_context ioc2(Backend);
        random_access_file f2(ioc2);
        BOOST_TEST(!f2.assign(raw));

        std::error_code ec;
        std::size_t n = 0;
        char buf[8]{};
        auto reader = [&]() -> capy::task<> {
            auto [rec, rn] = co_await f2.read_some_at(
                0, capy::mutable_buffer(buf, sizeof(buf)));
            ec = rec;
            n  = rn;
        };
        capy::run_async(ioc2.get_executor())(reader());
        ioc2.run();
        BOOST_TEST(!ec);
        BOOST_TEST_EQ(n, 5u);
    }

    void testFileReleaseWithPendingFailsAndKeeps()
    {
        // A read is in flight until the run loop dequeues its packet,
        // even when the disk finished it at once, unless the file skips
        // the port on success: the mode is off here. poll_one() starts
        // the reader, which issues the read, and stops there.
        temp_file tmp("raf_relbusy_", "hello");
        io_context_options through_port;
        through_port.skip_on_success = skip_on_success_mode::disabled;
        io_context a(Backend, through_port);
        io_context b(Backend);
        random_access_file fa(a);
        random_access_file fb(b);
        BOOST_TEST(!fa.open(tmp.path, file_base::read_only));
        native_handle_type const held = fa.native_handle();

        std::error_code rec;
        char buf[8]{};
        auto reader = [&]() -> capy::task<> {
            [[maybe_unused]] auto [e, n] = co_await fa.read_some_at(
                0, capy::mutable_buffer(buf, sizeof(buf)));
            rec = e;
        };
        capy::run_async(a.get_executor())(reader());
        BOOST_TEST_EQ(a.poll_one(), 1u);

        auto [bec, bh] = fa.release();
        BOOST_TEST(bec == std::errc::device_or_resource_busy);
        BOOST_TEST(bh == detail::invalid_native_handle);
        BOOST_TEST(fa.is_open());
        BOOST_TEST_EQ(fa.native_handle(), held);

        a.run();
        // The disk may have finished the read before the cancel reached
        // it; a decided result is reported as is.
        BOOST_TEST(!rec || rec == capy::cond::canceled);
        auto [fa_ec, fa_h] = fa.release();
        BOOST_TEST(!fa_ec);
        BOOST_TEST(!fb.assign(fa_h));
        BOOST_TEST(!fa.is_open());
        BOOST_TEST(fb.is_open());
    }
#endif

    void testWrongDirectionIoFails()
    {
        temp_file tmp("raf_wrongdir_", "data");
        io_context ioc(Backend);
        random_access_file wo(ioc), ro(ioc);

        BOOST_TEST(!wo.open(tmp.path, file_base::write_only));
        BOOST_TEST(!ro.open(tmp.path, file_base::read_only));

        bool done = false;
        auto task = [&]() -> capy::task<> {
            char buf[8];
            auto [rec, rn] = co_await wo.read_some_at(
                0, capy::mutable_buffer(buf, sizeof(buf)));
            BOOST_TEST(bool(rec));

            auto [wec, wn] =
                co_await ro.write_some_at(0, capy::const_buffer("x", 1));
            BOOST_TEST(bool(wec));
            done = true;
        };
        capy::run_async(ioc.get_executor())(task());
        ioc.run();
        BOOST_TEST(done);
    }

#if BOOST_COROSIO_POSIX
    void testHugeOffsetFails()
    {
        // An offset beyond off_t's range is rejected through the
        // async completion.
        temp_file tmp("raf_hugeoff_", "data");
        io_context ioc(Backend);
        random_access_file f(ioc);

        BOOST_TEST(!f.open(tmp.path, file_base::read_write));

        bool done = false;
        auto task = [&]() -> capy::task<> {
            char buf[8];
            // Past off_t's range on the pool backend, and a negative
            // offset on io_uring (whose ~0 means "current position").
            auto [ec, n] = co_await f.read_some_at(
                std::uint64_t(1) << 63, capy::mutable_buffer(buf, sizeof(buf)));
            BOOST_TEST(bool(ec));
            BOOST_TEST_EQ(n, 0u);
            done = true;
        };
        capy::run_async(ioc.get_executor())(task());
        ioc.run();
        BOOST_TEST(done);
    }
#endif

    void testClosedFileErrors()
    {
        io_context ioc(Backend);
        random_access_file f(ioc);
        BOOST_TEST(!f.is_open());

        // Sync operations on a closed file report bad_file_descriptor
        auto [sec, sz] = f.size();
        BOOST_TEST(sec == std::errc::bad_file_descriptor);
        BOOST_TEST_EQ(sz, 0u);
        auto [rec, rh] = f.release();
        BOOST_TEST(rec == std::errc::bad_file_descriptor);
        BOOST_TEST(rh == detail::invalid_native_handle);

        // Error-returning operations report bad_file_descriptor
        BOOST_TEST(f.resize(0) == std::errc::bad_file_descriptor);
        BOOST_TEST(f.sync_data() == std::errc::bad_file_descriptor);
        BOOST_TEST(f.sync_all() == std::errc::bad_file_descriptor);
    }

    // Open flag variants

    void testOpenSyncAllOnWrite()
    {
        // Exercises the O_SYNC mapping in posix_random_access_file::open_file.
        temp_file tmp("raf_sync_open_");
        io_context ioc(Backend);
        random_access_file f(ioc);

        BOOST_TEST(!f.open(
            tmp.path,
            file_base::write_only | file_base::create | file_base::truncate |
                file_base::sync_all_on_write));
        BOOST_TEST(f.is_open());

        bool done = false;
        auto task = [](random_access_file& f_ref, bool& d) -> capy::task<> {
            auto [ec, n] = co_await f_ref.write_some_at(
                0, capy::const_buffer("synced", 6));
            BOOST_TEST(!ec);
            BOOST_TEST_EQ(n, 6u);
            d = true;
        };
        capy::run_async(ioc.get_executor())(task(f, done));
        ioc.run();
        BOOST_TEST(done);
    }

    void testOpenExclusiveExistingFails()
    {
        // create|exclusive on an existing file maps to O_EXCL and
        // surfaces EEXIST.
        temp_file tmp("raf_excl_", "x");
        io_context ioc(Backend);
        random_access_file f(ioc);

        auto ec = f.open(
            tmp.path,
            file_base::write_only | file_base::create | file_base::exclusive);
        BOOST_TEST(ec == std::errc::file_exists);
        BOOST_TEST(!f.is_open());
    }

    void testOpenExclusiveNewFile()
    {
        // create|exclusive on a new file path succeeds and exercises
        // the O_EXCL flag mapping.
        temp_file tmp("raf_excl_new_"); // no contents, file does not exist
        io_context ioc(Backend);
        random_access_file f(ioc);

        BOOST_TEST(!f.open(
            tmp.path,
            file_base::write_only | file_base::create | file_base::exclusive));
        BOOST_TEST(f.is_open());
        f.close();
    }

    void testEmptyBufferReadWrite()
    {
        // Zero-byte read/write short-circuits before the pool dispatch
        // (early return at the top of read_some_at/write_some_at).
        temp_file tmp("raf_empty_", "hi");
        io_context ioc(Backend);
        random_access_file f(ioc);

        BOOST_TEST(!f.open(tmp.path, file_base::read_write));

        bool done = false;
        auto task = [](random_access_file& f_ref, bool& d) -> capy::task<> {
            auto [rec, rn] = co_await f_ref.read_some_at(
                0, capy::mutable_buffer(nullptr, 0));
            BOOST_TEST(!rec);
            BOOST_TEST_EQ(rn, 0u);

            auto [wec, wn] =
                co_await f_ref.write_some_at(0, capy::const_buffer(nullptr, 0));
            BOOST_TEST(!wec);
            BOOST_TEST_EQ(wn, 0u);
            d = true;
        };
        capy::run_async(ioc.get_executor())(task(f, done));
        ioc.run();
        BOOST_TEST(done);
    }

    void testCancelInflightOperation()
    {
        // Launch many concurrent reads, then call cancel() to mark the
        // outstanding_ops_ list. Exercises the for_each callback that
        // stamps each op's cancelled flag.
        std::string data(std::size_t{64} * 1024, 'X');
        temp_file tmp("raf_cancel_inflight_", data);
        io_context ioc(Backend);
        random_access_file f(ioc);

        BOOST_TEST(!f.open(tmp.path, file_base::read_only));

        constexpr std::uint64_t num_ops = 16;
        std::atomic<int> completed{0};

        auto reader = [](random_access_file* f, std::uint64_t off,
                         std::atomic<int>* c) -> capy::task<> {
            char buf[1024];
            [[maybe_unused]] auto [ec, n] =
                co_await f->read_some_at(off, capy::mutable_buffer(buf, 1024));
            c->fetch_add(1);
        };

        for (std::uint64_t i = 0; i < num_ops; ++i)
            capy::run_async(ioc.get_executor())(
                reader(&f, i * 1024, &completed));

        // Immediately cancel before any op can complete.
        f.cancel();

        ioc.run();

        BOOST_TEST_EQ(completed.load(), num_ops);
    }

    void testReadAtPastEofErrorPath()
    {
        // Reading past end returns eof error code via the op-completion
        // bytes_transferred==0 branch (different from explicit EOF earlier).
        temp_file tmp("raf_pasteof_", "abc");
        io_context ioc(Backend);
        random_access_file f(ioc);

        BOOST_TEST(!f.open(tmp.path, file_base::read_only));

        bool done = false;
        auto task = [](random_access_file& f_ref, bool& d) -> capy::task<> {
            char buf[16];
            auto [ec, n] = co_await f_ref.read_some_at(
                1000, capy::mutable_buffer(buf, sizeof(buf)));
            BOOST_TEST(ec); // EOF or io error - non-zero size, zero read
            BOOST_TEST_EQ(n, 0u);
            d = true;
        };
        capy::run_async(ioc.get_executor())(task(f, done));
        ioc.run();
        BOOST_TEST(done);
    }

    // Cancellation

    void testCancelWithStoppedToken()
    {
        temp_file tmp("raf_cancel_tok_", "hello world");
        io_context ioc(Backend);
        random_access_file f(ioc);

        BOOST_TEST(!f.open(tmp.path, file_base::read_only));

        std::stop_source stop_src;
        stop_src.request_stop();

        bool completed = false;
        std::error_code result_ec;

        auto task = [](random_access_file& f_ref, std::error_code& ec_out,
                       bool& done) -> capy::task<> {
            char buf[64];
            auto [ec, n] = co_await f_ref.read_some_at(
                0, capy::mutable_buffer(buf, sizeof(buf)));
            ec_out = ec;
            done   = true;
        };
        capy::run_async(ioc.get_executor(), stop_src.get_token())(
            task(f, result_ec, completed));

        ioc.run();

        BOOST_TEST(completed);
        BOOST_TEST(result_ec == capy::cond::canceled);
    }

    // A stop requested while a read/write is in flight surfaces at
    // await_resume as operation_canceled (the token branch), distinct
    // from the backend cancel() path. run_async drives each task to its
    // first suspension, so requesting stop before run() lands mid-flight.
    void testStopTokenInflight()
    {
        std::string data(std::size_t{64} * 1024, 'X');
        temp_file tmp("raf_stoptok_inflight_", data);
        io_context ioc(Backend);
        random_access_file f(ioc);

        BOOST_TEST(!f.open(tmp.path, file_base::read_write));

        std::stop_source ss;
        std::error_code rec, wec;
        bool rdone = false, wdone = false;

        auto reader = [](random_access_file& f_ref, std::error_code& ec,
                         bool& d) -> capy::task<> {
            char buf[1024];
            auto [e, n] = co_await f_ref.read_some_at(
                0, capy::mutable_buffer(buf, sizeof(buf)));
            ec = e;
            d  = true;
        };
        auto writer = [](random_access_file& f_ref, std::error_code& ec,
                         bool& d) -> capy::task<> {
            char buf[1024] = {};
            auto [e, n]    = co_await f_ref.write_some_at(
                0, capy::const_buffer(buf, sizeof(buf)));
            ec = e;
            d  = true;
        };

        capy::run_async(
            ioc.get_executor(), ss.get_token())(reader(f, rec, rdone));
        capy::run_async(
            ioc.get_executor(), ss.get_token())(writer(f, wec, wdone));
        ss.request_stop();
        ioc.run();

        BOOST_TEST(rdone);
        BOOST_TEST(wdone);
        BOOST_TEST(rec == capy::cond::canceled);
        BOOST_TEST(wec == capy::cond::canceled);
    }

    // sync_all

    void testSyncAll()
    {
        temp_file tmp("raf_syncall_");
        io_context ioc(Backend);
        random_access_file f(ioc);

        BOOST_TEST(!f.open(
            tmp.path,
            file_base::write_only | file_base::create | file_base::truncate));

        bool completed = false;

        auto task = [](random_access_file& f_ref, bool& done) -> capy::task<> {
            auto [ec, n] = co_await f_ref.write_some_at(
                0, capy::const_buffer("sync_all", 8));
            BOOST_TEST(!ec);
            BOOST_TEST(!f_ref.sync_all());
            done = true;
        };
        capy::run_async(ioc.get_executor())(task(f, completed));

        ioc.run();

        BOOST_TEST(completed);
    }

    // release

    void testRelease()
    {
        temp_file tmp("raf_release_", "hello");
        io_context ioc(Backend);
        random_access_file f(ioc);

        BOOST_TEST(!f.open(tmp.path, file_base::read_only));
        BOOST_TEST(f.is_open());

        auto [rel_ec, handle] = f.release();
        BOOST_TEST(!rel_ec);
        BOOST_TEST(!f.is_open());

        // The handle is still valid — we can read from it
        char buf[5] = {};
#if BOOST_COROSIO_HAS_IOCP
        // release() detached the handle from the completion port, so
        // no packet is queued. The low-order bit of hEvent would
        // suppress one anyway; it costs nothing to keep.
        HANDLE h   = reinterpret_cast<HANDLE>(handle);
        HANDLE evt = ::CreateEvent(nullptr, TRUE, FALSE, nullptr);
        OVERLAPPED ov{};
        ov.Offset = 0;
        ov.hEvent =
            reinterpret_cast<HANDLE>(reinterpret_cast<ULONG_PTR>(evt) | 1);
        DWORD bytes_read = 0;
        BOOL ok          = ::ReadFile(h, buf, 5, &bytes_read, &ov);
        if (!ok && ::GetLastError() == ERROR_IO_PENDING)
            ok = ::GetOverlappedResult(h, &ov, &bytes_read, TRUE);
        BOOST_TEST(ok);
        BOOST_TEST_EQ(bytes_read, 5u);
        ::CloseHandle(evt);
#else
        auto n = ::pread(handle, buf, 5, 0);
        BOOST_TEST_EQ(n, 5);
#endif
        BOOST_TEST(std::memcmp(buf, "hello", 5) == 0);

#if BOOST_COROSIO_HAS_IOCP
        ::CloseHandle(reinterpret_cast<HANDLE>(handle));
#else
        ::close(handle);
#endif
    }

    // assign

    void testAssign()
    {
        temp_file tmp("raf_assign_", "world");

        // Open with raw platform API, then assign to random_access_file
#if BOOST_COROSIO_HAS_IOCP
        HANDLE h = ::CreateFileW(
            tmp.path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
            nullptr, OPEN_EXISTING,
            FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OVERLAPPED, nullptr);
        BOOST_TEST(h != INVALID_HANDLE_VALUE);
        auto raw_handle = reinterpret_cast<native_handle_type>(h);
#else
        int fd = ::open(tmp.path.c_str(), O_RDONLY);
        BOOST_TEST(fd >= 0);
        auto raw_handle = fd;
#endif

        io_context ioc(Backend);
        random_access_file f(ioc);
        BOOST_TEST(!f.assign(raw_handle));
        BOOST_TEST(f.is_open());

        bool completed = false;

        auto task = [](random_access_file& f_ref, bool& done) -> capy::task<> {
            char buf[5] = {};
            auto [ec, n] =
                co_await f_ref.read_some_at(0, capy::mutable_buffer(buf, 5));
            BOOST_TEST(!ec);
            BOOST_TEST_EQ(n, 5u);
            BOOST_TEST(std::memcmp(buf, "world", 5) == 0);
            done = true;
        };
        capy::run_async(ioc.get_executor())(task(f, completed));

        ioc.run();

        BOOST_TEST(completed);
    }

    // A stop that races the completion must never discard a transfer:
    // canceled implies nothing moved — the caller's buffer and the file
    // stay untouched — and a completed op is reported verbatim. The
    // loop samples both sides of the race.
    void testStopRaceReportsTransfer()
    {
        int bad_reads  = 0;
        int bad_writes = 0;
        for (int i = 0; i < 25; ++i)
        {
            io_context ioc(Backend);
            auto ex = ioc.get_executor();

            // Read-at race: canceled ⟹ the caller's buffer is untouched.
            temp_file rf("raf_race_r_", "hello");
            random_access_file f(ioc);
            BOOST_TEST(!f.open(rf.path, file_base::read_only));

            std::stop_source rss;
            std::error_code rec = capy::error::eof;
            std::size_t rn      = 99;
            char buf[8]         = {};
            std::memset(buf, 'X', sizeof(buf));
            auto reader = [&]() -> capy::task<> {
                auto [ec, n] = co_await f.read_some_at(
                    0, capy::mutable_buffer(buf, sizeof(buf)));
                rec = ec;
                rn  = n;
            };
            auto rstopper = [&]() -> capy::task<> {
                rss.request_stop();
                co_return;
            };
            capy::run_async(ex, rss.get_token())(reader());
            capy::run_async(ex)(rstopper());
            ioc.run();
            ioc.restart();
            f.close();

            bool const r_canceled_ok =
                rec == capy::cond::canceled && rn == 0 && buf[0] == 'X';
            bool const r_success_ok =
                !rec && rn == 5 && std::memcmp(buf, "hello", 5) == 0;
            if (!(r_canceled_ok || r_success_ok))
                ++bad_reads;

            // Write-at race: canceled ⟹ the file stayed empty.
            temp_file wf("raf_race_w_", "");
            random_access_file g(ioc);
            BOOST_TEST(!g.open(wf.path, file_base::write_only));

            std::stop_source wss;
            std::error_code wec = capy::error::eof;
            std::size_t wn      = 99;
            auto writer         = [&]() -> capy::task<> {
                auto [ec, n] =
                    co_await g.write_some_at(0, capy::const_buffer("hello", 5));
                wec = ec;
                wn  = n;
            };
            auto wstopper = [&]() -> capy::task<> {
                wss.request_stop();
                co_return;
            };
            capy::run_async(ex, wss.get_token())(writer());
            capy::run_async(ex)(wstopper());
            ioc.run();
            g.close();

            auto const wsz = std::filesystem::file_size(wf.path);
            bool const w_canceled_ok =
                wec == capy::cond::canceled && wn == 0 && wsz == 0;
            bool const w_success_ok = !wec && wn == 5 && wsz == 5;
            if (!(w_canceled_ok || w_success_ok))
                ++bad_writes;
        }
        BOOST_TEST_EQ(bad_reads, 0);
        BOOST_TEST_EQ(bad_writes, 0);
    }

    void testOffsetOverflowFails()
    {
        io_context ioc(Backend);
        temp_file tf("raf_ovf_", "hello");
        random_access_file f(ioc);
        BOOST_TEST(!f.open(tf.path, file_base::read_write));

        bool done = false;
        auto task = [&]() -> capy::task<> {
            char buf[8]{};
            auto const max_off = (std::numeric_limits<std::uint64_t>::max)();
            auto [rec, rn] = co_await f.read_some_at(
                max_off, capy::mutable_buffer(buf, sizeof(buf)));
            BOOST_TEST(!!rec);
            BOOST_TEST_EQ(rn, 0u);

#if BOOST_COROSIO_POSIX
            auto [wec, wn] = co_await f.write_some_at(
                max_off, capy::const_buffer("hi", 2));
            BOOST_TEST(!!wec);
            BOOST_TEST_EQ(wn, 0u);
#endif

            done = true;
        };
        capy::run_async(ioc.get_executor())(task());
        ioc.run();
        BOOST_TEST(done);
        f.close();
    }
};

COROSIO_BACKEND_TESTS(
    random_access_file_test, "boost.corosio.random_access_file")

} // namespace boost::corosio
