//
// Copyright (c) 2026 Michael Vandeberg
//
// Distributed under the Boost Software License, Version 1.0. (See accompanying
// file LICENSE_1_0.txt or copy at http://www.boost.org/LICENSE_1_0.txt)
//
// Official repository: https://github.com/cppalliance/corosio
//

// Test that header file is self-contained.
#include <boost/corosio/win_stream_handle.hpp>

#include <boost/corosio/detail/platform.hpp>

#if BOOST_COROSIO_HAS_IOCP

#include <boost/corosio/error.hpp>
#include <boost/corosio/tcp_socket.hpp>
#include <boost/capy/buffers.hpp>
#include <boost/capy/concept/read_stream.hpp>
#include <boost/capy/concept/write_stream.hpp>
#include <boost/capy/cond.hpp>
#include <boost/capy/ex/run_async.hpp>
#include <boost/capy/io/read.hpp>
#include <boost/capy/task.hpp>

#include <atomic>
#include <chrono>
#include <cstring>
#include <stop_token>
#include <system_error>
#include <thread>
#include <type_traits>
#include <tuple>
#include <vector>

#include "context.hpp"
#include "test_suite.hpp"
#include "win_test_handles.hpp"

namespace boost::corosio {

static_assert(capy::ReadStream<win_stream_handle>);
static_assert(capy::WriteStream<win_stream_handle>);
static_assert(std::is_base_of_v<io_stream, win_stream_handle>);
static_assert(!std::is_copy_constructible_v<win_stream_handle>);
static_assert(std::is_move_constructible_v<win_stream_handle>);
static_assert(std::is_same_v<
              decltype(std::declval<win_stream_handle&>().assign(
                  std::declval<native_handle_type>())),
              std::error_code>);

template<auto Backend>
struct win_stream_handle_test
{
    // Adopts p.server into h; p.server no longer owns it.
    static void adopt(win_stream_handle& h, test::pipe_pair& p)
    {
        BOOST_TEST(!h.assign(test::as_native(p.server.get())));
        p.server.release();
    }

    void testConstruction()
    {
        io_context ioc(Backend);
        win_stream_handle h(ioc);
        BOOST_TEST(!h.is_open());
        BOOST_TEST_EQ(h.native_handle(), detail::invalid_native_handle);
    }

    void testAssignRejectsAnonymousPipe()
    {
        io_context ioc(Backend);
        win_stream_handle h(ioc);
        HANDLE r = nullptr, w = nullptr;
        BOOST_TEST(::CreatePipe(&r, &w, nullptr, 0));
        test::unique_handle rr(r), ww(w);
        BOOST_TEST(
            h.assign(test::as_native(r)) == std::errc::operation_not_supported);
        BOOST_TEST(!h.is_open());
    }

    void testAssignRejectsDiskFile()
    {
        io_context ioc(Backend);
        win_stream_handle h(ioc);
        test::temp_path t("sh_disk");
        auto f = test::open_file(t.path, true);
        BOOST_TEST(
            h.assign(test::as_native(f.get())) ==
            std::errc::operation_not_supported);
    }

    void testAssignRejectsInvalid()
    {
        io_context ioc(Backend);
        win_stream_handle h(ioc);
        BOOST_TEST(
            h.assign(test::as_native(INVALID_HANDLE_VALUE)) ==
            std::errc::bad_file_descriptor);
    }

    void testAssignRejectsSelf()
    {
        io_context ioc(Backend);
        win_stream_handle h(ioc);
        auto p = test::make_pipe_pair();
        adopt(h, p);
        auto const held = h.native_handle();
        BOOST_TEST(h.assign(held) == error::already_open);
        BOOST_TEST_EQ(h.native_handle(), held);
    }

    void testAssignRejectsHandleBoundElsewhere()
    {
        io_context ioc(Backend);
        win_stream_handle h(ioc);
        auto p = test::make_pipe_pair();
        test::unique_handle other(
            ::CreateIoCompletionPort(INVALID_HANDLE_VALUE, nullptr, 0, 1));
        BOOST_TEST(::CreateIoCompletionPort(p.server.get(), other.get(), 0, 0));
        BOOST_TEST(
            h.assign(test::as_native(p.server.get())) ==
            std::errc::invalid_argument);
        BOOST_TEST(!h.is_open());
    }

