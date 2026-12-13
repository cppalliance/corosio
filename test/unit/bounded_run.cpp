//
// Copyright (c) 2026 Steve Gerbino
//
// Distributed under the Boost Software License, Version 1.0. (See accompanying
// file LICENSE_1_0.txt or copy at http://www.boost.org/LICENSE_1_0.txt)
//
// Official repository: https://github.com/cppalliance/corosio
//

// Bounded run variants (run_for / run_one_for / poll) on the reactor
// schedulers. Durations here bound how long a call may block; nothing
// asserts elapsed time, only that parked work stays parked and armed
// timers still fire within the bound.

#include <boost/corosio/detail/platform.hpp>

#if BOOST_COROSIO_HAS_EPOLL || BOOST_COROSIO_HAS_KQUEUE || \
    BOOST_COROSIO_HAS_SELECT

#include <boost/corosio/delay.hpp>
#include <boost/corosio/io_context.hpp>
#include <boost/corosio/tcp_acceptor.hpp>
#include <boost/corosio/tcp_socket.hpp>

#include <boost/corosio/test/socket_pair.hpp>

#include <boost/capy/buffers.hpp>
#include <boost/capy/cond.hpp>
#include <boost/capy/error.hpp>
#include <boost/capy/ex/run_async.hpp>
#include <boost/capy/task.hpp>

#include <chrono>
#include <thread>
#include <limits>
#include <stdexcept>
#include <system_error>

#include <poll.h>
#include <sys/socket.h>

#include "context.hpp"
#include "must.hpp"
#include "test_suite.hpp"

namespace boost::corosio {

template<auto Backend>
struct bounded_run_test
{
    void testRunForLeavesParkedReadParked()
    {
        io_context ioc(Backend);
        auto ex = ioc.get_executor();
        auto [s1, s2] = test::must(
            test::make_socket_pair<tcp_socket, tcp_acceptor, false>(ioc));

        char buf[8];
        std::error_code rec;
        bool resumed = false;
        auto reader  = [&]() -> capy::task<> {
            auto [ec, n] =
                co_await s1.read_some(capy::mutable_buffer(buf, sizeof(buf)));
            std::ignore = n;
            rec         = ec;
            resumed     = true;
        };
        capy::run_async(ex)(reader());
        std::ignore = ioc.poll();

        std::ignore = ioc.run_for(std::chrono::milliseconds(50));
        BOOST_TEST(!resumed);

        s1.cancel();
        ioc.restart();
        ioc.run();
        BOOST_TEST(resumed);
        BOOST_TEST(rec == capy::cond::canceled);
    }

    void testRunOneForLeavesParkedReadParked()
    {
        io_context ioc(Backend);
        auto ex = ioc.get_executor();
        auto [s1, s2] = test::must(
            test::make_socket_pair<tcp_socket, tcp_acceptor, false>(ioc));

        char buf[8];
        bool resumed = false;
        auto reader  = [&]() -> capy::task<> {
            auto [ec, n] =
                co_await s1.read_some(capy::mutable_buffer(buf, sizeof(buf)));
            std::ignore = n;
            std::ignore = ec;
            resumed     = true;
        };
        capy::run_async(ex)(reader());
        std::ignore = ioc.poll();

        // Only the parked read is left, so each slice waits out its
        // bound.
        std::ignore = ioc.run_one_for(std::chrono::milliseconds(20));
        std::ignore = ioc.run_one_for(std::chrono::milliseconds(20));
        BOOST_TEST(!resumed);

        s1.cancel();
        ioc.restart();
        ioc.run();
        BOOST_TEST(resumed);
    }

    void testRunForFiresArmedDelay()
    {
        io_context ioc(Backend);
        auto ex = ioc.get_executor();

        bool fired = false;
        auto task  = [&]() -> capy::task<> {
            std::ignore =
                co_await corosio::delay(std::chrono::milliseconds(10));
            fired = true;
        };
        capy::run_async(ex)(task());

        // The bound exceeds the delay, so the scheduler's timed wait
        // must be capped by the timer and the delay must complete.
        std::ignore = ioc.run_for(std::chrono::seconds(20));
        BOOST_TEST(fired);
    }

