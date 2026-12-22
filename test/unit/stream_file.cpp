//
// Copyright (c) 2026 Michael Vandeberg
//
// Distributed under the Boost Software License, Version 1.0. (See accompanying
// file LICENSE_1_0.txt or copy at http://www.boost.org/LICENSE_1_0.txt)
//
// Official repository: https://github.com/cppalliance/corosio
//

// Test that header file is self-contained.
#include <boost/corosio/stream_file.hpp>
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
#include <boost/capy/task.hpp>

#include "context.hpp"
#include "pool_teardown.hpp"
#include "test_suite.hpp"

#include <coroutine>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <optional>
#include <limits>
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
#include "win_test_handles.hpp"
#endif

#if defined(__SANITIZE_THREAD__)
#define COROSIO_TEST_HAS_TSAN 1
#elif defined(__has_feature)
#if __has_feature(thread_sanitizer)
#define COROSIO_TEST_HAS_TSAN 1
#endif
#endif

namespace boost::corosio {

using test::temp_file;

template<auto Backend>
struct stream_file_test
{
    // Construction and move semantics

    void testConstruction()
    {
        io_context ioc(Backend);
        stream_file f(ioc);

        BOOST_TEST(!f.is_open());
        BOOST_TEST_PASS();
    }

    void testConstructionFromExecutor()
    {
        io_context ioc(Backend);
        stream_file f(ioc.get_executor());

        BOOST_TEST(!f.is_open());
        BOOST_TEST_PASS();
    }

    void testMoveConstruct()
    {
        io_context ioc(Backend);
        stream_file f1(ioc);
        stream_file f2(std::move(f1));

        BOOST_TEST_PASS();
    }

    void testMoveAssign()
    {
        io_context ioc(Backend);
        stream_file f1(ioc);
        stream_file f2(ioc);

        f2 = std::move(f1);
        BOOST_TEST_PASS();
    }

    // Open / close

    void testOpenReadOnly()
    {
        temp_file tmp("sf_open_ro_", "hello");
        io_context ioc(Backend);
        stream_file f(ioc);

        BOOST_TEST(!f.open(tmp.path, file_base::read_only));
        BOOST_TEST(f.is_open());

        f.close();
        BOOST_TEST(!f.is_open());
    }

    void testOpenCreateWrite()
    {
        temp_file tmp("sf_open_cw_");
        io_context ioc(Backend);
        stream_file f(ioc);

        BOOST_TEST(
            !f.open(tmp.path, file_base::write_only | file_base::create));
        BOOST_TEST(f.is_open());
        f.close();

        // File should exist
        BOOST_TEST(std::filesystem::exists(tmp.path));
    }

    void testOpenNonexistent()
    {
        io_context ioc(Backend);
        stream_file f(ioc);

        auto ec = f.open(
            "/tmp/corosio_nonexistent_file_zzz_12345", file_base::read_only);
        BOOST_TEST(ec == std::errc::no_such_file_or_directory);
        BOOST_TEST(!f.is_open());
    }

    void testOpenExclusive()
    {
        temp_file tmp("sf_excl_", "existing");
        io_context ioc(Backend);
        stream_file f(ioc);

        // Opening with create|exclusive on an existing file should fail
        auto ec = f.open(
            tmp.path,
            file_base::write_only | file_base::create | file_base::exclusive);
        BOOST_TEST(ec == std::errc::file_exists);
    }

    void testOpenSyncAllOnWrite()
    {
        // Exercises the O_SYNC mapping in posix_stream_file::open_file.
        temp_file tmp("sf_sync_open_");
        io_context ioc(Backend);
        stream_file f(ioc);

        BOOST_TEST(!f.open(
            tmp.path,
            file_base::write_only | file_base::create | file_base::truncate |
                file_base::sync_all_on_write));
        BOOST_TEST(f.is_open());

        bool done = false;
        auto task = [](stream_file& f_ref, bool& d) -> capy::task<> {
            auto [ec, n] =
                co_await f_ref.write_some(capy::const_buffer("synced", 6));
            BOOST_TEST(!ec);
            BOOST_TEST_EQ(n, 6u);
            d = true;
        };
        capy::run_async(ioc.get_executor())(task(f, done));
        ioc.run();
        BOOST_TEST(done);
    }

    // File metadata

    void testSize()
    {
        std::string data = "hello world";
        temp_file tmp("sf_size_", data);
        io_context ioc(Backend);
        stream_file f(ioc);

        BOOST_TEST(!f.open(tmp.path, file_base::read_only));
        auto [size_ec, size_n] = f.size();
        BOOST_TEST(!size_ec);
        BOOST_TEST_EQ(size_n, static_cast<std::uint64_t>(data.size()));
    }