    void testAssignOnOpenKeepsPendingRead()
    {
        io_context ioc(Backend);
        win_stream_handle h(ioc);
        auto p = test::make_pipe_pair();
        adopt(h, p);
        auto q = test::make_pipe_pair();

        std::error_code ec;
        std::size_t n = 0;
        char buf[8]{};
        auto reader = [&]() -> capy::task<> {
            auto [rec, rn] =
                co_await h.read_some(capy::mutable_buffer(buf, sizeof(buf)));
            ec = rec;
            n  = rn;
        };
        auto poker = [&]() -> capy::task<> {
            BOOST_TEST(
                h.assign(test::as_native(q.server.get())) ==
                error::already_open);
            BOOST_TEST(test::write_all(p.client.get(), "x", 1));
            co_return;
        };
        capy::run_async(ioc.get_executor())(reader());
        capy::run_async(ioc.get_executor())(poker());
        ioc.run();
        BOOST_TEST(!ec);
        BOOST_TEST_EQ(n, 1u);
    }

    void testReadWrite()
    {
        io_context ioc(Backend);
        win_stream_handle h(ioc);
        auto p = test::make_pipe_pair();
        adopt(h, p);

        BOOST_TEST(test::write_all(p.client.get(), "ping", 4));
        std::error_code rec, wec;
        std::size_t rn = 0, wn = 0;
        char buf[8]{};
        auto task = [&]() -> capy::task<> {
            auto [e1, n1] =
                co_await h.read_some(capy::mutable_buffer(buf, sizeof(buf)));
            rec = e1;
            rn  = n1;
            auto [e2, n2] = co_await h.write_some(capy::const_buffer("pong", 4));
            wec = e2;
            wn  = n2;
        };
        capy::run_async(ioc.get_executor())(task());
        ioc.run();
        BOOST_TEST(!rec);
        BOOST_TEST_EQ(rn, 4u);
        BOOST_TEST(std::memcmp(buf, "ping", 4) == 0);
        BOOST_TEST(!wec);
        BOOST_TEST_EQ(wn, 4u);

        char back[4]{};
        DWORD got = 0;
        BOOST_TEST(::ReadFile(p.client.get(), back, 4, &got, nullptr));
        BOOST_TEST(std::memcmp(back, "pong", 4) == 0);
    }

    void testConcurrentReadAndWrite()
    {
        io_context ioc(Backend);
        win_stream_handle h(ioc);
        auto p = test::make_pipe_pair();
        adopt(h, p);

        std::error_code rec, wec;
        std::size_t rn = 0, wn = 0;
        char buf[8]{};
        auto reader = [&]() -> capy::task<> {
            auto [e, n] =
                co_await h.read_some(capy::mutable_buffer(buf, sizeof(buf)));
            rec = e;
            rn  = n;
        };
        auto writer = [&]() -> capy::task<> {
            auto [e, n] = co_await h.write_some(capy::const_buffer("out", 3));
            wec = e;
            wn  = n;
            // The read is still parked; feed it now.
            BOOST_TEST(test::write_all(p.client.get(), "in", 2));
        };
        capy::run_async(ioc.get_executor())(reader());
        capy::run_async(ioc.get_executor())(writer());
        ioc.run();
        BOOST_TEST(!rec);
        BOOST_TEST_EQ(rn, 2u);
        BOOST_TEST(!wec);
        BOOST_TEST_EQ(wn, 3u);
    }

    void testEofWhenPeerCloses()
    {
        io_context ioc(Backend);
        win_stream_handle h(ioc);
        auto p = test::make_pipe_pair();
        adopt(h, p);

        std::error_code ec;
        std::size_t n = 1;
        char buf[8]{};
        auto reader = [&]() -> capy::task<> {
            auto [e, rn] =
                co_await h.read_some(capy::mutable_buffer(buf, sizeof(buf)));
            ec = e;
            n  = rn;
        };
        auto closer = [&]() -> capy::task<> {
            p.client.reset();
            co_return;
        };
        capy::run_async(ioc.get_executor())(reader());
        capy::run_async(ioc.get_executor())(closer());
        ioc.run();
        BOOST_TEST(ec == capy::cond::eof);
        BOOST_TEST_EQ(n, 0u);
    }