    void testPollLeavesParkedReadParked()
    {
        io_context ioc(Backend);
        auto ex = ioc.get_executor();
        auto [s1, s2] = test::must(
            test::make_socket_pair<tcp_socket, tcp_acceptor, false>(ioc));

        char buf[8];
        bool resumed = false;
        auto reader  = [&]() -> capy::task<> {
            auto [ec, n] =
                co_await s1.read_some(capy::mutable_buffer(buf, sizeof(buf)));
            std::ignore = n;
            std::ignore = ec;
            resumed     = true;
        };
        capy::run_async(ex)(reader());

        std::ignore = ioc.poll();
        BOOST_TEST(!resumed);
        ioc.restart();
        std::ignore = ioc.poll_one();
        BOOST_TEST(!resumed);

        // Queued work alongside the parked read makes the reactor pass
        // run with a zero timeout instead of blocking.
        bool posted = false;
        auto nop    = [&]() -> capy::task<> {
            posted = true;
            co_return;
        };
        capy::run_async(ex)(nop());
        ioc.restart();
        std::ignore = ioc.poll();
        BOOST_TEST(posted);
        BOOST_TEST(!resumed);

        // With nothing queued the reactor pass itself runs with a
        // zero timeout.
        ioc.restart();
        std::ignore = ioc.poll();
        BOOST_TEST(!resumed);

        s1.cancel();
        ioc.restart();
        ioc.run();
        BOOST_TEST(resumed);
    }