    void testResize()
    {
        temp_file tmp("sf_resize_", "hello world");
        io_context ioc(Backend);
        stream_file f(ioc);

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

    void testSeek()
    {
        temp_file tmp("sf_seek_", "0123456789");
        io_context ioc(Backend);
        stream_file f(ioc);

        BOOST_TEST(!f.open(tmp.path, file_base::read_only));

        auto [ec1, pos1] = f.seek(5, file_base::seek_set);
        BOOST_TEST(!ec1);
        BOOST_TEST_EQ(pos1, 5u);

        auto [ec2, pos2] = f.seek(3, file_base::seek_cur);
        BOOST_TEST(!ec2);
        BOOST_TEST_EQ(pos2, 8u);

        auto [ec3, pos3] = f.seek(-2, file_base::seek_end);
        BOOST_TEST(!ec3);
        BOOST_TEST_EQ(pos3, 8u); // size=10, 10-2=8

        // Seeking past EOF is allowed
        auto [ec4, pos4] = f.seek(100, file_base::seek_set);
        BOOST_TEST(!ec4);
        BOOST_TEST_EQ(pos4, 100u);
    }

    // Async read

    void testReadSome()
    {
        std::string data = "hello world";
        temp_file tmp("sf_read_", data);
        io_context ioc(Backend);
        stream_file f(ioc);

        BOOST_TEST(!f.open(tmp.path, file_base::read_only));

        bool completed = false;
        std::error_code result_ec;
        std::size_t result_bytes = 0;
        char buf[64]             = {};

        auto task = [](stream_file& f_ref, char* buf_ptr,
                       std::error_code& ec_out, std::size_t& bytes_out,
                       bool& done) -> capy::task<> {
            auto [ec, n] =
                co_await f_ref.read_some(capy::mutable_buffer(buf_ptr, 64));
            ec_out    = ec;
            bytes_out = n;
            done      = true;
        };
        capy::run_async(ioc.get_executor())(
            task(f, buf, result_ec, result_bytes, completed));

        ioc.run();

        BOOST_TEST(completed);
        BOOST_TEST(!result_ec);
        BOOST_TEST_EQ(result_bytes, data.size());
        BOOST_TEST(std::memcmp(buf, data.data(), data.size()) == 0);
    }

    void testReadEOF()
    {
        temp_file tmp("sf_eof_", "hi");
        io_context ioc(Backend);
        stream_file f(ioc);

        BOOST_TEST(!f.open(tmp.path, file_base::read_only));

        bool got_eof = false;

        auto task = [](stream_file& f_ref, bool& eof_out) -> capy::task<> {
            char buf[64];

            // First read: should return 2 bytes
            auto [ec1, n1] = co_await f_ref.read_some(
                capy::mutable_buffer(buf, sizeof(buf)));
            BOOST_TEST(!ec1);
            BOOST_TEST_EQ(n1, 2u);

            // Second read: should return EOF
            auto [ec2, n2] = co_await f_ref.read_some(
                capy::mutable_buffer(buf, sizeof(buf)));
            eof_out = (ec2 == capy::cond::eof);
        };
        capy::run_async(ioc.get_executor())(task(f, got_eof));

        ioc.run();

        BOOST_TEST(got_eof);
    }

    // Async write

    void testWriteSome()
    {
        temp_file tmp("sf_write_");
        io_context ioc(Backend);
        stream_file f(ioc);

        BOOST_TEST(!f.open(
            tmp.path,
            file_base::write_only | file_base::create | file_base::truncate));

        std::string data = "written by corosio";
        bool completed   = false;

        auto task = [](stream_file& f_ref, std::string const& data_ref,
                       bool& done) -> capy::task<> {
            auto [ec, n] = co_await f_ref.write_some(
                capy::const_buffer(data_ref.data(), data_ref.size()));
            BOOST_TEST(!ec);
            BOOST_TEST_EQ(n, data_ref.size());
            done = true;
        };
        capy::run_async(ioc.get_executor())(task(f, data, completed));

        ioc.run();

        BOOST_TEST(completed);

        // Verify contents by reading the file back
        f.close();
        std::ifstream ifs(tmp.path, std::ios::binary);
        std::string contents(
            (std::istreambuf_iterator<char>(ifs)),
            std::istreambuf_iterator<char>());
        BOOST_TEST_EQ(contents, data);
    }

    // Sequential read/write (verifies position tracking)

    void testSequentialReadWrite()
    {
        temp_file tmp("sf_seqrw_");
        io_context ioc(Backend);
        stream_file f(ioc);

        BOOST_TEST(!f.open(
            tmp.path,
            file_base::read_write | file_base::create | file_base::truncate));

        bool completed = false;

        auto task = [](stream_file& f_ref, bool& done) -> capy::task<> {
            // Write "AAABBB"
            {
                auto [ec, n] =
                    co_await f_ref.write_some(capy::const_buffer("AAA", 3));
                BOOST_TEST(!ec);
                BOOST_TEST_EQ(n, 3u);
            }
            {
                auto [ec, n] =
                    co_await f_ref.write_some(capy::const_buffer("BBB", 3));
                BOOST_TEST(!ec);
                BOOST_TEST_EQ(n, 3u);
            }

            // Seek back to start
            auto [sec, spos] = f_ref.seek(0, file_base::seek_set);
            BOOST_TEST(!sec);

            // Read back
            char buf[6] = {};
            {
                auto [ec, n] = co_await f_ref.read_some(
                    capy::mutable_buffer(buf, sizeof(buf)));
                BOOST_TEST(!ec);
                BOOST_TEST_EQ(n, 6u);
            }
            BOOST_TEST(std::memcmp(buf, "AAABBB", 6) == 0);

            done = true;
        };
        capy::run_async(ioc.get_executor())(task(f, completed));

        ioc.run();

        BOOST_TEST(completed);
    }

    // Sync data

    void testSyncData()
    {
        temp_file tmp("sf_sync_");
        io_context ioc(Backend);
        stream_file f(ioc);

        BOOST_TEST(!f.open(
            tmp.path,
            file_base::write_only | file_base::create | file_base::truncate));

        bool completed = false;

        auto task = [](stream_file& f_ref, bool& done) -> capy::task<> {
            auto [ec, n] =
                co_await f_ref.write_some(capy::const_buffer("data", 4));
            BOOST_TEST(!ec);
            BOOST_TEST(!f_ref.sync_data());
            done = true;
        };
        capy::run_async(ioc.get_executor())(task(f, completed));

        ioc.run();

        BOOST_TEST(completed);
    }

    // Cancel

    void testCancelNoOperation()
    {
        temp_file tmp("sf_cancel_", "data");
        io_context ioc(Backend);
        stream_file f(ioc);

        BOOST_TEST(!f.open(tmp.path, file_base::read_only));
        f.cancel(); // Should not crash

        BOOST_TEST_PASS();
    }

    void testCancelOnClosedFile()
    {
        io_context ioc(Backend);
        stream_file f(ioc);

        // cancel() on a closed file is a no-op (early return).
        f.cancel();
        BOOST_TEST(!f.is_open());
    }

    void testNativeHandleClosedAndOpen()
    {
        temp_file tmp("sf_nh_", "x");
        io_context ioc(Backend);
        stream_file f(ioc);

        auto const invalid = detail::invalid_native_handle;
        // Closed: returns the platform sentinel.
        BOOST_TEST(f.native_handle() == invalid);

        BOOST_TEST(!f.open(tmp.path, file_base::read_only));
        BOOST_TEST(f.native_handle() != invalid);
    }

    void testOpenReplacesExisting()
    {
        temp_file tmp1("sf_replace_a_", "first");
        temp_file tmp2("sf_replace_b_", "second");
        io_context ioc(Backend);
        stream_file f(ioc);

        BOOST_TEST(!f.open(tmp1.path, file_base::read_only));
        BOOST_TEST(f.is_open());

        // Reopen on an already-open file closes the previous handle.
        BOOST_TEST(!f.open(tmp2.path, file_base::read_only));
        BOOST_TEST(f.is_open());
    }

#if BOOST_COROSIO_POSIX
    void testOpenSingleThreadedNotSupported()
    {
#if BOOST_COROSIO_HAS_URING
        // io_uring performs file I/O through the ring itself, so the
        // single-threaded restriction below does not apply.
        if constexpr (
            std::is_same_v<std::remove_const_t<decltype(Backend)>, uring_t>)
            return;
#endif
        // POSIX file I/O requires the shared thread pool; in single-threaded
        // mode the service short-circuits with operation_not_supported.
        temp_file tmp("sf_st_", "data");
        io_context_options opts;
        opts.locking = locking_mode::unsafe;
        io_context ioc(Backend, opts, 1);
        stream_file f(ioc);

        auto ec = f.open(tmp.path, file_base::read_only);
        BOOST_TEST(ec == std::errc::operation_not_supported);
    }

    // Adopting a descriptor is refused in the unsafe tier for the
    // same reason opening is, and the caller keeps the descriptor.
    void testAssignSingleThreadedNotSupported()
    {
#if BOOST_COROSIO_HAS_URING
        if constexpr (
            std::is_same_v<std::remove_const_t<decltype(Backend)>, uring_t>)
            return;
#endif
        temp_file tmp("sf_assign_st_", "data");
        io_context_options opts;
        opts.locking = locking_mode::unsafe;
        io_context ioc(Backend, opts, 1);
        stream_file f(ioc);

        int const fd = ::open(tmp.path.c_str(), O_RDONLY | O_CLOEXEC);
        BOOST_TEST(fd >= 0);
        BOOST_TEST(f.assign(fd) == std::errc::operation_not_supported);
        BOOST_TEST(!f.is_open());
        BOOST_TEST(::fcntl(fd, F_GETFD) >= 0);
        ::close(fd);
    }

    void testOpenUnsafeIoStillSupported()
    {
#if BOOST_COROSIO_HAS_URING
        if constexpr (
            std::is_same_v<std::remove_const_t<decltype(Backend)>, uring_t>)
            return;
#endif
        // The unsafe_io tier keeps scheduler locking on, so the shared file
        // thread pool remains available: open() must succeed (matching asio,
        // whose file restriction keys on the scheduler lock, not UNSAFE_IO).
        temp_file tmp("sf_st_io_", "data");
        io_context_options opts;
        opts.locking = locking_mode::unsafe_io;
        io_context ioc(Backend, opts, 1);
        stream_file f(ioc);

        BOOST_TEST(!f.open(tmp.path, file_base::read_only));
        BOOST_TEST(f.is_open());
    }
#endif

    void testReadEmptyBuffer()
    {
        // Zero-byte read should short-circuit to completion via the
        // empty-iovec fast path in read_some.
        temp_file tmp("sf_read0_", "hello");
        io_context ioc(Backend);
        stream_file f(ioc);

        BOOST_TEST(!f.open(tmp.path, file_base::read_only));

        bool completed = false;

        auto task = [](stream_file& f_ref, bool& done) -> capy::task<> {
            char b;
            auto [ec, n] =
                co_await f_ref.read_some(capy::mutable_buffer(&b, 0));
            BOOST_TEST(!ec);
            BOOST_TEST_EQ(n, 0u);
            done = true;
        };
        capy::run_async(ioc.get_executor())(task(f, completed));
        ioc.run();
        BOOST_TEST(completed);
    }

    void testWriteEmptyBuffer()
    {
        // Same empty-iovec fast path for write_some.
        temp_file tmp("sf_write0_");
        io_context ioc(Backend);
        stream_file f(ioc);

        BOOST_TEST(!f.open(
            tmp.path,
            file_base::write_only | file_base::create | file_base::truncate));

        bool completed = false;

        auto task = [](stream_file& f_ref, bool& done) -> capy::task<> {
            char const b = 'x';
            auto [ec, n] = co_await f_ref.write_some(capy::const_buffer(&b, 0));
            BOOST_TEST(!ec);
            BOOST_TEST_EQ(n, 0u);
            done = true;
        };
        capy::run_async(ioc.get_executor())(task(f, completed));
        ioc.run();
        BOOST_TEST(completed);
    }

    // Open flags

    void testTruncate()
    {
        temp_file tmp("sf_trunc_", "original data here");
        io_context ioc(Backend);
        stream_file f(ioc);

        BOOST_TEST(
            !f.open(tmp.path, file_base::write_only | file_base::truncate));
        auto [size_ec, size_n] = f.size();
        BOOST_TEST(!size_ec);
        BOOST_TEST_EQ(size_n, 0u);
    }

    // Append mode

    void testAppendMode()
    {
        temp_file tmp("sf_append_", "hello");
        io_context ioc(Backend);
        stream_file f(ioc);

        BOOST_TEST(
            !f.open(tmp.path, file_base::write_only | file_base::append));

        bool completed = false;

        auto task = [](stream_file& f_ref, bool& done) -> capy::task<> {
            auto [ec, n] =
                co_await f_ref.write_some(capy::const_buffer(" world", 6));
            BOOST_TEST(!ec);
            BOOST_TEST_EQ(n, 6u);
            done = true;
        };
        capy::run_async(ioc.get_executor())(task(f, completed));

        ioc.run();

        BOOST_TEST(completed);

        // Verify write went to end, not beginning
        f.close();
        std::ifstream ifs(tmp.path, std::ios::binary);
        std::string contents(
            (std::istreambuf_iterator<char>(ifs)),
            std::istreambuf_iterator<char>());
        BOOST_TEST_EQ(contents, "hello world");
    }

    // sync_all

    void testSyncAll()
    {
        temp_file tmp("sf_syncall_");
        io_context ioc(Backend);
        stream_file f(ioc);

        BOOST_TEST(!f.open(
            tmp.path,
            file_base::write_only | file_base::create | file_base::truncate));

        bool completed = false;

        auto task = [](stream_file& f_ref, bool& done) -> capy::task<> {
            auto [ec, n] =
                co_await f_ref.write_some(capy::const_buffer("data", 4));
            BOOST_TEST(!ec);
            BOOST_TEST(!f_ref.sync_all());
            done = true;
        };
        capy::run_async(ioc.get_executor())(task(f, completed));

        ioc.run();

        BOOST_TEST(completed);
    }

    // Release and assign

    void testRelease()
    {
        temp_file tmp("sf_release_", "hello");
        io_context ioc(Backend);
        stream_file f(ioc);

        BOOST_TEST(!f.open(tmp.path, file_base::read_only));
        BOOST_TEST(f.is_open());

        auto [rel_ec, handle] = f.release();
        BOOST_TEST(!rel_ec);
        BOOST_TEST(!f.is_open());

        // The raw handle should still be usable
        char buf[5] = {};
#if BOOST_COROSIO_HAS_IOCP
        HANDLE h         = reinterpret_cast<HANDLE>(handle);
        DWORD bytes_read = 0;
        OVERLAPPED ov{};
        ov.Offset  = 0;
        HANDLE evt = ::CreateEvent(nullptr, TRUE, FALSE, nullptr);
        ov.hEvent =
            reinterpret_cast<HANDLE>(reinterpret_cast<ULONG_PTR>(evt) | 1);
        BOOL ok = ::ReadFile(h, buf, 5, &bytes_read, &ov);
        if (!ok && ::GetLastError() == ERROR_IO_PENDING)
            ok = ::GetOverlappedResult(h, &ov, &bytes_read, TRUE);
        BOOST_TEST(ok);
        ::CloseHandle(evt);
        ::CloseHandle(h);
#else
        auto n = ::pread(handle, buf, 5, 0);
        BOOST_TEST_EQ(n, 5);
        ::close(handle);
#endif
        BOOST_TEST(std::memcmp(buf, "hello", 5) == 0);
    }

    void testAssign()
    {
        temp_file tmp("sf_assign_", "world");

#if BOOST_COROSIO_HAS_IOCP
        HANDLE h = ::CreateFileW(
            tmp.path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
            nullptr, OPEN_EXISTING,
            FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OVERLAPPED |
                FILE_FLAG_SEQUENTIAL_SCAN,
            nullptr);
        BOOST_TEST(h != INVALID_HANDLE_VALUE);
        auto raw_handle = reinterpret_cast<native_handle_type>(h);
#else
        int fd = ::open(tmp.path.c_str(), O_RDONLY);
        BOOST_TEST(fd >= 0);
        auto raw_handle = fd;
#endif

        io_context ioc(Backend);
        stream_file f(ioc);
        BOOST_TEST(!f.assign(raw_handle));
        BOOST_TEST(f.is_open());

        bool completed = false;

        auto task = [](stream_file& f_ref, bool& done) -> capy::task<> {
            char buf[5] = {};
            auto [ec, n] =
                co_await f_ref.read_some(capy::mutable_buffer(buf, 5));
            BOOST_TEST(!ec);
            BOOST_TEST_EQ(n, 5u);
            BOOST_TEST(std::memcmp(buf, "world", 5) == 0);
            done = true;
        };
        capy::run_async(ioc.get_executor())(task(f, completed));

        ioc.run();

        BOOST_TEST(completed);
    }

    // Operations on closed file

    void testResizeReadOnlyFails()
    {
        // ftruncate on a read-only descriptor reports a genuine
        // runtime error through the returned code.
        temp_file tmp("sf_resize_ro_", "0123456789");
        io_context ioc(Backend);
        stream_file f(ioc);

        BOOST_TEST(!f.open(tmp.path, file_base::read_only));
        BOOST_TEST(f.resize(4));
        auto [size_ec, size_n] = f.size();
        BOOST_TEST(!size_ec);
        BOOST_TEST_EQ(size_n, 10u);
    }

    void testAssignRejectsBadHandle()
    {
        io_context ioc(Backend);
        stream_file f(ioc);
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
        stream_file f(ioc);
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
        test::temp_path t("sf_sync");
        auto h = test::open_file(t.path, false);
        io_context ioc(Backend);
        stream_file f(ioc);
        BOOST_TEST(
            f.assign(test::as_native(h.get())) ==
            std::errc::operation_not_supported);
        BOOST_TEST(!f.is_open());
    }

    void testFailedAssignKeepsHeldFileIocp()
    {
        temp_file tmp("sf_keep_", "hello");
        io_context ioc(Backend);
        stream_file f(ioc);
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
            auto [rec, rn] =
                co_await f.read_some(capy::mutable_buffer(buf, sizeof(buf)));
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
        temp_file tmp("sf_readopt_", "again");
        native_handle_type raw{};
        {
            io_context ioc1(Backend);
            stream_file f1(ioc1);
            BOOST_TEST(!f1.open(tmp.path, file_base::read_only));
            auto [rel_ec, rel_h] = f1.release();
            BOOST_TEST(!rel_ec);
            raw = rel_h;
        }
        io_context ioc2(Backend);
        stream_file f2(ioc2);
        BOOST_TEST(!f2.assign(raw));

        std::error_code ec;
        std::size_t n = 0;
        char buf[8]{};
        auto reader = [&]() -> capy::task<> {
            auto [rec, rn] =
                co_await f2.read_some(capy::mutable_buffer(buf, sizeof(buf)));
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
        temp_file tmp("sf_relbusy_", "hello world");
        io_context a(Backend, test::through_port());
        io_context b(Backend);
        stream_file fa(a);
        stream_file fb(b);
        BOOST_TEST(!fa.open(tmp.path, file_base::read_only));
        auto [sec, spos] = fa.seek(6, file_base::seek_set);
        BOOST_TEST(!sec);
        BOOST_TEST_EQ(spos, 6u);
        native_handle_type const held = fa.native_handle();

        std::error_code rec;
        char buf[8]{};
        auto reader = [&]() -> capy::task<> {
            [[maybe_unused]] auto [e, n] =
                co_await fa.read_some(capy::mutable_buffer(buf, sizeof(buf)));
            rec = e;
        };
        capy::run_async(a.get_executor())(reader());
        BOOST_TEST_EQ(a.poll_one(), 1u);

        auto [bec, bh] = fa.release();
        BOOST_TEST(bec == std::errc::device_or_resource_busy);
        BOOST_TEST(bh == detail::invalid_native_handle);
        BOOST_TEST(fa.is_open());
        BOOST_TEST_EQ(fa.native_handle(), held);
        // The failed release() left the position alone.
        auto [pec, pos] = fa.seek(0, file_base::seek_cur);
        BOOST_TEST(!pec);
        BOOST_TEST_EQ(pos, 6u);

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

    void testReassignIgnoresStaleCompletion()
    {
        // close() and assign() run while the old read's packet is still
        // queued. Its bytes came from the old file, so they must not
        // move the new file's position. In skip-on-success mode the
        // read would complete inline and leave no packet behind.
        temp_file ta("sf_stale_a_", "hello");
        temp_file tb("sf_stale_b_", "WORLD");
        io_context ioc(Backend, test::through_port());
        native_handle_type rawb{};
        {
            stream_file t(ioc);
            BOOST_TEST(!t.open(tb.path, file_base::read_only));
            auto [rel_ec, rel_h] = t.release();
            BOOST_TEST(!rel_ec);
            rawb = rel_h;
        }
        stream_file f(ioc);
        BOOST_TEST(!f.open(ta.path, file_base::read_only));

        char old_buf[8]{};
        auto old_reader = [&]() -> capy::task<> {
            [[maybe_unused]] auto [e, n] = co_await f.read_some(
                capy::mutable_buffer(old_buf, sizeof(old_buf)));
        };
        capy::run_async(ioc.get_executor())(old_reader());
        BOOST_TEST_EQ(ioc.poll_one(), 1u);

        f.close();
        BOOST_TEST(!f.assign(rawb));
        ioc.run();
        ioc.restart();

        auto [sec, pos] = f.seek(0, file_base::seek_cur);
        BOOST_TEST(!sec);
        BOOST_TEST_EQ(pos, 0u);

        std::error_code ec;
        std::size_t n = 0;
        char buf[8]{};
        auto reader = [&]() -> capy::task<> {
            auto [rec, rn] =
                co_await f.read_some(capy::mutable_buffer(buf, sizeof(buf)));
            ec = rec;
            n  = rn;
        };
        capy::run_async(ioc.get_executor())(reader());
        ioc.run();
        BOOST_TEST(!ec);
        BOOST_TEST_EQ(n, 5u);
        BOOST_TEST(std::memcmp(buf, "WORLD", 5) == 0);
    }
#endif

    void testWrongDirectionIoFails()
    {
        // Reading a write-only file (and writing a read-only one)
        // completes with an error from the underlying I/O.
        temp_file tmp("sf_wrongdir_", "data");
        io_context ioc(Backend);
        stream_file wo(ioc), ro(ioc);

        BOOST_TEST(!wo.open(tmp.path, file_base::write_only));
        BOOST_TEST(!ro.open(tmp.path, file_base::read_only));

        bool done = false;
        auto task = [&]() -> capy::task<> {
            char buf[8];
            auto [rec, rn] =
                co_await wo.read_some(capy::mutable_buffer(buf, sizeof(buf)));
            BOOST_TEST(bool(rec));
            BOOST_TEST_EQ(rn, 0u);

            auto [wec, wn] = co_await ro.write_some(capy::const_buffer("x", 1));
            BOOST_TEST(bool(wec));
            BOOST_TEST_EQ(wn, 0u);
            done = true;
        };
        capy::run_async(ioc.get_executor())(task());
        ioc.run();
        BOOST_TEST(done);
    }

    void testClosedFileErrors()
    {
        io_context ioc(Backend);
        stream_file f(ioc);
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
        auto [ec, pos] = f.seek(0, file_base::seek_set);
        BOOST_TEST(ec == std::errc::bad_file_descriptor);

        // Async operations complete with bad_file_descriptor
        bool done = false;
        auto task = [&]() -> capy::task<> {
            char buf[4] = {};
            auto [rec, rn] =
                co_await f.read_some(capy::mutable_buffer(buf, sizeof(buf)));
            BOOST_TEST(rec == std::errc::bad_file_descriptor);
            BOOST_TEST_EQ(rn, 0u);
            auto [wec, wn] =
                co_await f.write_some(capy::const_buffer(buf, sizeof(buf)));
            BOOST_TEST(wec == std::errc::bad_file_descriptor);
            BOOST_TEST_EQ(wn, 0u);

            // The zero-length no-op does not outrank the closed-object
            // contract: closed wins on every backend.
            auto [zrec, zrn] =
                co_await f.read_some(capy::mutable_buffer(buf, 0));
            BOOST_TEST(zrec == std::errc::bad_file_descriptor);
            BOOST_TEST_EQ(zrn, 0u);
            auto [zwec, zwn] =
                co_await f.write_some(capy::const_buffer(buf, 0));
            BOOST_TEST(zwec == std::errc::bad_file_descriptor);
            BOOST_TEST_EQ(zwn, 0u);
            done = true;
        };
        capy::run_async(ioc.get_executor())(task());
        ioc.run();
        BOOST_TEST(done);
    }

    // Negative seek validation

    void testSeekNegative()
    {
        temp_file tmp("sf_seekneg_", "0123456789");
        io_context ioc(Backend);
        stream_file f(ioc);

        BOOST_TEST(!f.open(tmp.path, file_base::read_only));

        auto expect_negative = [](std::error_code ec) {
            // POSIX lseek reports EINVAL; the Windows guard's
            // ERROR_NEGATIVE_SEEK is normalized by make_err.
            BOOST_TEST(ec == std::errc::invalid_argument);
        };

        // seek_set with negative offset
        {
            auto [ec, pos] = f.seek(-1, file_base::seek_set);
            expect_negative(ec);
        }

        // seek_end past beginning
        {
            auto [ec, pos] = f.seek(-100, file_base::seek_end);
            expect_negative(ec);
        }

        // seek_cur past beginning
        {
            auto [ec, pos] = f.seek(-100, file_base::seek_cur);
            expect_negative(ec);
        }
    }

    void testSeekOverflowAndInvalidOrigin()
    {
        temp_file tmp("sf_seekovf_", "0123456789");
        io_context ioc(Backend);
        stream_file f(ioc);

        BOOST_TEST(!f.open(tmp.path, file_base::read_only));

        auto [sec, spos] = f.seek(5, file_base::seek_set);
        BOOST_TEST(!sec);
        BOOST_TEST_EQ(spos, 5u);

        auto const max_off = (std::numeric_limits<std::int64_t>::max)();

        auto expect_overflow = [](std::error_code ec) {
#if BOOST_COROSIO_HAS_URING
            if constexpr (
                std::is_same_v<std::remove_const_t<decltype(Backend)>, uring_t>)
            {
                // Linux lseek() reports EINVAL rather than EOVERFLOW on
                // 64-bit off_t overflow.
                BOOST_TEST(
                    ec == std::errc::value_too_large ||
                    ec == std::errc::invalid_argument);
                return;
            }
#endif
            BOOST_TEST(ec == std::errc::value_too_large);
        };

        // seek_cur overflow: must report overflow and keep position
        {
            auto [ec, pos] = f.seek(max_off, file_base::seek_cur);
            expect_overflow(ec);
            BOOST_TEST_EQ(pos, 0u);
            auto [cec, cpos] = f.seek(0, file_base::seek_cur);
            BOOST_TEST(!cec);
            BOOST_TEST_EQ(cpos, 5u);
        }

        // seek_end overflow: must report overflow and keep position
        {
            auto [ec, pos] = f.seek(max_off, file_base::seek_end);
            expect_overflow(ec);
            BOOST_TEST_EQ(pos, 0u);
            auto [cec, cpos] = f.seek(0, file_base::seek_cur);
            BOOST_TEST(!cec);
            BOOST_TEST_EQ(cpos, 5u);
        }

        // Invalid origin: must report invalid_argument and keep position
        {
            auto [ec, pos] =
                f.seek(0, static_cast<file_base::seek_basis>(99));
            BOOST_TEST(ec == std::errc::invalid_argument);
            BOOST_TEST_EQ(pos, 0u);
            auto [cec, cpos] = f.seek(0, file_base::seek_cur);
            BOOST_TEST(!cec);
            BOOST_TEST_EQ(cpos, 5u);
        }
    }

#if BOOST_COROSIO_POSIX
    void testOpenSetsCloexec()
    {
        temp_file tmp("sf_cloexec_", "data");
        io_context ioc(Backend);
        stream_file f(ioc);

        BOOST_TEST(!f.open(tmp.path, file_base::read_only));
        int flags = ::fcntl(f.native_handle(), F_GETFD);
        BOOST_TEST(flags >= 0);
        BOOST_TEST((flags & FD_CLOEXEC) != 0);
    }

    // Positional I/O must not overwrite what precedes the adopted
    // descriptor's position, and the descriptor must come back
    // positioned after what the stream wrote.
    void testAssignReleaseKeepPosition()
    {
        temp_file tmp("sf_assign_pos_");
        int fd = ::open(
            tmp.path.c_str(), O_CREAT | O_TRUNC | O_RDWR | O_CLOEXEC, 0600);
        BOOST_TEST(fd >= 0);
        BOOST_TEST_EQ(::write(fd, "HEADER", 6), 6);

        io_context ioc(Backend);
        stream_file f(ioc);
        BOOST_TEST(!f.assign(fd));
        capy::run_async(ioc.get_executor())(
            [](stream_file& sf) -> capy::task<> {
                auto [ec, n] =
                    co_await sf.write_some(capy::const_buffer("BODY", 4));
                BOOST_TEST(!ec);
                BOOST_TEST_EQ(n, 4u);
            }(f));
        ioc.run();
        auto [rec, rfd] = f.release();
        BOOST_TEST(!rec);
        BOOST_TEST_EQ(::write(rfd, "!", 1), 1);
        ::close(rfd);

        std::ifstream in(tmp.path);
        std::string contents;
        std::getline(in, contents);
        BOOST_TEST_EQ(contents, "HEADERBODY!");
    }
#endif

    // Destroy the io_context with a file the service still owns. The
    // file and the parked accept share a coroutine frame that the
    // accept never unwinds, so the service reclaims a live implementation
    // at shutdown instead of an empty list.
    void testDestroyWithLiveFile()
    {
        temp_file tmp("sf_teardown_", "hello world");
        // Copy out of the anonymous-namespace type: capturing it
        // by reference gives the lambda a member whose type has
        // internal linkage, which -Wsubobject-linkage rejects.
        auto const path = tmp.path;
        bool resumed    = false;
        {
            io_context ioc(Backend);
            auto keeper = [&]() -> capy::task<> {
                stream_file f(ioc);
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
    void testReadWriteAfterPoolShutdown()
    {
#if BOOST_COROSIO_HAS_URING
        // io_uring reads through the ring, never through the pool.
        if constexpr (
            std::is_same_v<std::remove_const_t<decltype(Backend)>, uring_t>)
            return;
#endif
        temp_file tmp("sf_pool_shut_", "hello world");
        io_context ioc(Backend);
        auto ex = ioc.get_executor();
        stream_file f(ioc);
        BOOST_TEST(!f.open(tmp.path, file_base::read_write));
        ioc.use_service<detail::thread_pool>().shutdown();

        std::error_code rec, wec;
        int done    = 0;
        auto driver = [&]() -> capy::task<> {
            char buf[16];
            auto [r, rn] =
                co_await f.read_some(capy::mutable_buffer(buf, sizeof(buf)));
            std::ignore = rn;
            rec         = r;
            ++done;
            auto [w, wn] = co_await f.write_some(capy::const_buffer("x", 1));
            std::ignore  = wn;
            wec          = w;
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
        temp_file tmp("sf_pool_teardown_", "hello world");
        auto const path = tmp.path;
        bool resumed    = false;
        test::pool_blocker blocker;
        {
            io_context ioc(Backend);
            BOOST_TEST(test::park_pool_worker(ioc, blocker));

            stream_file f(ioc);
            std::ignore = f.open(path, file_base::read_only);
            auto reader = [&]() -> capy::task<> {
                char buf[16];
                std::ignore = co_await f.read_some(
                    capy::mutable_buffer(buf, sizeof(buf)));
                resumed = true;
            };

            capy::run_async(ioc.get_executor())(reader());
            std::ignore = ioc.poll_one();
        }
        BOOST_TEST(!resumed);
    }

#if BOOST_COROSIO_POSIX
    // A rejected assign() leaves a read queued on the pool alone: a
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
        temp_file tmp1("sf_assign_cancel_a_", "OLDOLDOLD");
        temp_file tmp2("sf_assign_cancel_b_", "NEWNEWNEW");

        // blocker must outlive ioc: the pool joins its workers while
        // the context is being destroyed, and pool_release_gate's
        // shutdown() calls blocker.release() at that point (see
        // pool_teardown.hpp). Declaring it after ioc destroys it first,
        // and ioc's destructor then releases an already-dead object.
        test::pool_blocker blocker;
        io_context ioc(Backend);
        BOOST_TEST(test::park_pool_worker(ioc, blocker));

        stream_file f(ioc);
        BOOST_TEST(!f.open(tmp1.path, file_base::read_only));

        bool resumed              = false;
        std::error_code result_ec = {};
        std::size_t result_bytes  = 0;
        char buf[16]              = {};

        auto reader = [&]() -> capy::task<> {
            auto [ec, n] =
                co_await f.read_some(capy::mutable_buffer(buf, sizeof(buf)));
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
        temp_file tmp1("sf_release_queued_a_", "OLDOLDOLD");
        temp_file tmp2("sf_release_queued_b_", "NEWNEWNEW");

        // blocker must outlive ioc; see testAssignKeepsQueuedRead.
        test::pool_blocker blocker;
        io_context ioc(Backend);
        BOOST_TEST(test::park_pool_worker(ioc, blocker));

        stream_file f(ioc);
        BOOST_TEST(!f.open(tmp1.path, file_base::read_write));

        bool resumed              = false;
        std::error_code result_ec = {};

        auto writer = [&]() -> capy::task<> {
            auto [ec, n] =
                co_await f.write_some(capy::const_buffer("XXXXXXXXX", 9));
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

    void testReassignDuringInFlightReadKeepsNewOffset()
    {
        // A read already in flight when close() + assign() swap the file
        // must not advance the new file's position: on POSIX it runs on
        // the pool, on IOCP its cancelled completion may still carry
        // bytes. That needs the read's packet, so the mode is off.
#if BOOST_COROSIO_HAS_URING
        // No pool on io_uring: the ring cancels the old fd's read.
        if constexpr (
            std::is_same_v<std::remove_const_t<decltype(Backend)>, uring_t>)
            return;
#endif
#ifdef COROSIO_TEST_HAS_TSAN
        // close() closes the fd a worker may be mid-preadv on: the
        // fd-number reuse hazard, which this test does not cover and
        // TSan reports on every run.
        return;
#endif
        temp_file tmp1("sf_reassign_offset_a_", std::string(4096, 'a'));
        temp_file tmp2("sf_reassign_offset_b_", std::string(4096, 'b'));

        // The race is timing-dependent; repeat to give it a chance.
        int moved = 0;
        for (int i = 0; i < 200; ++i)
        {
            io_context ioc(Backend, test::through_port(), 1);
            stream_file f(ioc);
            BOOST_TEST(!f.open(tmp1.path, file_base::read_only));

            char buf[4096];
            auto reader = [&]() -> capy::task<> {
                [[maybe_unused]] auto [e, n] = co_await f.read_some(
                    capy::mutable_buffer(buf, sizeof(buf)));
            };
            auto swapper = [&]() -> capy::task<> {
#if BOOST_COROSIO_HAS_IOCP
                HANDLE h2 = ::CreateFileW(
                    tmp2.path.c_str(), GENERIC_READ,
                    FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                    OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OVERLAPPED,
                    nullptr);
                f.close();
                BOOST_TEST(!f.assign(reinterpret_cast<native_handle_type>(h2)));
#else
                int fd2 = ::open(tmp2.path.c_str(), O_RDONLY);
                f.close();
                BOOST_TEST(!f.assign(static_cast<native_handle_type>(fd2)));
#endif
                co_return;
            };
            capy::run_async(ioc.get_executor())(reader());
            capy::run_async(ioc.get_executor())(swapper());
            ioc.run();

            auto [sec, pos] = f.seek(0, file_base::seek_cur);
            BOOST_TEST(!sec);
            if (pos != 0u)
                ++moved;
        }
        BOOST_TEST_EQ(moved, 0);
    }

    void testAssignOnOpenIsAlreadyOpen()
    {
        temp_file tmp1("sf_open_a_", "first");
        temp_file tmp2("sf_open_b_", "second");
        io_context ioc(Backend);
        stream_file f(ioc);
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

    void run()
    {
        testAssignOnOpenIsAlreadyOpen();
        testConstruction();
        testConstructionFromExecutor();
        testMoveConstruct();
        testMoveAssign();

        testOpenReadOnly();
        testOpenCreateWrite();
        testOpenNonexistent();
        testOpenExclusive();
        testOpenSyncAllOnWrite();

        testSize();
        testResize();
        testSeek();

        testReadSome();
        testReadEOF();
        testWriteSome();
        testSequentialReadWrite();

        testSyncData();
        testSyncAll();
        testCancelNoOperation();
        testCancelOnClosedFile();
        testNativeHandleClosedAndOpen();
        testOpenReplacesExisting();
        testReadEmptyBuffer();
        testWriteEmptyBuffer();
#if BOOST_COROSIO_POSIX
        testOpenSingleThreadedNotSupported();
        testAssignSingleThreadedNotSupported();
        testOpenUnsafeIoStillSupported();
#endif
        testTruncate();

        testAppendMode();
        testRelease();
        testAssign();
        testClosedFileErrors();
        testResizeReadOnlyFails();
        testAssignPipeRejected();
        testWrongDirectionIoFails();
        testAssignRejectsBadHandle();
#if BOOST_COROSIO_HAS_IOCP
        testAssignRejectsSynchronousHandle();
        testFailedAssignKeepsHeldFileIocp();
        testReleaseDetachesForReadoption();
        testFileReleaseWithPendingFailsAndKeeps();
        testReassignIgnoresStaleCompletion();
#endif
        testSeekNegative();
        testSeekOverflowAndInvalidOrigin();
#if BOOST_COROSIO_POSIX
        testOpenSetsCloexec();
        testAssignReleaseKeepPosition();
#endif
        testCancelWithStoppedToken();
        testStopRaceReportsTransfer();

#if BOOST_COROSIO_POSIX
        // POSIX file work runs on the pool; IOCP uses overlapped I/O.
        testDestroyWithPoolWorkQueued();
        testReadWriteAfterPoolShutdown();
        testAssignKeepsQueuedRead();
        testReleaseCancelsQueuedWrite();
#endif
        testReassignDuringInFlightReadKeepsNewOffset();

        testDestroyWithLiveFile();
    }

    // Cancellation

    void testCancelWithStoppedToken()
    {
        temp_file tmp("sf_cancel_tok_", "hello world");
        io_context ioc(Backend);
        stream_file f(ioc);

        BOOST_TEST(!f.open(tmp.path, file_base::read_only));

        // Pre-stop the source so the token is already cancelled
        // when the coroutine starts
        std::stop_source stop_src;
        stop_src.request_stop();

        bool completed = false;
        std::error_code result_ec;

        auto task = [](stream_file& f_ref, std::error_code& ec_out,
                       bool& done) -> capy::task<> {
            char buf[64];
            auto [ec, n] = co_await f_ref.read_some(
                capy::mutable_buffer(buf, sizeof(buf)));
            ec_out = ec;
            done   = true;
        };
        capy::run_async(ioc.get_executor(), stop_src.get_token())(
            task(f, result_ec, completed));

        ioc.run();

        BOOST_TEST(completed);
        BOOST_TEST(result_ec == capy::cond::canceled);
    }

    // A stop that races the completion must never discard a transfer:
    // canceled implies nothing moved, and a completed op is reported
    // verbatim. The loop samples both sides of the race; every
    // interleaving must land on one of the two conforming outcomes.
    // On IOCP the race needs the op's packet queued, so the mode is off.
    void testStopRaceReportsTransfer()
    {
        int bad_writes = 0;
        int bad_reads  = 0;
        for (int i = 0; i < 25; ++i)
        {
            io_context ioc(Backend, test::through_port(), 1);
            auto ex = ioc.get_executor();

            // Write race: canceled ⟹ the file stayed empty.
            temp_file wf("sf_race_w_", "");
            stream_file f(ioc);
            BOOST_TEST(!f.open(wf.path, file_base::write_only));

            std::stop_source wss;
            std::error_code wec = capy::error::eof;
            std::size_t wn      = 99;
            auto writer         = [&]() -> capy::task<> {
                auto [ec, n] =
                    co_await f.write_some(capy::const_buffer("hello", 5));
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
            ioc.restart();
            f.close();

            auto const wsz = std::filesystem::file_size(wf.path);
            bool const w_canceled_ok =
                wec == capy::cond::canceled && wn == 0 && wsz == 0;
            bool const w_success_ok = !wec && wn == 5 && wsz == 5;
            if (!(w_canceled_ok || w_success_ok))
                ++bad_writes;

            // Read race: canceled ⟹ nothing consumed — a follow-up
            // read still delivers the full content.
            temp_file rf("sf_race_r_", "hello");
            stream_file g(ioc);
            BOOST_TEST(!g.open(rf.path, file_base::read_only));

            std::stop_source rss;
            std::error_code rec = capy::error::eof;
            std::size_t rn      = 99;
            char buf[8]         = {};
            auto reader         = [&]() -> capy::task<> {
                auto [ec, n] = co_await g.read_some(
                    capy::mutable_buffer(buf, sizeof(buf)));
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

            bool ok = false;
            if (!rec && rn == 5 && std::memcmp(buf, "hello", 5) == 0)
            {
                ok = true;
            }
            else if (rec == capy::cond::canceled && rn == 0)
            {
                std::error_code vec = capy::error::eof;
                std::size_t vn      = 0;
                char vbuf[8]        = {};
                auto verifier       = [&]() -> capy::task<> {
                    auto [ec, n] = co_await g.read_some(
                        capy::mutable_buffer(vbuf, sizeof(vbuf)));
                    vec = ec;
                    vn  = n;
                };
                capy::run_async(ex)(verifier());
                ioc.run();
                ok = !vec && vn == 5 && std::memcmp(vbuf, "hello", 5) == 0;
            }
            if (!ok)
                ++bad_reads;
            g.close();
        }
        BOOST_TEST_EQ(bad_writes, 0);
        BOOST_TEST_EQ(bad_reads, 0);
    }
};

COROSIO_BACKEND_TESTS(stream_file_test, "boost.corosio.stream_file")

} // namespace boost::corosio