    void testWriteToClosedPeerIsBrokenPipe()
    {
        io_context ioc(Backend);
        win_stream_handle h(ioc);
        auto p = test::make_pipe_pair();
        adopt(h, p);
        p.client.reset();

        std::error_code ec;
        auto writer = [&]() -> capy::task<> {
            [[maybe_unused]] auto [e, n] =
                co_await h.write_some(capy::const_buffer("x", 1));
            ec = e;
        };
        capy::run_async(ioc.get_executor())(writer());
        ioc.run();
        BOOST_TEST(ec == std::errc::broken_pipe);
    }

    void testMessageModeMoreData()
    {
        io_context ioc(Backend);
        win_stream_handle h(ioc);
        auto p = test::make_pipe_pair(/*message_mode=*/true);
        adopt(h, p);
        BOOST_TEST(test::write_all(p.client.get(), "0123456789", 10));

        std::size_t sizes[3]{};
        std::error_code ecs[3];
        auto reader = [&]() -> capy::task<> {
            char buf[4];
            for (int i = 0; i < 3; ++i)
            {
                auto [e, n] =
                    co_await h.read_some(capy::mutable_buffer(buf, sizeof(buf)));
                ecs[i]   = e;
                sizes[i] = n;
            }
        };
        capy::run_async(ioc.get_executor())(reader());
        ioc.run();
        for (auto& e : ecs)
            BOOST_TEST(!e);
        BOOST_TEST_EQ(sizes[0], 4u);
        BOOST_TEST_EQ(sizes[1], 4u);
        BOOST_TEST_EQ(sizes[2], 2u);
    }

    void testZeroLength()
    {
        io_context ioc(Backend);
        win_stream_handle h(ioc);
        auto p = test::make_pipe_pair();
        adopt(h, p);

        std::error_code rec, wec;
        std::size_t rn = 1, wn = 1;
        auto task = [&]() -> capy::task<> {
            auto [e1, n1] = co_await h.read_some(capy::mutable_buffer());
            rec = e1;
            rn  = n1;
            auto [e2, n2] = co_await h.write_some(capy::const_buffer());
            wec = e2;
            wn  = n2;
        };
        capy::run_async(ioc.get_executor())(task());
        ioc.run();
        BOOST_TEST(!rec);
        BOOST_TEST_EQ(rn, 0u);
        BOOST_TEST(!wec);
        BOOST_TEST_EQ(wn, 0u);
    }

    void testCancelPendingRead()
    {
        io_context ioc(Backend);
        win_stream_handle h(ioc);
        auto p = test::make_pipe_pair();
        adopt(h, p);

        std::error_code ec;
        char buf[8]{};
        auto reader = [&]() -> capy::task<> {
            [[maybe_unused]] auto [e, n] =
                co_await h.read_some(capy::mutable_buffer(buf, sizeof(buf)));
            ec = e;
        };
        auto canceller = [&]() -> capy::task<> {
            h.cancel();
            co_return;
        };
        capy::run_async(ioc.get_executor())(reader());
        capy::run_async(ioc.get_executor())(canceller());
        ioc.run();
        BOOST_TEST(ec == capy::cond::canceled);
    }