    // Data waiting for a parked read is ready work, so a poll must
    // check the reactor even when nothing else is queued.
    void pollCompletesReadyRead(bool one)
    {
        io_context ioc(Backend);
        auto ex       = ioc.get_executor();
        auto [s1, s2] = test::must(
            test::make_socket_pair<tcp_socket, tcp_acceptor, false>(ioc));

        char buf[8];
        std::error_code rec;
        bool resumed = false;
        auto reader  = [&]() -> capy::task<> {
            auto [ec, n] =
                co_await s1.read_some(capy::mutable_buffer(buf, sizeof(buf)));
            std::ignore = n;
            rec         = ec;
            resumed     = true;
        };
        capy::run_async(ex)(reader());
        std::ignore = ioc.poll();
        BOOST_TEST(!resumed);

        char const c = 'x';
        BOOST_TEST_EQ(::send(s2.native_handle(), &c, 1, 0), 1);
        pollfd pfd{};
        pfd.fd     = s1.native_handle();
        pfd.events = POLLIN;
        BOOST_TEST_EQ(::poll(&pfd, 1, -1), 1);

        // On Darwin ::poll can report the byte before kqueue does, so one
        // pass may find nothing. Without the fix, no number of polls
        // completes the read.
        auto const deadline =
            std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (!resumed && std::chrono::steady_clock::now() < deadline)
        {
            ioc.restart();
            std::ignore = one ? ioc.poll_one() : ioc.poll();
            if (!resumed)
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        BOOST_TEST(resumed);
        BOOST_TEST(!rec);
    }

    void testPollCompletesReadyRead()
    {
        pollCompletesReadyRead(false);
    }

    void testPollOneCompletesReadyRead()
    {
        pollCompletesReadyRead(true);
    }

    // A timer past its deadline is ready work, found by the same reactor
    // pass as ready I/O.
    void pollFiresExpiredTimer(bool one)
    {
        io_context ioc(Backend);
        auto ex = ioc.get_executor();

        bool fired = false;
        auto const tp =
            std::chrono::steady_clock::now() + std::chrono::milliseconds(20);
        auto waiter = [&]() -> capy::task<> {
            auto [ec] = co_await corosio::delay(tp);
            fired     = !ec;
        };
        capy::run_async(ex)(waiter());
        std::ignore = ioc.poll();

        std::this_thread::sleep_until(tp);

        std::ignore = one ? ioc.poll_one() : ioc.poll();
        BOOST_TEST(fired);
    }

    void testPollFiresExpiredTimer()
    {
        pollFiresExpiredTimer(false);
    }

    void testPollOneFiresExpiredTimer()
    {
        pollFiresExpiredTimer(true);
    }

    // A bounded wait runs what its reactor pass found, instead of
    // leaving it queued for the next call.
    void testBoundedPassRunsWhatItFound()
    {
        struct probe_context : io_context
        {
            using io_context::io_context;

            std::size_t wait_one(long usec)
            {
                return sched_->wait_one(usec);
            }
        };

        probe_context ioc(Backend);
        auto ex       = ioc.get_executor();
        auto [s1, s2] = test::must(
            test::make_socket_pair<tcp_socket, tcp_acceptor, false>(ioc));

        char buf[8];
        bool resumed = false;
        auto reader  = [&]() -> capy::task<> {
            auto [ec, n] =
                co_await s1.read_some(capy::mutable_buffer(buf, sizeof(buf)));
            std::ignore = n;
            std::ignore = ec;
            resumed     = true;
        };
        capy::run_async(ex)(reader());
        std::ignore = ioc.poll();

        char const c = 'x';
        BOOST_TEST_EQ(::send(s2.native_handle(), &c, 1, 0), 1);
        pollfd pfd{};
        pfd.fd     = s1.native_handle();
        pfd.events = POLLIN;
        BOOST_TEST_EQ(::poll(&pfd, 1, -1), 1);

        BOOST_TEST_EQ(ioc.wait_one(30'000'000), 1u);
        BOOST_TEST(resumed);
    }

    void testTwoThreadBoundedFollower()
    {
        // Two threads inside the scheduler: one holds reactor
        // leadership on a parked read, the other's bounded slices take
        // the follower timed wait. Bounds cap blocking; nothing
        // asserts elapsed time.
        io_context ioc(Backend);
        auto ex = ioc.get_executor();
        auto [s1, s2] = test::must(
            test::make_socket_pair<tcp_socket, tcp_acceptor, false>(ioc));

        char buf[8];
        bool resumed = false;
        auto reader  = [&]() -> capy::task<> {
            auto [ec, n] =
                co_await s1.read_some(capy::mutable_buffer(buf, sizeof(buf)));
            std::ignore = n;
            std::ignore = ec;
            resumed     = true;
        };
        capy::run_async(ex)(reader());

        std::thread follower([&] {
            for (int i = 0; i < 5 && !resumed; ++i)
            {
                std::ignore = ioc.run_one_for(std::chrono::milliseconds(20));
                std::ignore = ioc.poll();
            }
        });
        for (int i = 0; i < 5 && !resumed; ++i)
            std::ignore = ioc.run_one_for(std::chrono::milliseconds(20));
        follower.join();
        BOOST_TEST(!resumed);

        s1.cancel();
        ioc.restart();
        ioc.run();
        BOOST_TEST(resumed);
    }

    void testOversizeBudgetThrows()
    {
        io_context_options opts;
        opts.inline_budget_max = (std::numeric_limits<unsigned>::max)();
        BOOST_TEST_THROWS(
            ([&] { io_context tmp(Backend, opts); }()), std::invalid_argument);
    }

    // run_one() on a context with no outstanding work returns 0 at once,
    // taking the idle early-out before the event loop.
    void testRunOneOnIdleReturnsZero()
    {
        io_context ioc(Backend);
        BOOST_TEST(ioc.run_one() == 0);
    }

    void run()
    {
        testRunForLeavesParkedReadParked();
        testRunOneForLeavesParkedReadParked();
        testRunForFiresArmedDelay();
        testPollLeavesParkedReadParked();
        testPollCompletesReadyRead();
        testPollOneCompletesReadyRead();
        testPollFiresExpiredTimer();
        testPollOneFiresExpiredTimer();
        testBoundedPassRunsWhatItFound();
        testTwoThreadBoundedFollower();
        testOversizeBudgetThrows();
        testRunOneOnIdleReturnsZero();
    }
};

COROSIO_REACTOR_BACKEND_TESTS(bounded_run_test, "boost.corosio.bounded_run")

} // namespace boost::corosio

#endif