    void testStopTokenCancelsRead()
    {
        io_context ioc(Backend);
        win_stream_handle h(ioc);
        auto p = test::make_pipe_pair();
        adopt(h, p);

        std::stop_source ss;
        std::error_code ec;
        char buf[8]{};
        auto reader = [&]() -> capy::task<> {
            [[maybe_unused]] auto [e, n] =
                co_await h.read_some(capy::mutable_buffer(buf, sizeof(buf)));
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

    void testReleaseCancelsPendingRead()
    {
        io_context ioc(Backend);
        win_stream_handle h(ioc);
        auto p = test::make_pipe_pair();
        adopt(h, p);

        std::error_code ec;
        std::error_code release_ec;
        char buf[8]{};
        auto reader = [&]() -> capy::task<> {
            [[maybe_unused]] auto [e, n] =
                co_await h.read_some(capy::mutable_buffer(buf, sizeof(buf)));
            ec = e;
        };
        auto releaser = [&]() -> capy::task<> {
            // The read is in flight, so release() cancels it and fails.
            auto [rec, rh] = h.release();
            release_ec     = rec;
            BOOST_TEST(rh == detail::invalid_native_handle);
            co_return;
        };
        capy::run_async(ioc.get_executor())(reader());
        capy::run_async(ioc.get_executor())(releaser());
        ioc.run();
        BOOST_TEST(release_ec == std::errc::device_or_resource_busy);
        BOOST_TEST(ec == capy::cond::canceled);
        BOOST_TEST(h.is_open());

        auto [raw_ec, raw] = h.release();
        BOOST_TEST(!raw_ec);
        BOOST_TEST(!h.is_open());

        // The caller owns the released handle.
        DWORD flags = 0;
        BOOST_TEST(::GetHandleInformation(
            reinterpret_cast<HANDLE>(raw), &flags));
        ::CloseHandle(reinterpret_cast<HANDLE>(raw));
    }

    void testReleaseIdleReadopts()
    {
        auto p = test::make_pipe_pair();
        native_handle_type raw{};
        {
            io_context ioc(Backend);
            win_stream_handle h(ioc);
            adopt(h, p);
            auto [rel_ec, rel_h] = h.release();
            BOOST_TEST(!rel_ec);
            raw = rel_h;
            BOOST_TEST(!h.is_open());
        }

        io_context ioc2(Backend);
        win_stream_handle h2(ioc2);
        BOOST_TEST(!h2.assign(raw));
        BOOST_TEST(test::write_all(p.client.get(), "ok", 2));
        std::error_code ec;
        std::size_t n = 0;
        auto reader = [&]() -> capy::task<> {
            char buf[8];
            auto [e, rn] =
                co_await h2.read_some(capy::mutable_buffer(buf, sizeof(buf)));
            ec = e;
            n  = rn;
        };
        capy::run_async(ioc2.get_executor())(reader());
        ioc2.run();
        BOOST_TEST(!ec);
        BOOST_TEST_EQ(n, 2u);
    }

    void testReleaseAfterCompletedReadReadopts()
    {
        // A finished op leaves nothing in flight, so release() detaches
        // and a second context can adopt the handle.
        auto p = test::make_pipe_pair();
        native_handle_type raw{};
        {
            io_context ioc(Backend);
            win_stream_handle h(ioc);
            adopt(h, p);
            BOOST_TEST(test::write_all(p.client.get(), "ab", 2));
            std::error_code ec;
            auto reader = [&]() -> capy::task<> {
                char buf[8];
                [[maybe_unused]] auto [e, n] = co_await h.read_some(
                    capy::mutable_buffer(buf, sizeof(buf)));
                ec = e;
            };
            capy::run_async(ioc.get_executor())(reader());
            ioc.run();
            BOOST_TEST(!ec);
            auto [rel_ec, rel_h] = h.release();
            BOOST_TEST(!rel_ec);
            raw = rel_h;
        }

        io_context ioc2(Backend);
        win_stream_handle h2(ioc2);
        BOOST_TEST(!h2.assign(raw));
        BOOST_TEST(test::write_all(p.client.get(), "ok", 2));
        std::error_code ec;
        std::size_t n = 0;
        auto reader = [&]() -> capy::task<> {
            char buf[8];
            auto [e, rn] =
                co_await h2.read_some(capy::mutable_buffer(buf, sizeof(buf)));
            ec = e;
            n  = rn;
        };
        capy::run_async(ioc2.get_executor())(reader());
        ioc2.run();
        BOOST_TEST(!ec);
        BOOST_TEST_EQ(n, 2u);
    }

    void testReleaseWhenClosedFails()
    {
        io_context ioc(Backend);
        win_stream_handle h(ioc);
        auto [ec, rh] = h.release();
        BOOST_TEST(ec == std::errc::bad_file_descriptor);
        BOOST_TEST(rh == detail::invalid_native_handle);
    }

    void testComposedRead()
    {
        io_context ioc(Backend);
        win_stream_handle h(ioc);
        auto p = test::make_pipe_pair();
        adopt(h, p);
        BOOST_TEST(test::write_all(p.client.get(), "abc", 3));
        BOOST_TEST(test::write_all(p.client.get(), "def", 3));

        std::error_code ec;
        std::size_t n = 0;
        char buf[6]{};
        auto reader = [&]() -> capy::task<> {
            auto [e, rn] =
                co_await capy::read(h, capy::mutable_buffer(buf, sizeof(buf)));
            ec = e;
            n  = rn;
        };
        capy::run_async(ioc.get_executor())(reader());
        ioc.run();
        BOOST_TEST(!ec);
        BOOST_TEST_EQ(n, 6u);
        BOOST_TEST(std::memcmp(buf, "abcdef", 6) == 0);
    }

    void testReleaseWithPendingFailsAndKeeps()
    {
        io_context a(Backend);
        io_context b(Backend);
        win_stream_handle ha(a);
        win_stream_handle hb(b);
        auto p = test::make_pipe_pair();
        adopt(ha, p);
        native_handle_type const held = ha.native_handle();

        std::error_code rec;
        char buf[4];
        auto reader = [&]() -> capy::task<> {
            [[maybe_unused]] auto [e, n] =
                co_await ha.read_some(capy::mutable_buffer(buf, sizeof(buf)));
            rec = e;
        };
        capy::run_async(a.get_executor())(reader());
        a.poll(); // the read is now issued and pending

        auto [bec, bh] = ha.release();
        BOOST_TEST(bec == std::errc::device_or_resource_busy);
        BOOST_TEST(bh == detail::invalid_native_handle);
        BOOST_TEST(ha.is_open());
        BOOST_TEST_EQ(ha.native_handle(), held);

        a.run(); // the cancelled read drains
        BOOST_TEST(rec == capy::cond::canceled);

        auto [rel_ec, released] = ha.release(); // idle now
        BOOST_TEST(!rel_ec);
        BOOST_TEST_EQ(released, held);
        BOOST_TEST(!ha.is_open());
        BOOST_TEST(!hb.assign(released)); // detached: another context adopts it
    }

    void testServerDisconnectIsEof()
    {
        io_context ioc(Backend);
        win_stream_handle h(ioc);
        auto p = test::make_pipe_pair_overlapped_client();
        BOOST_TEST(!h.assign(test::as_native(p.client.get())));
        p.client.release();

        std::error_code rec, wec;
        char buf[4];
        auto t = [&]() -> capy::task<> {
            ::FlushFileBuffers(p.server.get());
            ::DisconnectNamedPipe(p.server.get());
            [[maybe_unused]] auto [e1, n1] =
                co_await h.read_some(capy::mutable_buffer(buf, sizeof(buf)));
            rec = e1;
            [[maybe_unused]] auto [e2, n2] =
                co_await h.write_some(capy::const_buffer("x", 1));
            wec = e2;
        };
        capy::run_async(ioc.get_executor())(t());
        ioc.run();

        BOOST_TEST(rec == capy::cond::eof);
        BOOST_TEST(wec == std::errc::broken_pipe);
    }

    void testAssignRejectsSocket()
    {
        // A SOCKET reports FILE_TYPE_PIPE; adopting it would later close
        // it with CloseHandle.
        io_context ioc(Backend);
        tcp_socket s(ioc);
        BOOST_TEST(!s.open());
        win_stream_handle h(ioc);
        BOOST_TEST(
            h.assign(static_cast<native_handle_type>(s.native_handle())) ==
            std::errc::operation_not_supported);
        BOOST_TEST(!h.is_open());
    }

    void testStopRaceWithClose()
    {
        io_context ioc(Backend, 2);
        auto ex = ioc.get_executor();

        std::atomic<bool> quit{false};
        std::vector<std::thread> runners;
        for (int i = 0; i < 2; ++i)
            runners.emplace_back([&] {
                while (!quit.load(std::memory_order_acquire))
                    std::ignore = ioc.run_one_for(std::chrono::milliseconds(5));
            });

        for (int i = 0; i < 100; ++i)
        {
            win_stream_handle h(ioc);
            auto p = test::make_pipe_pair();
            adopt(h, p);

            std::stop_source ss;
            std::atomic<bool> done{false};
            char buf[8]{};
            capy::run_async(ex, ss.get_token())(
                [](win_stream_handle& sh, char* b,
                   std::atomic<bool>& d) -> capy::task<> {
                    std::ignore = co_await sh.read_some(capy::mutable_buffer(b, 8));
                    d.store(true, std::memory_order_release);
                }(h, buf, done));

            std::thread stopper([&] { ss.request_stop(); });
            h.close();
            stopper.join();

            for (int k = 0; k < 400 && !done.load(std::memory_order_acquire); ++k)
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
            BOOST_TEST(done.load(std::memory_order_acquire));
        }

        quit.store(true, std::memory_order_release);
        for (auto& t : runners)
            t.join();
    }

    void testCancelReleaseReassignStress()
    {
        io_context ioc(Backend, 2);
        auto ex = ioc.get_executor();

        win_stream_handle h(ioc);
        auto p = test::make_pipe_pair();
        adopt(h, p);

        for (int i = 0; i < 100; ++i)
        {
            std::atomic<bool> done1{false};
            char buf1[8]{};
            capy::run_async(ex)(
                [](win_stream_handle& sh, char* b,
                   std::atomic<bool>& d) -> capy::task<> {
                    std::ignore =
                        co_await sh.read_some(capy::mutable_buffer(b, 8));
                    d.store(true, std::memory_order_release);
                }(h, buf1, done1));

            // Drive coroutine 1 to its suspension point so the overlapped
            // ReadFile is guaranteed in flight before the worker runs.
            std::ignore = ioc.run_one();

            std::thread worker([&] { ioc.run(); });

            h.cancel();

            native_handle_type rel = detail::invalid_native_handle;
            auto const deadline =
                std::chrono::steady_clock::now() + std::chrono::seconds(5);
            for (int k = 0; std::chrono::steady_clock::now() < deadline; ++k)
            {
                auto [ec, nh] = h.release();
                if (!ec)
                {
                    rel = nh;
                    break;
                }
                if (k < 2000)
                    std::this_thread::yield();
                else
                    std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
            BOOST_TEST(rel != detail::invalid_native_handle);

            // Re-assign immediately after release() sees idle, exercising
            // slot_op::do_complete's in_flight release ordering.
            BOOST_TEST(!h.assign(rel));

            std::atomic<bool> done2{false};
            std::error_code ec2;
            std::size_t n2 = 0;
            char buf2[8]{};
            capy::run_async(ex)(
                [](win_stream_handle& sh, char* b, std::error_code& ec_out,
                   std::size_t& n_out, std::atomic<bool>& d) -> capy::task<> {
                    auto [ec, n] =
                        co_await sh.read_some(capy::mutable_buffer(b, 8));
                    ec_out = ec;
                    n_out  = n;
                    d.store(true, std::memory_order_release);
                }(h, buf2, ec2, n2, done2));

            BOOST_TEST(test::write_all(p.client.get(), "z", 1));

            worker.join();
            ioc.restart();

            // If worker exited before coroutine 2 was posted, finish it now.
            if (!done2.load(std::memory_order_acquire))
            {
                ioc.run();
                ioc.restart();
            }

            BOOST_TEST(done1.load(std::memory_order_acquire));
            BOOST_TEST(done2.load(std::memory_order_acquire));
            BOOST_TEST(!ec2);
            BOOST_TEST_EQ(n2, 1u);
        }

        h.close();
    }

    void run()
    {
        testConstruction();
        testAssignRejectsAnonymousPipe();
        testAssignRejectsDiskFile();
        testAssignRejectsInvalid();
        testAssignRejectsSelf();
        testAssignRejectsHandleBoundElsewhere();
        testAssignOnOpenKeepsPendingRead();
        testReadWrite();
        testConcurrentReadAndWrite();
        testEofWhenPeerCloses();
        testWriteToClosedPeerIsBrokenPipe();
        testMessageModeMoreData();
        testZeroLength();
        testCancelPendingRead();
        testStopTokenCancelsRead();
        testReleaseCancelsPendingRead();
        testReleaseIdleReadopts();
        testReleaseWhenClosedFails();
        testReleaseAfterCompletedReadReadopts();
        testComposedRead();
        testReleaseWithPendingFailsAndKeeps();
        testServerDisconnectIsEof();
        testAssignRejectsSocket();
        testStopRaceWithClose();
        testCancelReleaseReassignStress();
    }
};

COROSIO_BACKEND_TESTS(win_stream_handle_test, "boost.corosio.win_stream_handle")

} // namespace boost::corosio

#endif // BOOST_COROSIO_HAS_IOCP
